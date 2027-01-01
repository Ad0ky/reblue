/**
 * @file    gpu/depth_first.h
 * @brief   The scene's solid draws into the depth buffer before the pass, so
 *          the GPU does not shade what they hide (bd_depth_first, deko3d).
 *
 * A pass draws walls behind walls: on castle main street the building shader
 * alone shades more than twice the screen's pixels. When the first draw of a
 * pass comes that is certain to replace every pixel it covers, the pass is cut
 * there, and the depth of that draw and of all such draws after it goes in
 * front of the rest (plume's Deko3DDrawDepthFirst: the same vertex shader and
 * data, no pixel shader). The draws themselves are recorded as ever; what lies
 * behind one of them now fails its depth test before it is shaded.
 *
 * The picture is the same: only pixels are left out that one of these draws
 * replaces whole later in the same pass. "Certain" is a proof, not a guess:
 * the building shader's output alpha is texture x material x vertex colour,
 * and each has to be 1 everywhere (VertexAlphaProofs for the last).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include <rex/types.h>

namespace bd::gpu {

struct VideoState;
struct GuestDrawState;

namespace depth_first {

// Whether the scene's textures are looked at for their alpha as they load.
bool Enabled();

// Right before an indexed draw is recorded, with all its state set.
void BeforeIndexedDraw(VideoState &s, const GuestDrawState &guest,
                       u32 index_count, u32 start_index, i32 base_vertex);
// Something that counts pixels follows.
void End(VideoState &s);

struct Stats {
  u64 solid = 0;          // draws of the building shader proven solid
  u64 texture = 0;        // not: a texture with see-through texels
  u64 material = 0;       // not: the material's alpha
  u64 vertex = 0;         // not: a vertex colour's alpha
  u64 waiting = 0;        // not yet looked at
  u64 state = 0;          // solid, but its state is not one for this
  u64 small = 0;          // solid, but too small on the screen for its vertices
  u64 noBox = 0;          // solid, its size not known: goes ahead
  u64 blend = 0;          // not: channels or blend factors that keep something
  u64 constants = 0;      // not: constants not known
  u64 noColors = 0;       // any lit draw: vertex colours of a kind not read
  u64 changing = 0;       // any lit draw: buffers whose contents may change
  u64 seeThrough = 0;     // lit draws of any kind not proven solid
  u64 verticesRead = 0;   // by the proofs
};
Stats TakeStats();

// The corners of a draw's vertices, in the model's space.
struct Bounds {
  float low[3] = {INFINITY, INFINITY, INFINITY};
  float high[3] = {-INFINITY, -INFINITY, -INFINITY};
};

// The pixels of the screen rectangle around a box, for 'world' then 'view'
// (four registers each, a row a register, as the building shader multiplies
// them); all of the target's when the box reaches behind the eye. Only for the
// choice of what goes ahead: any choice gives the same picture.
inline float PixelsAround(const Bounds &b, const float (&world)[4][4],
                          const float (&view)[4][4], float width,
                          float height) {
  float x0 = 1, x1 = -1, y0 = 1, y1 = -1;
  for (u32 corner = 0; corner < 8; ++corner) {
    const float p[4] = {corner & 1 ? b.high[0] : b.low[0],
                        corner & 2 ? b.high[1] : b.low[1],
                        corner & 4 ? b.high[2] : b.low[2], 1.0f};
    float w[4], c[4];
    for (u32 r = 0; r < 4; ++r)
      w[r] = world[r][0] * p[0] + world[r][1] * p[1] + world[r][2] * p[2] +
             world[r][3] * p[3];
    for (u32 r = 0; r < 4; ++r)
      c[r] = view[r][0] * w[0] + view[r][1] * w[1] + view[r][2] * w[2] +
             view[r][3] * w[3];
    if (!(c[3] > 1e-3f))
      return width * height;
    const float x = c[0] / c[3], y = c[1] / c[3];
    x0 = std::min(x0, x), x1 = std::max(x1, x);
    y0 = std::min(y0, y), y1 = std::max(y1, y);
  }
  x0 = std::max(x0, -1.0f), x1 = std::min(x1, 1.0f);
  y0 = std::max(y0, -1.0f), y1 = std::min(y1, 1.0f);
  return x1 > x0 && y1 > y0
             ? (x1 - x0) * 0.5f * width * (y1 - y0) * 0.5f * height
             : 0.0f;
}

// Whether every vertex an indexed draw can use has alpha 255 in its 8-bit
// colour, for buffers whose contents never change. The buffers are uncached
// for the CPU, so a draw is looked at once, a bounded piece at a time.
class VertexAlphaProofs {
public:
  enum class Answer : u8 { kWaiting, kOpaque, kNot };
  struct Draw {
    u64 vertexSerial, indexSerial; // of the buffers, never given twice
    const u8 *colors;              // vertex 0's colour word (alpha on top)
    u32 vertexBytes;               // from 'colors' to the end of the binding
    u32 stride;
    const u8 *indices;
    u32 indexBytes; // from 'indices' to the end of the binding
    u32 colorOffset, indexOffset; // in their buffers, for the key
    u32 start, count;
    i32 baseVertex;
    bool wide; // 32-bit indices
    bool hasPosition;  // three floats, this far from the colour
    i32 positionDelta;
  };

  // 'budget': reads left this frame. 'bounds': set once the answer is kOpaque,
  // for a draw with a position; valid until the next Ask.
  Answer Ask(const Draw &d, u32 &budget, const Bounds **bounds = nullptr) {
    if (!d.vertexSerial || !d.indexSerial || !d.colors || !d.indices ||
        d.stride < 4 || !d.count)
      return Answer::kNot;
    Proof &p = ProofOf(d);
    if (p.answer == Answer::kWaiting)
      p.answer = Look(p, d, budget);
    if (bounds && p.answer == Answer::kOpaque && d.hasPosition)
      *bounds = &p.bounds;
    return p.answer;
  }

private:
  static constexpr u32 kProofs = 16384; // a power of two

  // A line of memory each, so that a draw waits for memory once. The draw is
  // known by 64 bits mixed from all that says which vertices it uses.
  struct alignas(64) Proof {
    u64 key = 0;
    u32 at = 0; // the next index, then the next vertex
    u32 low = ~0u, high = 0;
    Bounds bounds;
    Answer answer = Answer::kWaiting;
    bool indicesDone = false;
  };
  static_assert(sizeof(Proof) == 64);

  static u64 Mix(u64 h, u64 v) {
    h ^= v * 0x9E3779B97F4A7C15ull;
    h = (h ^ (h >> 30)) * 0xBF58476D1CE4E5B9ull;
    h = (h ^ (h >> 27)) * 0x94D049BB133111EBull;
    return h ^ (h >> 31);
  }

  Proof &ProofOf(const Draw &d) {
    u64 key = Mix(d.vertexSerial, d.indexSerial);
    key = Mix(key, u64(d.colorOffset) << 32 | d.indexOffset);
    key = Mix(key, u64(d.start) << 32 | d.count);
    key = Mix(key, u64(u32(d.baseVertex)) << 32 | d.stride << 1 | u32(d.wide));
    key += key == 0; // 0 is an empty line
    if (used_ >= kProofs / 2) { // buffers of areas long gone
      std::fill(proofs_.begin(), proofs_.end(), Proof{});
      used_ = 0;
    }
    for (u32 i = u32(key >> 32);; ++i) {
      Proof &p = proofs_[i & (kProofs - 1)];
      if (p.key == key)
        return p;
      if (p.key)
        continue;
      ++used_;
      p.key = key;
      return p;
    }
  }

  // The range of vertices from the indices, then each colour in it: also those
  // between that the draw does not use, so "not" can be too careful.
  static Answer Look(Proof &p, const Draw &d, u32 &budget) {
    if (!p.indicesDone) {
      const u32 size = d.wide ? 4 : 2;
      if ((u64(d.start) + d.count) * size > d.indexBytes)
        return Answer::kNot;
      const u8 *from = d.indices + size_t(d.start) * size;
      while (p.at < d.count) {
        if (!budget)
          return Answer::kWaiting;
        --budget;
        // 16 bytes a read.
        u32 words[4] = {~0u, ~0u, ~0u, ~0u};
        const u32 n = d.count - p.at < 16 / size ? d.count - p.at : 16 / size;
        std::memcpy(words, from + size_t(p.at) * size, size_t(n) * size);
        for (u32 i = 0; i < n; ++i) {
          const u32 v = d.wide ? words[i]
                               : (words[i / 2] >> (16 * (i & 1))) & 0xFFFFu;
          if (v == (d.wide ? 0xFFFFFFFFu : 0xFFFFu))
            continue; // a strip's restart
          p.low = v < p.low ? v : p.low;
          p.high = v > p.high ? v : p.high;
        }
        p.at += n;
      }
      p.indicesDone = true;
      if (p.low > p.high)
        return Answer::kNot;
      const i64 low = i64(p.low) + d.baseVertex, high = i64(p.high) + d.baseVertex;
      if (low < 0 || u64(high) * d.stride + 4 > d.vertexBytes ||
          (d.hasPosition &&
           i64(u64(high) * d.stride) + d.positionDelta + 12 > i64(d.vertexBytes)))
        return Answer::kNot;
      p.low = u32(low);
      p.high = u32(high);
      p.at = p.low;
    }
    for (; p.at <= p.high; ++p.at) {
      if (!budget)
        return Answer::kWaiting;
      --budget;
      if (d.colors[size_t(p.at) * d.stride + 3] != 0xFF)
        return Answer::kNot;
      if (d.hasPosition) {
        float v[3];
        std::memcpy(v, d.colors + size_t(p.at) * d.stride + d.positionDelta, 12);
        for (u32 i = 0; i < 3; ++i) {
          p.bounds.low[i] = std::min(p.bounds.low[i], v[i]);
          p.bounds.high[i] = std::max(p.bounds.high[i], v[i]);
        }
      }
    }
    return Answer::kOpaque;
  }

  std::vector<Proof> proofs_ = std::vector<Proof>(kProofs);
  u32 used_ = 0;
};

} // namespace depth_first
} // namespace bd::gpu
