// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace idroid_vr {

constexpr uint32_t kSplashWidth = 640;
constexpr uint32_t kSplashHeight = 640;
constexpr int kDotSize = 32;
constexpr int kPillHeight = 64;
constexpr int kPillSteps = 9;
constexpr int kExitPillY = kDotSize;
constexpr int kRecenterPillY = kDotSize + kPillSteps * kPillHeight;
constexpr int kHomePillY = kDotSize + 2 * kPillSteps * kPillHeight;
constexpr int kAtlasWidth = 256;
constexpr int kAtlasHeight = kDotSize + 3 * kPillSteps * kPillHeight;

constexpr float kQuadPlaneZ = -1.6f;
constexpr float kQuadWorldWidth = 2.8f;
constexpr float kQuadWorldHeight = 2.52f;
constexpr float kQuadMinDistance = 1.0f;
constexpr float kQuadMaxDistance = 2.5f;
constexpr float kQuadDefaultDistance = 1.6f;
constexpr float kQuadEyeYOffset = -0.02f;
constexpr float kCylinderDefaultDistance = 1.65f;
constexpr float kCylinderArcWidth = 2.90f;
constexpr float kCylinderMinRadius = 1.85f;
constexpr float kCylinderRadiusRatio = 1.15f;
constexpr float kCylinderBackOffset = 0.015f;
constexpr float kDotPlaneZ = -1.592f;
constexpr float kDotFrontOffset = 0.008f;
constexpr float kSplashFrontOffset = 0.004f;
constexpr float kBackdropBackOffset = -0.010f;
constexpr float kDotWorldSize = 0.032f;
constexpr float kDotWorldPressedSize = 0.024f;
constexpr float kDirectTouchPlaneZ = 0.48f;
constexpr float kDirectHoverMaxDist = 0.14f;
constexpr float kDirectPressDist = 0.012f;
constexpr float kDirectReleaseDist = 0.026f;
constexpr float kDirectMaxDepth = -0.10f;
constexpr float kDirectMinFingerLen = 0.040f;
constexpr int64_t kDirectArmHoverMs = 20;
constexpr int64_t kDirectLossGraceMs = 60;
constexpr float kTapDeadzonePx = 12.0f;
constexpr float kMinMoveDeltaPx = 1.5f;
constexpr int kBackdropSize = 64;

// Exact wakeboardd V201HMD rendered frustum (0x100080c68 patched to 48.0 deg half-HFOV on 1920x1728).
constexpr float kVisionOsHalfFovH = 0.83775806f;                 // 48.0 deg in rad
constexpr float kVisionOsTanH = 1.11061251f;                     // tan(48.0 deg)
constexpr float kVisionOsTanV = kVisionOsTanH / (1920.0f / 1728.0f);  // 0.99955126f
constexpr float kVisionOsHalfFovV = 0.78517371f;                 // atan(kVisionOsTanV) ~= 44.987 deg
constexpr float kSpatialAimDistance = 1.80f;
constexpr float kSpatialDotDistance = 1.65f;

// Timing: 300ms grace period on already-active reconnect, brief 600ms minimum hold to avoid
// flicker on fast boot, and 500ms smooth cross-fade into the live visionOS Home Screen.
constexpr int64_t kSplashAfterMs = 300;
constexpr int64_t kSplashIntroMs = 600;
constexpr int64_t kSplashFadeMs = 500;

enum class PanelFlagMode : int {
  Absent = 0,
  Loading = 1,
  Active = 2,
  Failed = 3,
};

// Must match BootSplash.STAGE_* in BootSplash.java.
enum class BootStage : int {
  Preparing = 0,
  Panel = 1,
  Frame = 2,
  Home = 3,
  Finishing = 4,
  Active = 5,
  Failed = 6,
};

enum class SplashVisual : int {
  Hidden = 0,   // Initial <300ms grace period before showing splash on standalone reconnect.
  Showing = 1,  // Minimalist iDroid logo + loading bar on main quad (guest boot artifacts hidden).
  Fading = 2,   // 500ms smooth cross-fade over the live visionOS Home Screen.
  Active = 3,   // Splash gone; pure visionOS Home Screen + Touch / Hand controls.
};

struct ParsedPanelFlag {
  PanelFlagMode mode = PanelFlagMode::Absent;
  int stage_hint = -1;     // Optional stage from Loading|<stage>|<pct>|<detail>
  int percent_hint = 0;    // Optional 0..100 progress from preview-panel
};

inline ParsedPanelFlag parse_panel_flag(const char* raw) {
  ParsedPanelFlag out{};
  if (!raw) return out;

  while (*raw == ' ' || *raw == '\t' || *raw == '\r' || *raw == '\n') ++raw;
  if (*raw == '\0') return out;

  const char* end = raw;
  while (*end && *end != '\r' && *end != '\n') ++end;
  std::string line(raw, static_cast<size_t>(end - raw));
  while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();

  if (line == "Active" || line.rfind("Active|", 0) == 0 || line[0] == 'A') {
    out.mode = PanelFlagMode::Active;
    out.percent_hint = 100;
    return out;
  }
  if (line == "Failed" || line.rfind("Failed|", 0) == 0 || line[0] == 'F') {
    out.mode = PanelFlagMode::Failed;
    return out;
  }
  if (line == "Loading" || line.rfind("Loading|", 0) == 0 || line[0] == 'L') {
    out.mode = PanelFlagMode::Loading;
    size_t p1 = line.find('|');
    if (p1 != std::string::npos) {
      size_t p2 = line.find('|', p1 + 1);
      std::string st = (p2 == std::string::npos) ? line.substr(p1 + 1) : line.substr(p1 + 1, p2 - p1 - 1);
      if (st == "preparing") out.stage_hint = static_cast<int>(BootStage::Preparing);
      else if (st == "panel") out.stage_hint = static_cast<int>(BootStage::Panel);
      else if (st == "frame") out.stage_hint = static_cast<int>(BootStage::Frame);
      else if (st == "home") out.stage_hint = static_cast<int>(BootStage::Home);
      else if (st == "finishing") out.stage_hint = static_cast<int>(BootStage::Finishing);

      if (p2 != std::string::npos) {
        size_t p3 = line.find('|', p2 + 1);
        std::string pct = (p3 == std::string::npos) ? line.substr(p2 + 1) : line.substr(p2 + 1, p3 - p2 - 1);
        if (!pct.empty()) {
          int val = 0;
          bool ok = true;
          for (char c : pct) {
            if (c < '0' || c > '9') {
              ok = false;
              break;
            }
            val = std::min(100, val * 10 + (c - '0'));
          }
          if (ok) out.percent_hint = val;
        }
      }
    }
    return out;
  }
  return out;
}

struct BootSnapshot {
  BootStage stage = BootStage::Preparing;
  SplashVisual visual = SplashVisual::Showing;
  int percent = 0;
  int elapsed_sec = 0;
  int anim_elapsed_ms = 0;
  float fade_alpha = 1.0f;
  bool need_splash = true;
};

struct BootStateMachine {
  int64_t boot_start_ms = 0;
  int64_t splash_start_ms = 0;
  int64_t fade_start_ms = 0;
  SplashVisual visual = SplashVisual::Hidden;
  bool initialized = false;

  void reset(int64_t now_ms, bool start_immediately) {
    initialized = true;
    boot_start_ms = now_ms;
    fade_start_ms = 0;
    if (start_immediately) {
      visual = SplashVisual::Showing;
      splash_start_ms = now_ms;
    } else {
      visual = SplashVisual::Hidden;
      splash_start_ms = 0;
    }
  }

  BootSnapshot update(int64_t now_ms, const ParsedPanelFlag& flag, bool display_connected,
                      uint64_t frame_count, bool skip_intro_requested) {
    if (!initialized) {
      reset(now_ms, flag.mode == PanelFlagMode::Loading || flag.mode == PanelFlagMode::Failed);
    }

    const bool guest_ready = (flag.mode == PanelFlagMode::Active) ||
                             (flag.mode == PanelFlagMode::Absent && frame_count > 0);
    const bool is_failed = (flag.mode == PanelFlagMode::Failed);

    if (is_failed) {
      if (visual == SplashVisual::Active || visual == SplashVisual::Hidden) {
        visual = SplashVisual::Showing;
        if (splash_start_ms == 0) splash_start_ms = now_ms;
      }
      fade_start_ms = 0;
    } else if (!guest_ready) {
      if (visual == SplashVisual::Active) {
        reset(now_ms, true);
      } else if (visual == SplashVisual::Fading) {
        visual = SplashVisual::Showing;
        fade_start_ms = 0;
      } else if (visual == SplashVisual::Hidden) {
        if (flag.mode == PanelFlagMode::Loading || (now_ms - boot_start_ms) >= kSplashAfterMs) {
          visual = SplashVisual::Showing;
          splash_start_ms = now_ms;
        }
      }
    } else {
      if (visual == SplashVisual::Hidden) {
        visual = SplashVisual::Active;
      } else if (visual == SplashVisual::Showing) {
        const int64_t anim_ms = std::max<int64_t>(0, now_ms - splash_start_ms);
        if (anim_ms >= kSplashIntroMs || skip_intro_requested) {
          visual = SplashVisual::Fading;
          fade_start_ms = now_ms;
        }
      } else if (visual == SplashVisual::Fading) {
        if ((now_ms - fade_start_ms) >= kSplashFadeMs) {
          visual = SplashVisual::Active;
        }
      }
    }

    BootSnapshot out{};
    out.visual = visual;
    out.elapsed_sec = static_cast<int>(std::max<int64_t>(0, now_ms - boot_start_ms) / 1000);
    out.anim_elapsed_ms = (splash_start_ms > 0)
                              ? static_cast<int>(std::max<int64_t>(0, now_ms - splash_start_ms))
                              : 0;
    out.percent = flag.percent_hint;

    if (is_failed) {
      out.stage = BootStage::Failed;
      out.fade_alpha = 1.0f;
      out.need_splash = true;
      return out;
    }

    if (visual == SplashVisual::Active) {
      out.stage = BootStage::Active;
      out.fade_alpha = 0.0f;
      out.percent = 100;
      out.need_splash = false;
      return out;
    }

    if (visual == SplashVisual::Fading) {
      float u = std::clamp(static_cast<float>(now_ms - fade_start_ms) / static_cast<float>(kSplashFadeMs),
                           0.0f, 1.0f);
      float smooth = u * u * (3.0f - 2.0f * u);
      out.stage = BootStage::Finishing;
      out.fade_alpha = 1.0f - smooth;
      out.percent = 100;
      out.need_splash = true;
      return out;
    }

    if (guest_ready) {
      out.stage = BootStage::Finishing;
      out.percent = 100;
    } else {
      int native_stage = static_cast<int>(BootStage::Preparing);
      if (frame_count >= 60) native_stage = static_cast<int>(BootStage::Home);
      else if (frame_count > 0) native_stage = static_cast<int>(BootStage::Frame);
      else if (display_connected) native_stage = static_cast<int>(BootStage::Panel);
      int combined = std::max(native_stage, flag.stage_hint);
      combined = std::clamp(combined, static_cast<int>(BootStage::Preparing),
                            static_cast<int>(BootStage::Home));
      out.stage = static_cast<BootStage>(combined);
    }
    out.fade_alpha = 1.0f;
    out.need_splash = (visual != SplashVisual::Active);
    return out;
  }
};

// Extracts the OpenXR -Z forward direction from a unit quaternion (qx, qy, qz, qw).
inline void ray_forward_from_quat(float qx, float qy, float qz, float qw,
                                  float& dx, float& dy, float& dz) {
  dx = -2.0f * (qx * qz + qw * qy);
  dy = -2.0f * (qy * qz - qw * qx);
  dz = 2.0f * (qx * qx + qy * qy) - 1.0f;
}

inline void quat_normalize(float& qx, float& qy, float& qz, float& qw) {
  const float len = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  if (len > 1e-6f) {
    const float inv = (qw < 0.0f ? -1.0f : 1.0f) / len;
    qx *= inv;
    qy *= inv;
    qz *= inv;
    qw *= inv;
  } else {
    qx = 0.0f;
    qy = 0.0f;
    qz = 0.0f;
    qw = 1.0f;
  }
}

inline void quat_mul(float ax, float ay, float az, float aw,
                     float bx, float by, float bz, float bw,
                     float& ox, float& oy, float& oz, float& ow) {
  ox = aw * bx + ax * bw + ay * bz - az * by;
  oy = aw * by - ax * bz + ay * bw + az * bx;
  oz = aw * bz + ax * by - ay * bx + az * bw;
  ow = aw * bw - ax * bx - ay * by - az * bz;
}

inline void quat_rotate_vec(float qx, float qy, float qz, float qw,
                            float vx, float vy, float vz,
                            float& ox, float& oy, float& oz) {
  const float tx = 2.0f * (qy * vz - qz * vy);
  const float ty = 2.0f * (qz * vx - qx * vz);
  const float tz = 2.0f * (qx * vy - qy * vx);
  ox = vx + qw * tx + (qy * tz - qz * ty);
  oy = vy + qw * ty + (qz * tx - qx * tz);
  oz = vz + qw * tz + (qx * ty - qy * tx);
}

inline void quat_rotate_vec_inv(float qx, float qy, float qz, float qw,
                                float vx, float vy, float vz,
                                float& ox, float& oy, float& oz) {
  quat_rotate_vec(-qx, -qy, -qz, qw, vx, vy, vz, ox, oy, oz);
}

// Tracks the recenterable horizontal reference origin for 6DoF head tracking so A/X recenter
// resets visionOS world (0,0,0) in front of the user while preserving true vertical gravity (+Y).
struct HeadPoseReference {
  float orig_x = 0.0f;
  float orig_y = 0.0f;
  float orig_z = 0.0f;
  float orig_yaw = 0.0f;
  bool initialized = false;

  void recenter(float hx, float hy, float hz, float hqx, float hqy, float hqz, float hqw) {
    float fx = 0.0f, fy = 0.0f, fz = -1.0f;
    ray_forward_from_quat(hqx, hqy, hqz, hqw, fx, fy, fz);
    const float hlen = std::hypot(fx, fz);
    if (hlen > 1e-4f) {
      fx /= hlen;
      fz /= hlen;
    } else {
      fx = 0.0f;
      fz = -1.0f;
    }
    orig_x = hx;
    orig_y = hy;
    orig_z = hz;
    orig_yaw = std::atan2(-fx, -fz);
    initialized = true;
  }

  void world_to_relative(float wx, float wy, float wz,
                         float wqx, float wqy, float wqz, float wqw,
                         float& rx, float& ry, float& rz,
                         float& rqx, float& rqy, float& rqz, float& rqw) const {
    if (!initialized) {
      rx = wx;
      ry = wy;
      rz = wz;
      rqx = wqx;
      rqy = wqy;
      rqz = wqz;
      rqw = wqw;
      quat_normalize(rqx, rqy, rqz, rqw);
      return;
    }
    const float half = -orig_yaw * 0.5f;
    const float sy = std::sin(half);
    const float cy = std::cos(half);
    quat_rotate_vec(0.0f, sy, 0.0f, cy, wx - orig_x, wy - orig_y, wz - orig_z, rx, ry, rz);
    quat_mul(0.0f, sy, 0.0f, cy, wqx, wqy, wqz, wqw, rqx, rqy, rqz, rqw);
    quat_normalize(rqx, rqy, rqz, rqw);
  }
};

// Projects a 3D controller/hand aim ray (sampled at aim_dist meters along the ray) into the
// live 6DoF visionOS view frustum [0,1]x[0,1] for perspective-accurate spatial pointing.
inline bool project_ray_to_view_frustum(float rx, float ry, float rz,
                                        float rqx, float rqy, float rqz, float rqw,
                                        float hx, float hy, float hz,
                                        float hqx, float hqy, float hqz, float hqw,
                                        float aim_dist, float tan_h, float tan_v,
                                        float& out_u, float& out_v) {
  float dx = 0.0f, dy = 0.0f, dz = -1.0f;
  ray_forward_from_quat(rqx, rqy, rqz, rqw, dx, dy, dz);
  const float px = rx + aim_dist * dx;
  const float py = ry + aim_dist * dy;
  const float pz = rz + aim_dist * dz;
  float cx = 0.0f, cy = 0.0f, cz = 0.0f;
  quat_rotate_vec_inv(hqx, hqy, hqz, hqw, px - hx, py - hy, pz - hz, cx, cy, cz);
  if (cz >= -0.05f || tan_h <= 1e-4f || tan_v <= 1e-4f) return false;
  out_u = 0.5f + (cx / -cz) / (2.0f * tan_h);
  out_v = 0.5f - (cy / -cz) / (2.0f * tan_v);
  return true;
}

// Places the floating 3D cursor dot along the exact 6DoF view ray matching normalized pixel (u, v).
inline void unproject_uv_to_view_dot(float u, float v,
                                     float hx, float hy, float hz,
                                     float hqx, float hqy, float hqz, float hqw,
                                     float dot_dist, float tan_h, float tan_v,
                                     float& out_wx, float& out_wy, float& out_wz) {
  const float lx = (u - 0.5f) * 2.0f * tan_h;
  const float ly = (0.5f - v) * 2.0f * tan_v;
  const float lz = -1.0f;
  const float inv = dot_dist / std::sqrt(lx * lx + ly * ly + lz * lz);
  float dx = 0.0f, dy = 0.0f, dz = 0.0f;
  quat_rotate_vec(hqx, hqy, hqz, hqw, lx * inv, ly * inv, lz * inv, dx, dy, dz);
  out_wx = hx + dx;
  out_wy = hy + dy;
  out_wz = hz + dz;
}

// Computes the unit gaze orientation quaternion pointing from the camera through normalized
// frustum pixel (u, v) in visionOS right-handed (-Z forward, +Y up) coordinates.
inline void gaze_quat_for_uv(float u, float v,
                             float cam_qx, float cam_qy, float cam_qz, float cam_qw,
                             float tan_h, float tan_v,
                             float& out_qx, float& out_qy, float& out_qz, float& out_qw) {
  const float cu = std::clamp(u, 0.0f, 1.0f);
  const float cv = std::clamp(v, 0.0f, 1.0f);
  const float lx = (cu - 0.5f) * 2.0f * tan_h;
  const float ly = (0.5f - cv) * 2.0f * tan_v;
  const float lz = -1.0f;
  const float len = std::sqrt(lx * lx + ly * ly + lz * lz);
  const float dx = lx / len;
  const float dy = ly / len;
  const float dz = lz / len;
  // Shortest-arc quaternion mapping (0, 0, -1) -> (dx, dy, dz): cross = (dy, -dx, 0), w = 1 - dz.
  float lqx = dy, lqy = -dx, lqz = 0.0f, lqw = 1.0f - dz;
  quat_normalize(lqx, lqy, lqz, lqw);
  quat_mul(cam_qx, cam_qy, cam_qz, cam_qw, lqx, lqy, lqz, lqw, out_qx, out_qy, out_qz, out_qw);
  quat_normalize(out_qx, out_qy, out_qz, out_qw);
}

// Tracks the 3D position, horizontal facing yaw, and distance of the floating visionOS window.
// Supports auto-recenter to head direction, A/X manual recenter, and Grip grab-move + zoom.
struct SpatialQuadPose {
  float cx = 0.0f;
  float cy = 0.0f;
  float cz = kQuadPlaneZ;
  float yaw = 0.0f;
  float distance = kQuadDefaultDistance;
  float width = kQuadWorldWidth;
  float height = kQuadWorldHeight;
  bool initialized = false;
  bool grabbing = false;
  float grab_dist = kQuadDefaultDistance;
  float grab_off_x = 0.0f;
  float grab_off_y = 0.0f;
  float grab_off_z = 0.0f;

  void orientation_quat(float& qx, float& qy, float& qz, float& qw) const {
    qx = 0.0f;
    qy = std::sin(yaw * 0.5f);
    qz = 0.0f;
    qw = std::cos(yaw * 0.5f);
  }

  void recenter_to_head(float hx, float hy, float hz,
                        float hqx, float hqy, float hqz, float hqw) {
    float fx = 0.0f, fy = 0.0f, fz = -1.0f;
    ray_forward_from_quat(hqx, hqy, hqz, hqw, fx, fy, fz);
    const float hlen = std::hypot(fx, fz);
    if (hlen > 1e-4f) {
      fx /= hlen;
      fz /= hlen;
    } else {
      fx = 0.0f;
      fz = -1.0f;
    }
    distance = std::clamp(distance, kQuadMinDistance, kQuadMaxDistance);
    cx = hx + fx * distance;
    cy = hy + kQuadEyeYOffset;
    cz = hz + fz * distance;
    yaw = std::atan2(-fx, -fz);
    initialized = true;
    grabbing = false;
  }

  void begin_grab(float rx, float ry, float rz, float rqx, float rqy, float rqz, float rqw) {
    float dx = 0.0f, dy = 0.0f, dz = -1.0f;
    ray_forward_from_quat(rqx, rqy, rqz, rqw, dx, dy, dz);
    const float vx = cx - rx;
    const float vy = cy - ry;
    const float vz = cz - rz;
    const float proj = vx * dx + vy * dy + vz * dz;
    const float raw_d = (proj > 0.35f) ? proj : std::sqrt(vx * vx + vy * vy + vz * vz);
    grab_dist = std::clamp(raw_d, kQuadMinDistance * 0.75f, kQuadMaxDistance * 1.15f);
    grab_off_x = cx - (rx + dx * grab_dist);
    grab_off_y = cy - (ry + dy * grab_dist);
    grab_off_z = cz - (rz + dz * grab_dist);
    grabbing = true;
  }

  void update_grab(float rx, float ry, float rz, float rqx, float rqy, float rqz, float rqw,
                   float hx, float hy, float hz, bool head_valid, float stick_y, float dt) {
    if (!grabbing) {
      begin_grab(rx, ry, rz, rqx, rqy, rqz, rqw);
    }
    if (std::fabs(stick_y) > 0.18f && dt > 0.0f) {
      grab_dist = std::clamp(grab_dist + stick_y * 1.0f * dt,
                             kQuadMinDistance * 0.75f, kQuadMaxDistance * 1.15f);
    }
    float dx = 0.0f, dy = 0.0f, dz = -1.0f;
    ray_forward_from_quat(rqx, rqy, rqz, rqw, dx, dy, dz);
    float nx = rx + dx * grab_dist + grab_off_x;
    float ny = ry + dy * grab_dist + grab_off_y;
    float nz = rz + dz * grab_dist + grab_off_z;
    if (head_valid) {
      ny = std::clamp(ny, hy - 0.85f, hy + 0.85f);
      const float hdx = nx - hx;
      const float hdy = ny - hy;
      const float hdz = nz - hz;
      const float hdist = std::sqrt(hdx * hdx + hdy * hdy + hdz * hdz);
      if (hdist > 1e-4f) {
        const float clamped = std::clamp(hdist, kQuadMinDistance, kQuadMaxDistance);
        if (clamped != hdist) {
          const float s = clamped / hdist;
          nx = hx + hdx * s;
          ny = hy + hdy * s;
          nz = hz + hdz * s;
        }
        distance = clamped;
      }
      if (std::hypot(hx - nx, hz - nz) > 0.1f) {
        yaw = std::atan2(hx - nx, hz - nz);
      }
    }
    cx = nx;
    cy = ny;
    cz = nz;
    initialized = true;
  }

  void end_grab() { grabbing = false; }

  void local_to_world(float lx, float ly, float lz_front,
                      float& wx, float& wy, float& wz) const {
    const float c = std::cos(yaw);
    const float s = std::sin(yaw);
    wx = cx + lx * c + lz_front * s;
    wy = cy + ly;
    wz = cz - lx * s + lz_front * c;
  }

  void pixel_to_dot_world(int x, int y, uint32_t quad_w, uint32_t quad_h,
                          float& out_wx, float& out_wy, float& out_wz) const {
    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(quad_w);
    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(quad_h);
    const float d = std::max(0.5f, distance);
    const float ratio = (d - kDotFrontOffset) / d;
    const float lx = (u - 0.5f) * width * ratio;
    const float ly = (0.5f - v) * height * ratio;
    local_to_world(lx, ly, kDotFrontOffset, out_wx, out_wy, out_wz);
  }

  float cylinder_radius() const {
    return std::max(distance * kCylinderRadiusRatio, kCylinderMinRadius);
  }

  float cylinder_angle() const {
    return std::clamp(kCylinderArcWidth / cylinder_radius(), 0.5f, 2.35f);
  }

  float cylinder_height(float aspect) const {
    const float a = std::max(0.25f, aspect);
    return (cylinder_radius() * cylinder_angle()) / a;
  }

  void cylinder_axis_world(float& ax, float& ay, float& az) const {
    local_to_world(0.0f, 0.0f, cylinder_radius(), ax, ay, az);
  }

  void pixel_to_cylinder_dot_world(int x, int y, uint32_t quad_w, uint32_t quad_h,
                                   float& out_wx, float& out_wy, float& out_wz,
                                   float& out_dot_yaw) const {
    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(quad_w);
    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(quad_h);
    const float aspect = static_cast<float>(quad_w) / static_cast<float>(quad_h);
    const float r = cylinder_radius();
    const float theta = cylinder_angle();
    const float cyl_h = cylinder_height(aspect);
    const float alpha = (u - 0.5f) * theta;
    const float r_dot = std::max(0.25f, r - kDotFrontOffset);
    const float lx = r_dot * std::sin(alpha);
    const float ly = (0.5f - v) * cyl_h;
    const float lz_front = r - r_dot * std::cos(alpha);
    local_to_world(lx, ly, lz_front, out_wx, out_wy, out_wz);
    out_dot_yaw = yaw - alpha;
  }
};

// Intersects an OpenXR -Z aim ray against a concave curved cylinder centered on
// quad.cylinder_axis_world() with surface center at (quad.cx, quad.cy, quad.cz).
inline bool intersect_oriented_cylinder(float px, float py, float pz,
                                        float qx, float qy, float qz, float qw,
                                        const SpatialQuadPose& quad, float aspect,
                                        float& out_u, float& out_v) {
  float dx = 0.0f, dy = 0.0f, dz = -1.0f;
  ray_forward_from_quat(qx, qy, qz, qw, dx, dy, dz);
  float ax = 0.0f, ay = 0.0f, az = 0.0f;
  quad.cylinder_axis_world(ax, ay, az);
  const float ox = px - ax;
  const float oy = py - ay;
  const float oz = pz - az;
  const float c = std::cos(quad.yaw);
  const float s = std::sin(quad.yaw);
  const float ox_l = ox * c - oz * s;
  const float oy_l = oy;
  const float oz_l = ox * s + oz * c;
  const float dx_l = dx * c - dz * s;
  const float dy_l = dy;
  const float dz_l = dx * s + dz * c;

  const float r = quad.cylinder_radius();
  const float qa = dx_l * dx_l + dz_l * dz_l;
  if (qa < 1e-6f) return false;
  const float qb = 2.0f * (ox_l * dx_l + oz_l * dz_l);
  const float qc = ox_l * ox_l + oz_l * oz_l - r * r;
  const float disc = qb * qb - 4.0f * qa * qc;
  if (disc < 0.0f) return false;
  const float t = (-qb + std::sqrt(disc)) / (2.0f * qa);
  if (t <= 0.01f) return false;

  const float hx_l = ox_l + t * dx_l;
  const float hy_l = oy_l + t * dy_l;
  const float hz_l = oz_l + t * dz_l;
  const float angle = std::atan2(hx_l, -hz_l);
  if (std::fabs(angle) > 1.8f) return false;
  const float theta = quad.cylinder_angle();
  const float cyl_h = quad.cylinder_height(aspect);
  out_u = 0.5f + angle / theta;
  out_v = 0.5f - hy_l / cyl_h;
  return true;
}

// Intersects an OpenXR -Z aim ray against an arbitrarily positioned, yaw-oriented floating quad.
inline bool intersect_oriented_quad_plane(float px, float py, float pz,
                                          float qx, float qy, float qz, float qw,
                                          const SpatialQuadPose& quad,
                                          float& out_u, float& out_v) {
  float dx = 0.0f, dy = 0.0f, dz = -1.0f;
  ray_forward_from_quat(qx, qy, qz, qw, dx, dy, dz);
  const float ox = px - quad.cx;
  const float oy = py - quad.cy;
  const float oz = pz - quad.cz;
  const float c = std::cos(quad.yaw);
  const float s = std::sin(quad.yaw);
  const float ox_l = ox * c - oz * s;
  const float oy_l = oy;
  const float oz_l = ox * s + oz * c;
  const float dx_l = dx * c - dz * s;
  const float dy_l = dy;
  const float dz_l = dx * s + dz * c;
  if (dz_l >= -0.001f || oz_l <= 0.01f) return false;
  const float t = -oz_l / dz_l;
  const float hx_l = ox_l + t * dx_l;
  const float hy_l = oy_l + t * dy_l;
  out_u = 0.5f + hx_l / quad.width;
  out_v = 0.5f - hy_l / quad.height;
  return true;
}

// Intersects an OpenXR -Z aim ray (origin px,py,pz, unit quaternion qx,qy,qz,qw)
// against the default floating quad plane at z = kQuadPlaneZ.
inline bool intersect_quad_plane(float px, float py, float pz, float qx, float qy, float qz, float qw,
                                 float& out_u, float& out_v) {
  const SpatialQuadPose default_quad{};
  return intersect_oriented_quad_plane(px, py, pz, qx, qy, qz, qw, default_quad, out_u, out_v);
}

// Intersects an OpenXR -Z aim ray against the floating quad bounds [0, 1) x [0, 1).
inline bool intersect_quad_ray(float px, float py, float pz, float qx, float qy, float qz, float qw,
                               uint32_t quad_w, uint32_t quad_h, int& out_x, int& out_y) {
  float u = 0.0f, v = 0.0f;
  if (!intersect_quad_plane(px, py, pz, qx, qy, qz, qw, u, v)) return false;
  if (!(u >= 0.0f && u < 1.0f && v >= 0.0f && v < 1.0f)) return false;
  out_x = static_cast<int>(u * static_cast<float>(quad_w));
  out_y = static_cast<int>(v * static_cast<float>(quad_h));
  return true;
}

enum class TouchAction : int {
  None = 0,
  Down = 1,  // IDTC phase 0
  Move = 2,  // IDTC phase 1
  Up = 3,    // IDTC phase 2
  Cancel = 4,  // IDTC phase 3
};

struct TouchEvent {
  TouchAction action = TouchAction::None;
  float u = 0.0f;
  float v = 0.0f;
  bool was_drag = false;
  uint32_t finger = 0;
};

// Velocity-adaptive cursor smoother: strongly filters VR wrist/hand tremor when hovering
// over small buttons, while snapping immediately during rapid pointer sweeps across the screen.
struct CursorSmoother {
  static constexpr float kMinAlpha = 0.48f;
  static constexpr float kMaxAlpha = 0.96f;
  static constexpr float kSlowPx = 2.0f;
  static constexpr float kFastPx = 28.0f;

  bool valid = false;
  float sx = 0.0f;
  float sy = 0.0f;

  void reset() { valid = false; }

  void update(float raw_x, float raw_y, float& out_x, float& out_y) {
    if (!valid) {
      sx = raw_x;
      sy = raw_y;
      valid = true;
      out_x = sx;
      out_y = sy;
      return;
    }
    const float dist = std::hypot(raw_x - sx, raw_y - sy);
    const float t = std::clamp((dist - kSlowPx) / (kFastPx - kSlowPx), 0.0f, 1.0f);
    const float alpha = kMinAlpha + (kMaxAlpha - kMinAlpha) * t;
    sx += (raw_x - sx) * alpha;
    sy += (raw_y - sy) * alpha;
    out_x = sx;
    out_y = sy;
  }
};

// Tracks continuous VR pointer touch (tap + drag/swipe) with an anti-jitter tap deadzone
// so natural VR hand/controller tremor never breaks icon taps, while deliberate movement
// streams smooth 1:1 phase=1 drag/swipe events clamped cleanly to the panel.
struct TouchGestureTracker {
  bool is_down = false;
  bool is_dragging = false;
  float anchor_x = 0.0f;
  float anchor_y = 0.0f;
  float smooth_x = 0.0f;
  float smooth_y = 0.0f;
  float last_sent_x = 0.0f;
  float last_sent_y = 0.0f;

  TouchEvent update(bool pressed, bool has_point, float px, float py,
                    uint32_t quad_w, uint32_t quad_h, float smooth_alpha = 0.65f) {
    TouchEvent ev{};
    const float max_x = static_cast<float>(quad_w > 0 ? quad_w - 1 : 0);
    const float max_y = static_cast<float>(quad_h > 0 ? quad_h - 1 : 0);
    const float cx = std::clamp(px, 0.0f, max_x);
    const float cy = std::clamp(py, 0.0f, max_y);
    const float inv_w = quad_w > 0 ? 1.0f / static_cast<float>(quad_w) : 0.0f;
    const float inv_h = quad_h > 0 ? 1.0f / static_cast<float>(quad_h) : 0.0f;

    if (!is_down) {
      if (pressed && has_point) {
        is_down = true;
        is_dragging = false;
        anchor_x = smooth_x = last_sent_x = cx;
        anchor_y = smooth_y = last_sent_y = cy;
        ev.action = TouchAction::Down;
        ev.u = cx * inv_w;
        ev.v = cy * inv_h;
      }
      return ev;
    }

    if (has_point) {
      const float a = std::clamp(smooth_alpha, 0.1f, 1.0f);
      smooth_x += (cx - smooth_x) * a;
      smooth_y += (cy - smooth_y) * a;
    }

    if (!pressed) {
      const bool dragged = is_dragging;
      const float ux = dragged ? smooth_x : anchor_x;
      const float uy = dragged ? smooth_y : anchor_y;
      is_down = false;
      is_dragging = false;
      ev.action = TouchAction::Up;
      ev.u = ux * inv_w;
      ev.v = uy * inv_h;
      ev.was_drag = dragged;
      return ev;
    }

    if (!is_dragging) {
      const float dx = smooth_x - anchor_x;
      const float dy = smooth_y - anchor_y;
      if (dx * dx + dy * dy >= kTapDeadzonePx * kTapDeadzonePx) {
        is_dragging = true;
        last_sent_x = smooth_x;
        last_sent_y = smooth_y;
        ev.action = TouchAction::Move;
        ev.u = smooth_x * inv_w;
        ev.v = smooth_y * inv_h;
        ev.was_drag = true;
      }
      return ev;
    }

    const float mx = smooth_x - last_sent_x;
    const float my = smooth_y - last_sent_y;
    if (mx * mx + my * my >= kMinMoveDeltaPx * kMinMoveDeltaPx) {
      last_sent_x = smooth_x;
      last_sent_y = smooth_y;
      ev.action = TouchAction::Move;
      ev.u = smooth_x * inv_w;
      ev.v = smooth_y * inv_h;
      ev.was_drag = true;
    }
    return ev;
  }

  TouchEvent release_if_down(uint32_t quad_w, uint32_t quad_h) {
    if (!is_down) return {};
    return update(false, false, smooth_x, smooth_y, quad_w, quad_h);
  }
};

// Probes an index fingertip in world space against a flat floating quad surface.
// out_dist is signed distance in meters in front of the panel (>0 in front, <=0 touching/behind).
inline bool probe_direct_touch_quad(float tx, float ty, float tz,
                                    const SpatialQuadPose& quad,
                                    float& out_u, float& out_v, float& out_dist) {
  if (!std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(tz)) return false;
  const float ox = tx - quad.cx;
  const float oy = ty - quad.cy;
  const float oz = tz - quad.cz;
  const float c = std::cos(quad.yaw);
  const float s = std::sin(quad.yaw);
  const float lx = ox * c - oz * s;
  const float ly = oy;
  const float lz = ox * s + oz * c;
  out_u = 0.5f + lx / quad.width;
  out_v = 0.5f - ly / quad.height;
  out_dist = lz;
  return out_u >= 0.0f && out_u < 1.0f && out_v >= 0.0f && out_v < 1.0f;
}

// Probes an index fingertip in world space against a concave curved cylinder surface.
// out_dist is signed radial distance in front of the cylinder (>0 closer to user, <=0 pressed in).
inline bool probe_direct_touch_cylinder(float tx, float ty, float tz,
                                        const SpatialQuadPose& quad, float aspect,
                                        float& out_u, float& out_v, float& out_dist) {
  if (!std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(tz)) return false;
  float ax = 0.0f, ay = 0.0f, az = 0.0f;
  quad.cylinder_axis_world(ax, ay, az);
  const float ox = tx - ax;
  const float oy = ty - ay;
  const float oz = tz - az;
  const float c = std::cos(quad.yaw);
  const float s = std::sin(quad.yaw);
  const float lx = ox * c - oz * s;
  const float ly = oy;
  const float lz = ox * s + oz * c;
  const float radial = std::hypot(lx, lz);
  if (radial < 0.20f) return false;
  const float angle = std::atan2(lx, -lz);
  const float theta = quad.cylinder_angle();
  const float cyl_h = quad.cylinder_height(aspect);
  out_u = 0.5f + angle / theta;
  out_v = 0.5f - ly / cyl_h;
  out_dist = quad.cylinder_radius() - radial;
  return out_u >= 0.0f && out_u < 1.0f && out_v >= 0.0f && out_v < 1.0f;
}

// Probes an extended index fingertip in world space against a virtual near-field touch plane
// at arm's reach (plane_dist meters in front of head along camera -Z) for 6DoF projection mode.
// Requires the index finger (MCP -> tip) to be extended forward so relaxed hands never poke.
inline bool probe_direct_touch_6dof(float tx, float ty, float tz,
                                    float mx, float my, float mz,
                                    float hx, float hy, float hz,
                                    float cam_qx, float cam_qy, float cam_qz, float cam_qw,
                                    float tan_h, float tan_v, float plane_dist,
                                    float& out_u, float& out_v, float& out_dist) {
  if (!std::isfinite(tx) || !std::isfinite(ty) || !std::isfinite(tz) ||
      !std::isfinite(mx) || !std::isfinite(my) || !std::isfinite(mz) ||
      tan_h <= 1e-4f || tan_v <= 1e-4f || plane_dist <= 0.15f) {
    return false;
  }
  float tcx = 0.0f, tcy = 0.0f, tcz = 0.0f;
  float mcx = 0.0f, mcy = 0.0f, mcz = 0.0f;
  quat_rotate_vec_inv(cam_qx, cam_qy, cam_qz, cam_qw, tx - hx, ty - hy, tz - hz, tcx, tcy, tcz);
  quat_rotate_vec_inv(cam_qx, cam_qy, cam_qz, cam_qw, mx - hx, my - hy, mz - hz, mcx, mcy, mcz);
  const float fx = tcx - mcx;
  const float fy = tcy - mcy;
  const float fz = tcz - mcz;
  const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
  // Require a reasonably extended index finger pointing generally away from the user.
  if (flen < kDirectMinFingerLen || fz > -0.015f) return false;
  if (tcz >= -0.18f) return false;
  const float depth = -tcz;
  out_u = 0.5f + (tcx / depth) / (2.0f * tan_h);
  out_v = 0.5f - (tcy / depth) / (2.0f * tan_v);
  out_dist = tcz + plane_dist;  // >0 closer to head than plane, <=0 poked past plane
  return out_u >= 0.0f && out_u < 1.0f && out_v >= 0.0f && out_v < 1.0f;
}

// Per-hand near-field direct finger touch state machine (virtual keyboard typing & direct UI taps).
// Approaches must spend >= kDirectArmHoverMs in the front hover zone before pressing so tracking
// pop-in behind the plane never fires phantom touches. Hysteresis prevents release bounce.
struct DirectPokeTracker {
  uint32_t finger_id = 0;
  bool active = false;
  bool armed = false;
  bool pressed = false;
  int64_t hover_since_ms = -1;
  int64_t last_valid_ms = -1;
  float px = 0.0f;
  float py = 0.0f;
  float dist = kDirectHoverMaxDist;
  float proximity = 0.0f;  // 0 = far edge of hover zone, 1 = touching plane
  CursorSmoother smoother;
  TouchGestureTracker gesture;

  void reset_state() {
    active = false;
    armed = false;
    pressed = false;
    hover_since_ms = -1;
    last_valid_ms = -1;
    dist = kDirectHoverMaxDist;
    proximity = 0.0f;
    smoother.reset();
  }

  TouchEvent release(uint32_t quad_w, uint32_t quad_h) {
    TouchEvent ev = gesture.release_if_down(quad_w, quad_h);
    ev.finger = finger_id;
    reset_state();
    return ev;
  }

  TouchEvent update(bool valid_probe, bool pinching, float u, float v, float signed_dist,
                    uint32_t quad_w, uint32_t quad_h, int64_t now_ms) {
    TouchEvent ev{};
    ev.finger = finger_id;

    // Never hijack an intentional far-field thumb-index pinch when not already direct-pressing.
    if (pinching && !pressed) {
      return release(quad_w, quad_h);
    }

    const bool in_zone = valid_probe && std::isfinite(signed_dist) &&
                         std::isfinite(u) && std::isfinite(v) &&
                         signed_dist <= kDirectHoverMaxDist && signed_dist >= kDirectMaxDepth;
    if (!in_zone) {
      if (pressed && !pinching && last_valid_ms >= 0 && (now_ms - last_valid_ms) <= kDirectLossGraceMs) {
        return ev;
      }
      return release(quad_w, quad_h);
    }

    last_valid_ms = now_ms;
    active = true;
    dist = signed_dist;
    const float span = std::max(1e-4f, kDirectHoverMaxDist - kDirectPressDist);
    proximity = std::clamp((kDirectHoverMaxDist - signed_dist) / span, 0.0f, 1.0f);

    const float raw_x = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(quad_w > 0 ? quad_w - 1 : 0);
    const float raw_y = std::clamp(v, 0.0f, 1.0f) * static_cast<float>(quad_h > 0 ? quad_h - 1 : 0);
    smoother.update(raw_x, raw_y, px, py);

    if (!pressed) {
      if (signed_dist > kDirectPressDist) {
        if (hover_since_ms < 0) hover_since_ms = now_ms;
        if ((now_ms - hover_since_ms) >= kDirectArmHoverMs) armed = true;
      } else if (armed) {
        pressed = true;
      }
    } else {
      if (signed_dist >= kDirectReleaseDist) {
        pressed = false;
        armed = true;
        hover_since_ms = now_ms;
      }
    }

    ev = gesture.update(pressed, true, px, py, quad_w, quad_h, 0.85f);
    ev.finger = finger_id;
    return ev;
  }
};

// Converts Right Touch thumbstick deflection into smooth synthetic touch swipes so
// users can flip Home Screen pages and scroll lists effortlessly with their thumb.
struct ThumbstickScroller {
  static constexpr float kEngage = 0.38f;
  static constexpr float kRelease = 0.22f;
  static constexpr float kSpeedU = 0.90f;  // normalized screen width per second
  static constexpr float kSpeedV = 0.90f;  // normalized screen height per second
  static constexpr int64_t kRestrokeCooldownMs = 140;

  bool active = false;
  float cur_u = 0.5f;
  float cur_v = 0.5f;
  int64_t last_ms = 0;
  int64_t cooldown_until_ms = 0;

  TouchEvent update(bool enabled, float stick_x, float stick_y, float anchor_u, float anchor_v,
                    int64_t now_ms) {
    TouchEvent ev{};
    const float mag = std::sqrt(stick_x * stick_x + stick_y * stick_y);
    if (!enabled) {
      if (active) {
        active = false;
        ev.action = TouchAction::Up;
        ev.u = cur_u;
        ev.v = cur_v;
        ev.was_drag = true;
      }
      return ev;
    }

    if (!active) {
      if (mag >= kEngage && now_ms >= cooldown_until_ms) {
        active = true;
        cur_u = std::clamp(anchor_u, 0.25f, 0.75f);
        cur_v = std::clamp(anchor_v, 0.25f, 0.75f);
        last_ms = now_ms;
        ev.action = TouchAction::Down;
        ev.u = cur_u;
        ev.v = cur_v;
        ev.was_drag = true;
      }
      return ev;
    }

    if (mag < kRelease) {
      active = false;
      ev.action = TouchAction::Up;
      ev.u = cur_u;
      ev.v = cur_v;
      ev.was_drag = true;
      return ev;
    }

    const float dt = std::clamp(static_cast<float>(now_ms - last_ms) * 0.001f, 0.0f, 0.05f);
    last_ms = now_ms;
    // Natural content scrolling: stick right -> swipe finger left; stick down -> swipe finger up.
    const float next_u = std::clamp(cur_u - stick_x * kSpeedU * dt, 0.08f, 0.92f);
    const float next_v = std::clamp(cur_v + stick_y * kSpeedV * dt, 0.08f, 0.92f);
    const bool hit_limit = (next_u <= 0.081f || next_u >= 0.919f || next_v <= 0.081f || next_v >= 0.919f);
    cur_u = next_u;
    cur_v = next_v;
    if (hit_limit) {
      active = false;
      cooldown_until_ms = now_ms + kRestrokeCooldownMs;
      ev.action = TouchAction::Up;
      ev.u = cur_u;
      ev.v = cur_v;
      ev.was_drag = true;
      return ev;
    }
    if (dt > 0.0f) {
      ev.action = TouchAction::Move;
      ev.u = cur_u;
      ev.v = cur_v;
      ev.was_drag = true;
    }
    return ev;
  }

  TouchEvent release_if_active() {
    if (!active) return {};
    active = false;
    return {TouchAction::Up, cur_u, cur_v, true};
  }
};

// Projects a main-quad pixel coordinate (x, y) onto the slightly closer cursor quad plane
// along the eye ray so the hardware-blended cursor aligns with the hit point without z-fighting.
inline void quad_pixel_to_dot_world(int x, int y, uint32_t quad_w, uint32_t quad_h,
                                    float& out_wx, float& out_wy, float& out_wz) {
  const SpatialQuadPose default_quad{};
  default_quad.pixel_to_dot_world(x, y, quad_w, quad_h, out_wx, out_wy, out_wz);
}

// Renders a soft rounded-rectangle premultiplied dark slate glass backdrop (size x size RGBA8)
// used when the user toggles dark backdrop dimming (thumbstick click) in bright rooms.
inline void fill_dark_backdrop_rgba(uint8_t* rgba, int size) {
  if (!rgba || size <= 0) return;
  const float half = static_cast<float>(size) * 0.5f;
  const float margin = 1.5f;
  const float radius = static_cast<float>(size) * 0.08f;
  const float inner_half = half - margin - radius;
  for (int y = 0; y < size; ++y) {
    const float py = (static_cast<float>(y) + 0.5f) - half;
    for (int x = 0; x < size; ++x) {
      const float px = (static_cast<float>(x) + 0.5f) - half;
      const float qx = std::fabs(px) - inner_half;
      const float qy = std::fabs(py) - inner_half;
      const float ox = std::max(qx, 0.0f);
      const float oy = std::max(qy, 0.0f);
      const float sdf = std::hypot(ox, oy) + std::min(std::max(qx, qy), 0.0f) - radius;
      const float cov = std::clamp(0.5f - sdf, 0.0f, 1.0f);
      const bool rim = (sdf >= -1.4f && sdf <= 0.4f);
      const float alpha_f = cov * (rim ? 0.55f : 0.72f);
      const uint8_t a = static_cast<uint8_t>(std::lround(alpha_f * 255.0f));
      const float r_lin = rim ? 220.0f : 12.0f;
      const float g_lin = rim ? 228.0f : 14.0f;
      const float b_lin = rim ? 240.0f : 20.0f;
      uint8_t* dst = rgba + (static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)) * 4;
      dst[0] = static_cast<uint8_t>(std::lround(r_lin * alpha_f));
      dst[1] = static_cast<uint8_t>(std::lround(g_lin * alpha_f));
      dst[2] = static_cast<uint8_t>(std::lround(b_lin * alpha_f));
      dst[3] = a;
    }
  }
}

// Counts non-black, opaque sampled pixels inside a cropped RGBA probe buffer (stride=4).
inline int count_colored_probe_samples(const uint8_t* rgba, uint32_t width, uint32_t height, uint32_t step = 4) {
  int count = 0;
  for (uint32_t y = 0; y < height; y += step) {
    const uint8_t* row = rgba + static_cast<size_t>(y) * width * 4;
    for (uint32_t x = 0; x < width; x += step) {
      const uint8_t* px = row + static_cast<size_t>(x) * 4;
      if (px[3] > 32 && (px[0] > 12 || px[1] > 12 || px[2] > 12)) ++count;
    }
  }
  return count;
}

// A lost tracker or a paused session must never complete a dwell.
struct ExitHold {
  int64_t start = -1, last = -1;
  int step = 0;
  bool fired = false;
  bool update(bool inside, int64_t now, int64_t hold_ms = 2000) {
    if (!inside || now < last || now - last > 150) {
      start = -1;
      fired = false;
    }
    last = now;
    if (inside && start < 0) start = now;
    const int64_t elapsed = (inside && start >= 0) ? (now - start) : 0;
    const int64_t step_ms = std::max<int64_t>(1, hold_ms / 8);
    step = inside ? 1 + std::min(7, int(elapsed / step_ms)) : 0;
    if (inside && !fired && elapsed >= hold_ms) {
      fired = true;
      return true;
    }
    return false;
  }
};

// Each hand must actually open between contacts. An inactive tracker reports
// zero strength too, but that is not evidence of a released pinch.
struct PinchLatch {
  bool armed = false;
  int64_t open_since = -1;

  bool observe(bool usable, bool pinched, float strength, int64_t now) {
    if (!usable || !std::isfinite(strength)) {
      armed = false;
      open_since = -1;
      return false;
    }
    if (!pinched && strength < .35f) {
      if (open_since < 0) open_since = now;
      if (now - open_since >= 25) armed = true;
    } else {
      open_since = -1;
    }
    if (!armed || !(pinched || strength > .78f)) return false;
    armed = false;
    return true;
  }
};

struct HandChoice {
  int selected = -1;
  int64_t seen = -1;
  // A pinching hand owns the drag, even if the other hand crosses it.
  int choose(bool right, bool left, bool pinch_r, bool pinch_l, bool held, int64_t now) {
    if (held && selected >= 0) {
      if (selected == 0 ? right : left) seen = now;
      return now - seen <= 85 ? selected : -1;
    }
    if (right && pinch_r && !pinch_l) selected = 0;
    else if (left && pinch_l && !pinch_r) selected = 1;
    else if (!(selected == 0 && right) && !(selected == 1 && left))
      selected = right ? 0 : left ? 1 : -1;
    if (selected >= 0) seen = now;
    return selected;
  }
};

// Hover by pointing. On pinch, capture the target and measure movement from
// the hand base instead of amplifying wrist rotation over the ray length.
struct PinchPointer {
  float x = 0, y = 0;
  float start_x = 0, start_y = 0, base_x = 0, base_y = 0;
  float ray_x = 0, ray_y = 0;
  bool visible = false, captured = false, relative = false, moving = false;
  int64_t last_ms = -1;

  void reset() { *this = {}; }
  void end_capture() { captured = relative = moving = false; }

  void update(int64_t now, bool held, bool point, float px, float py,
              bool base_valid, float bx, float by, float width, float height) {
    point = point && std::isfinite(px) && std::isfinite(py);
    base_valid = base_valid && std::isfinite(bx) && std::isfinite(by);
    if (!point) {
      if (!held || !captured || now - last_ms > 85) reset();
      return;
    }
    const float dt = std::clamp(float(now - last_ms), 1.f, 50.f);
    if (now - last_ms > 100 && !captured) visible = false;
    last_ms = now;
    if (!held) {
      const float dist = std::hypot(px - x, py - y);
      if (!visible || dist > 90.f) {
        x = px;
        y = py;
      } else if (dist > 1.6f) {
        const float tau = 32.f - 26.f * std::clamp((dist - 2.f) / 18.f, 0.f, 1.f);
        const float a = 1.f - std::exp(-dt / tau);
        x += (px - x) * a;
        y += (py - y) * a;
      }
      visible = true;
      captured = moving = false;
      return;
    }
    if (!captured) {
      if (!visible || std::hypot(px - x, py - y) > 34.f) { x = px; y = py; }
      start_x = x; start_y = y;
      ray_x = px; ray_y = py;
      relative = base_valid;
      base_x = bx; base_y = by;
      visible = captured = true;
      moving = false;
      return;
    }
    if (relative && !base_valid) return;
    const float dx = relative ? (bx - base_x) * width * 1.48f : px - ray_x;
    const float dy = relative ? (base_y - by) * height * 1.65f : py - ray_y;
    // About 8 mm of initial movement separates taps from intentional drags.
    if (!moving && std::hypot(dx, dy) < (relative ? 19.f : 16.f)) return;
    moving = true;
    const float a = 1.f - std::exp(-dt / 9.f);
    x += (std::clamp(start_x + dx, 0.f, width - 1.f) - x) * a;
    y += (std::clamp(start_y + dy, 0.f, height - 1.f) - y) * a;
  }
};

// Project a stable knuckle relative to the same-side shoulder when the
// runtime supplies joints but no usable hand aim. Coordinates are head-local.
inline bool knuckle_uv(float x, float y, float z, bool right, float& u, float& v) {
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || z >= -0.06f) return false;
  const float reach = std::clamp(-z, 0.28f, 0.65f);
  u = std::clamp(0.5f + (x - (right ? 0.14f : -0.14f)) / (2 * reach * kVisionOsTanH), 0.005f, 0.995f);
  v = std::clamp(0.5f - (y + 0.22f) / (2 * reach * kVisionOsTanV), 0.005f, 0.995f);
  return true;
}

// Hysteresis state machine for bare-hand pinch select and home gesture edges.
struct HandGestureEdge {
  bool select_held = false;
  bool home_held = false;

  bool update_select(bool active, bool pinching, float strength) {
    if (!active) {
      select_held = false;
      return false;
    }
    const bool down = pinching || strength > 0.78f;
    const bool up = !pinching && strength < 0.35f;
    bool fired = false;
    if (down && !select_held) {
      select_held = true;
      fired = true;
    } else if (up) {
      select_held = false;
    }
    return fired;
  }

  bool update_home(bool menu_pressed, bool middle_pinching, float middle_strength,
                   float index_strength, bool system_gesture) {
    const bool middle_only =
        !system_gesture && index_strength < 0.40f && (middle_pinching || middle_strength > 0.85f);
    const bool down = menu_pressed || middle_only;
    const bool up = !menu_pressed && !middle_pinching && middle_strength < 0.35f;
    bool fired = false;
    if (down && !home_held) {
      home_held = true;
      fired = true;
    } else if (up) {
      home_held = false;
    }
    return fired;
  }
};

// Scales premultiplied RGBA8888 pixels by opacity in [0, 1].
inline void scale_premul_rgba(const uint8_t* src, uint8_t* dst, size_t byte_count, float alpha) {
  const float clamped = std::clamp(alpha, 0.0f, 1.0f);
  if (clamped >= 0.999f) {
    std::memcpy(dst, src, byte_count);
    return;
  }
  if (clamped <= 0.001f) {
    std::memset(dst, 0, byte_count);
    return;
  }
  const uint32_t scale = static_cast<uint32_t>(std::lround(clamped * 256.0f));
  for (size_t i = 0; i < byte_count; ++i) {
    dst[i] = static_cast<uint8_t>((static_cast<uint32_t>(src[i]) * scale + 128u) >> 8);
  }
}

}  // namespace idroid_vr
