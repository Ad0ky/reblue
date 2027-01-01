/**
 * @file    gpu/occlusion_proxy.cpp
 * @brief   Hidden-object test: see occlusion_proxy.h.
 *
 * Why: in the castle town's main street 60-68 % of the characters' draws shade
 * no pixel (they stand behind buildings and each other), yet each costs the
 * Draw Thread and the GPU's vertex stage as much as a visible one (2026-11-15:
 * ~1,000 of ~4,300 draws a frame, ~9 ms of GPU). The engine side
 * (engine/frame_interp.cpp, VisibilityScope) asks here whether an object's
 * bounds were hidden and leaves the object's draws out when they were.
 *
 * How: per test, the host pipeline below draws copy_vs' triangle through a
 * viewport that is the rectangle with its depth range collapsed to the test
 * depth; the pixel shader forces the early depth test and the blend is
 * ZERO/ONE, so color and depth stay as they are. The fragment shader
 * invocation counter is reported before and after into the frame slot's
 * query pool (the mechanism of pass_timer's [gpu-hidden]) and read when the
 * slot's fence has passed.
 *
 * The first test of each frame is also drawn with the depth test off: that
 * count must not be zero. If it is, the counter does not see this pipeline
 * and every object would look hidden, so the feature turns itself off.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#include "gpu/occlusion_proxy.h"
#include "gpu/depth_first.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <plume_render_interface.h>
#include <rex/cvar.h>

#include "core/logging.h"
#include "gpu/backend.h"
#include "gpu/device.h"
#include "gpu/frame.h"
#include "gpu/render_queue.h"

#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

REXCVAR_DEFINE_BOOL(bd_occlusion_skip, false, "Switch",
                    "Objects whose bounds were completely hidden in the last "
                    "frames are not drawn (deko3d). The answer is one or two "
                    "frames old: a margin around the bounds covers that, but "
                    "an object uncovered very quickly could appear a frame "
                    "late. Read at start.");

namespace bd::gpu::occlusion_proxy {
namespace {

constexpr u32 kMaxTests = 510; // a frame's tests; the rest get no result

struct Entry {
  u64 key;
  u32 token;
  bool drawn; // false: the rectangle was off the target (no fragment)
};
struct Slot {
  std::unique_ptr<plume::RenderQueryPool> counters;
  std::vector<Entry> entries;
  u32 reports = 0;     // counter reports written
  bool open = false, ready = false;
  bool calibrated = false; // entry 0 is followed by the depth-test-off draw
  u32 calibrationArea = 0;
};
Slot g_slots[kNumFrames];

// Render thread only: tests waiting for their target to be left.
struct Pending {
  u64 key;
  u32 token;
  float x0, y0, x1, y1, z;
  bool nearIsLess;
  GuestTexture *rt, *ds;
  plume::RenderViewport viewport;
};
std::vector<Pending> g_pending;

std::mutex g_resultsMutex;
std::unordered_map<u64, Result> g_results;
std::atomic<bool> g_failed{false};

struct Stats {
  u64 frames = 0, tests = 0, hidden = 0, offTarget = 0, dropped = 0,
      wrongTarget = 0;
};
Stats g_stats;

struct PipelineKey {
  plume::RenderFormat color, depth;
  int mode; // 0 near is less, 1 near is greater, 2 no depth test
  bool operator<(const PipelineKey &o) const {
    return std::tie(color, depth, mode) < std::tie(o.color, o.depth, o.mode);
  }
};
std::map<PipelineKey, std::unique_ptr<plume::RenderPipeline>> g_pipelines;

plume::RenderPipeline *Pipeline(VideoState &s, plume::RenderFormat color,
                                plume::RenderFormat depth, int mode) {
  const PipelineKey key{color, depth, mode};
  auto it = g_pipelines.find(key);
  if (it != g_pipelines.end())
    return it->second.get();
  if (!s.copy_vs || !s.occl_proxy_ps)
    return nullptr;
  plume::RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = s.pipeline_layout.get();
  desc.vertexShader = s.copy_vs.get();
  desc.pixelShader = s.occl_proxy_ps.get();
  desc.depthEnabled = mode != 2;
  desc.depthWriteEnabled = false;
  desc.depthFunction = mode == 0   ? plume::RenderComparisonFunction::LESS_EQUAL
                       : mode == 1 ? plume::RenderComparisonFunction::GREATER_EQUAL
                                   : plume::RenderComparisonFunction::ALWAYS;
  desc.primitiveTopology = plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  desc.cullMode = plume::RenderCullMode::NONE;
  desc.renderTargetCount = 1;
  desc.renderTargetFormat[0] = color;
  // dst * 1 + src * 0: the target keeps its value, and the pixel shader has an
  // output to run for.
  plume::RenderBlendDesc blend;
  blend.blendEnabled = true;
  blend.srcBlend = plume::RenderBlend::ZERO;
  blend.dstBlend = plume::RenderBlend::ONE;
  blend.blendOp = plume::RenderBlendOperation::ADD;
  blend.srcBlendAlpha = plume::RenderBlend::ZERO;
  blend.dstBlendAlpha = plume::RenderBlend::ONE;
  blend.blendOpAlpha = plume::RenderBlendOperation::ADD;
  desc.renderTargetBlend[0] = blend;
  desc.depthTargetFormat = depth;
  auto pso = CreateHostGraphicsPipeline(s.device.get(), desc, "occlusion-proxy");
  auto *raw = pso.get();
  // A failed build is remembered too (null): not retried every test.
  g_pipelines.emplace(key, std::move(pso));
  return raw;
}

void Report(VideoState &s, Slot &slot) {
#if defined(PLUME_DEKO3D)
  depth_first::End(s); // counts the pixels a box keeps
  plume::Deko3DReportShaderCounters(s.command_list, slot.counters.get(),
                                    slot.reports);
#endif
  ++slot.reports;
}

void Exec(const Pending &p) {
  const u64 key = p.key;
  const u32 token = p.token;
  const float x0 = p.x0, y0 = p.y0, x1 = p.x1, y1 = p.y1, z = p.z;
  const bool near_is_less = p.nearIsLess;
  auto &s = state();
  if (!s.ready || !s.device || g_failed.load(std::memory_order_relaxed))
    return;
  BeginCommandList(s);
  if (!s.command_list_open)
    return;
  Slot &slot = g_slots[s.frame.load(std::memory_order_relaxed)];
  if (!slot.open)
    return;
  if (slot.entries.size() >= kMaxTests) {
    ++g_stats.dropped;
    return;
  }
  GuestTexture *rt = s.render_target, *ds = s.depth_stencil;
  if (p.ds != ds || p.rt != rt) {
    ++g_stats.wrongTarget;
    return;
  }
  if (!rt || !ds || rt->sampleCount != plume::RenderSampleCount::COUNT_1 ||
      rt->width != ds->width || rt->height != ds->height)
    return;

  // The viewport the object was drawn with (D3D: y down), then the target's
  // bounds.
  const plume::RenderViewport vp = p.viewport;
  const float fx0 = vp.x + (x0 * 0.5f + 0.5f) * vp.width;
  const float fx1 = vp.x + (x1 * 0.5f + 0.5f) * vp.width;
  const float fy0 = vp.y + (0.5f - y1 * 0.5f) * vp.height;
  const float fy1 = vp.y + (0.5f - y0 * 0.5f) * vp.height;
  const float lo_x = std::max(vp.x, 0.0f), lo_y = std::max(vp.y, 0.0f);
  const float hi_x = std::min(vp.x + vp.width, float(rt->width));
  const float hi_y = std::min(vp.y + vp.height, float(rt->height));
  const i32 ix0 = i32(std::floor(std::clamp(fx0, lo_x, hi_x)));
  const i32 ix1 = i32(std::ceil(std::clamp(fx1, lo_x, hi_x)));
  const i32 iy0 = i32(std::floor(std::clamp(fy0, lo_y, hi_y)));
  const i32 iy1 = i32(std::ceil(std::clamp(fy1, lo_y, hi_y)));
  if (!(ix1 > ix0) || !(iy1 > iy0) || !std::isfinite(fx0 + fx1 + fy0 + fy1)) {
    slot.entries.push_back({key, token, false});
    return;
  }
  const float lo_z = std::min(vp.minDepth, vp.maxDepth);
  const float hi_z = std::max(vp.minDepth, vp.maxDepth);
  const float wz =
      std::clamp(vp.minDepth + z * (vp.maxDepth - vp.minDepth), lo_z, hi_z);

  plume::RenderPipeline *pso =
      Pipeline(s, rt->format, ds->format, near_is_less ? 0 : 1);
  const bool calibrate = slot.entries.empty();
  plume::RenderPipeline *always =
      calibrate ? Pipeline(s, rt->format, ds->format, 2) : nullptr;
  g_seed_reason = SeedReason::kOther;
  if (!pso || (calibrate && !always) || !Video::BindDrawFramebufferLocked())
    return;

  const plume::RenderViewport view(float(ix0), float(iy0), float(ix1 - ix0),
                                   float(iy1 - iy0), wz, wz);
  const plume::RenderRect rect{ix0, iy0, ix1, iy1};
  s.command_list->setViewports(&view, 1);
  s.command_list->setScissors(&rect, 1);
  s.command_list->setPipeline(pso);
  Report(s, slot);
  s.command_list->drawInstanced(3, 1, 0, 0);
  Report(s, slot);
  slot.entries.push_back({key, token, true});
  if (calibrate) {
    s.command_list->setPipeline(always);
    s.command_list->drawInstanced(3, 1, 0, 0);
    Report(s, slot);
    slot.calibrated = true;
    slot.calibrationArea = u32(ix1 - ix0) * u32(iy1 - iy0);
  }
  // The guest's pipeline, viewport and scissor come back with its next draw.
  s.current_pso = nullptr;
  s.dirtyStates.pipelineState = true;
  s.dirtyStates.viewport = true;
  s.dirtyStates.scissorRect = true;
}

void LogStats() {
  Stats &t = g_stats;
  if (t.frames < 300)
    return;
  const double f = double(t.frames);
  BD_INFO("[occlusion] {} frames: {:.1f} tests a frame, {:.1f} hidden ({:.1f} "
          "of them off the target), {:.1f} over the limit of {}, {:.1f} not "
          "run (their target was not left before the present)",
          t.frames, t.tests / f, t.hidden / f, t.offTarget / f, t.dropped / f,
          kMaxTests, t.wrongTarget / f);
  t = Stats{};
}

} // namespace

bool Enabled() {
  static const bool on = REXCVAR_GET(bd_occlusion_skip) && UsingDeko3D();
  return on && !g_failed.load(std::memory_order_relaxed);
}

void Submit(u64 key, u32 token, float x0, float y0, float x1, float y1,
            float z, bool near_is_less) {
  if (!Enabled())
    return;
  rq::Run([=] {
    auto &s = state();
    if (g_pending.size() >= kMaxTests) {
      ++g_stats.dropped;
      return;
    }
    g_pending.push_back({key, token, x0, y0, x1, y1, z, near_is_less,
                         s.render_target, s.depth_stencil, s.viewport});
  });
}

void BeforeTargetChange(const void *new_rt, const void *new_ds) {
  if (g_pending.empty())
    return;
  auto &s = state();
  if (new_rt == s.render_target && new_ds == s.depth_stencil)
    return;
  std::lock_guard lock(s.mutex);
  for (const Pending &p : g_pending)
    Exec(p);
  g_pending.clear();
}

bool Latest(u64 key, Result &out) {
  if (g_failed.load(std::memory_order_relaxed))
    return false;
  std::lock_guard lock(g_resultsMutex);
  const auto it = g_results.find(key);
  if (it == g_results.end())
    return false;
  out = it->second;
  return true;
}

void BeginFrame(u32 slot_index) {
  if (!Enabled() || slot_index >= kNumFrames)
    return;
  auto &s = state();
  Slot &slot = g_slots[slot_index];
  slot.ready = false;
  slot.open = false;
  if (!slot.counters && s.device) {
    // Two counters a report; a test is two reports, the first of a frame three.
    slot.counters = s.device->createQueryPool(2 * (2 * kMaxTests + 2));
    if (!slot.counters) {
      g_failed.store(true, std::memory_order_relaxed);
      BD_INFO("[occlusion] no query pool: bd_occlusion_skip is off");
      return;
    }
  }
  slot.entries.clear();
  slot.reports = 0;
  slot.calibrated = false;
  slot.open = true;
}

void EndFrame(plume::RenderCommandList * /*list*/, u32 slot_index) {
  if (slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  // Tests whose target was never left before the present: not run (the
  // present may have drawn over it).
  g_stats.wrongTarget += g_pending.size();
  g_pending.clear();
  if (!slot.open)
    return;
  slot.open = false;
  slot.ready = true;
}

void Collect(u32 slot_index) {
  if (slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  if (!slot.ready)
    return;
  slot.ready = false;
  ++g_stats.frames;
  if (slot.entries.empty()) {
    LogStats();
    return;
  }
  std::vector<u64> c(2 * size_t(slot.reports), 0);
#if defined(PLUME_DEKO3D)
  if (slot.reports)
    plume::Deko3DQueryCounterValues(slot.counters.get(), 2 * slot.reports,
                                    c.data());
#endif
  // Report r's fragment count is c[2 * r].
  const auto between = [&](u32 a, u32 b) {
    const u64 lo = c[2 * a], hi = c[2 * b];
    return u32(std::min<u64>(hi >= lo ? hi - lo : 0, 0xFFFFFFFFu));
  };
  u32 report = 0;
  bool first_drawn = true;
  std::lock_guard lock(g_resultsMutex);
  for (const Entry &e : slot.entries) {
    u32 samples = 0;
    if (e.drawn) {
      samples = between(report, report + 1);
      report += 2;
      if (first_drawn && slot.calibrated) {
        // The same rectangle with the depth test off: every pixel of it.
        const u32 all = between(report - 1, report);
        ++report;
        if (all == 0 && slot.calibrationArea != 0) {
          g_failed.store(true, std::memory_order_relaxed);
          g_results.clear();
          BD_INFO("[occlusion] the check rectangle ({} pixels, no depth test) "
                  "counted no fragment: the counter does not see the test, "
                  "bd_occlusion_skip is off for this session",
                  slot.calibrationArea);
          return;
        }
      }
      first_drawn = false;
    } else {
      ++g_stats.offTarget;
    }
    ++g_stats.tests;
    g_stats.hidden += samples == 0;
    g_results[e.key] = Result{e.token, samples};
  }
  // Keys nobody asks about any more would stay forever otherwise.
  if (g_results.size() > 8192)
    g_results.clear();
  LogStats();
}

} // namespace bd::gpu::occlusion_proxy
