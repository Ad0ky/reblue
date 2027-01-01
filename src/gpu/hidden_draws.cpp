/**
 * @file    gpu/hidden_draws.cpp
 * @brief   Which draws are tried first, and what came of it (hidden_draws.h).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "gpu/hidden_draws.h"

#include <array>
#include <cstddef>
#include <algorithm>
#include <vector>

#include <rex/cvar.h>

#include <plume_render_interface.h>
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

#include "core/logging.h"
#include "gpu/constant_buffers.h"
#include "gpu/device.h"
#include "gpu/frame.h"
#include "gpu/shaders/shader_constants.h"

REXCVAR_DEFINE_BOOL(bd_hidden_draws, true, "Switch",
                    "Character parts that turned out hidden in the last frames "
                    "are first tried with a cheap test, and the GPU leaves "
                    "them out when no pixel would show (the picture is the "
                    "same; deko3d)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace bd::gpu::hidden_draws {

#if defined(PLUME_DEKO3D) && REBLUE_UBO_CONSTANTS
namespace {

constexpr u64 kToonPixelShader = 0xDEE2B1556C478B0Cull;
constexpr u64 kToonVertexShader = 0x941E04676ACE94C0ull; // bd_toon_vs_env
constexpr u32 kSlots = 8;       // more than any kNumFrames
constexpr u32 kMeshes = 8192; // a power of two
constexpr u32 kGoodProofs = 32; // before the first draw is left to the GPU
constexpr u32 kProvingTests = 32; // a frame until then

// The draws of one mesh part in a frame, by their order; kWatches to a line of
// memory, so that a draw waits for memory once (more of them: further lines,
// their keys made from this one).
constexpr u32 kWatches = 22;
struct alignas(64) Mesh {
  u64 key = 0;
  u32 frame = 0, drawn = 0;
  Watch watches[kWatches];
};
static_assert(sizeof(Mesh) == 64);
struct Record {
  u64 key;
  u32 mesh, nth, indices;
  int number; // of the test or measurement in its list
  bool test, conditional;
};

std::vector<Mesh> g_meshes(kMeshes);
u32 g_meshes_used = 0;
std::array<std::vector<Record>, kSlots> g_records;
u32 g_frame = 1, g_slot = 0, g_proving = 0;
u64 g_good = 0;
bool g_broken = false;
Stats g_stats;

u64 HashOf(const GuestShader *shader) {
  return shader && shader->shaderCacheEntry ? shader->shaderCacheEntry->hash
                                            : 0;
}

u64 Mix(u64 h, u64 v) {
  h = (h ^ v) * 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 31);
}

// The key's line, made when there is none.
u32 MeshOf(u64 key) {
  key |= 1; // 0 is an empty line
  for (u32 i = u32(key >> 32);; ++i) {
    Mesh &m = g_meshes[i & (kMeshes - 1)];
    if (m.key == key)
      return i & (kMeshes - 1);
    if (m.key)
      continue;
    if (g_meshes_used >= kMeshes / 2) { // parts of areas long gone
      std::fill(g_meshes.begin(), g_meshes.end(), Mesh{});
      g_meshes_used = 0;
      return MeshOf(key);
    }
    ++g_meshes_used;
    m.key = key;
    return i & (kMeshes - 1);
  }
}

} // namespace

bool Enabled() {
  static const bool on = REXCVAR_GET(bd_hidden_draws) && UsingDeko3D() &&
                         DeltaConstantsEnabled();
  return on;
}

bool Wants(const PipelineState &state) {
  return Enabled() && HashOf(state.pixelShader) == kToonPixelShader &&
         HashOf(state.vertexShader) == kToonVertexShader;
}

void BeginFrame(u32 slot) {
  g_slot = slot % kSlots;
  g_records[g_slot].clear();
  ++g_frame;
  g_proving = 0;
}

void BeforeIndexedDraw(VideoState &s, u32 index_count, u32 start_index,
                       i32 base_vertex) {
  if (!Enabled() || g_broken || s.occlusion_counting)
    return;
  const PipelineState &p = s.pipelineState;
  const GuestTexture *rt = s.bound_fb_rt, *ds = s.bound_fb_ds;
  if (!rt || !ds || rt->width < 640 || rt->height < 360 || !p.zEnable ||
      !p.colorWriteEnable || !Wants(p))
    return;
  const auto &vb = s.vertex_views[0];
  const auto &ib = s.index_view;
  if (!vb.buffer.ref || !ib.buffer.ref)
    return;
  ++g_stats.seen;
  u64 key = Mix(u64(reinterpret_cast<uintptr_t>(vb.buffer.ref)),
                vb.buffer.offset);
  key = Mix(key, u64(reinterpret_cast<uintptr_t>(ib.buffer.ref)));
  key = Mix(key, ib.buffer.offset);
  key = Mix(key, u64(start_index) << 32 | index_count);
  key = Mix(key, u64(u32(base_vertex)) << 32 | rt->width);
  u32 at = MeshOf(key);
  if (g_meshes[at].frame != g_frame) {
    g_meshes[at].frame = g_frame;
    g_meshes[at].drawn = 0;
  }
  const u32 drawn = g_meshes[at].drawn++;
  if (drawn >= kWatches) {
    key = Mix(key, drawn / kWatches);
    at = MeshOf(key);
  }
  const u32 nth = drawn % kWatches;
  key = g_meshes[at].key;

  const auto act = g_meshes[at].watches[nth].Next(g_frame, u32(key >> 1) + drawn);
  const bool proven = g_good >= kGoodProofs;
  const bool proving = !proven && g_proving < kProvingTests;
  if (proving || (proven && act == Watch::Do::kTry)) {
    const HeldConstants held = ConstantsHeld();
    const u32 vertex_bytes = FloatConstantBytes(p.vertexShader);
    constexpr u32 kFrom = u32(offsetof(SharedConstants, booleansArr));
    const int number =
        held.vertexBytes < vertex_bytes || !held.shared
            ? -1
            : plume::Deko3DTestDraw(
                  s.command_list, held.vertex, vertex_bytes,
                  reinterpret_cast<const u8 *>(held.shared) + kFrom, kFrom,
                  u32(sizeof(SharedConstants)) - kFrom, index_count,
                  start_index, base_vertex, proven, held.changedForTests);
    if (number >= 0)
      std::fill_n(held.changedForTests, 4, 0ull);
    if (number < 0) {
      ++g_stats.unready;
    } else if (proven) {
      ++g_stats.tried;
      g_records[g_slot].push_back(
          {key, at, nth, index_count, number, true, true});
    } else {
      ++g_proving;
    }
    if (proven)
      return;
  }
  if (act == Watch::Do::kMeasure) {
    const int number = plume::Deko3DMeasureDraw(s.command_list);
    if (number >= 0) {
      ++g_stats.measured;
      g_records[g_slot].push_back(
          {key, at, nth, index_count, number, false, false});
    }
  }
}

void Collect(VideoState &s, u32 slot) {
  if (!Enabled() || g_broken)
    return;
  const auto *list = s.command_lists[slot].get();
  u32 good = 0, bad = 0;
  plume::Deko3DConditionProof(list, good, bad);
  g_good += good;
  g_stats.bad += bad;
  if (bad) {
    g_broken = true;
    BD_WARN("[hidden-draws] a draw under a condition that held was left out "
            "({} of {} in this frame, {} right before): off until the next "
            "start",
            bad, good + bad, g_good);
    return;
  }
  for (const Record &r : g_records[slot % kSlots]) {
    const u64 samples = r.test ? plume::Deko3DTestResult(list, r.number)
                               : plume::Deko3DMeasureResult(list, r.number);
    if (samples == ~0ull)
      continue;
    if (samples == 0) {
      ++(r.test ? g_stats.hidden : g_stats.empty);
      if (r.test)
        g_stats.hiddenIndices += r.indices;
    }
    if (g_meshes[r.mesh].key != r.key)
      continue; // forgotten since
    Watch &w = g_meshes[r.mesh].watches[r.nth];
    r.test ? w.Tried(samples) : w.Measured(samples);
  }
  g_records[slot % kSlots].clear();
}

Stats TakeStats() {
  Stats now = g_stats;
  now.good = g_good;
  now.on = !g_broken && g_good >= kGoodProofs;
  const u64 bad = g_stats.bad;
  g_stats = {};
  g_stats.bad = bad;
  return now;
}
#else
bool Enabled() { return false; }
bool Wants(const PipelineState &) { return false; }
void BeforeIndexedDraw(VideoState &, u32, u32, i32) {}
void BeginFrame(u32) {}
void Collect(VideoState &, u32) {}
Stats TakeStats() { return {}; }
#endif

} // namespace bd::gpu::hidden_draws
