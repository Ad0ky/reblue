/**
 * @file    gpu/skin_census.cpp
 * @brief   See skin_census.h.
 *
 * Why (2026-11-17): the castle street's GPU time is mostly vertex work, and
 * the characters' vertex shader (the skinning) runs in the shadow pass, the
 * crowd's depth-only pass and the colour pass. If the same mesh with the same
 * bones is drawn several times a frame, its skinning could be done once and
 * the passes read the result. This counts how much that would be.
 *
 * How: a draw whose vertex shader reads past the bone rows' start (float
 * register 60, byte 960: exMatrix) is "skinned". Its key is the bound vertex
 * streams, index buffer and draw range, and a hash of the vertex constants
 * the shader reads from register 60 on (the bones as the game set them). A key
 * already seen this frame is a repeat; the census sums vertices (the draw's
 * index or vertex count) by vertex shader.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#include "gpu/skin_census.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>

#include "core/logging.h"
#include "gpu/constant_buffers.h"
#include "gpu/d3d.h"
#include "gpu/device.h"
#include "core/memory_helpers.h"
#include "gpu/resources.h"
#include "gpu/shaders/shader_cache.h"

REXCVAR_DEFINE_BOOL(bd_skin_census, false, "Switch",
                    "Measurement: every 10 s a [skin-census] line with the "
                    "skinned draws a frame and how many of their vertices are "
                    "the same mesh with the same bones drawn again in the same "
                    "frame (the most skinning once a frame could save)");

namespace bd::gpu::skin_census {
namespace {

constexpr u32 kBoneByteStart = 960; // float register 60: exMatrix

struct Stream {
  u32 buffer = 0, offset = 0, stride = 0;
};
Stream g_streams[4];
u32 g_indices = 0;

struct PerShader {
  double vertices = 0, repeated = 0, draws = 0, repeated_draws = 0;
};
std::unordered_map<u64, PerShader> g_by_shader;
std::unordered_set<u64> g_seen;
u32 g_frames = 0;
std::chrono::steady_clock::time_point g_window_start{};

u64 ShaderKey(const GuestShader *shader) {
  if (shader->shaderCacheEntry)
    return shader->shaderCacheEntry->hash;
  return (u64(1) << 63) | shader->selfVa;
}

inline u64 Mix(u64 h, u64 v) {
  h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  return h * 0xFF51AFD7ED558CCDull;
}

} // namespace

bool Enabled() {
  static const bool on = REXCVAR_GET(bd_skin_census);
  return on;
}

void NoteStream(u32 stream, u32 buffer_guest, u32 offset, u32 stride) {
  if (stream < 4)
    g_streams[stream] = {buffer_guest, offset, stride};
}

void NoteIndices(u32 indices_guest) { g_indices = indices_guest; }

void NoteDraw(u32 device_guest, const GuestShader *vs, u32 count,
              i32 base_vertex, u32 start_index, u32 start_vertex,
              bool indexed) {
  if (!device_guest || !vs || !count)
    return;
  const u32 bytes = FloatConstantBytes(vs);
  if (bytes <= kBoneByteStart)
    return;
  u64 key = 0x243F6A8885A308D3ull;
  for (const Stream &s : g_streams) {
    key = Mix(key, s.buffer);
    key = Mix(key, (u64(s.offset) << 32) | s.stride);
  }
  key = Mix(key, indexed ? g_indices : 0);
  key = Mix(key, (u64(count) << 32) | u32(base_vertex));
  key = Mix(key, (u64(start_index) << 32) | start_vertex);
  const u8 *bones = bd::mem::at<const u8>(
      device_guest + u32(offsetof(D3DDevice, vsFloatConstants)) +
      kBoneByteStart);
  if (!bones)
    return;
  const u32 n = bytes - kBoneByteStart;
  u64 bh = 0xCBF29CE484222325ull;
  for (u32 i = 0; i + 8 <= n; i += 8) {
    u64 w;
    std::memcpy(&w, bones + i, 8);
    bh = Mix(bh, w);
  }
  key = Mix(key, bh);
  const bool repeat = !g_seen.insert(key).second;
  PerShader &p = g_by_shader[ShaderKey(vs)];
  p.vertices += count;
  p.draws += 1;
  if (repeat) {
    p.repeated += count;
    p.repeated_draws += 1;
  }
}

void FrameEnd() {
  g_seen.clear();
  ++g_frames;
  const auto now = std::chrono::steady_clock::now();
  if (g_window_start.time_since_epoch().count() == 0)
    g_window_start = now;
  if (now - g_window_start < std::chrono::seconds(10))
    return;
  const double f = g_frames ? double(g_frames) : 1.0;
  double vtx = 0, rep = 0, draws = 0, rep_draws = 0;
  std::vector<std::pair<u64, PerShader>> rows(g_by_shader.begin(),
                                              g_by_shader.end());
  for (const auto &[h, p] : rows) {
    vtx += p.vertices;
    rep += p.repeated;
    draws += p.draws;
    rep_draws += p.repeated_draws;
  }
  BD_INFO("[skin-census] {:.0f} frames: {:.0f} skinned draws a frame, {:.0f} "
          "Kvtx; the same mesh with the same bones again in the frame: {:.0f} "
          "draws, {:.0f} Kvtx ({:.1f} %)",
          f, draws / f, vtx / f / 1000.0, rep_draws / f, rep / f / 1000.0,
          vtx > 0 ? rep * 100.0 / vtx : 0.0);
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return a.second.vertices > b.second.vertices;
  });
  for (const auto &[h, p] : rows) {
    if (p.vertices / f < 1000.0)
      break;
    BD_INFO("[skin-census]   vs {:016x}  {:6.0f} draws {:7.1f} Kvtx a frame, "
            "repeated {:5.1f} % of the vertices",
            h, p.draws / f, p.vertices / f / 1000.0,
            p.vertices > 0 ? p.repeated * 100.0 / p.vertices : 0.0);
  }
  g_by_shader.clear();
  g_frames = 0;
  g_window_start = now;
}

} // namespace bd::gpu::skin_census
