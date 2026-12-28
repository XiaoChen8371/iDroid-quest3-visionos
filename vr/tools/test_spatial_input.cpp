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
  puts("Spatial input tests passed");
}
