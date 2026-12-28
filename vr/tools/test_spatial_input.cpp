// SPDX-License-Identifier: GPL-3.0-or-later
// c++ -std=c++20 vr/tools/test_spatial_input.cpp -o /tmp/test_spatial_input
#include "../jni/boot_state.h"
#include "../jni/handle_target.h"
#include <cassert>
#include <cstdio>

using namespace idroid_vr;
int main() {
  ExitHold dwell;
  for (int t = 0; t < 2000; t += 10) assert(!dwell.update(true,t));
  assert(dwell.update(true,2000) && dwell.step == 8);
  assert(!dwell.update(false,2010) && dwell.step == 0);
  assert(!dwell.update(true,2020));
  assert(!dwell.update(true,5020) && dwell.step == 1);
  HandChoice hands;
  PinchLatch right, left;
  assert(!right.observe(true,true,.95f,0));
  assert(!right.observe(true,false,0,10));
  assert(!right.observe(true,false,0,38));
  assert(right.observe(true,true,.95f,52));
  assert(!right.observe(false,false,0,70));
  assert(!right.observe(true,true,.95f,200));
  assert(!right.observe(true,false,0,214));
  assert(!right.observe(true,true,.95f,228));
  for (auto* latch : {&right,&left}) {
    assert(!latch->observe(true,false,.1f,250));
    assert(!latch->observe(true,false,.1f,280));
    assert(latch->observe(true,false,.9f,300));
    assert(!latch->observe(true,true,.95f,400));
  }
  assert(hands.choose(true,true,false,false,false,0) == 0);
  assert(hands.choose(true,true,false,true,false,12) == 1);
  assert(hands.choose(true,true,true,false,true,24) == 1);
  assert(hands.choose(true,false,true,false,true,75) == 1);
  assert(hands.choose(true,false,true,false,true,112) == -1);
  assert(hands.choose(true,false,true,false,false,125) == 0);
  float u,v;
  assert(knuckle_uv(.14f,-.22f,-.35f,true,u,v) && u==.5f && v==.5f);
  assert(knuckle_uv(-.14f,-.48f,-.35f,false,u,v) && v>.83f && v<1.f);
  assert(!knuckle_uv(0,0,.1f,true,u,v));
  assert(!knuckle_uv(NAN,0,-.3f,false,u,v));
  HandleTarget target;
  uint8_t pixels[HandleTarget::bytes]{};
  for (int x = 40; x < 120; ++x) {
    const int top = 30 + x / 10;
    for (int y = top; y < top+5; ++y) {
      auto* p = pixels + 4*(y*HandleTarget::width+x);
      p[0] = p[1] = p[2] = 134;
      p[3] = 57;
    }
  }
  target.inspect(pixels,720,900,1000);
  float offset = 949;
  assert(target.snap(1050,800,offset) && std::abs(offset-940)<1.f);
  assert(!target.snap(1111,800,offset));
  assert(!target.snap(1050,860,offset));
  offset = 963;
  assert(!target.snap(1050,800,offset));
  for (int i=3; i<HandleTarget::bytes; i+=4) pixels[i]=255;
  target.inspect(pixels,720,900,1010);
  offset = 940;
  assert(!target.snap(1050,800,offset));
  for (int interval : {10, 14, 17}) {
    PinchPointer ptr;
    ptr.update(0,false,true,750,1200,true,0,0,1600,1440);
    ptr.update(interval,false,true,751,1199,true,0,0,1600,1440);
    assert(ptr.x==750 && ptr.y==1200);
    ptr.update(interval*2,true,true,770,1210,true,0,0,1600,1440);
    // Pinch perturbs aim, then the wrist rotates while palm stays put.
    ptr.update(interval*3,true,true,610,1080,true,.004f,.002f,1600,1440);
    assert(ptr.captured && !ptr.moving && ptr.x==750 && ptr.y==1200);
    for (int i=4; i<=14; i++)
      ptr.update(interval*i,true,true,610,1080,true,.1f,.04f,1600,1440);
    assert(ptr.moving && std::abs(ptr.x-986.8f)<.1f && std::abs(ptr.y-1104.96f)<.1f);
    ptr.update(interval*14+70,true,false,0,0,false,0,0,1600,1440);
    assert(ptr.visible);
    ptr.update(interval*14+90,true,false,0,0,false,0,0,1600,1440);
    assert(!ptr.visible && !ptr.captured);
    ptr.update(500,true,true,900,600,false,0,0,1600,1440);
    ptr.update(520,true,true,940,600,false,0,0,1600,1440);
    assert(ptr.moving && ptr.x>930);
  }
  TouchGestureTracker touch;
  assert(touch.update(true,true,800,1260,1600,1440).action==TouchAction::Down);
  assert(touch.update(true,false,0,0,1600,1440).action==TouchAction::None);
  auto tap=touch.update(false,true,804,1265,1600,1440);
  assert(tap.action==TouchAction::Up && tap.u==.5f && tap.v==.875f && !tap.was_drag);
  assert(touch.update(true,true,800,960,1600,1440).action==TouchAction::Down);
  assert(touch.update(true,true,860,980,1600,1440).action==TouchAction::Move);
  assert(touch.release_if_down(1600,1440).was_drag);
  assert(touch.release_if_down(1600,1440).action==TouchAction::None);

  // 3D gaze quaternion exact round-trip against frustum projection (identity & yawed camera)
  for (float yaw_deg : {0.f, 25.f, -40.f}) {
    const float rad = yaw_deg * 3.14159265f / 180.f;
    const float cqx = 0.f, cqy = std::sin(rad * .5f), cqz = 0.f, cqw = std::cos(rad * .5f);
    for (auto [tu, tv] : std::initializer_list<std::pair<float,float>>{{.5f,.5f},{.22f,.31f},{.81f,.78f},{.5f,.92f}}) {
      float gqx, gqy, gqz, gqw, ru, rv;
      gaze_quat_for_uv(tu, tv, cqx, cqy, cqz, cqw, kVisionOsTanH, kVisionOsTanV, gqx, gqy, gqz, gqw);
      assert(project_ray_to_view_frustum(0,0,0,gqx,gqy,gqz,gqw, 0,0,0,cqx,cqy,cqz,cqw,
                                         1.8f, kVisionOsTanH, kVisionOsTanV, ru, rv));
      assert(std::abs(ru - tu) < 1e-4f && std::abs(rv - tv) < 1e-4f);
    }
  }
  // Custom dwell duration + single-fire latch + PinchPointer end_capture preserves visibility
  {
    ExitHold pill;
    for (int t = 0; t < 1200; t += 20) assert(!pill.update(true, t, 1200));
    assert(pill.update(true, 1200, 1200));
    assert(!pill.update(true, 1220, 1200));  // does not re-fire while held
    assert(!pill.update(false, 1240, 1200));
    for (int t = 1260; t < 2460; t += 20) assert(!pill.update(true, t, 1200));
    assert(pill.update(true, 2460, 1200));   // re-arms cleanly after look-away

    PinchPointer pp;
    pp.update(0, false, true, 640, 900, true, 0, 0, 1600, 1440);
    pp.update(16, true, true, 642, 902, true, 0, 0, 1600, 1440);
    assert(pp.visible && pp.captured);
    pp.end_capture();
    assert(pp.visible && !pp.captured && pp.x == 640 && pp.y == 900);
  }
  // Near-field direct finger touch geometry probes (6DoF, flat quad, curved cylinder)
  {
    float du = 0, dv = 0, dist = 0;
    // Extended index finger approaching 6DoF virtual keyboard plane at z=-0.48m
    assert(probe_direct_touch_6dof(0.0f, -0.05f, -0.42f,  // tip
                                   0.0f, -0.05f, -0.35f,  // mcp (7 cm behind tip)
                                   0, 0, 0, 0, 0, 0, 1,
                                   kVisionOsTanH, kVisionOsTanV, kDirectTouchPlaneZ,
                                   du, dv, dist));
    assert(std::abs(du - 0.5f) < 1e-4f && dv > 0.5f && std::abs(dist - 0.06f) < 1e-4f);
    // Curled finger (tip behind MCP) must be rejected
    assert(!probe_direct_touch_6dof(0.0f, 0.0f, -0.35f, 0.0f, 0.0f, -0.42f,
                                    0, 0, 0, 0, 0, 0, 1,
                                    kVisionOsTanH, kVisionOsTanV, kDirectTouchPlaneZ,
                                    du, dv, dist));
    // Short stub vector (< 4 cm) rejected
    assert(!probe_direct_touch_6dof(0.0f, 0.0f, -0.42f, 0.0f, 0.0f, -0.40f,
                                    0, 0, 0, 0, 0, 0, 1,
                                    kVisionOsTanH, kVisionOsTanV, kDirectTouchPlaneZ,
                                    du, dv, dist));
    // Flat quad probe
    SpatialQuadPose quad{};
    assert(probe_direct_touch_quad(0.0f, 0.0f, kQuadPlaneZ + 0.04f, quad, du, dv, dist));
    assert(std::abs(du - 0.5f) < 1e-4f && std::abs(dv - 0.5f) < 1e-4f && std::abs(dist - 0.04f) < 1e-4f);
    // Curved cylinder probe
    const float aspect = 1600.0f / 1440.0f;
    assert(probe_direct_touch_cylinder(0.0f, 0.0f, quad.cz + 0.03f, quad, aspect, du, dv, dist));
    assert(std::abs(du - 0.5f) < 1e-4f && std::abs(dv - 0.5f) < 1e-4f && std::abs(dist - 0.03f) < 1e-3f);
  }
  // Dual-hand DirectPokeTracker state machine (arming, hysteresis, pop-in guard, pinch guard, multi-finger)
  {
    DirectPokeTracker r_poke{}, l_poke{};
    r_poke.finger_id = 0;
    l_poke.finger_id = 1;
    // Tracking pop-in directly behind plane must NEVER click without front approach
    assert(r_poke.update(true, false, 0.5f, 0.7f, -0.01f, 1600, 1440, 100).action == TouchAction::None);
    assert(!r_poke.pressed && !r_poke.armed);
    // Approach in front hover zone for >= 20ms arms the finger
    assert(r_poke.update(true, false, 0.5f, 0.7f, 0.08f, 1600, 1440, 120).action == TouchAction::None);
    assert(r_poke.active && !r_poke.armed);
    assert(r_poke.update(true, false, 0.5f, 0.7f, 0.05f, 1600, 1440, 145).action == TouchAction::None);
    assert(r_poke.armed && r_poke.proximity > 0.5f);
    // Cross press threshold -> Down on finger 0
    auto d0 = r_poke.update(true, false, 0.5f, 0.7f, 0.005f, 1600, 1440, 160);
    assert(d0.action == TouchAction::Down && d0.finger == 0 && r_poke.pressed);
    // Simultaneous left-hand approach & press -> Down on finger 1 without affecting finger 0
    assert(l_poke.update(true, false, 0.3f, 0.7f, 0.07f, 1600, 1440, 160).action == TouchAction::None);
    assert(l_poke.update(true, false, 0.3f, 0.7f, 0.04f, 1600, 1440, 185).action == TouchAction::None);
    auto d1 = l_poke.update(true, false, 0.3f, 0.7f, 0.004f, 1600, 1440, 195);
    assert(d1.action == TouchAction::Down && d1.finger == 1 && l_poke.pressed && r_poke.pressed);
    // Hysteresis: pulling back to 0.018m stays pressed (< kDirectReleaseDist=0.026m)
    assert(r_poke.update(true, false, 0.5f, 0.7f, 0.018f, 1600, 1440, 200).action == TouchAction::None);
    assert(r_poke.pressed);
    // Pull back past 0.026m -> Up on finger 0, immediately re-armed for rapid typing
    auto u0 = r_poke.update(true, false, 0.5f, 0.7f, 0.032f, 1600, 1440, 215);
    assert(u0.action == TouchAction::Up && u0.finger == 0 && !r_poke.pressed && r_poke.armed);
    // Brief tracking drop (<60ms) on finger 1 holds contact; longer drop releases cleanly
    assert(l_poke.update(false, false, 0, 0, 0, 1600, 1440, 230).action == TouchAction::None);
    assert(l_poke.pressed);
    auto u1 = l_poke.update(false, false, 0, 0, 0, 1600, 1440, 280);
    assert(u1.action == TouchAction::Up && u1.finger == 1 && !l_poke.pressed);
    // Pinching while hovering disarms direct poke so far-field pinch isn't hijacked
    assert(r_poke.update(true, true, 0.5f, 0.7f, 0.04f, 1600, 1440, 300).action == TouchAction::None);
    assert(!r_poke.active && !r_poke.armed);
  }
  puts("Spatial input tests passed");
}
