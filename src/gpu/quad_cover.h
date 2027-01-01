/**
 * @file    gpu/quad_cover.h
 * @brief   Whether a draw's few triangles cover every pixel of its target.
 *
 * Plain geometry on positions in clip space with w = 1, so it can be tested on
 * the build machine against a rasterizer.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cmath>

#include <rex/types.h>

namespace bd::gpu {

enum class CoverPrimitive { kFan, kStrip, kQuad };

struct CoverViewport {
  float x, y, width, height;
};

// 'count' positions, x and y as floats 'stride' bytes apart. 'facing': 0 both
// ways are drawn, +1 only the triangles clockwise on the screen, -1 only the
// others. True only when every pixel centre of a width x height target is
// inside a drawn triangle.
//
// The shapes taken: a strip or a quad of four corners, a fan of up to 16. All
// triangles turn the same way, so neighbours lie on either side of the edge
// they share; a fan goes round its first vertex once at most. No two overlap
// then, and with areas that add up to that of the box around them they fill it.
inline bool CoversTarget(CoverPrimitive primitive, const u8 *vertices,
                         u32 count, u32 stride, int facing,
                         const CoverViewport &viewport, u32 width, u32 height) {
  if (!vertices || stride < 8 || count < 4 || count > 16 ||
      (primitive != CoverPrimitive::kFan && count != 4) || !width || !height)
    return false;
  if (!(viewport.width > 0.0f && viewport.width < 32768.0f &&
        viewport.height > 0.0f && viewport.height < 32768.0f))
    return false;
  double x[16], y[16];
  double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
  for (u32 i = 0; i < count; ++i) {
    float p[2];
    __builtin_memcpy(p, vertices + size_t(i) * stride, sizeof(p));
    if (!std::isfinite(p[0]) || !std::isfinite(p[1]))
      return false;
    x[i] = double(viewport.x) + (double(p[0]) + 1.0) * 0.5 * viewport.width;
    y[i] = double(viewport.y) + (1.0 - double(p[1])) * 0.5 * viewport.height;
    x0 = std::min(x0, x[i]);
    x1 = std::max(x1, x[i]);
    y0 = std::min(y0, y[i]);
    y1 = std::max(y1, y[i]);
  }
  // The box holds every pixel centre, with a margin over the rasterizer's 1/256
  // of a pixel.
  constexpr double kIn = 0.5 - 1.0 / 64.0;
  if (!(x0 <= kIn && y0 <= kIn && x1 >= double(width) - kIn &&
        y1 >= double(height) - kIn))
    return false;
  // The scissor is the viewport's rectangle.
  if (viewport.x > 0.0f || viewport.y > 0.0f ||
      viewport.x + viewport.width < float(width) ||
      viewport.y + viewport.height < float(height))
    return false;

  double area = 0.0, turned = 0.0;
  int turn = 0;
  for (u32 t = 0; t + 2 < count; ++t) {
    u32 a = 0, b = t + 1, c = t + 2; // a fan, and a quad's (0 1 2) (0 2 3)
    if (primitive == CoverPrimitive::kStrip) {
      a = t & 1 ? t + 1 : t;
      b = t & 1 ? t : t + 1;
    }
    const double ux = x[b] - x[a], uy = y[b] - y[a];
    const double vx = x[c] - x[a], vy = y[c] - y[a];
    const double cross = ux * vy - uy * vx; // over 0: clockwise, y down
    if (cross == 0.0)
      return false;
    const int way = cross > 0.0 ? 1 : -1;
    if ((turn && way != turn) || (facing && way != facing))
      return false;
    turn = way;
    area += std::fabs(cross) * 0.5;
    turned += std::fabs(std::atan2(cross, ux * vx + uy * vy));
  }
  if (primitive == CoverPrimitive::kFan && turned > 6.2832)
    return false;
  // A missing sliver would have to be thinner than the margin above.
  const double box = (x1 - x0) * (y1 - y0);
  return std::fabs(area - box) <= 1e-7 * box;
}

} // namespace bd::gpu
