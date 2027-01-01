/**
 * @file    gpu/pass_timer.cpp
 * @brief   GPU time per render pass from timestamp queries (Switch). See
 *          pass_timer.h.
 */
#include "gpu/pass_timer.h"

#if defined(__SWITCH__)

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <plume_render_interface.h>
#include <rex/cvar.h>
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

#include "core/logging.h"
#include "gpu/device.h"
#include "gpu/output.h"
#include "gpu/resources.h"
#include "platform/switch_tuning.h"
#include "gpu/shaders/shader_cache.h"

namespace bd::gpu::pass_timer {

namespace {

// Timestamps per frame. A frame with more render-target changes keeps the
// first ones and folds the rest into the last pass it timed.
constexpr u32 kMaxStamps = 128;

struct Slot {
  std::unique_ptr<plume::RenderQueryPool> pool;
  u32 used = 0;       // timestamps written this frame
  bool open = false;  // between BeginFrame and EndFrame
  bool ready = false; // EndFrame reached, results pending
  // Label of the segment that starts at timestamp i (i < used - 1).
  std::vector<std::string> labels;
  // deko3d: the primitive counters at the frame's start (reports 0..5) and
  // end (6..11), plume::Deko3DReportPrimitiveCounters.
  std::unique_ptr<plume::RenderQueryPool> prims;
  bool prims_written = false;
};

struct Totals {
  double ns = 0;
  u64 passes = 0;
};

Slot g_slots[kNumFrames];
bool g_failed = false;

// ---- shaders ----

// One frame in this many is timed per shader.
constexpr u32 kShaderFrameEvery = 8;
// Timestamps in such a frame. A frame with more shader changes keeps the
// first ones and folds the rest into the last segment.
constexpr u32 kMaxShaderStamps = 2048;

// What the GPU time after a stamp belongs to.
struct Segment {
  u64 ps = 0; // pixel shader hash, 0 for none
  u64 vs = 0;
  u32 target = 0; // index into g_targetNames
  u32 draws = 0;  // 0: clears, copies and resolves before the target's first draw
  bool present = false;
  u32 vsBool = 0, psBool = 0; // the stages' first bool constant words
};

// Per shader: draws and GPU time per bool word (collected with the timed
// frames' segments, on the thread that collects them).
struct BoolTotals {
  u64 draws = 0;
  std::unordered_map<u32, std::pair<u64, double>> words; // draws, ns
};
std::unordered_map<u64, BoolTotals> g_psBools, g_vsBools;

struct ShaderSlot {
  std::unique_ptr<plume::RenderQueryPool> pool;
  // Beside each stamp: the pixel and vertex shader invocation counters
  // (queries 2i, 2i+1), so a segment's GPU time comes with the pixels and
  // vertices it shaded.
  std::unique_ptr<plume::RenderQueryPool> counters;
  // And the samples that passed the depth, stencil and alpha tests (query i):
  // against the pixel shader runs, the share a pixel shader computes for
  // pixels that end up cut out or hidden (2026-11-17).
  std::unique_ptr<plume::RenderQueryPool> samples;
  u32 used = 0;
  bool open = false;
  bool ready = false;
  std::vector<Segment> segments; // segment i starts at stamp i
};

struct ShaderTotals {
  double ns = 0;
  u64 draws = 0;
  u64 pixels = 0;   // pixel shader invocations
  u64 vertices = 0; // vertex shader invocations
  u64 passed = 0;   // samples that passed the depth, stencil and alpha tests
  std::unordered_map<u64, u64> vsDraws;
  std::unordered_map<u32, double> targetNs;
};

ShaderSlot g_shaderSlots[kNumFrames];
bool g_shaderFailed = false;
u64 g_frameCounter = 0;
u32 g_currentTarget = 0; // of the frame being recorded

std::vector<std::string> g_targetNames;
std::unordered_map<std::string, u32> g_targetIndex;

std::unordered_map<u64, ShaderTotals> g_shaderTotals;
double g_shaderFrameNs = 0;  // all stamped GPU time of the timed frames
double g_betweenNs = 0;      // time not inside draws (clears, resolves)
u64 g_shaderFrames = 0;
u64 g_shaderDraws = 0;
u64 g_shaderOverflow = 0;

u32 TargetIndex(const std::string &name) {
  auto it = g_targetIndex.find(name);
  if (it != g_targetIndex.end())
    return it->second;
  const u32 index = u32(g_targetNames.size());
  g_targetNames.push_back(name);
  g_targetIndex.emplace(name, index);
  return index;
}

u64 ShaderHash(const GuestShader *shader) {
  if (!shader)
    return 0;
  if (shader->shaderCacheEntry)
    return shader->shaderCacheEntry->hash;
  // Not in the cache: by guest address, marked with the top bit.
  return (u64(1) << 63) | shader->selfVa;
}

void ShaderStamp(plume::RenderCommandList *list, ShaderSlot &slot,
                 const Segment &segment) {
  if (slot.used >= kMaxShaderStamps - 1) { // the last index is EndFrame's
    ++g_shaderOverflow;
    if (!slot.segments.empty())
      slot.segments.back().draws += segment.draws;
    return;
  }
  list->writeTimestamp(slot.pool.get(), slot.used);
#if defined(PLUME_DEKO3D)
  if (slot.counters)
    plume::Deko3DReportShaderCounters(list, slot.counters.get(), slot.used);
  if (slot.samples)
    plume::Deko3DReportSamplesPassed(list, slot.samples.get(), slot.used);
#endif
  slot.segments.resize(slot.used + 1);
  slot.segments[slot.used] = segment;
  ++slot.used;
}

// ---- visibility (deko3d) ----
//
// One frame in kVisFrameEvery: the pixel and vertex shader counters before
// every draw, so each draw gets the pixels it shaded. Per pixel shader: how
// many of its draws shaded nothing (hidden behind what was drawn before, or
// off screen) and the vertices those draws cost, the work a visibility test
// could skip with the picture unchanged.
constexpr u32 kVisFrameEvery = 32;
constexpr u32 kVisFramePhase = 4; // not a shader-timed frame
constexpr u32 kMaxVisDraws = 8190;

struct VisSlot {
  std::unique_ptr<plume::RenderQueryPool> counters; // 2 per report
  struct Draw {
    u64 ps, vs;
    u32 state, target;
  };
  std::vector<Draw> draws;
  bool open = false;
  bool ready = false;
};
VisSlot g_visSlots[kNumFrames];
bool g_visFailed = false;

struct VisTotals {
  u64 draws = 0;
  u64 hidden = 0;    // 0 pixels
  u64 tiny = 0;      // 1..16 pixels
  u64 pixels = 0;
  u64 vertices = 0;
  u64 hiddenVertices = 0;
  u64 tinyVertices = 0;
};
std::unordered_map<u64, VisTotals> g_visTotals;
// The same draws by render target, pixel shader and render state
// (2026-11-15): 60-75% of the castle street's draws shade no pixel, and
// whether those are occluded objects or passes that write no color (a depth
// pass shades nothing by design) decides what a visibility test could save.
struct VisKey {
  u64 ps;
  u32 state, target;
  bool operator==(const VisKey &o) const {
    return ps == o.ps && state == o.state && target == o.target;
  }
};
struct VisKeyHash {
  size_t operator()(const VisKey &k) const {
    return size_t(k.ps * 0x9E3779B97F4A7C15ull ^ (u64(k.state) << 32) ^
                  k.target);
  }
};
std::unordered_map<VisKey, VisTotals, VisKeyHash> g_visByState;
u32 g_visFrames = 0;

std::string StateText(u32 state) {
  static const char *const kBlend[] = {
      "?",        "ZERO",       "ONE",       "SRC_COLOR", "INV_SRC_COLOR",
      "SRC_ALPHA", "INV_SRC_ALPHA", "DEST_ALPHA", "INV_DEST_ALPHA",
      "DEST_COLOR", "INV_DEST_COLOR", "SRC_ALPHA_SAT", "FACTOR", "INV_FACTOR"};
  std::string s = (state & kDrawAlphaTest) ? "alpha-tested" : "no alpha test";
  if (state & kDrawBlend) {
    const u32 src = (state >> 8) & 0xFF, dst = (state >> 16) & 0xFF;
    s += std::string(", blend ") + (src < 14 ? kBlend[src] : "?") + "/" +
         (dst < 14 ? kBlend[dst] : "?");
  }
  if (state & kDrawOpaque)
    s += ", OPAQUE";
  if (state & kDrawOpaqueButVertex)
    s += ", OPAQUE if its vertex colours are";
  if (state & kDrawStencil)
    s += ", stencil";
  if (state & kDrawNoColor)
    s += ", no color";
  if (state & kDrawNoDepthTest)
    s += ", no depth test";
  else if (state & kDrawDepthEqual)
    s += ", depth EQUAL";
  if (state & kDrawNoDepthWrite)
    s += ", no depth write";
  return s;
}

void ReportVisibility(double window_s) {
  if (!g_visFrames)
    return;
  std::vector<std::pair<u64, VisTotals *>> rows;
  u64 draws = 0, hidden = 0, vtx = 0, hiddenVtx = 0;
  for (auto &[hash, t] : g_visTotals) {
    rows.emplace_back(hash, &t);
    draws += t.draws;
    hidden += t.hidden;
    vtx += t.vertices;
    hiddenVtx += t.hiddenVertices;
  }
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return a.second->vertices > b.second->vertices;
  });
  const double f = double(g_visFrames);
  BD_INFO("[gpu-hidden] {:.1f} s, {} frames: {:.0f} draws/frame, {:.0f} shaded "
          "no pixel ({:.1f}%), {:.0f} of {:.0f} Kvtx/frame in those",
          window_s, g_visFrames, draws / f, hidden / f,
          draws ? 100.0 * double(hidden) / double(draws) : 0.0,
          hiddenVtx / f / 1e3, vtx / f / 1e3);
  size_t shown = 0;
  for (auto &[hash, t] : rows) {
    if (shown++ == 8)
      break;
    BD_INFO("[gpu-hidden]   ps {:016x}: {:6.1f} draws/frame, hidden {:5.1f}% "
            "(their vertices {:5.1f}%), 1-16 px {:5.1f}% (vertices {:5.1f}%), "
            "{:6.1f} Kvtx {:7.1f} Kpx /frame",
            hash, t->draws / f,
            t->draws ? 100.0 * double(t->hidden) / double(t->draws) : 0.0,
            t->vertices ? 100.0 * double(t->hiddenVertices) / double(t->vertices) : 0.0,
            t->draws ? 100.0 * double(t->tiny) / double(t->draws) : 0.0,
            t->vertices ? 100.0 * double(t->tinyVertices) / double(t->vertices) : 0.0,
            t->vertices / f / 1e3, t->pixels / f / 1e3);
  }
  std::vector<std::pair<VisKey, VisTotals *>> by;
  for (auto &[key, t] : g_visByState)
    by.emplace_back(key, &t);
  std::sort(by.begin(), by.end(), [](const auto &a, const auto &b) {
    return a.second->draws > b.second->draws;
  });
  shown = 0;
  for (auto &[key, t] : by) {
    if (shown++ == 32)
      break;
    BD_INFO("[gpu-hidden-by]   {:6.1f} draws/frame, hidden {:5.1f}% (vertices "
            "{:5.1f}%), 1-16 px {:5.1f}%, {:6.1f} Kvtx {:7.1f} Kpx /frame  ps "
            "{:016x}  {}  in {}",
            t->draws / f,
            t->draws ? 100.0 * double(t->hidden) / double(t->draws) : 0.0,
            t->vertices ? 100.0 * double(t->hiddenVertices) / double(t->vertices) : 0.0,
            t->draws ? 100.0 * double(t->tiny) / double(t->draws) : 0.0,
            t->vertices / f / 1e3, t->pixels / f / 1e3, key.ps,
            StateText(key.state),
            key.target < g_targetNames.size() ? g_targetNames[key.target] : "?");
  }
  g_visTotals.clear();
  g_visByState.clear();
  g_visFrames = 0;
}

void CollectVisibility(u32 slot_index) {
  VisSlot &slot = g_visSlots[slot_index];
  if (!slot.ready)
    return;
  slot.ready = false;
  const u32 n = u32(slot.draws.size());
  if (!n)
    return;
  std::vector<u64> c(2 * (n + 1), 0);
#if defined(PLUME_DEKO3D)
  plume::Deko3DQueryCounterValues(slot.counters.get(), 2 * (n + 1), c.data());
#endif
  for (u32 i = 0; i < n; ++i) {
    const u64 pa = c[2 * i], pb = c[2 * (i + 1)];
    const u64 va = c[2 * i + 1], vb = c[2 * (i + 1) + 1];
    const u64 px = pb >= pa ? pb - pa : 0, vtx = vb >= va ? vb - va : 0;
    const VisSlot::Draw &d = slot.draws[i];
    for (VisTotals *tp :
         {&g_visTotals[d.ps], &g_visByState[VisKey{d.ps, d.state, d.target}]}) {
      VisTotals &t = *tp;
      ++t.draws;
      t.pixels += px;
      t.vertices += vtx;
      if (px == 0) {
        ++t.hidden;
        t.hiddenVertices += vtx;
      } else if (px <= 16) {
        ++t.tiny;
        t.tinyVertices += vtx;
      }
    }
  }
  ++g_visFrames;
}

// ---- bool constant words per shader (the timed frames) ----
//
// The game's big shaders branch on bool constants (BOOL_BIT), and compiled
// for one fixed word they shrink a lot (bd_normal_ps: 65 registers and 1760
// instruction slots as it is, 5 to 25 registers for fixed words). Which words
// each shader runs with decides whether precompiled fixed-word variants pay.

void ReportBoolsOf(const char *stage, std::unordered_map<u64, BoolTotals> &m,
                   double frames) {
  std::vector<std::pair<u64, BoolTotals *>> rows;
  for (auto &[h, t] : m)
    rows.emplace_back(h, &t);
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return a.second->draws > b.second->draws;
  });
  size_t shown = 0;
  for (auto &[h, t] : rows) {
    if (shown++ == 8)
      break;
    std::vector<std::pair<u32, std::pair<u64, double>>> w(t->words.begin(),
                                                          t->words.end());
    std::sort(w.begin(), w.end(), [](const auto &a, const auto &b) {
      return a.second.second > b.second.second;
    });
    std::string list;
    for (size_t i = 0; i < w.size() && i < 8; ++i)
      list += fmt::format(" {:08x} {:.0f}% {:.2f}ms", w[i].first,
                          100.0 * double(w[i].second.first) / double(t->draws),
                          w[i].second.second / frames / 1e6);
    BD_INFO("[gpu-bools]   {} {:016x}: {:6.1f} draws/frame, {} words:{}", stage,
            h, double(t->draws) / frames, w.size(), list);
  }
}

void ReportBools(u64 frames) {
  if (frames)
    BD_INFO("[gpu-bools] {} timed frames, {} pixel shaders, {} vertex shaders "
          "(draws and GPU time per first bool constant word)",
          frames, g_psBools.size(), g_vsBools.size());
  if (frames && !g_psBools.empty()) {
    ReportBoolsOf("ps", g_psBools, double(frames));
    ReportBoolsOf("vs", g_vsBools, double(frames));
  }
  g_psBools.clear();
  g_vsBools.clear();
}

void ReportShaders(double window_s) {
  if (!g_shaderFrames)
    return;
  std::vector<std::pair<u64, ShaderTotals *>> rows;
  rows.reserve(g_shaderTotals.size());
  for (auto &[hash, totals] : g_shaderTotals)
    rows.emplace_back(hash, &totals);
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return a.second->ns > b.second->ns;
  });
  const double frames = double(g_shaderFrames);
  BD_INFO("[gpu-shaders] {:.1f} s, {} frames timed: {:.1f} ms of GPU per frame "
          "in {:.0f} draws, {} pixel shaders; {:.1f} ms outside draws (clears, "
          "copies, resolves){}",
          window_s, g_shaderFrames, g_shaderFrameNs / frames / 1e6,
          double(g_shaderDraws) / frames, rows.size(),
          g_betweenNs / frames / 1e6,
          g_shaderOverflow ? " (frames with more shader changes than timed)"
                           : "");
  const size_t shown = std::min<size_t>(rows.size(), 20);
  for (size_t i = 0; i < shown; ++i) {
    const u64 hash = rows[i].first;
    const ShaderTotals &t = *rows[i].second;
    u64 vs = 0, vsMost = 0;
    for (const auto &[h, n] : t.vsDraws)
      if (n > vsMost) {
        vsMost = n;
        vs = h;
      }
    u32 target = 0;
    double targetMost = -1;
    for (const auto &[index, ns] : t.targetNs)
      if (ns > targetMost) {
        targetMost = ns;
        target = index;
      }
    // Pixels and vertices shaded per frame, and the GPU time per draw and
    // per thousand pixels: pixel-bound shaders cost per pixel, the rest per
    // draw or per vertex.
    BD_INFO("[gpu-shaders]   {:5.2f} ms/frame {:4.1f}%  {:6.1f} draws/frame  "
            "{:7.1f} Kpx {:6.1f} Kvtx /frame  {:5.1f} us/draw {:5.2f} us/Kpx  "
            "{:5.1f}% of the pixels kept  ps {:016x}  vs {:016x}{}  in {}",
            t.ns / frames / 1e6,
            g_shaderFrameNs > 0 ? 100.0 * t.ns / g_shaderFrameNs : 0.0,
            double(t.draws) / frames, double(t.pixels) / frames / 1e3,
            double(t.vertices) / frames / 1e3,
            t.draws ? t.ns / double(t.draws) / 1e3 : 0.0,
            t.pixels ? t.ns / (double(t.pixels) / 1e3) / 1e3 : 0.0,
            t.pixels ? 100.0 * double(t.passed) / double(t.pixels) : 0.0, hash,
            vs,
            t.vsDraws.size() > 1
                ? " (+" + std::to_string(t.vsDraws.size() - 1) + " more)"
                : std::string(),
            target < g_targetNames.size() ? g_targetNames[target] : "?");
  }
  // The same frames by vertex shader (2026-11-14, the castle street's ~1.6
  // million vertices a frame): a row's vertices and GPU time are shared out
  // among its vertex shaders by their draws, so the split is approximate when
  // a pixel shader runs with several.
  struct VsTotals {
    double vertices = 0, ns = 0, draws = 0;
    u32 pixelShaders = 0;
  };
  std::unordered_map<u64, VsTotals> byVs;
  double allVertices = 0;
  for (const auto &[hash, t] : g_shaderTotals) {
    if (!t.draws)
      continue;
    allVertices += double(t.vertices);
    for (const auto &[h, n] : t.vsDraws) {
      const double share = double(n) / double(t.draws);
      VsTotals &v = byVs[h];
      v.vertices += double(t.vertices) * share;
      v.ns += t.ns * share;
      v.draws += double(n);
      ++v.pixelShaders;
    }
  }
  std::vector<std::pair<u64, VsTotals>> vsRows(byVs.begin(), byVs.end());
  std::sort(vsRows.begin(), vsRows.end(), [](const auto &a, const auto &b) {
    return a.second.vertices > b.second.vertices;
  });
  if (!vsRows.empty())
    BD_INFO("[gpu-vs] {} vertex shaders, {:.0f} Kvtx per timed frame (the "
            "[gpu-shaders] rows by vertex shader, most vertices first)",
            vsRows.size(), allVertices / frames / 1e3);
  for (size_t i = 0; i < vsRows.size() && i < 12; ++i) {
    const VsTotals &v = vsRows[i].second;
    BD_INFO("[gpu-vs]   vs {:016x}  {:7.1f} Kvtx/frame {:4.1f}%  {:6.1f} "
            "draws/frame  {:5.2f} ms/frame (with its pixels)  with {} pixel "
            "shader(s)",
            vsRows[i].first, v.vertices / frames / 1e3,
            allVertices > 0 ? 100.0 * v.vertices / allVertices : 0.0,
            v.draws / frames, v.ns / frames / 1e6, v.pixelShaders);
  }
  g_shaderTotals.clear();
  g_shaderFrameNs = 0;
  g_betweenNs = 0;
  g_shaderFrames = 0;
  g_shaderDraws = 0;
  g_shaderOverflow = 0;
}

void CollectShaders(u32 slot_index) {
  ShaderSlot &slot = g_shaderSlots[slot_index];
  if (!slot.ready)
    return;
  slot.ready = false;
  slot.pool->queryResults();
  const u64 *ts = slot.pool->getResults();
  if (!ts || slot.used == 0)
    return;
  const u32 last = slot.used;
  if (ts[last] <= ts[0])
    return;
  std::vector<u64> c(2 * (last + 1), 0);
#if defined(PLUME_DEKO3D)
  if (slot.counters)
    plume::Deko3DQueryCounterValues(slot.counters.get(), 2 * (last + 1), c.data());
#endif
  auto delta = [&](u32 i, u32 k) {
    const u64 a = c[2 * i + k], b = c[2 * (i + 1) + k];
    return b >= a ? b - a : 0;
  };
  std::vector<u64> sp(last + 1, 0);
#if defined(PLUME_DEKO3D)
  if (slot.samples)
    plume::Deko3DQueryCounterValues(slot.samples.get(), last + 1, sp.data());
#endif
  auto passed = [&](u32 i) {
    return sp[i + 1] >= sp[i] ? sp[i + 1] - sp[i] : 0;
  };
  for (u32 i = 0; i < last; ++i) {
    if (ts[i + 1] < ts[i])
      continue;
    const double ns = double(ts[i + 1] - ts[i]);
    const Segment &seg = slot.segments[i];
    if (seg.present || seg.draws == 0) {
      g_betweenNs += ns;
      continue;
    }
    ShaderTotals &t = g_shaderTotals[seg.ps];
    t.ns += ns;
    t.draws += seg.draws;
    t.pixels += delta(i, 0);
    t.vertices += delta(i, 1);
    t.passed += passed(i);
    t.vsDraws[seg.vs] += seg.draws;
    {
      BoolTotals &p = g_psBools[seg.ps];
      p.draws += seg.draws;
      auto &pw = p.words[seg.psBool];
      pw.first += seg.draws;
      pw.second += ns;
      BoolTotals &v = g_vsBools[seg.vs];
      v.draws += seg.draws;
      auto &vw = v.words[seg.vsBool];
      vw.first += seg.draws;
      vw.second += ns;
    }
    t.targetNs[seg.target] += ns;
    g_shaderDraws += seg.draws;
  }
  g_shaderFrameNs += double(ts[last] - ts[0]);
  ++g_shaderFrames;
}

// Accumulated over the report window.
std::unordered_map<std::string, Totals> g_totals;
double g_frame_ns = 0;
double g_worst_frame_ns = 0;
u64 g_frames = 0;
u64 g_overflow = 0;
std::chrono::steady_clock::time_point g_window_start{};
// The primitive counters summed over the window's frames (Slot::prims).
double g_prims[6] = {};
u64 g_prim_frames = 0;

const char *FormatName(plume::RenderFormat f) {
  switch (f) {
  case plume::RenderFormat::R8G8B8A8_UNORM:
    return "RGBA8";
  case plume::RenderFormat::B8G8R8A8_UNORM:
    return "BGRA8";
  case plume::RenderFormat::R16G16B16A16_FLOAT:
    return "RGBA16F";
  case plume::RenderFormat::R32_FLOAT:
    return "R32F";
  case plume::RenderFormat::R16G16_FLOAT:
    return "RG16F";
  case plume::RenderFormat::D32_FLOAT_S8_UINT:
    return "D32S8";
  case plume::RenderFormat::D32_FLOAT:
    return "D32";
  case plume::RenderFormat::D24_UNORM_S8_UINT:
    return "D24S8";
  case plume::RenderFormat::D16_UNORM:
    return "D16";
  default:
    return nullptr;
  }
}

void Describe(std::string &out, const GuestTexture *t) {
  char buf[64];
  const char *name = FormatName(t->format);
  if (name)
    std::snprintf(buf, sizeof(buf), "%ux%u %s", t->width, t->height, name);
  else
    std::snprintf(buf, sizeof(buf), "%ux%u fmt%u", t->width, t->height,
                  static_cast<u32>(t->format));
  out += buf;
  if (t->sampleCount != plume::RenderSampleCount::COUNT_1)
    out += " MSAA";
}

std::string Label(const GuestTexture *rt, const GuestTexture *ds) {
  std::string s;
  if (rt)
    Describe(s, rt);
  else
    s = "depth only";
  if (ds) {
    s += rt ? " + depth " : " ";
    if (!rt)
      Describe(s, ds);
    else {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%ux%u", ds->width, ds->height);
      s += buf;
    }
  }
  return s;
}

void Stamp(plume::RenderCommandList *list, Slot &slot, std::string label) {
  if (slot.used >= kMaxStamps - 1) { // keep the last index for EndFrame
    ++g_overflow;
    return;
  }
  list->writeTimestamp(slot.pool.get(), slot.used);
  slot.labels.resize(slot.used + 1);
  slot.labels[slot.used] = std::move(label);
  ++slot.used;
}

void Report(double window_s) {
  if (!g_frames)
    return;
  std::vector<std::pair<std::string, Totals>> rows(g_totals.begin(),
                                                  g_totals.end());
  std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
    return a.second.ns > b.second.ns;
  });
  const double frames = double(g_frames);
  const double frame_ms = g_frame_ns / frames / 1e6;
  std::string experiment;
#if defined(PLUME_DEKO3D)
  // bd_deko3d_diag: the experiment runs every other window; this line says
  // which state the window just measured had, then the state flips.
  // bd_deko3d_diag_cycle (2026-11-17): one combination after another, each
  // after a window with none: 2 no pixels; 128 no triangles set up (rasterizer
  // discard); 128+64 that and the vertex shaders only read the position;
  // 128+64+16 that and the vertex buffers at stride 0; 8 one triangle a draw.
  auto &o = plume::g_deko3dOptions;
  if (o.diag) {
    experiment = std::string(" | GPU COST EXPERIMENT ") +
                 std::to_string(o.diagNow) +
                 (o.diagNow ? " ON in this window" : " off in this window");
    if (o.diagCycle) {
      static constexpr unsigned kCycle[] = {2, 128, 128 | 64, 128 | 64 | 16, 8};
      static u32 s_step = 0;
      if (o.diagNow) {
        o.diagNow = 0;
      } else {
        o.diagNow = kCycle[s_step % (sizeof(kCycle) / sizeof(kCycle[0]))];
        ++s_step;
      }
    } else {
      o.diagActive = !o.diagActive;
      o.diagNow = o.diagActive ? o.diag : 0;
    }
  }
#endif
  BD_INFO("[gpu-passes] {:.1f} s, {} frames: GPU {:.1f} ms per frame (worst "
          "{:.1f}), {} distinct targets{}{}",
          window_s, g_frames, frame_ms, g_worst_frame_ns / 1e6, rows.size(),
          g_overflow ? " (some frames had more passes than timed)" : "",
          experiment);
  const size_t shown = std::min<size_t>(rows.size(), 14);
  for (size_t i = 0; i < shown; ++i) {
    const auto &[label, t] = rows[i];
    BD_INFO("[gpu-passes]   {:5.1f} ms/frame {:4.1f}%  x{:.1f}/frame  {}",
            t.ns / frames / 1e6, g_frame_ns > 0 ? 100.0 * t.ns / g_frame_ns : 0.0,
            double(t.passes) / frames, label);
  }
  if (g_prim_frames) {
    const double f = double(g_prim_frames);
    const double *p = g_prims;
    BD_INFO("[gpu-prims] per frame: {:.0f} K vertices in, {:.0f} K vertex "
            "shader runs ({:.2f} per vertex in), {:.0f} K triangles in, {:.0f} "
            "K into clipping, {:.0f} K out of clipping ({:.0f}% of the "
            "triangles in), {:.0f} K pixel shader runs ({:.1f} per triangle "
            "out){}",
            p[0] / f / 1e3, p[2] / f / 1e3, p[0] > 0 ? p[2] / p[0] : 0.0,
            p[1] / f / 1e3, p[3] / f / 1e3, p[4] / f / 1e3,
            p[1] > 0 ? 100.0 * p[4] / p[1] : 0.0, p[5] / f / 1e3,
            p[4] > 0 ? p[5] / p[4] : 0.0, experiment);
  }
  for (double &v : g_prims)
    v = 0;
  g_prim_frames = 0;
  g_totals.clear();
  g_frame_ns = 0;
  g_worst_frame_ns = 0;
  g_frames = 0;
  g_overflow = 0;
}

} // namespace

REXCVAR_DEFINE_INT32(bd_gpu_profile, 1, "Switch",
                     "GPU timing in the log: 0 off, 1 render passes ([gpu-passes], "
                     "about 10 timestamps a frame), 2 also per shader, bool words and "
                     "hidden draws ([gpu-shaders], [gpu-bools], [gpu-hidden]: one frame "
                     "in 8 and one in 32 are timed draw by draw, which costs GPU time). "
                     "Read at start.");

bool CountsHiddenDraws() {
  static const bool on = REXCVAR_GET(bd_gpu_profile) >= 2;
  return on;
}

void BeginFrame(plume::RenderDevice *device, plume::RenderCommandList *list,
                u32 slot_index) {
  static const int level = REXCVAR_GET(bd_gpu_profile);
  if (level <= 0 || g_failed || !device || !list || slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  if (!slot.pool) {
    slot.pool = device->createQueryPool(kMaxStamps);
    if (!slot.pool) {
      g_failed = true;
      return;
    }
  }
  // Reopened before its results were read (an abandoned frame): drop them.
  slot.ready = false;
  slot.used = 0;
  slot.open = true;
  list->resetQueryPool(slot.pool.get(), 0, kMaxStamps);
  Stamp(list, slot, "start of frame (before the first target)");
#if defined(PLUME_DEKO3D)
  slot.prims_written = false;
  if (UsingDeko3D()) {
    if (!slot.prims)
      slot.prims =
          device->createQueryPool(2 * plume::Deko3DPrimitiveCounterCount);
    if (slot.prims)
      plume::Deko3DReportPrimitiveCounters(list, slot.prims.get(), 0);
  }
#endif

  VisSlot &vis = g_visSlots[slot_index];
  vis.ready = false;
  vis.open = false;
#if defined(PLUME_DEKO3D)
  if (level >= 2 && !g_visFailed && UsingDeko3D() &&
      g_frameCounter % kVisFrameEvery == kVisFramePhase) {
    if (!vis.counters) {
      vis.counters = device->createQueryPool(2 * (kMaxVisDraws + 1));
      g_visFailed = !vis.counters;
    }
    if (vis.counters) {
      vis.draws.clear();
      vis.open = true;
    }
  }
#endif

  // One frame in kShaderFrameEvery: per-shader timestamps too.
  ShaderSlot &shaders = g_shaderSlots[slot_index];
  shaders.ready = false;
  shaders.open = false;
  if (level < 2 || g_shaderFailed ||
      (g_frameCounter++ % kShaderFrameEvery) != 0)
    return;
  if (!shaders.pool) {
    shaders.pool = device->createQueryPool(kMaxShaderStamps);
    if (!shaders.pool) {
      g_shaderFailed = true;
      return;
    }
#if defined(PLUME_DEKO3D)
    if (UsingDeko3D()) // counters only on deko3d
    {
      shaders.counters = device->createQueryPool(2 * kMaxShaderStamps);
      shaders.samples = device->createQueryPool(kMaxShaderStamps);
    }
#endif
  }
  shaders.used = 0;
  shaders.segments.clear();
  shaders.open = true;
  g_currentTarget = TargetIndex("start of frame");
  list->resetQueryPool(shaders.pool.get(), 0, kMaxShaderStamps);
  Segment start;
  start.target = g_currentTarget;
  ShaderStamp(list, shaders, start);
}

void MarkTargets(plume::RenderCommandList *list, u32 slot_index,
                 const GuestTexture *rt, const GuestTexture *ds) {
  if (slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  if (!slot.open)
    return;
  std::string label = Label(rt, ds);
  ShaderSlot &shaders = g_shaderSlots[slot_index];
#if defined(PLUME_DEKO3D)
  if (g_visSlots[slot_index].open)
    g_currentTarget = TargetIndex(label);
#endif
  if (shaders.open) {
    g_currentTarget = TargetIndex(label);
    Segment seg;
    seg.target = g_currentTarget;
    ShaderStamp(list, shaders, seg);
  }
  Stamp(list, slot, std::move(label));
}

void MarkDraw(plume::RenderCommandList *list, u32 slot_index,
              const GuestShader *vs, const GuestShader *ps, u32 vs_bool,
              u32 ps_bool, u32 state) {
  if (slot_index >= kNumFrames)
    return;
#if defined(PLUME_DEKO3D)
  VisSlot &vis = g_visSlots[slot_index];
  if (vis.open && list && vis.draws.size() < kMaxVisDraws) {
    plume::Deko3DReportShaderCounters(list, vis.counters.get(),
                                      u32(vis.draws.size()));
    vis.draws.push_back({ShaderHash(ps), ShaderHash(vs), state, g_currentTarget});
  }
#endif
  ShaderSlot &slot = g_shaderSlots[slot_index];
  if (!slot.open || !list)
    return;
  const u64 psHash = ShaderHash(ps);
  const u64 vsHash = ShaderHash(vs);
  if (!slot.segments.empty()) {
    Segment &cur = slot.segments.back();
    if (cur.draws > 0 && !cur.present && cur.ps == psHash && cur.vs == vsHash &&
        cur.target == g_currentTarget && cur.psBool == ps_bool &&
        cur.vsBool == vs_bool) {
      ++cur.draws;
      return;
    }
  }
  Segment seg;
  seg.ps = psHash;
  seg.vs = vsHash;
  seg.target = g_currentTarget;
  seg.draws = 1;
  seg.vsBool = vs_bool;
  seg.psBool = ps_bool;
  ShaderStamp(list, slot, seg);
}

void MarkPresent(plume::RenderCommandList *list, u32 slot_index) {
  if (slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  if (!slot.open)
    return;
  ShaderSlot &shaders = g_shaderSlots[slot_index];
  if (shaders.open) {
    Segment seg;
    seg.present = true;
    ShaderStamp(list, shaders, seg);
  }
  Stamp(list, slot, "present (scale to the swapchain)");
}

void EndFrame(plume::RenderCommandList *list, u32 slot_index) {
  if (slot_index >= kNumFrames)
    return;
  Slot &slot = g_slots[slot_index];
  if (!slot.open)
    return;
  // Every query of the pool must be written for the results to be available,
  // so the unused ones repeat the last timestamp.
  for (u32 i = slot.used; i < kMaxStamps; ++i)
    list->writeTimestamp(slot.pool.get(), i);
  slot.open = false;
  slot.ready = true;
#if defined(PLUME_DEKO3D)
  if (slot.prims) {
    plume::Deko3DReportPrimitiveCounters(list, slot.prims.get(),
                                         plume::Deko3DPrimitiveCounterCount);
    slot.prims_written = true;
  }
#endif

#if defined(PLUME_DEKO3D)
  VisSlot &vis = g_visSlots[slot_index];
  if (vis.open) {
    plume::Deko3DReportShaderCounters(list, vis.counters.get(),
                                      u32(vis.draws.size()));
    vis.open = false;
    vis.ready = true;
  }
#endif

  ShaderSlot &shaders = g_shaderSlots[slot_index];
  if (shaders.open) {
    for (u32 i = shaders.used; i < kMaxShaderStamps; ++i)
      list->writeTimestamp(shaders.pool.get(), i);
#if defined(PLUME_DEKO3D)
    if (shaders.counters)
      plume::Deko3DReportShaderCounters(list, shaders.counters.get(),
                                        shaders.used);
    if (shaders.samples)
      plume::Deko3DReportSamplesPassed(list, shaders.samples.get(),
                                       shaders.used);
#endif
    shaders.open = false;
    shaders.ready = true;
  }
}

void Collect(u32 slot_index) {
  if (slot_index >= kNumFrames)
    return;
  CollectShaders(slot_index);
  CollectVisibility(slot_index);
  Slot &slot = g_slots[slot_index];
  if (!slot.ready)
    return;
  slot.ready = false;
  slot.pool->queryResults();
  const u64 *ts = slot.pool->getResults();
  if (!ts || slot.used == 0)
    return;
  // Index `used` holds the first of the end-of-frame stamps.
  const u32 last = slot.used;
  const u64 start = ts[0];
  const u64 end = ts[last];
  if (end <= start)
    return;
  for (u32 i = 0; i < last; ++i) {
    const u64 a = ts[i];
    const u64 b = ts[i + 1];
    if (b < a)
      continue;
    Totals &t = g_totals[slot.labels[i]];
    t.ns += double(b - a);
    ++t.passes;
  }
  const double frame_ns = double(end - start);
#if defined(PLUME_DEKO3D)
  if (slot.prims && slot.prims_written) {
    constexpr u32 n = plume::Deko3DPrimitiveCounterCount;
    u64 c[2 * n] = {};
    plume::Deko3DQueryCounterValues(slot.prims.get(), 2 * n, c);
    bool sane = true;
    for (u32 i = 0; i < n; ++i)
      sane = sane && c[n + i] >= c[i];
    if (sane) {
      for (u32 i = 0; i < n; ++i)
        g_prims[i] += double(c[n + i] - c[i]);
      ++g_prim_frames;
    }
    slot.prims_written = false;
  }
#endif
  // Dynamic resolution (bd_switch_dynamic_resolution): the frame's GPU time;
  // a new handheld height is applied where the game rebuilds its render
  // targets (applying it here let the game draw a frame at the new size into
  // the old targets: the picture shrunk into the top-left corner).
  if (bd::platform::SwitchDynamicResolutionFrame(frame_ns / 1e6))
    Output::RequestRecompute();
  g_frame_ns += frame_ns;
  g_worst_frame_ns = std::max(g_worst_frame_ns, frame_ns);
  ++g_frames;

  const auto now = std::chrono::steady_clock::now();
  if (g_window_start.time_since_epoch().count() == 0)
    g_window_start = now;
  const double window_s =
      std::chrono::duration<double>(now - g_window_start).count();
  if (window_s >= 10.0) {
    Report(window_s);
    ReportBools(g_shaderFrames);
    ReportShaders(window_s);
    ReportVisibility(window_s);
    g_window_start = now;
  }
}

} // namespace bd::gpu::pass_timer

#endif // __SWITCH__
