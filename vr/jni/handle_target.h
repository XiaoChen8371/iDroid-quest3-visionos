// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace idroid_vr {
// Only consider an isolated, narrow neutral stroke over transparent pixels.
// The estimate is short-lived and used only at hover/pinch acquisition.
struct HandleTarget {
  static constexpr int width = 160, height = 80;
  static constexpr int bytes = width * height * 4;
  int64_t sampled = -1;
  float cx = 0, cy = 0, slope = 0, radius = 0;

  bool snap(int64_t now, float x, float& y) const {
    if (sampled < 0 || now < sampled || now - sampled > 110 ||
        std::abs(x - cx) > radius) return false;
    const float target = cy + slope * (x - cx);
    if (std::abs(target - y) > 11.f) return false;
    y = target;
    return true;
  }

  void inspect(const uint8_t* pixels, int left, int top, int64_t now) {
    sampled = -1;
    auto pixel = [&](int x, int y) { return pixels + 4 * (y * width + x); };
    auto stroke = [&](int x, int y) {
      const auto* p = pixel(x,y);
      return p[3] >= 28 && p[0] >= 100 && std::abs(int(p[0])-p[1]) < 8 &&
             std::abs(int(p[2])-p[1]) < 8;
    };
    // Trace a stroke by consecutive column centers. A tilted window's bar
    // can span multiple scan lines even at the same physical height.
    int count = 0, first = 0;
    float initial = 0, last = 0, min_thick = 0, max_thick = 0;
    for (int x=0; x<=width; ++x) {
      bool found = false;
      float center = 0, thick = 0;
      if (x < width) {
        const int begin = count ? std::max(4, int(last)-10) : 4;
        const int end = count ? std::min(height-4, int(last)+11) : height-4;
        for (int y=begin; y<end; ++y) {
          if (!stroke(x,y) || pixel(x,y-3)[3] > 8) continue;
          int bottom = y+1;
          while (bottom < height-3 && bottom-y <= 15 && stroke(x,bottom)) ++bottom;
          if (bottom-y < 3 || bottom-y > 15 || pixel(x,bottom+2)[3] > 8) continue;
          center = (y+bottom-1)*.5f;
          if (count && std::abs(center-last) > 1.6f) continue;
          thick = float(bottom-y);
          found = true;
          break;
        }
      }
      if (found) {
        if (!count) { first=x; initial=center; min_thick=max_thick=thick; }
        last=center;
        min_thick=std::min(min_thick,thick);
        max_thick=std::max(max_thick,thick);
        ++count;
      } else {
        if (count >= 36 && count >= 5*max_thick && max_thick-min_thick <= 6 &&
            std::abs(last-initial) < count*.45f) {
          cx = left + (first+x-1)*.5f;
          cy = top + (initial+last)*.5f;
          slope = (last-initial)/(count-1);
          radius = count*.5f-3;
          sampled = now;
          return;
        }
        count=0;
      }
    }
  }
};
}  // namespace idroid_vr
