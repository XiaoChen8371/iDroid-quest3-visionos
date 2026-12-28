// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Cross-process shared 6DoF XR pose page mapped read-only in every guest at vm::kXrPosePage
// (0xFFFFF0000) and updated directly by ikernel's hostlink 'IDHP' handler.
struct alignas(64) XrPoseShared {
  float hmd_pos[4];    // +0x00: px, py, pz, 0.0f (meters, OpenXR right-handed)
  float hmd_quat[4];   // +0x10: qx, qy, qz, qw (unit quaternion)
  float gaze_pos[4];   // +0x20: optional gaze origin/pos
  float gaze_quat[4];  // +0x30: optional gaze unit quaternion
  uint32_t seq;        // +0x40: increments on each update
  uint32_t flags;      // +0x44: bit 0 = live 6DoF pose received
  float fov_tan_h;     // +0x48: optional horizontal half-FOV tangent
  float fov_tan_v;     // +0x4c: optional vertical half-FOV tangent
};
static_assert(sizeof(XrPoseShared) <= 0x100);

inline constexpr uint32_t kXrPoseFlagHmd = 1u << 0;
inline constexpr uint32_t kXrPoseFlagGaze = 1u << 1;
inline constexpr uint32_t kXrPoseFlagIndependent = 1u << 2;

// Allocates the single cross-process XR pose memfd. Call once in main() before fork().
void init_xr_pose();
// Updates the live 6DoF head and/or 3D gaze pose visible at vm::kXrPosePage in all guest processes.
void update_xr_pose(const float pos[3], const float quat[4], uint32_t flags = kXrPoseFlagHmd);
bool is_internal_fd(int fd);

// Maps and fills both commpages (and the shared XR pose page). Call after vm::reserve_all().
void install();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
inline constexpr uint64_t kTimebaseNumer = 125, kTimebaseDenom = 3;
inline constexpr uint64_t kFrequency = 24000000;
// Nanoseconds in `ticks` timebase ticks, held at UINT64_MAX (about 584 years) instead of
// wrapping, so a far-away deadline never turns into a short sleep.
constexpr uint64_t ticks_to_ns_saturating(uint64_t ticks) {
  const __uint128_t ns = static_cast<__uint128_t>(ticks) * kTimebaseNumer / kTimebaseDenom;
  return ns > UINT64_MAX ? UINT64_MAX : static_cast<uint64_t>(ns);
}
struct Scale {
  uint64_t mul_int;
  uint64_t mul_frac;
};
constexpr Scale make_scale(uint64_t rate) {
  if (!rate) return {0, 0};
  return {kFrequency / rate,
          static_cast<uint64_t>((static_cast<__uint128_t>(kFrequency % rate) << 64) / rate)};
}
constexpr uint64_t scale_ticks(uint64_t elapsed, Scale s) {
  const uint64_t frac = static_cast<uint64_t>((static_cast<__uint128_t>(elapsed) * s.mul_frac) >> 64);
  return elapsed * s.mul_int + frac;
}
uint64_t frequency();
uint64_t absolute_time();
void update_fast_time(bool allow);
// Moves the CPU quiescent counter on when its time has come. Called on guest traps (trap.cpp).
void quiescent_tick();
// CNTVCT_EL0 ticks per second. Validate CNTFRQ_EL0 against CLOCK_MONOTONIC_RAW before
// forking, since some hosts return inconsistent values across reads.
uint64_t host_frequency();
uint64_t reported_frequency();  // original register sample for diagnostics
}  // namespace idroid::commpage
