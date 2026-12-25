#pragma once
// gtav - VR phase 3: the player's head turns the game's own camera (docs/VR_CAMERA.md).

#include <cstdint>

namespace gtav::vr {

// The head's rotation relative to the recentre pose, in the camera's own frame: columns are the
// new right, up and back axes, each as (right, up, back) components of the old ones (the game
// camera's rows are right, up, back, position; it looks along -back, like ARKit's -z).
// Column-major, 9 floats. Identity (or never called) leaves the camera alone.
void SetHeadRotation(const float rotation[9]);

// The recentre pose moved (the rotation jumps): the game camera takes the next rotation as its
// new reference instead of turning by the jump.
void Recentred();

// How many times Recentred() was called.
uint32_t RecentreCount();

// The head pose a rendered frame was drawn for: the head's yaw (right positive) and pitch (up
// positive), radians, relative to the recentre pose, and the game camera's vertical field of view
// (degrees). The headset shows the frame in that direction, so the world it shows holds still
// while the head moves on between game frames.
struct RenderPose {
  float yaw = 0, pitch = 0, fov = 0;
  uint32_t recentres = 0;  // Recentred() calls when the pose was taken
  bool valid = false;
};

// The pose of the frame the guest is drawing now; read at its Swap (native/capture.cpp).
RenderPose CurrentRenderPose();

// Whether the headset shows each frame at its render pose (gtav_vr_head_locked) instead of on a
// screen fixed in the room.
bool HeadLockedDisplay();

// Whether each frame is also painted onto a panorama fixed in the room (gtav_vr_surround), and the
// part of the frame painted (1: all; less keeps the HUD at the edges out of the panorama).
bool SurroundDisplay();
float SurroundInset();

}  // namespace gtav::vr
