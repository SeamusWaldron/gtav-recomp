// gtav - VR phase 3: the player's head turns the game's own camera (see vr_camera.h).
//
// The game keeps its viewports in a list at 0x839FF470 + 2144 (count at + 2148); each holds a
// 944-byte grcViewport at + 16 (camera matrix at + 192: rows right, up, back, position,
// big-endian floats, world Z up; view matrix, its inverse, at + 256). Every render phase takes
// its own copy of a game viewport with sub_832B84C8, through its vtable (sub_826C8000,
// sub_826C5BD8...). Turning those copies turns the picture; the game viewports themselves, and
// so the camera system and the game's logic, are left alone and nothing accumulates. The
// position stays.
//
// The per-frame view update sub_825A2860 also copies the largest game viewport into
// 0x839FF470 + 2192 (sub_8231E430) and sets the main viewport and the CPU culling frustum from
// it; that copy is turned too and put back when the update returns. Turning only that one turned
// the culling but not the picture (docs/VR_CAMERA.md).

#include "vr_camera.h"

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <vector>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>

REXCVAR_DEFINE_DOUBLE(gtav_vr_test_yaw, 0.0, "GTAV",
                      "VR test: turn the game camera this many degrees to the right (0: off)");
REXCVAR_DEFINE_BOOL(gtav_vr_test_sweep, false, "GTAV",
                    "VR test: swing the game camera 30 degrees left and right every 5 s");
REXCVAR_DEFINE_BOOL(gtav_vr_restore, true, "GTAV",
                    "VR research: put the camera back when the frame update returns");
REXCVAR_DEFINE_BOOL(gtav_vr_head_aims, false, "GTAV",
                    "VR: the head turns the game camera's own heading and pitch, like the stick, so "
                    "the game aims where the head looks. The third-person camera then swings around "
                    "the player and smooths the turn, so a frame shown at the head's pose does not "
                    "hold still (off: gtav_vr_turn_frame or gtav_vr_turn_copies)");
REXCVAR_DEFINE_BOOL(gtav_vr_turn_frame, true, "GTAV",
                    "VR: turn the finished camera frame by the head's yaw and pitch, in place: the "
                    "camera stays where the game put it and only looks where the head looks, exactly "
                    "as far, so the frame shown at that pose holds still in the room. The aim does "
                    "not follow the head. Not with gtav_vr_head_aims, or the turn doubles");
REXCVAR_DEFINE_BOOL(gtav_vr_turn_copies, true, "GTAV",
                    "VR: turn every copy taken of a game viewport (the render phases take "
                    "theirs with sub_832B84C8)");
REXCVAR_DEFINE_BOOL(gtav_vr_log, false, "GTAV",
                    "VR: log once a second how the camera was turned");
REXCVAR_DEFINE_BOOL(gtav_vr_trace, false, "GTAV",
                    "VR research: log ten times a second the active camera's heading before and "
                    "after the head's step and after its update");
REXCVAR_DEFINE_BOOL(gtav_vr_head_locked, true, "GTAV",
                    "VR: show each game frame in the direction the head had when it was rendered, "
                    "sized to its field of view, so the world holds still around the player (off: "
                    "on a screen fixed in the room). With gtav_vr_fov the frame fills the view");
REXCVAR_DEFINE_DOUBLE(gtav_vr_fov, 80.0, "GTAV",
                      "VR: the game camera's vertical field of view in degrees, so the frame shown "
                      "at its render pose fills the headset's view (0: the game's own, 30-50 "
                      "degrees, which leaves a small picture following the gaze). Aiming no longer "
                      "zooms while it is set");
REXCVAR_DEFINE_BOOL(gtav_vr_surround, false, "GTAV",
                    "VR (with gtav_vr_head_locked): paint every game frame onto a panorama fixed in "
                    "the room at its render pose, so the world surrounds the player; where the player "
                    "is not looking shows the last view seen there");
REXCVAR_DEFINE_DOUBLE(gtav_vr_surround_inset, 0.8, "GTAV",
                      "VR: the part of each frame painted into the panorama (1: all of it), so the "
                      "HUD at the frame's edges is not stamped around the room");
REXCVAR_DEFINE_DOUBLE(gtav_vr_fov_scale, 1.0, "GTAV",
                      "VR: multiplies the game's field of view when sizing the head-locked frame "
                      "(tuning: the world should hold still while the head turns)");
REXCVAR_DEFINE_BOOL(gtav_vr_diff, false, "GTAV",
                    "VR research: log once a second the angle-sized floats that changed in the "
                    "gameplay director and the cameras updated that frame");

namespace gtav::vr {

constexpr uint32_t kCameraObject = 0x839FF470;
constexpr uint32_t kCameraMatrix = kCameraObject + 2384;  // 0x839FFDC0

std::mutex g_head_mutex;
float g_head[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
std::atomic<bool> g_head_set{false};

uint32_t LoadBE(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float FloatBE(const uint8_t* p) {
  uint32_t u = LoadBE(p);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
void StoreFloatBE(uint8_t* p, float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  p[0] = uint8_t(u >> 24), p[1] = uint8_t(u >> 16), p[2] = uint8_t(u >> 8), p[3] = uint8_t(u);
}

// The rotation to apply now (column-major, camera frame); false when there is none.
bool CurrentRotation(float out[9]) {
  if (g_head_set.load(std::memory_order_acquire)) {
    std::lock_guard<std::mutex> lock(g_head_mutex);
    std::memcpy(out, g_head, sizeof(g_head));
    return true;
  }
  double yaw = REXCVAR_GET(gtav_vr_test_yaw);
  if (REXCVAR_GET(gtav_vr_test_sweep)) {
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    double t = duration<double>(steady_clock::now() - start).count();
    yaw += 30.0 * std::sin(t * 2 * M_PI / 5.0);
  }
  if (yaw == 0) return false;
  // Turning right by yaw: right' = cos R + sin B, back' = cos B - sin R, up stays.
  float c = float(std::cos(yaw * M_PI / 180)), s = float(std::sin(yaw * M_PI / 180));
  const float r[9] = {c, 0, s, 0, 1, 0, -s, 0, c};
  std::memcpy(out, r, sizeof(r));
  return true;
}

void Log(const uint8_t* before, const uint8_t* after) {
  static std::atomic<uint32_t> frames{0};
  static std::atomic<int64_t> last{0};
  frames.fetch_add(1);
  int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
  if (int64_t prev = last.load(); now != prev && last.compare_exchange_strong(prev, now))
    REXLOG_INFO("[vr] {} frames turned; back ({:.3f} {:.3f} {:.3f}) -> ({:.3f} {:.3f} {:.3f})",
                frames.exchange(0), FloatBE(before + 32), FloatBE(before + 36),
                FloatBE(before + 40), FloatBE(after + 32), FloatBE(after + 36), FloatBE(after + 40));
}

std::atomic<uint32_t> g_recentres{0};
void Recentred() { g_recentres.fetch_add(1, std::memory_order_release); }
uint32_t RecentreCount() { return g_recentres.load(std::memory_order_acquire); }

void SetHeadRotation(const float rotation[9]) {
  std::lock_guard<std::mutex> lock(g_head_mutex);
  std::memcpy(g_head, rotation, sizeof(g_head));
  g_head_set.store(true, std::memory_order_release);
}

bool HeadLockedDisplay() { return REXCVAR_GET(gtav_vr_head_locked); }
bool SurroundDisplay() { return REXCVAR_GET(gtav_vr_head_locked) && REXCVAR_GET(gtav_vr_surround); }
float SurroundInset() { return std::clamp(float(REXCVAR_GET(gtav_vr_surround_inset)), 0.1f, 1.0f); }

// Render poses. The camera update (update thread) records, for each frame it builds, the frame's
// forward vector with the head pose that turned it. The render phases (render thread, possibly a
// frame or two later) copy the game viewport with sub_832B84C8; its camera matrix's forward picks
// the recorded entry, so the pose belongs to the frame actually drawn, whatever the lag between
// the threads.
struct PoseEntry {
  float forward[3];
  RenderPose pose;
};
std::mutex g_pose_mutex;
PoseEntry g_poses[8];
uint32_t g_pose_next = 0;
RenderPose g_render_pose;  // the frame being drawn
struct PoseStats {
  uint32_t matched = 0, missed = 0;
};
PoseStats g_pose_stats;

void RecordPose(const float forward[3], const RenderPose& pose) {
  std::lock_guard<std::mutex> lock(g_pose_mutex);
  PoseEntry& e = g_poses[g_pose_next++ % 8];
  std::memcpy(e.forward, forward, sizeof(e.forward));
  e.pose = pose;
}

// A render phase copied a game viewport whose camera looks along forward.
void MatchPose(const float forward[3]) {
  std::lock_guard<std::mutex> lock(g_pose_mutex);
  float best = 0.99999f;
  const PoseEntry* found = nullptr;
  for (const PoseEntry& e : g_poses) {
    if (!e.pose.valid) continue;
    const float d = e.forward[0] * forward[0] + e.forward[1] * forward[1] + e.forward[2] * forward[2];
    if (d > best) best = d, found = &e;
  }
  if (found) {
    g_render_pose = found->pose;
    g_pose_stats.matched++;
  } else {
    g_pose_stats.missed++;
  }
}

RenderPose CurrentRenderPose() {
  std::lock_guard<std::mutex> lock(g_pose_mutex);
  if (REXCVAR_GET(gtav_vr_log) && g_pose_stats.matched + g_pose_stats.missed >= 600) {
    REXLOG_INFO("[vr] render poses: {} viewport copies matched a camera update, {} did not; now yaw "
                "{:.1f} pitch {:.1f} fov {:.1f}",
                g_pose_stats.matched, g_pose_stats.missed, g_render_pose.yaw * 180 / M_PI,
                g_render_pose.pitch * 180 / M_PI, g_render_pose.fov);
    g_pose_stats = {};
  }
  return g_render_pose;
}

}  // namespace gtav::vr

namespace {
thread_local bool g_in_view_update = false;
thread_local bool g_turned = false;
thread_local uint8_t g_saved[128];

// Turns the camera matrix at m (rows right, up, back, position) by rot, and when view is set,
// rewrites the view matrix there as its inverse (3x3 transposed, translation -P.axis).
void Turn(uint8_t* m, const float rot[9], uint8_t* view) {
  using namespace gtav::vr;
  float axes[3][3], pos[3], out[3][3];
  for (int a = 0; a < 3; ++a)
    for (int i = 0; i < 3; ++i) axes[a][i] = FloatBE(m + 16 * a + 4 * i);
  for (int i = 0; i < 3; ++i) pos[i] = FloatBE(m + 48 + 4 * i);
  for (int col = 0; col < 3; ++col)
    for (int i = 0; i < 3; ++i) {
      out[col][i] = rot[3 * col + 0] * axes[0][i] + rot[3 * col + 1] * axes[1][i] +
                    rot[3 * col + 2] * axes[2][i];
      StoreFloatBE(m + 16 * col + 4 * i, out[col][i]);
    }
  if (!view) return;
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) StoreFloatBE(view + 16 * i + 4 * j, out[j][i]);
  for (int j = 0; j < 3; ++j)
    StoreFloatBE(view + 48 + 4 * j,
                 -(pos[0] * out[j][0] + pos[1] * out[j][1] + pos[2] * out[j][2]));
}
}  // namespace

// The frame update: the camera is turned only inside it, and put back when it returns.
REX_EXTERN(__imp__sub_825A2860);
REX_HOOK_RAW(sub_825A2860) {
  g_in_view_update = true;
  g_turned = false;
  __imp__sub_825A2860(ctx, base);
  g_in_view_update = false;
  if (g_turned && REXCVAR_GET(gtav_vr_restore))
    std::memcpy(rex::memory::GuestPtr(base, gtav::vr::kCameraMatrix), g_saved, 128);
}

// Picks the active camera and copies its frame into 0x839FF470 + 2192 (the matrix lands at
// +2384), first thing in the frame update. Turned right after that copy.
REX_EXTERN(__imp__sub_8231E430);
REX_HOOK_RAW(sub_8231E430) {
  using namespace gtav::vr;
  const uint32_t self = ctx.r3.u32;
  __imp__sub_8231E430(ctx, base);
  float rot[9];
  if (REXCVAR_GET(gtav_vr_head_aims) || REXCVAR_GET(gtav_vr_turn_frame) || !g_in_view_update ||
      self != kCameraObject ||
      !CurrentRotation(rot))
    return;
  uint8_t* m = rex::memory::GuestPtr(base, kCameraMatrix);
  std::memcpy(g_saved, m, 128);
  g_turned = true;
  if (REXCVAR_GET(gtav_vr_log)) {
    // Check the view matrix convention: the game's own view at +64 against the inverse Turn
    // would write for the unturned camera.
    static std::atomic<int64_t> last{0};
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();
    if (int64_t prev = last.load(); now != prev && last.compare_exchange_strong(prev, now)) {
      uint8_t probe[128];
      std::memcpy(probe, g_saved, 128);
      const float identity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
      Turn(probe, identity, probe + 64);
      float worst = 0;
      for (int o = 64; o < 128; o += 4)
        worst = std::max(worst, std::fabs(FloatBE(probe + o) - FloatBE(g_saved + o)));
      REXLOG_INFO("[vr] view matrix vs inverse of camera: max diff {:.4f}; view row3 ({:.2f} {:.2f} {:.2f} {:.2f})",
                  worst, FloatBE(g_saved + 112), FloatBE(g_saved + 116), FloatBE(g_saved + 120),
                  FloatBE(g_saved + 124));
    }
  }
  Turn(m, rot, m + 64);
  if (REXCVAR_GET(gtav_vr_log)) Log(g_saved, m);
}

namespace {
// Whether guest address grc is the grcViewport (+16) of one of the game viewports.
bool IsGameViewport(uint8_t* base, uint32_t grc) {
  using namespace gtav::vr;
  const uint8_t* mgr = rex::memory::GuestPtr(base, kCameraObject);
  uint32_t list = LoadBE(mgr + 2144);
  uint32_t count = uint32_t(mgr[2148]) << 8 | mgr[2149];
  for (uint32_t i = 0; i < count && i < 16; ++i)
    if (LoadBE(rex::memory::GuestPtr(base, list + 4 * i)) + 16 == grc) return true;
  return false;
}
}  // namespace

// Copies a 944-byte grcViewport (r3 = destination, r4 = source). The render phases take their
// viewport from the game viewport with it (sub_826C8000 and the like, through their vtables).
REX_EXTERN(__imp__sub_832B84C8);
REX_HOOK_RAW(sub_832B84C8) {
  using namespace gtav::vr;
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
  __imp__sub_832B84C8(ctx, base);
  if (dst == kCameraObject + 2192 || !IsGameViewport(base, src)) return;
  if (REXCVAR_GET(gtav_vr_head_aims) || REXCVAR_GET(gtav_vr_turn_frame)) {
    // A render phase's copy: which camera update's frame it draws (forward = minus the back row).
    const uint8_t* m = rex::memory::GuestPtr(base, dst + 192);
    const float forward[3] = {-FloatBE(m + 32), -FloatBE(m + 36), -FloatBE(m + 40)};
    MatchPose(forward);
    return;
  }
  float rot[9];
  if (!REXCVAR_GET(gtav_vr_turn_copies) || !CurrentRotation(rot)) return;
  uint8_t* m = rex::memory::GuestPtr(base, dst + 192);
  Turn(m, rot, m + 64);
  if (REXCVAR_GET(gtav_vr_log)) {
    static std::atomic<uint32_t> copies{0};
    static std::atomic<int64_t> last{0};
    copies.fetch_add(1);
    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();
    if (int64_t prev = last.load(); now != prev && last.compare_exchange_strong(prev, now))
      REXLOG_INFO("[vr] {} game viewport copies turned (last into 0x{:08X})", copies.exchange(0), dst);
  }
}

namespace {
// Head aims: the head turns the game's own camera, the way the right stick does, so the game turns
// the picture, the aim and the ped itself, and the stick still adds on top.
//
// Where the cameras keep their direction (docs/VR_CAMERA.md, "Head aims through the camera's own
// angles"):
//   follow camera (vtable 0x820114C4): its update hands its heading and pitch (radians; heading
//     atan2(-forward.x, forward.y), falling as it turns right; pitch asin(forward.z), world Z up)
//     by pointer to sub_823112B0(camera, &heading, &pitch), which turns them by the stick and
//     copies them to +928 / +936. Those two are only copies: written there, the step was lost.
//   aim camera (vtable 0x82010C84): no angles; its forward vector at +704, which the stick turns
//     and which the next camera starts from.
// Each camera update takes the change in the head's yaw and pitch since the last one and adds it
// there, once per camera. Turning only the finished frame (the earlier approach) turned the
// picture, but the aim and the ped follow these angles, not the frame.
constexpr uint32_t kFollowCameraVtable = 0x820114C4;
constexpr uint32_t kAimCameraVtable = 0x82010C84;
// A recentre is signalled (Recentred()) and only re-takes the reference. A bigger jump than this
// in one camera update is a tracking glitch, not a turn; a hitch during a fast turn stays below it.
constexpr float kGlitchStep = 1.5f;  // radians

bool g_have_head = false;
uint32_t g_seen_recentres = 0;
float g_head_yaw = 0, g_head_pitch = 0;      // at the last camera update
float g_step_yaw = 0, g_step_pitch = 0;      // to add this camera update (yaw: right positive)
uint32_t g_stepped[4];                       // cameras that took this update's step
int g_stepped_count = 0;

// Yaw (right positive) and pitch (up positive) of the head's forward, from the rotation in camera
// axes (column-major; x right, y up, z back, so forward is minus the third column).
void HeadAngles(const float rot[9], float& yaw, float& pitch) {
  const float fx = -rot[6], fy = -rot[7], fz = -rot[8];
  yaw = std::atan2(fx, -fz);
  pitch = std::asin(std::clamp(fy, -1.0f, 1.0f));
}

float Wrap(float a) {
  while (a > float(M_PI)) a -= 2 * float(M_PI);
  while (a < -float(M_PI)) a += 2 * float(M_PI);
  return a;
}

// Called at the start of each camera update: the step since the last one.
void NextStep() {
  g_step_yaw = g_step_pitch = 0;
  g_stepped_count = 0;
  float rot[9], yaw, pitch;
  if (!gtav::vr::CurrentRotation(rot)) {
    g_have_head = false;
    return;
  }
  HeadAngles(rot, yaw, pitch);
  const uint32_t recentres = gtav::vr::g_recentres.load(std::memory_order_acquire);
  if (REXCVAR_GET(gtav_vr_head_aims) && g_have_head && recentres == g_seen_recentres) {
    const float dy = Wrap(yaw - g_head_yaw), dp = pitch - g_head_pitch;
    if (std::fabs(dy) < kGlitchStep && std::fabs(dp) < kGlitchStep) g_step_yaw = dy, g_step_pitch = dp;
  }
  g_seen_recentres = recentres;
  g_have_head = true;
  g_head_yaw = yaw, g_head_pitch = pitch;
}

// Whether camera still takes this update's step (once per camera per update); records it.
bool TakeStep(uint32_t camera) {
  if (g_step_yaw == 0 && g_step_pitch == 0) return false;
  for (int i = 0; i < g_stepped_count; ++i)
    if (g_stepped[i] == camera) return false;
  if (g_stepped_count < 4) g_stepped[g_stepped_count++] = camera;
  if (REXCVAR_GET(gtav_vr_log)) {
    static int64_t last = 0;
    static float sum_yaw = 0;
    sum_yaw += g_step_yaw;
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now != last) {
      last = now;
      REXLOG_INFO("[vr] head steps: {:.2f} deg of yaw in the last second, camera 0x{:08X}, head "
                  "yaw {:.1f} pitch {:.1f}",
                  sum_yaw * 180 / M_PI, camera, g_head_yaw * 180 / M_PI, g_head_pitch * 180 / M_PI);
      sum_yaw = 0;
    }
  }
  return true;
}

// The aim camera, before its update: its forward vector turned by the step.
void StepAimCamera(uint8_t* base, uint32_t camera) {
  using namespace gtav::vr;
  uint8_t* c = rex::memory::GuestPtr(base, camera);
  if (LoadBE(c) != kAimCameraVtable) return;
  float x = FloatBE(c + 704), y = FloatBE(c + 708), z = FloatBE(c + 712);
  const float len = std::sqrt(x * x + y * y + z * z);
  if (len < 0.5f || len > 1.5f || !TakeStep(camera)) return;
  float heading = std::atan2(-x, y) - g_step_yaw;
  float pitch = std::clamp(std::asin(std::clamp(z / len, -1.0f, 1.0f)) + g_step_pitch, -1.5f, 1.5f);
  StoreFloatBE(c + 704, -std::sin(heading) * std::cos(pitch));
  StoreFloatBE(c + 708, std::cos(heading) * std::cos(pitch));
  StoreFloatBE(c + 712, std::sin(pitch));
}

// The follow camera's heading and pitch, as sub_823112B0 receives them: turned by the step.
void StepFollowAngles(uint8_t* base, uint32_t camera, uint32_t heading_addr, uint32_t pitch_addr) {
  using namespace gtav::vr;
  if (LoadBE(rex::memory::GuestPtr(base, camera)) != kFollowCameraVtable || !heading_addr ||
      !pitch_addr || !TakeStep(camera))
    return;
  uint8_t* h = rex::memory::GuestPtr(base, heading_addr);
  uint8_t* p = rex::memory::GuestPtr(base, pitch_addr);
  StoreFloatBE(h, Wrap(FloatBE(h) - g_step_yaw));
  StoreFloatBE(p, std::clamp(FloatBE(p) + g_step_pitch, -1.5f, 1.5f));
}

// --gtav_vr_diff (research): which floats change in the cameras while the stick turns them. Once
// a second, every big-endian float in the gameplay director (pointer at 0x83A000C4) and the
// cameras updated since the last second that changed by more than 0.001 and stays within +-10.
constexpr uint32_t kGameplayDirectorPtr = 0x83A000C4;
uint32_t g_cameras[8];  // cameras that ran sub_8235D338 since the last camera update
int g_camera_count = 0;

void LogDiffs(uint8_t* base) {
  using namespace gtav::vr;
  static std::map<uint32_t, std::vector<uint8_t>> snapshots;
  static int64_t last = 0;
  const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now == last) return;
  last = now;
  std::vector<std::pair<uint32_t, uint32_t>> objects;  // address, size
  if (uint32_t director = LoadBE(rex::memory::GuestPtr(base, kGameplayDirectorPtr)))
    objects.push_back({director, 4096});
  for (int i = 0; i < g_camera_count; ++i) {
    objects.push_back({g_cameras[i], 1216});
    const uint8_t* c = rex::memory::GuestPtr(base, g_cameras[i]);
    // The follow camera's helpers (sub_823112B0 reads +832 before turning its angles).
    if (LoadBE(c) == kFollowCameraVtable)
      for (uint32_t field : {832u, 836u})
        if (uint32_t helper = LoadBE(c + field); helper >= 0x40000000u)
          objects.push_back({helper, 1024});
    REXLOG_INFO("[vr] camera 0x{:08X} vtable 0x{:08X} +704 ({:.3f} {:.3f} {:.3f}) +928 {:.3f} "
                "+936 {:.3f}",
                g_cameras[i], LoadBE(c), FloatBE(c + 704), FloatBE(c + 708), FloatBE(c + 712),
                FloatBE(c + 928), FloatBE(c + 936));
  }
  for (auto [addr, size] : objects) {
    const uint8_t* p = rex::memory::GuestPtr(base, addr);
    auto& snap = snapshots[addr];
    if (snap.size() == size) {
      std::string list;
      int count = 0;
      for (uint32_t o = 0; o < size; o += 4) {
        float a = FloatBE(snap.data() + o), b = FloatBE(p + o);
        if (!std::isfinite(a) || !std::isfinite(b) || std::fabs(b) > 10 || std::fabs(a) > 10 ||
            std::fabs(b - a) < 0.001f)
          continue;
        if (++count <= 48) list += fmt::format(" +{}:{:.3f}>{:.3f}", o, a, b);
      }
      if (count) REXLOG_INFO("[vr] diff 0x{:08X} ({} changed):{}", addr, count, list);
    }
    snap.assign(p, p + size);
  }
}
}  // namespace

// The camera update: the directors update their cameras (sub_8235D338 each), blend their frames,
// set the game viewport (sub_8236E880) and save the global frame at 0x838E3140.
REX_EXTERN(__imp__sub_82376EB8);
REX_HOOK_RAW(sub_82376EB8) {
  NextStep();
  if (REXCVAR_GET(gtav_vr_diff)) LogDiffs(base);
  g_camera_count = 0;
  __imp__sub_82376EB8(ctx, base);
}

// A camera's update (r3 = camera): the head's step goes into its angles first.
REX_EXTERN(__imp__sub_8235D338);
REX_HOOK_RAW(sub_8235D338) {
  using namespace gtav::vr;
  const uint32_t camera = ctx.r3.u32;
  const uint8_t* c = rex::memory::GuestPtr(base, camera);
  // --gtav_vr_trace: the camera's heading (degrees, game convention: falls turning right) before
  // the head's step, after it, and after the camera's own update, ten times a second.
  auto heading = [&] {
    if (LoadBE(c) == kFollowCameraVtable) return FloatBE(c + 928) * float(180 / M_PI);
    return std::atan2(-FloatBE(c + 704), FloatBE(c + 708)) * float(180 / M_PI);
  };
  const uint32_t vtable = LoadBE(c);
  const bool trace = REXCVAR_GET(gtav_vr_trace) &&
                     (vtable == kFollowCameraVtable || vtable == kAimCameraVtable);
  const float h0 = trace ? heading() : 0;
  StepAimCamera(base, camera);
  const float h1 = trace ? heading() : 0;
  bool seen = false;
  for (int i = 0; i < g_camera_count; ++i) seen |= g_cameras[i] == camera;
  if (!seen && g_camera_count < 8) g_cameras[g_camera_count++] = camera;
  __imp__sub_8235D338(ctx, base);
  if (trace) {
    static int64_t last = 0;
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
    if (now != last) {
      last = now;
      REXLOG_INFO("[vr] trace {} head {:.1f} cam {:.1f} +step {:.1f} after {:.1f}",
                  vtable == kFollowCameraVtable ? "follow" : "aim", g_head_yaw * 180 / M_PI, h0, h1,
                  heading());
    }
  }
}

// Turns the follow camera's heading and pitch (r4, r5: pointers to them; r3 = camera) by the stick
// and copies them to +928 / +936. Its one direct caller is sub_8234F028, which a hook there never
// saw run on foot, so it is also reached some other way. The head's step goes in first.
REX_EXTERN(__imp__sub_823112B0);
REX_HOOK_RAW(sub_823112B0) {
  using namespace gtav::vr;
  const uint32_t camera = ctx.r3.u32, heading = ctx.r4.u32, pitch = ctx.r5.u32;
  StepFollowAngles(base, camera, heading, pitch);
  __imp__sub_823112B0(ctx, base);
  if (REXCVAR_GET(gtav_vr_trace)) {
    static int64_t last = 0;
    const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now != last && heading && pitch) {
      last = now;
      REXLOG_INFO("[vr] follow angles: camera 0x{:08X}, heading at 0x{:08X} (camera{:+d}) = {:.3f}, "
                  "pitch at 0x{:08X} = {:.3f}",
                  camera, heading, int64_t(heading) - int64_t(camera),
                  FloatBE(rex::memory::GuestPtr(base, heading)), pitch,
                  FloatBE(rex::memory::GuestPtr(base, pitch)));
    }
  }
}

// Sets the game viewport (r6) from the blended frame (r4; rows right, forward, up at +16, +32,
// +48, position at +64). With --gtav_vr_turn_frame the frame is turned here instead: the picture
// and the global frame follow the head, roll included, but the aim and the ped do not.
REX_EXTERN(__imp__sub_8236E880);
REX_HOOK_RAW(sub_8236E880) {
  using namespace gtav::vr;
  if (REXCVAR_GET(gtav_vr_turn_frame) && !REXCVAR_GET(gtav_vr_head_aims) && g_have_head) {
    // The head's yaw and pitch at this update, without roll: the same turn the headset undoes
    // when it shows the frame (immersive.mm FrameAxes), so the world holds still.
    const float cy = std::cos(-g_head_yaw), sy = std::sin(-g_head_yaw);
    const float cp = std::cos(g_head_pitch), sp = std::sin(g_head_pitch);
    const float rot[9] = {cy, 0, -sy, sy * sp, cp, cy * sp, sy * cp, -sp, cy * cp};
    uint8_t* frame = rex::memory::GuestPtr(base, ctx.r4.u32);
    // As right, up, back rows (the order Turn and the head rotation use), and back again.
    uint8_t m[64], before[64];
    std::memcpy(m, frame + 16, 16);
    std::memcpy(m + 16, frame + 48, 16);
    for (int i = 0; i < 3; ++i) StoreFloatBE(m + 32 + 4 * i, -FloatBE(frame + 32 + 4 * i));
    std::memcpy(m + 48, frame + 64, 16);
    std::memcpy(before, m, 64);
    Turn(m, rot, nullptr);
    std::memcpy(frame + 16, m, 12);
    std::memcpy(frame + 48, m + 16, 12);
    for (int i = 0; i < 3; ++i) StoreFloatBE(frame + 32 + 4 * i, -FloatBE(m + 32 + 4 * i));
    if (REXCVAR_GET(gtav_vr_log)) Log(before, m);
  }
  const uint32_t frame_addr = ctx.r4.u32;
  // Widen the field of view before the viewport (and from it the CPU culling frustum) is built.
  const double vr_fov = REXCVAR_GET(gtav_vr_fov);
  if (vr_fov > 1.0 && vr_fov < 170.0 && g_have_head) {
    StoreFloatBE(rex::memory::GuestPtr(base, frame_addr) + 96, float(vr_fov));
  }
  __imp__sub_8236E880(ctx, base);
  // The pose this frame was built for, to find again when it is drawn (RecordPose).
  if (!g_have_head) return;
  const uint8_t* frame = rex::memory::GuestPtr(base, frame_addr);
  const float forward[3] = {FloatBE(frame + 32), FloatBE(frame + 36), FloatBE(frame + 40)};
  const float fov = FloatBE(frame + 96) * float(REXCVAR_GET(gtav_vr_fov_scale));
  if (!(fov > 1.0f && fov < 170.0f)) return;
  RenderPose pose;
  pose.yaw = g_head_yaw, pose.pitch = g_head_pitch, pose.fov = fov;
  pose.recentres = g_seen_recentres;
  pose.valid = true;
  RecordPose(forward, pose);
}
