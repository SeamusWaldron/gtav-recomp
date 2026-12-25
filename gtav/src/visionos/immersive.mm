// gtav - visionOS immersive space: the compositor loop (docs/VISIONOS_PLAN.md, phases 2 and 3).
//
// Every display frame (90 Hz) it takes the predicted head pose from ARKit world tracking and draws
// the newest game frame, for each eye. The game renders at its own rate; the newest frame it
// published is shown again until the next one arrives.
//
// Head-locked (gtav_vr_head_locked, phase 3): the frame is drawn in the direction the head had
// when the game rendered it, at the game's field of view, around the head. The head turns the
// game camera (vr_camera.cpp), so the world in the frame lines up with the room's directions:
// between game frames the head moves on and the picture holds still, instead of swimming with it.
// Off, or before the game has a camera: a 16:9 screen fixed in the room, 3.2 m wide, 3 m in front
// of where the player looked when the space opened, at eye height.
//
// Recentre: hold both sticks in (L3 + R3) for 0.75 s; the reference (and the screen) moves to
// where the player looks.
// Compiled with ARC.
#include "immersive.h"

#import <GameController/GameController.h>
#import <UIKit/UIKit.h>
#include <SDL3/SDL.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <ARKit/ARKit.h>
#include <CompositorServices/CompositorServices.h>
#include <simd/simd.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

#include <rex/logging.h>

#include "../vr_camera.h"

namespace {

// The launch window (App.swift) holds SDL's hidden game window, which sizes its scene to 1280x720:
// an empty window with a grab bar in the room. Once the game draws in the space, that scene is
// closed. SwiftUI cannot do it: the game's main loop never hands the main queue back to it, so
// this goes through SDL's own main-thread callbacks. (Closing it before the game starts leaves
// SDL to put its window in the immersive scene, and the system kills the app.)
void CloseLauncherScene(void*) {
  for (UIScene* scene in UIApplication.sharedApplication.connectedScenes) {
    if (![scene.session.role isEqualToString:UIWindowSceneSessionRoleApplication]) continue;
    REXLOG_INFO("[immersive] closing the launch window's scene");
    [UIApplication.sharedApplication requestSceneSessionDestruction:scene.session
                                                            options:nil
                                                       errorHandler:^(NSError* error) {
                                                         REXLOG_WARN("[immersive] launch window close failed: {}",
                                                                     error.localizedDescription.UTF8String);
                                                       }];
  }
}

constexpr float kScreenDistance = 3.0f;  // metres in front of the player
constexpr float kScreenHalfWidth = 1.6f;
constexpr float kScreenHalfHeight = 0.9f;
constexpr double kRecentreHoldSeconds = 0.75;
// Head-locked frame: drawn this far away (only its angular size matters; far keeps the two eyes'
// views of the mono frame close together).
constexpr float kFrameDistance = 10.0f;
constexpr float kFrameAspect = 16.0f / 9.0f;

// The game frame is gamma-encoded in a UNORM texture and the drawable is sRGB: decode on read so
// the compositor's sRGB write encodes it back once. No game frame yet: a dim checkerboard.
const char* kShaderSource = R"(
#include <metal_stdlib>
using namespace metal;

struct Uniforms {
  float4x4 mvp;
  float4 params;  // x: 1 when the game frame is bound
};

struct VertexOut {
  float4 position [[position]];
  float2 uv;
};

vertex VertexOut screen_vs(uint vid [[vertex_id]], constant Uniforms& u [[buffer(0)]]) {
  const float2 corners[6] = {float2(-1, -1), float2(1, -1), float2(-1, 1),
                             float2(-1, 1),  float2(1, -1), float2(1, 1)};
  float2 p = corners[vid];
  VertexOut out;
  out.position = u.mvp * float4(p, 0.0, 1.0);
  out.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
  return out;
}

fragment float4 screen_fs(VertexOut in [[stage_in]], constant Uniforms& u [[buffer(0)]],
                          texture2d<float> game [[texture(0)]], sampler s [[sampler(0)]]) {
  float3 c;
  if (u.params.x > 0.5) {
    c = pow(game.sample(s, in.uv).rgb, 2.2);
  } else {
    float2 cell = floor(in.uv * float2(16.0, 9.0));
    c = fmod(cell.x + cell.y, 2.0) < 1.0 ? float3(0.03) : float3(0.08);
  }
  return float4(c, 1.0);
}

// Surround: an equirectangular panorama in screen-pose axes (x right, y up, z back), longitude 0
// straight ahead (-z), right positive; latitude up positive. Holds gamma-encoded colour, like the
// game frame.
struct FullVertexOut {
  float4 position [[position]];
  float2 ndc;
};

vertex FullVertexOut full_vs(uint vid [[vertex_id]]) {
  const float2 p[3] = {float2(-1, -1), float2(3, -1), float2(-1, 3)};
  FullVertexOut out;
  out.position = float4(p[vid], 0.0, 1.0);
  out.ndc = p[vid];
  return out;
}

struct PaintUniforms {
  float3x3 frame_from_ref;  // rows: the frame's right, up, back in screen-pose axes
  float4 proj;              // x: 1 / (tan(fov/2) * aspect), y: 1 / tan(fov/2), z: inset
};

// One texel of the panorama: the game frame where it covers that direction, else left as it was.
fragment float4 paint_fs(FullVertexOut in [[stage_in]], constant PaintUniforms& u [[buffer(0)]],
                         texture2d<float> game [[texture(0)]], sampler s [[sampler(0)]]) {
  const float2 uv = float2(in.ndc.x * 0.5 + 0.5, 0.5 - in.ndc.y * 0.5);
  const float lon = (uv.x - 0.5) * 2.0 * M_PI_F, lat = (0.5 - uv.y) * M_PI_F;
  const float3 d = float3(sin(lon) * cos(lat), sin(lat), -cos(lon) * cos(lat));
  const float3 c = u.frame_from_ref * d;
  if (c.z > -1e-3) discard_fragment();
  const float x = c.x / -c.z * u.proj.x, y = c.y / -c.z * u.proj.y;
  if (abs(x) > u.proj.z || abs(y) > u.proj.z) discard_fragment();
  return float4(game.sample(s, float2(x * 0.5 + 0.5, 0.5 - y * 0.5)).rgb, 1.0);
}

struct SkyUniforms {
  float4x4 inv_view_projection;  // the eye's, without translation: clip -> direction
  float3x3 ref_from_world;
};

fragment float4 sky_fs(FullVertexOut in [[stage_in]], constant SkyUniforms& u [[buffer(0)]],
                       texture2d<float> pano [[texture(0)]], sampler s [[sampler(0)]]) {
  const float4 p = u.inv_view_projection * float4(in.ndc, 1.0, 1.0);
  const float3 r = u.ref_from_world * normalize(p.xyz / p.w);
  const float lon = atan2(r.x, -r.z), lat = asin(clamp(r.y, -1.0, 1.0));
  const float2 uv = float2(lon / (2.0 * M_PI_F) + 0.5, 0.5 - lat / M_PI_F);
  return float4(pow(pano.sample(s, uv).rgb, 2.2), 1.0);
}
)";

struct Uniforms {
  simd_float4x4 mvp;
  simd_float4 params;
};

struct PaintUniforms {
  simd_float3x3 frame_from_ref;
  simd_float4 proj;
};

struct SkyUniforms {
  simd_float4x4 inv_view_projection;
  simd_float3x3 ref_from_world;
};

constexpr NSUInteger kPanoWidth = 4096, kPanoHeight = 2048;

std::atomic<bool> g_active{false};
std::mutex g_game_mutex;
id<MTLTexture> g_game_texture = nil;
GtavImmersivePose g_game_pose = {};

// The screen's transform in the world: facing the player, kScreenDistance along where they look
// (levelled), at their eye height.
simd_float4x4 PlaceScreen(simd_float4x4 head) {
  simd_float3 position = head.columns[3].xyz;
  simd_float3 forward = -head.columns[2].xyz;
  forward.y = 0.0f;
  forward = simd_length(forward) < 1e-3f ? simd_make_float3(0, 0, -1) : simd_normalize(forward);
  simd_float3 z = -forward;  // the screen's front faces the player
  simd_float3 y = simd_make_float3(0, 1, 0);
  simd_float3 x = simd_cross(y, z);
  simd_float3 center = position + forward * kScreenDistance;
  return simd_matrix(simd_make_float4(x, 0), simd_make_float4(y, 0), simd_make_float4(z, 0),
                     simd_make_float4(center, 1));
}

// Phase 3: the head's rotation relative to the screen (the recentre pose, levelled) turns the
// game camera. ARKit axes are x right, y up, z back, and so are the game camera's rows (right,
// up, back), so the relative rotation goes over as it is.
void SendHeadRotation(simd_float4x4 screen, simd_float4x4 head) {
  simd_float3x3 ref = simd_matrix(screen.columns[0].xyz, screen.columns[1].xyz, screen.columns[2].xyz);
  simd_float3x3 rot = simd_matrix(head.columns[0].xyz, head.columns[1].xyz, head.columns[2].xyz);
  simd_float3x3 rel = simd_mul(simd_transpose(ref), rot);  // head axes in screen coordinates
  float out[9];
  for (int c = 0; c < 3; ++c)
    for (int i = 0; i < 3; ++i) out[3 * c + i] = rel.columns[c][i];
  gtav::vr::SetHeadRotation(out);
}

// Yaw (right positive) and pitch (up positive) of the head's forward relative to the screen pose,
// as vr_camera.cpp measures them.
void HeadAngles(simd_float4x4 screen, simd_float4x4 head, float& yaw, float& pitch) {
  simd_float3x3 ref = simd_matrix(screen.columns[0].xyz, screen.columns[1].xyz, screen.columns[2].xyz);
  simd_float3 f = simd_mul(simd_transpose(ref), -head.columns[2].xyz);
  yaw = atan2f(f.x, -f.z);
  pitch = asinf(simd_clamp(f.y, -1.0f, 1.0f));
}

simd_float3x3 ScreenAxes(simd_float4x4 screen) {
  return simd_matrix(screen.columns[0].xyz, screen.columns[1].xyz, screen.columns[2].xyz);
}

// The frame's axes for yaw / pitch, in screen axes: Ry(-yaw) * Rx(pitch), columns right, up, back.
simd_float3x3 FrameAxes(float yaw, float pitch) {
  const float cy = cosf(-yaw), sy = sinf(-yaw), cp = cosf(pitch), sp = sinf(pitch);
  return simd_matrix(simd_make_float3(cy, 0, -sy), simd_make_float3(sy * sp, cp, cy * sp),
                     simd_make_float3(sy * cp, -sp, cy * cp));
}

// The head-locked frame's transform (scaled to its size): facing the eyes from yaw / pitch relative
// to the screen pose, around the head's current position, kFrameDistance away.
simd_float4x4 PlaceFrame(simd_float4x4 screen, simd_float4x4 head, float yaw, float pitch, float fov) {
  const simd_float3x3 axes = simd_mul(ScreenAxes(screen), FrameAxes(yaw, pitch));
  const simd_float3 x = axes.columns[0], y = axes.columns[1], z = axes.columns[2];
  const float half_h = kFrameDistance * tanf(fov * float(M_PI) / 360.0f);
  const float half_w = half_h * kFrameAspect;
  const simd_float3 center = head.columns[3].xyz - z * kFrameDistance;
  return simd_matrix(simd_make_float4(x * half_w, 0), simd_make_float4(y * half_h, 0), simd_make_float4(z, 0),
                     simd_make_float4(center, 1));
}

// Both sticks pressed on any connected controller (read directly, beside SDL's own reading).
bool RecentreButtonsHeld() {
  for (GCController* controller in GCController.controllers) {
    GCExtendedGamepad* pad = controller.extendedGamepad;
    if (pad && pad.leftThumbstickButton.isPressed && pad.rightThumbstickButton.isPressed) return true;
  }
  return false;
}

std::vector<cp_drawable_t> Drawables(cp_frame_t frame) {
  std::vector<cp_drawable_t> out;
  if (@available(visionOS 26.0, *)) {
    cp_drawable_array_t array = cp_frame_query_drawables(frame);
    for (size_t i = 0, n = cp_drawable_array_get_count(array); i < n; ++i)
      out.push_back(cp_drawable_array_get_drawable(array, i));
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (cp_drawable_t d = cp_frame_query_drawable(frame)) out.push_back(d);
#pragma clang diagnostic pop
  }
  return out;
}

}  // namespace

extern "C" bool gtav_immersive_active(void) { return g_active.load(); }

extern "C" void gtav_immersive_publish(void* mtl_texture, const GtavImmersivePose* pose) {
  std::lock_guard<std::mutex> lock(g_game_mutex);
  g_game_texture = (__bridge id<MTLTexture>)mtl_texture;
  g_game_pose = pose ? *pose : GtavImmersivePose{};
}

extern "C" void gtav_immersive_run(cp_layer_renderer_t layer) {
  id<MTLDevice> device = cp_layer_renderer_get_device(layer);
  id<MTLCommandQueue> queue = [device newCommandQueue];
  cp_layer_renderer_configuration_t config = cp_layer_renderer_get_configuration(layer);

  NSError* error = nil;
  id<MTLLibrary> library = [device newLibraryWithSource:@(kShaderSource) options:nil error:&error];
  if (!library) {
    REXLOG_ERROR("[immersive] shader compile failed: {}", error.localizedDescription.UTF8String);
    return;
  }
  MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [library newFunctionWithName:@"screen_vs"];
  pd.fragmentFunction = [library newFunctionWithName:@"screen_fs"];
  pd.colorAttachments[0].pixelFormat = cp_layer_renderer_configuration_get_color_format(config);
  pd.depthAttachmentPixelFormat = cp_layer_renderer_configuration_get_depth_format(config);
  id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
  if (!pipeline) {
    REXLOG_ERROR("[immersive] pipeline failed: {}", error.localizedDescription.UTF8String);
    return;
  }
  MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
  dd.depthCompareFunction = MTLCompareFunctionGreater;  // reverse Z: the compositor clears to 0
  dd.depthWriteEnabled = YES;
  id<MTLDepthStencilState> depth_state = [device newDepthStencilStateWithDescriptor:dd];
  MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
  sd.minFilter = MTLSamplerMinMagFilterLinear;
  sd.magFilter = MTLSamplerMinMagFilterLinear;
  sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
  sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
  id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
  // Bound while there is no game frame yet (Metal wants a texture in the slot).
  MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                               width:1
                                                                              height:1
                                                                           mipmapped:NO];
  id<MTLTexture> placeholder = [device newTextureWithDescriptor:td];

  // Surround (gtav_vr_surround): the panorama, the pass that paints a game frame into it and the
  // one that draws it around the eyes.
  MTLTextureDescriptor* pano_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:kPanoWidth
                                                                                     height:kPanoHeight
                                                                                  mipmapped:NO];
  pano_desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  pano_desc.storageMode = MTLStorageModePrivate;
  id<MTLTexture> pano = [device newTextureWithDescriptor:pano_desc];
  MTLRenderPipelineDescriptor* paint_pd = [MTLRenderPipelineDescriptor new];
  paint_pd.vertexFunction = [library newFunctionWithName:@"full_vs"];
  paint_pd.fragmentFunction = [library newFunctionWithName:@"paint_fs"];
  paint_pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  id<MTLRenderPipelineState> paint_pipeline = [device newRenderPipelineStateWithDescriptor:paint_pd error:&error];
  MTLRenderPipelineDescriptor* sky_pd = [MTLRenderPipelineDescriptor new];
  sky_pd.vertexFunction = [library newFunctionWithName:@"full_vs"];
  sky_pd.fragmentFunction = [library newFunctionWithName:@"sky_fs"];
  sky_pd.colorAttachments[0].pixelFormat = cp_layer_renderer_configuration_get_color_format(config);
  sky_pd.depthAttachmentPixelFormat = cp_layer_renderer_configuration_get_depth_format(config);
  id<MTLRenderPipelineState> sky_pipeline = [device newRenderPipelineStateWithDescriptor:sky_pd error:&error];
  if (!pano || !paint_pipeline || !sky_pipeline) {
    REXLOG_ERROR("[immersive] surround setup failed: {}", error ? error.localizedDescription.UTF8String : "no texture");
    pano = nil;
  }
  MTLDepthStencilDescriptor* sky_dd = [MTLDepthStencilDescriptor new];
  sky_dd.depthCompareFunction = MTLCompareFunctionAlways;  // behind everything: writes no depth
  sky_dd.depthWriteEnabled = NO;
  id<MTLDepthStencilState> sky_depth = [device newDepthStencilStateWithDescriptor:sky_dd];
  MTLSamplerDescriptor* wrap_sd = [MTLSamplerDescriptor new];
  wrap_sd.minFilter = MTLSamplerMinMagFilterLinear;
  wrap_sd.magFilter = MTLSamplerMinMagFilterLinear;
  wrap_sd.sAddressMode = MTLSamplerAddressModeRepeat;  // longitude wraps
  wrap_sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
  id<MTLSamplerState> wrap_sampler = [device newSamplerStateWithDescriptor:wrap_sd];
  bool pano_clear = true;            // cleared before its next paint (start, recentre)
  bool pano_painted = false;         // holds anything
  uint32_t pano_recentres = 0;       // the reference it was painted in
  void* last_painted = nullptr;      // the game frame painted last
  uint64_t paints = 0;

  ar_session_t session = ar_session_create();
  ar_world_tracking_configuration_t world_config = ar_world_tracking_configuration_create();
  ar_world_tracking_provider_t world = ar_world_tracking_provider_create(world_config);
  ar_data_providers_t providers = ar_data_providers_create();
  ar_data_providers_add_data_provider(providers, world);
  ar_session_run(session, providers);

  REXLOG_INFO("[immersive] compositor loop started ({}, {} views per drawable)", device.name.UTF8String,
              cp_layer_renderer_configuration_get_layout(config) == cp_layer_renderer_layout_dedicated
                  ? "dedicated textures"
                  : "shared/layered");
  g_active = true;
  bool placed = false;
  simd_float4x4 screen = PlaceScreen(matrix_identity_float4x4);
  const simd_float4x4 scale = simd_matrix(simd_make_float4(kScreenHalfWidth, 0, 0, 0),
                                          simd_make_float4(0, kScreenHalfHeight, 0, 0),
                                          simd_make_float4(0, 0, 1, 0), simd_make_float4(0, 0, 0, 1));
  uint64_t frames = 0, tracked = 0, head_locked = 0;
  CFTimeInterval recentre_since = 0;  // when L3 + R3 went down; 0 while not held
  bool recentre_armed = true;         // one recentre per press
  bool launcher_closed = false;       // CloseLauncherScene sent

  for (bool running = true; running;) {
    @autoreleasepool {
      switch (cp_layer_renderer_get_state(layer)) {
        case cp_layer_renderer_state_paused:
          cp_layer_renderer_wait_until_running(layer);
          continue;
        case cp_layer_renderer_state_invalidated:
          running = false;
          continue;
        default:
          break;
      }
      cp_frame_t frame = cp_layer_renderer_query_next_frame(layer);
      if (!frame) continue;
      cp_frame_timing_t timing = cp_frame_predict_timing(frame);
      if (!timing) continue;
      cp_frame_start_update(frame);
      if (RecentreButtonsHeld()) {
        CFTimeInterval now = CACurrentMediaTime();
        if (!recentre_since) recentre_since = now;
        if (recentre_armed && now - recentre_since >= kRecentreHoldSeconds) {
          placed = false;  // placed again from the next tracked head pose
          recentre_armed = false;
        }
      } else {
        recentre_since = 0;
        recentre_armed = true;
      }
      cp_frame_end_update(frame);
      cp_time_wait_until(cp_frame_timing_get_optimal_input_time(timing));
      cp_frame_start_submission(frame);

      id<MTLTexture> game;
      GtavImmersivePose pose;
      {
        std::lock_guard<std::mutex> lock(g_game_mutex);
        game = g_game_texture;
        pose = g_game_pose;
      }
      if (game && !launcher_closed) {
        launcher_closed = true;
        SDL_RunOnMainThread(CloseLauncherScene, nullptr, false);
      }
      const bool lock_to_pose = game && pose.valid && gtav::vr::HeadLockedDisplay();
      id<MTLCommandBuffer> cmd = [queue commandBuffer];

      // Surround: a new game frame, rendered in the current reference, is painted into the
      // panorama at its render pose. A recentre moves the reference: the panorama starts again.
      const bool surround = pano && lock_to_pose && gtav::vr::SurroundDisplay();
      const uint32_t recentres = gtav::vr::RecentreCount();
      if (recentres != pano_recentres) {
        pano_recentres = recentres;
        pano_clear = true;
        pano_painted = false;
      }
      if (surround && placed && pose.recentres == recentres && (__bridge void*)game != last_painted) {
        last_painted = (__bridge void*)game;
        const float t = tanf(pose.fov * float(M_PI) / 360.0f);
        PaintUniforms pu;
        pu.frame_from_ref = simd_transpose(FrameAxes(pose.yaw, pose.pitch));
        pu.proj = simd_make_float4(1.0f / (t * kFrameAspect), 1.0f / t, gtav::vr::SurroundInset(), 0);
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = pano;
        rp.colorAttachments[0].loadAction = pano_clear ? MTLLoadActionClear : MTLLoadActionLoad;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:paint_pipeline];
        [enc setFragmentBytes:&pu length:sizeof(pu) atIndex:0];
        [enc setFragmentTexture:game atIndex:0];
        [enc setFragmentSamplerState:sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        pano_clear = false;
        pano_painted = true;
        paints++;
      }
      for (cp_drawable_t drawable : Drawables(frame)) {
        CFTimeInterval when =
            cp_time_to_cf_time_interval(cp_frame_timing_get_presentation_time(cp_drawable_get_frame_timing(drawable)));
        ar_device_anchor_t anchor = ar_device_anchor_create();
        simd_float4x4 head = matrix_identity_float4x4;
        if (ar_world_tracking_provider_query_device_anchor_at_timestamp(world, when, anchor) ==
            ar_device_anchor_query_status_success) {
          head = ar_anchor_get_origin_from_anchor_transform(anchor);
          cp_drawable_set_device_anchor(drawable, anchor);
          tracked++;
          if (!placed) {
            screen = PlaceScreen(head);
            placed = true;
            gtav::vr::Recentred();  // the reference pose moved: not a head turn
            const float height = screen.columns[3].y;
            REXLOG_INFO("[immersive] screen placed {:.2f} m ahead at height {:.2f} m{}", kScreenDistance, height,
                        frames ? " (recentred)" : "");
          }
          SendHeadRotation(screen, head);
        }
        simd_float4x4 model = simd_mul(screen, scale);
        if (lock_to_pose) {
          float yaw = pose.yaw, pitch = pose.pitch;
          // Rendered before the last recentre: its angles are from the old reference. Shown
          // straight ahead until a frame for the new one arrives.
          if (pose.recentres != gtav::vr::RecentreCount()) HeadAngles(screen, head, yaw, pitch);
          model = PlaceFrame(screen, head, yaw, pitch, pose.fov);
          head_locked++;
        }
        for (size_t v = 0, n = cp_drawable_get_view_count(drawable); v < n; ++v) {
          cp_view_t view = cp_drawable_get_view(drawable, v);
          cp_view_texture_map_t map = cp_view_get_view_texture_map(view);
          size_t index = cp_view_texture_map_get_texture_index(map);
          simd_float4x4 view_matrix = simd_inverse(simd_mul(head, cp_view_get_transform(view)));
          simd_float4x4 projection =
              cp_drawable_compute_projection(drawable, cp_axis_direction_convention_right_up_back, v);
          Uniforms u;
          u.mvp = simd_mul(projection, simd_mul(view_matrix, model));
          u.params = simd_make_float4(game ? 1.0f : 0.0f, 0, 0, 0);

          MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
          rp.colorAttachments[0].texture = cp_drawable_get_color_texture(drawable, index);
          rp.colorAttachments[0].loadAction = MTLLoadActionClear;
          rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
          rp.colorAttachments[0].storeAction = MTLStoreActionStore;
          rp.depthAttachment.texture = cp_drawable_get_depth_texture(drawable, index);
          rp.depthAttachment.loadAction = MTLLoadActionClear;
          rp.depthAttachment.clearDepth = 0.0;
          rp.depthAttachment.storeAction = MTLStoreActionStore;
          id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:rp];
          [enc setViewport:cp_view_texture_map_get_viewport(map)];
          if (surround && pano_painted) {
            simd_float4x4 view_rot = view_matrix;
            view_rot.columns[3] = simd_make_float4(0, 0, 0, 1);
            SkyUniforms su;
            su.inv_view_projection = simd_inverse(simd_mul(projection, view_rot));
            su.ref_from_world = simd_transpose(ScreenAxes(screen));
            [enc setRenderPipelineState:sky_pipeline];
            [enc setDepthStencilState:sky_depth];
            [enc setFragmentBytes:&su length:sizeof(su) atIndex:0];
            [enc setFragmentTexture:pano atIndex:0];
            [enc setFragmentSamplerState:wrap_sampler atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
          }
          [enc setRenderPipelineState:pipeline];
          [enc setDepthStencilState:depth_state];
          [enc setVertexBytes:&u length:sizeof(u) atIndex:0];
          [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
          [enc setFragmentTexture:game ? game : placeholder atIndex:0];
          [enc setFragmentSamplerState:sampler atIndex:0];
          [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
          [enc endEncoding];
        }
        cp_drawable_encode_present(drawable, cmd);
      }
      [cmd commit];
      cp_frame_end_submission(frame);
      if (++frames % 900 == 0) {
        REXLOG_INFO("[immersive] {} frames, head tracked in {}, head-locked in {}, surround paints {}, game frame {}{}",
                    frames, tracked, head_locked, paints, game ? "shown" : "not published yet",
                    lock_to_pose ? fmt::format(" (yaw {:.1f} pitch {:.1f} fov {:.1f})", pose.yaw * 180 / M_PI,
                                               pose.pitch * 180 / M_PI, pose.fov)
                                 : std::string());
      }
    }
  }
  g_active = false;
  REXLOG_INFO("[immersive] compositor loop ended after {} frames", frames);
}
