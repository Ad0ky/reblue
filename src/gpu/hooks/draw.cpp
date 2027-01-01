/**
 * @file    gpu/hooks/draw.cpp
 * @brief   Guest draw calls, and the EDRAM resolve / tiling calls that bracket
 *          them.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/xenos.h>
#include <rex/hook.h>
#include <rex/runtime.h>
#include <rex/types.h>

#include <plume_render_interface.h>

#include "core/logging.h"
#include "core/memory_helpers.h"
#include "core/profiling.h"
#include "gpu/constant_buffers.h"
#include "gpu/d3d.h"
#include "gpu/depth_first.h"
#include "gpu/hidden_draws.h"
#include "gpu/device.h"
#include "gpu/format.h"
#include "gpu/skin_census.h"
#include "gpu/host_resource_heap.h"
#include "gpu/output.h"
#include "gpu/frame.h"
#include "gpu/quad_cover.h"
#include "gpu/shaders/shader_constants.h"
#include "gpu/render_queue.h"
#include "gpu/shaders/shader_cache.h"

namespace {

namespace xe = rex::graphics::xenos;

REXCVAR_DEFINE_INT32(bd_debug_draw_cap, 0, "Switch",
                     "Measurement, breaks the picture: each game draw draws "
                     "at most this many vertices (3: one triangle), keeping "
                     "all its state; the GPU time left is the per-draw cost");

struct DrawArgs {
  bool indexed = false;
  bool is_up = false;
  u32 vertexOrIndexCount = 0;
  i32 baseVertexIndex = 0;
  u32 startIndex = 0;
  u32 startVertex = 0;
  // The draw's own vertices as the GPU gets them, when it brought them.
  const u8 *upVertices = nullptr;
  u32 upStride = 0;
};

plume::RenderPrimitiveTopology MapPrimitiveType(u32 prim) {
  switch (static_cast<xe::PrimitiveType>(prim)) {
  case xe::PrimitiveType::kPointList:
    return plume::RenderPrimitiveTopology::POINT_LIST;
  case xe::PrimitiveType::kLineList:
    return plume::RenderPrimitiveTopology::LINE_LIST;
  case xe::PrimitiveType::kLineStrip:
    return plume::RenderPrimitiveTopology::LINE_STRIP;
  case xe::PrimitiveType::kTriangleList:
    return plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  case xe::PrimitiveType::kTriangleFan:
    return plume::RenderPrimitiveTopology::TRIANGLE_FAN;
  case xe::PrimitiveType::kTriangleStrip:
    return plume::RenderPrimitiveTopology::TRIANGLE_STRIP;
  case xe::PrimitiveType::kQuadList:
    return plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  default: {
    // Unmapped X360 primitive type (e.g. kRectangleList). Drawing as a
    // triangle list is almost certainly wrong, so warn rather than fail
    // silently.
    static std::atomic<u32> s_warn{0};
    if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
      BD_WARN("MapPrimitiveType: unmapped X360 primitive type {} drawn as "
              "TRIANGLE_LIST - rect/unknown topology not implemented",
              prim);
    }
    return plume::RenderPrimitiveTopology::TRIANGLE_LIST;
  }
  }
}

// What a queued draw carries of the guest's state (render thread plan,
// stage 2): read on the thread that issued it.
struct DrawCapture {
  bd::gpu::GuestDrawState guest;
#if REBLUE_UBO_CONSTANTS
  bd::gpu::DeltaCaptureView vs, ps;
#endif
};

// The post effects' vertex shader (bd_pe_vs): position = (x, y, 0, 1) as given.
constexpr u64 kPostVertexShader = 0xC1FCC6E345983D09ull;

// Their pixel shaders (bd_pe_ps_*): all write the colour of every pixel; the
// only thing that drops one is the alpha test.
bool IsPostPixelShader(u64 hash) {
  switch (hash) {
  case 0xFFDBD782126EB6E8ull: // brightpass
  case 0xD8F0F8BA9A0F14A6ull: // colcoord
  case 0xF9ADCBCF92CA2258ull: // discolor
  case 0xF6FF1BED057E0FC4ull: // dof
  case 0x66FC81994AC2E6F0ull: // dof_glare
  case 0x51DE4E8BB53154BEull: // dof_quoter
  case 0x500521BAC3F60D5Full: // fisheye
  case 0xE91190BD6F0C677Dull: // heatshimmer
  case 0x540B8B07B2908FABull: // lenzflare
  case 0x57119886DF6D73C0ull: // ms_ave
  case 0xD386EA2FABF16CE9ull: // ms_bright
  case 0x620B403BCBBF1B98ull: // ms_tex
  case 0x1E2676BD7DBBE4F7ull: // ms_weight
  case 0xA78FF7850A4C372Eull: // noise
  case 0x5B476664F31C6F18ull: // ntsc
  case 0x5C45045200D30CF0ull: // packed
  case 0x77344D98A7F5B956ull: // quoter
  case 0x92B9BD677B2A3B82ull: // reverse
    return true;
  default:
    return false;
  }
}

// Whether the draw about to be recorded writes every pixel of its colour
// target whatever was there: then the target needs no picture to start from.
// Only asked for a target that would get one.
bool OverwritesTarget(bd::gpu::VideoState &s, const bd::gpu::GuestDrawState &g,
                      u32 primitive_type, const DrawArgs &args) {
  using bd::gpu::SeedReason;
  bd::gpu::g_seed_reason = SeedReason::kOther;
  if (!bd::gpu::SkipTargetCopies())
    return false;
  bd::gpu::GuestTexture *rt = nullptr, *ds = nullptr;
  bd::gpu::ResolveEffectiveTargets(s, rt, ds);
  if (!rt || (rt->layout != plume::RenderTextureLayout::UNKNOWN &&
              rt->destinationTextures.empty() &&
              (!rt->sourceSurface || rt->sourceSurface == rt)))
    return false;

  const auto hash = [](const bd::gpu::GuestShader *shader) {
    return shader && shader->shaderCacheEntry ? shader->shaderCacheEntry->hash
                                              : 0;
  };
  bd::gpu::g_seed_draw = {hash(s.vertex_shader),
                          hash(s.pixel_shader),
                          primitive_type,
                          args.vertexOrIndexCount,
                          u32(g.colorControl),
                          u32(g.blendControl),
                          args.upVertices != nullptr,
                          ds != nullptr};
  bd::gpu::g_seed_reason = SeedReason::kNotQuad;
  if (args.indexed || args.startVertex != 0)
    return false;
  // The vertices: the draw's own, or those of the buffer the post effects keep
  // their one quad in (written once, when it is made).
  const u8 *vertices = args.upVertices;
  u32 stride = args.upStride;
  if (!vertices) {
    const auto &view = s.vertex_views[0];
    stride = s.input_slots[0].stride;
    if (static_cast<xe::PrimitiveType>(primitive_type) !=
            xe::PrimitiveType::kQuadList ||
        args.vertexOrIndexCount != 4 || !view.buffer.ref || stride < 8 ||
        view.size < u64(stride) * 4 ||
        hash(s.vertex_shader) != kPostVertexShader)
      return false;
    const auto *mapped = static_cast<const u8 *>(
        const_cast<plume::RenderBuffer *>(view.buffer.ref)->map());
    if (!mapped)
      return false;
    vertices = mapped + view.buffer.offset;
  }
  bd::gpu::CoverPrimitive primitive;
  switch (static_cast<xe::PrimitiveType>(primitive_type)) {
  case xe::PrimitiveType::kTriangleFan:
    primitive = bd::gpu::CoverPrimitive::kFan;
    break;
  case xe::PrimitiveType::kTriangleStrip:
    primitive = bd::gpu::CoverPrimitive::kStrip;
    break;
  case xe::PrimitiveType::kQuadList:
    primitive = bd::gpu::CoverPrimitive::kQuad;
    break;
  default:
    return false;
  }

  bd::gpu::g_seed_reason = SeedReason::kShader;
  if (hash(s.vertex_shader) != kPostVertexShader ||
      !IsPostPixelShader(hash(s.pixel_shader)) || s.occlusion_counting)
    return false;
  // Positions: two floats at the start of each vertex.
  const auto *decl = s.vertex_declaration;
  bool plain = false;
  if (decl && decl->swappedPositions == 0)
    for (u32 i = 0; i < decl->vertexElementCount; ++i) {
      const auto &e = decl->vertexElements[i];
      if (u32(e.type) == u32(bd::gpu::D3DDeclType::kUnused))
        break; // the end marker, whose usage reads as a position
      if (e.usage == u8(bd::gpu::D3DDeclUsage::kPosition) && e.usageIndex == 0)
        plain = u32(e.stream) == 0 && u32(e.offset) == 0 &&
                u32(e.type) == u32(bd::gpu::D3DDeclType::kFloat2);
    }
  if (!plain)
    return false;

  bd::gpu::g_seed_reason = SeedReason::kState;
  // Blending off, or ONE and ZERO added, for colour and alpha.
  const bool replaces = (g.colorControl & 0x80000000u) == 0 ||
                        (g.blendControl & 0x1FFF1FFFu) == 0x00010001u;
  const bool depth_passes =
      !ds || g.zEnable == 0u ||
      bd::gpu::ConvertCompareFunc(g.zFunc) ==
          plume::RenderComparisonFunction::ALWAYS;
  if (!g.device || !g.cache || !replaces || !depth_passes ||
      (g.colorWriteEnable & 0xFu) != 0xFu || (ds && g.stencilEnable != 0u) ||
      (s.pipelineState.specConstants & bd::gpu::kSpecConstantAlphaTest) != 0 ||
      bd::gpu::ConvertFillMode(g.fillMode) != plume::RenderFillMode::SOLID)
    return false;
  int facing = 0;
  switch (bd::gpu::ConvertCullMode(g.cullMode)) {
  case plume::RenderCullMode::NONE:
    break;
  case plume::RenderCullMode::BACK: // clockwise is the front
    facing = 1;
    break;
  default:
    facing = -1;
    break;
  }

  bd::gpu::g_seed_reason = SeedReason::kGeometry;
  return bd::gpu::CoversTarget(
      primitive, vertices, args.vertexOrIndexCount, stride, facing,
      {s.viewport.x, s.viewport.y, s.viewport.width, s.viewport.height},
      rt->width, rt->height);
}

void DispatchDraw(u32 device_guest, u32 primitive_type, const char *name,
                  const DrawArgs &game_args = {},
                  const DrawCapture *pre = nullptr) {
  DrawArgs args = game_args;
#if defined(REXGLUE_ENABLE_PROFILING)
  // Per-draw pass/shader attribution, only formatted while a profiler is
  // connected (TRACY_ON_DEMAND).
  char zone_name[64] = "Draw";
  if (BD_PROFILER_CONNECTED()) {
    const auto *ps = bd::gpu::state().pixel_shader;
    const u64 ps_hash =
        (ps && ps->shaderCacheEntry) ? ps->shaderCacheEntry->hash : 0;
    std::snprintf(zone_name, sizeof(zone_name), "Draw pass=%u ps=%016llX",
                  bd::gpu::CurrentRenderPassId(),
                  static_cast<unsigned long long>(ps_hash));
  }
  // CPU zone only: per-draw GPU timestamps serialize the GPU and poison every
  // GPU number in the capture. Coarse GPU cost comes from the per-frame zones.
  BD_CPU_ZONE_DYN(zone_name);
#endif
  // One lock across the whole recording sequence: loader threads record texture
  // uploads and Present records under the same mutex, and the per-frame command
  // list they all write is single-producer.
  // The guest render state is read before taking the renderer lock (render
  // thread plan, stage 1): the recording below reads only this copy.
  bd::gpu::GuestDrawState guest_state;
  if (!pre)
    bd::gpu::CaptureGuestDrawState(device_guest, guest_state);
  auto &s = bd::gpu::state();
  bd::gpu::BatchLock lock(s.mutex);
  bd::gpu::Video::OpenCommandListLocked();

  // PSO key includes topology, so set it before any flush.
  bd::gpu::Video::SetDirtyValue<plume::RenderPrimitiveTopology>(
      s.dirtyStates.pipelineState, s.pipelineState.primitiveTopology,
      MapPrimitiveType(primitive_type));

  const bool overwrites = OverwritesTarget(
      s, pre ? pre->guest : guest_state, primitive_type, args);
  if (!bd::gpu::Video::BindDrawFramebufferLocked(false, overwrites)) {
    return;
  }
#if REBLUE_UBO_CONSTANTS
  const bool flushed =
      pre ? bd::gpu::Video::FlushRenderStateLocked(device_guest, &pre->guest,
                                                   &pre->vs, &pre->ps)
          : bd::gpu::Video::FlushRenderStateLocked(device_guest, &guest_state);
#else
  const bool flushed = bd::gpu::Video::FlushRenderStateLocked(
      device_guest, pre ? &pre->guest : &guest_state);
#endif
  if (!flushed) {
    // The target was promised a whole picture: not what was in its memory.
    if (overwrites && s.command_list && s.draw_framebuffer_bound)
      s.command_list->clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
    return; // FlushRenderState logs its own reason
  }

  auto *cmd_list = s.command_list;
  if (!cmd_list)
    return;

  // bd_debug_draw_cap (measurement, breaks the picture): every draw keeps its
  // state, constants and binds but draws at most this many vertices, so the
  // GPU time left is the per-draw cost without the vertex and pixel work.
  static const u32 s_draw_cap = static_cast<u32>(
      std::max(0, REXCVAR_GET(bd_debug_draw_cap)));
  if (s_draw_cap && primitive_type != 13 &&
      args.vertexOrIndexCount > s_draw_cap)
    args.vertexOrIndexCount = s_draw_cap;

  if (s.occlusion_counting)
    bd::gpu::depth_first::End(s); // the sun test counts the pixels it keeps
  if (primitive_type == 13) {
    u32 quads = args.vertexOrIndexCount / 4;
    const u32 max_quads = bd::gpu::Video::QuadlistMaxQuads();
    if (quads > max_quads)
      quads = max_quads;
    const auto *ib = bd::gpu::Video::QuadlistExpansionIBView();
    if (quads && ib) {
      const i32 base = args.indexed ? args.baseVertexIndex
                                    : static_cast<i32>(args.startVertex);
      cmd_list->setIndexBuffer(ib);
      cmd_list->drawIndexedInstanced(quads * 6, 1, 0, base, 0);
      // The expansion IB replaced the tracked guest IB on the command list, and
      // without re-dirtying the next indexed draw reads quad pattern indices.
      s.dirtyStates.indices = true;
    }
  } else if (args.indexed) {
    // No IB bound on an indexed draw: FlushRenderState skipped setIndexBuffer
    // and D3D12 fires EXECUTION WARNING #211, every index reads as 0,
    // geometry collapses, scene goes black.
    if (s.index_view.buffer.ref == nullptr) {
      static std::atomic<u32> s_no_ib{0};
      const u32 k = s_no_ib.fetch_add(1, std::memory_order_relaxed);
      if (k < 16) {
        BD_WARN("[draw] indexed draw with no IB bound: #{} {} count={} "
                "startI={} baseV={}",
                k, name, args.vertexOrIndexCount, args.startIndex,
                args.baseVertexIndex);
      }
    }
    bd::gpu::depth_first::BeforeIndexedDraw(
        s, pre ? pre->guest : guest_state, args.vertexOrIndexCount,
        args.startIndex, args.baseVertexIndex);
    bd::gpu::hidden_draws::BeforeIndexedDraw(
        s, args.vertexOrIndexCount, args.startIndex, args.baseVertexIndex);
    cmd_list->drawIndexedInstanced(args.vertexOrIndexCount, 1, args.startIndex,
                                   args.baseVertexIndex, 0);
  } else {
    cmd_list->drawInstanced(args.vertexOrIndexCount, 1, args.startVertex, 0);
  }
}

// bdBuildQuadVertices assembles every glyph into this one buffer, and unlike
// bdPrim it divides each position by the 2D basis on the way in, so text
// arrives in the unit square while sprites arrive in canvas pixels.
constexpr u32 kTextQuadBatchEA = 0x82DBECF0;

// Which edges of a quad's UV rect the inset is allowed to move.
enum class UVEdges {
  All,      // every edge, for a batch whose cells are known to abut
  CellSeam, // only edges sitting on an interior texel boundary
};

void FitDesignCanvasVertices(u8 *verts, u32 primitiveType, u32 vertexCount,
                             u32 vertexStride, bool normalized);
void InsetQuadUVs(u8 *verts, u32 vertexCount, u32 vertexStride, UVEdges edges);
bool IsScreenSpriteQuad(u32 primitiveType, u32 vertexCount, u32 vertexStride);

// The uploaded, byte-swapped copy of a draw's UP vertices fitted to the
// design canvas and bound to stream 0.
bool BindUpVertices(const bd::gpu::ConstantAllocation &alloc, u32 primitiveType,
                    u32 pVertexData, u32 vertexCount, u32 vertexStride) {
  if (!alloc.memory)
    return false;
  const bool text_batch = pVertexData == kTextQuadBatchEA;
  FitDesignCanvasVertices(alloc.memory, primitiveType, vertexCount,
                          vertexStride, text_batch);
  if (text_batch)
    InsetQuadUVs(alloc.memory, vertexCount, vertexStride, UVEdges::All);
  else if (IsScreenSpriteQuad(primitiveType, vertexCount, vertexStride))
    InsetQuadUVs(alloc.memory, vertexCount, vertexStride, UVEdges::CellSeam);
  bd::gpu::Video::SetVertexStream(0, alloc.ref, alloc.size, vertexStride);
  return true;
}

bool UploadAndBindUpVertices(u32 primitiveType, u32 pVertexData,
                             u32 vertexCount, u32 vertexStride) {
  if (!pVertexData || !vertexCount || !vertexStride)
    return false;
  const u32 totalSize = vertexCount * vertexStride;
  auto alloc = bd::gpu::UploadGuestBytesByteSwap32(pVertexData, totalSize,
                                                   /*alignment=*/4);
  return BindUpVertices(alloc, primitiveType, pVertexData, vertexCount,
                        vertexStride);
}

// A draw's UP vertices: where the guest has them.
struct UpVertices {
  u32 va = 0;
  u32 count = 0;
  u32 stride = 0;
};

#if REBLUE_UBO_CONSTANTS
// The record a queued draw is carried in: this header, then the captured
// vertex and pixel constants (registers, then values), then the UP vertices
// as the guest has them.
struct QueuedDraw {
  u32 device_guest;
  u32 primitive_type;
  const char *name;
  DrawArgs args;
  bd::gpu::GuestDrawState guest;
  u16 vsRegs, vsCount, psRegs, psCount;
  UpVertices up;
  u32 upBytes;
};

inline u32 Align16(u32 v) { return (v + 15u) & ~15u; }
#endif

// A draw from the game (render thread plan, stage 2). Inline it is recorded
// now, as before the queue. Threaded, what it reads of the guest (render
// state, float constants, UP vertices) is captured here and the recording is
// queued for the render thread.
void IssueDraw(u32 device_guest, u32 primitive_type, const char *name,
               DrawArgs args, const UpVertices *up = nullptr) {
  if (bd::gpu::skin_census::Enabled())
    bd::gpu::skin_census::NoteDraw(
        device_guest, bd::gpu::Front().vs, args.vertexOrIndexCount,
        args.baseVertexIndex, args.startIndex, args.startVertex, args.indexed);
  if (!bd::gpu::rq::Threaded()) {
    if (up) {
      args.is_up = UploadAndBindUpVertices(primitive_type, up->va, up->count,
                                           up->stride);
    }
    DispatchDraw(device_guest, primitive_type, name, args);
    return;
  }

#if REBLUE_UBO_CONSTANTS
  const auto &front = bd::gpu::Front();
  static thread_local bd::gpu::DeltaCapture vs_cap, ps_cap;
  bd::gpu::CaptureDeltaConstants(bd::gpu::kVertexBank, device_guest,
                                 bd::gpu::FloatConstantBytes(front.vs),
                                 front.vs, vs_cap);
  bd::gpu::CaptureDeltaConstants(bd::gpu::kPixelBank, device_guest,
                                 bd::gpu::FloatConstantBytes(front.ps),
                                 front.ps, ps_cap);
  const u32 vs_count = vs_cap.count, ps_count = ps_cap.count;
  const u8 *up_src = nullptr;
  u32 up_bytes = 0;
  if (up && up->va && up->count && up->stride) {
    up_src = bd::mem::at<const u8>(up->va);
    if (up_src)
      up_bytes = up->count * up->stride;
  }

  const u32 head = Align16(u32(sizeof(QueuedDraw)));
  const u32 vs_regs_bytes = Align16(vs_count * 2u);
  const u32 ps_regs_bytes = Align16(ps_count * 2u);
  const u32 size = head + vs_regs_bytes + vs_count * 16u + ps_regs_bytes +
                   ps_count * 16u + Align16(up_bytes);
  // The record is made where it is sent from: nothing of it is copied twice,
  // and what CaptureGuestDrawState fills is not cleared first.
  static_assert(std::is_trivially_copyable_v<QueuedDraw> &&
                alignof(QueuedDraw) <= 16);
  auto write = [&](u8 *p) {
    auto &q = *reinterpret_cast<QueuedDraw *>(p);
    q.device_guest = device_guest;
    q.primitive_type = primitive_type;
    q.name = name;
    q.args = args;
    bd::gpu::CaptureGuestDrawState(device_guest, q.guest);
    q.vsRegs = vs_cap.regs;
    q.vsCount = u16(vs_count);
    q.psRegs = ps_cap.regs;
    q.psCount = u16(ps_count);
    q.up = up_bytes ? *up : UpVertices{};
    q.upBytes = up_bytes;
    u8 *at = p + head;
    std::memcpy(at, vs_cap.reg, vs_count * 2u);
    at += vs_regs_bytes;
    std::memcpy(at, vs_cap.values, vs_count * 16u);
    at += vs_count * 16u;
    std::memcpy(at, ps_cap.reg, ps_count * 2u);
    at += ps_regs_bytes;
    std::memcpy(at, ps_cap.values, ps_count * 16u);
    at += ps_count * 16u;
    if (up_bytes)
      std::memcpy(at, up_src, up_bytes);
  };

  bd::gpu::rq::RunDraw(size, write, [](const u8 *data, u32 /*size*/) {
    QueuedDraw q;
    std::memcpy(&q, data, sizeof(q));
    const u32 head = Align16(u32(sizeof(QueuedDraw)));
    const u8 *at = data + head;
    DrawCapture pre;
    pre.guest = q.guest;
    pre.vs = {q.vsRegs, q.vsCount, reinterpret_cast<const u16 *>(at),
              at + Align16(q.vsCount * 2u)};
    at += Align16(q.vsCount * 2u) + q.vsCount * 16u;
    pre.ps = {q.psRegs, q.psCount, reinterpret_cast<const u16 *>(at),
              at + Align16(q.psCount * 2u)};
    at += Align16(q.psCount * 2u) + q.psCount * 16u;
    // Taken in before anything can drop the draw: the capture has moved the
    // guest's registers past these values already.
    bd::gpu::AbsorbDeltaConstants(bd::gpu::kVertexBank, pre.vs);
    bd::gpu::AbsorbDeltaConstants(bd::gpu::kPixelBank, pre.ps);
    pre.vs.count = 0;
    pre.ps.count = 0;
    if (q.upBytes) {
      auto alloc = bd::gpu::UploadBytesByteSwap32(at, q.upBytes, 4);
      q.args.is_up = BindUpVertices(alloc, q.primitive_type, q.up.va,
                                    q.up.count, q.up.stride);
      if (q.args.is_up && q.up.count == q.args.vertexOrIndexCount) {
        q.args.upVertices = alloc.memory;
        q.args.upStride = q.up.stride;
      }
    }
    DispatchDraw(q.device_guest, q.primitive_type, q.name, q.args, &pre);
  });
#endif
}

// Zooming an event sprite about an off-canvas pivot retreats the authored art
// inside the frame and lets the power-of-two padding take the edge, which X360
// TV overscan hid. Pull the sampled UV back until the art edge meets the
// frame edge. Sibling of bdMotionBlurQuadInsetHook in gpu/hooks/tweaks.cpp.
constexpr u32 kQuadVertices = 4;

// An overshoot an artist could hide had to fit inside title-safe overscan. Past
// that, the art fills its canvas and the UV means what it says.
constexpr float kOverscanFraction = 0.05f;

// bdPrimPushVertex2D's layout. bdDrawRectPrimitive shares the stride but puts
// the color where u sits here, and submits nothing but QUADLIST or LINESTRIP,
// so the primitive type is what tells the two apart.
struct ScreenSpriteVertex {
  be_f32 x;
  be_f32 y;
  be_f32 u;
  be_f32 v;
  be_u32 color;
};
static_assert(sizeof(ScreenSpriteVertex) == 0x14);

// Stride tells the prim system's three vertex layouts apart. The two 2D ones
// lead with a canvas position, the 3D one with a world position.
constexpr u32 kPrimVertex2DDualTexStride = 0x1C;

bool Is2DPrimStride(u32 stride) {
  return stride == sizeof(ScreenSpriteVertex) ||
         stride == kPrimVertex2DDualTexStride;
}

// bdPrimPushVertex2D writes x,y,u,v,color and always submits a strip, while
// bdDrawRectPrimitive shares the stride but puts the color where u sits and
// submits QUADLIST or LINESTRIP. Matching all three tells the two apart.
bool IsScreenSpriteQuad(u32 primitiveType, u32 vertexCount, u32 vertexStride) {
  return static_cast<xe::PrimitiveType>(primitiveType) ==
             xe::PrimitiveType::kTriangleStrip &&
         vertexCount == kQuadVertices &&
         vertexStride == sizeof(ScreenSpriteVertex);
}

// uv runs linearly from uv_lo at pos_lo to uv_hi at pos_hi. Yields the uv_hi
// that puts art_uv on the frame edge, or nothing when the quad already keeps
// the padding off screen.
std::optional<float> InsetSampledSpan(float pos_lo, float pos_hi, float uv_lo,
                                      float uv_hi, float frame_extent,
                                      float art_uv) {
  const float span = pos_hi - pos_lo;
  const float reach = frame_extent - pos_lo;
  if (span <= 0.0f || uv_hi <= uv_lo || uv_lo >= art_uv)
    return std::nullopt;
  // Only a quad covering the whole frame can put padding on screen.
  if (pos_lo > 0.0f || pos_hi < frame_extent)
    return std::nullopt;
  const float at_edge = uv_lo + reach * (uv_hi - uv_lo) / span;
  if (at_edge <= art_uv || at_edge > art_uv * (1.0f + kOverscanFraction))
    return std::nullopt;
  return uv_lo + (art_uv - uv_lo) * span / reach;
}

void InsetOverscanScreenSprite(u32 pVertexData, u32 primitiveType,
                               u32 vertexCount, u32 vertexStride) {
  if (!IsScreenSpriteQuad(primitiveType, vertexCount, vertexStride))
    return;

  u32 width = 0, height = 0;
  if (bd::gpu::rq::Threaded()) {
    // The render thread owns VideoState: the size the issuing side noted.
    width = bd::gpu::Front().texture0Width;
    height = bd::gpu::Front().texture0Height;
  } else if (const auto *tex = bd::gpu::state().textures[0]) {
    width = tex->width;
    height = tex->height;
  }
  if (!width || !height)
    return;
  const auto tex_w = static_cast<float>(width);
  const auto tex_h = static_cast<float>(height);
  if (tex_w <= bd::gpu::kDesignCanvasWidth ||
      tex_h <= bd::gpu::kDesignCanvasHeight)
    return;

  auto *v = bd::mem::at<ScreenSpriteVertex>(pVertexData);
  if (!v)
    return;

  // Strip order is top-left, bottom-left, top-right, bottom-right, so u is
  // shared down each column and v across each row.
  if (auto inset_u = InsetSampledSpan(v[0].x, v[2].x, v[0].u, v[2].u,
                                      bd::gpu::kDesignCanvasWidth,
                                      bd::gpu::kDesignCanvasWidth / tex_w)) {
    v[2].u = *inset_u;
    v[3].u = *inset_u;
  }
  if (auto inset_v = InsetSampledSpan(v[0].y, v[1].y, v[0].v, v[1].v,
                                      bd::gpu::kDesignCanvasHeight,
                                      bd::gpu::kDesignCanvasHeight / tex_h)) {
    v[1].v = *inset_v;
    v[3].v = *inset_v;
  }
}

// Guest UV rects land on exact texel boundaries, so a fraction of a texel of
// slack is float noise rather than an authored position.
constexpr float kTexelBoundaryTolerance = 0.01f;

// An atlas packs its cells flush against each other, so a UV edge on a texel
// boundary with texture on both sides is a cell seam. An edge at 0 or 1 has no
// neighbor to reach across, and CLAMP already returns the border texel there.
bool OnCellSeam(float uv, float extent) {
  if (uv <= 0.0f || uv >= 1.0f)
    return false;
  const float texel = uv * extent;
  return std::abs(texel - std::round(texel)) < kTexelBoundaryTolerance;
}

// At any scale but 1:1 a bilinear tap at a quad edge reaches past it, so an
// edge sitting on a cell seam returns the neighbor cell: the next glyph's ink,
// the orange copy of a gauge behind the gray one, the far half of a nine slice.
// Pull the edge half a source texel inward, which keeps every tap inside its
// own cell at any scale and still puts the 1:1 case on texel centers.
//
// UVEdges::All moves both edges whether or not they measure onto a boundary,
// for the glyph batch, whose cells are known to abut. CellSeam moves only the
// edges that do. That is what leaves a quad spanning a whole texture, the frame
// composite above all, sampling its own texel grid untouched.
//
// Applied to the uploaded copy, after the byte swap, so guest memory is
// untouched.
void InsetQuadUVs(u8 *verts, u32 vertexCount, u32 vertexStride, UVEdges edges) {
  if (vertexStride != sizeof(ScreenSpriteVertex))
    return;
  const auto *tex = bd::gpu::state().textures[0];
  if (!tex || !tex->width || !tex->height)
    return;
  const float extent[2] = {static_cast<float>(tex->width),
                           static_cast<float>(tex->height)};

  for (u32 base = 0; base + kQuadVertices <= vertexCount;
       base += kQuadVertices) {
    auto uv = [verts, vertexStride, base](u32 i) {
      return reinterpret_cast<float *>(verts +
                                       (base + i) * size_t{vertexStride}) +
             2;
    };
    for (u32 axis = 0; axis < 2; ++axis) {
      const float inset = 0.5f / extent[axis];
      float lo = uv(0)[axis], hi = lo;
      for (u32 i = 1; i < kQuadVertices; ++i) {
        lo = std::min(lo, uv(i)[axis]);
        hi = std::max(hi, uv(i)[axis]);
      }
      if (hi - lo <= 2.0f * inset)
        continue;
      const bool move_lo =
          edges == UVEdges::All || OnCellSeam(lo, extent[axis]);
      const bool move_hi =
          edges == UVEdges::All || OnCellSeam(hi, extent[axis]);
      // bdBuildQuadVertices copies the rect's two u and two v values verbatim
      // into the corners, so comparing against the extremes recovers which
      // corner each vertex is regardless of winding or mirroring.
      for (u32 i = 0; i < kQuadVertices; ++i) {
        float &c = uv(i)[axis];
        if (move_lo && c == lo)
          c = lo + inset;
        else if (move_hi && c == hi)
          c = hi - inset;
      }
    }
  }
}

// Authored extents this far apart still count as the same canvas edge.
constexpr float kCanvasEdgeTolerance = 8.0f;

bool IsOnePrimitive(u32 primitiveType, u32 vertexCount) {
  switch (static_cast<xe::PrimitiveType>(primitiveType)) {
  case xe::PrimitiveType::kTriangleStrip:
  case xe::PrimitiveType::kTriangleFan:
  case xe::PrimitiveType::kLineStrip:
    return true;
  default:
    return vertexCount <= 4;
  }
}

// Scales one 2D draw about the canvas center. It has to be the geometry rather
// than a shrunk viewport: the rasterizer clips to the NDC box before the
// viewport transform, so a backdrop reaching for the surface edge would be cut
// off at exactly the rect it was trying to escape.
//
// Applied to the uploaded copy, so guest memory is untouched. 'normalized' says
// the draw arrived already divided by the 2D basis, as the text batch is.
void FitDesignCanvasVertices(u8 *verts, u32 primitiveType, u32 vertexCount,
                             u32 vertexStride, bool normalized) {
  if (!verts || !bd::gpu::Video::DesignCanvasDrain() ||
      !Is2DPrimStride(vertexStride) || !vertexCount)
    return;
  const float kx = bd::gpu::Output::DesignScaleX();
  const float ky = bd::gpu::Output::DesignScaleY();
  if (kx == 1.0f && ky == 1.0f)
    return;

  const float canvas_x = normalized ? 1.0f : bd::gpu::kDesignCanvasWidth;
  const float canvas_y = normalized ? 1.0f : bd::gpu::kDesignCanvasHeight;
  const float tol_x = kCanvasEdgeTolerance * canvas_x / bd::gpu::kDesignCanvasWidth;
  const float tol_y =
      kCanvasEdgeTolerance * canvas_y / bd::gpu::kDesignCanvasHeight;

  // Uploaded already byte-swapped, so position is two host floats at the front
  // of each vertex.
  auto pos = [verts, vertexStride](u32 i) {
    return reinterpret_cast<float *>(verts + i * vertexStride);
  };

  float min_x = 999999.0f, min_y = 999999.0f;
  float max_x = -999999.0f, max_y = -999999.0f;
  for (u32 i = 0; i < vertexCount; ++i) {
    const float *p = pos(i);
    min_x = std::min(min_x, p[0]);
    min_y = std::min(min_y, p[1]);
    max_x = std::max(max_x, p[0]);
    max_y = std::max(max_y, p[1]);
  }

  // Covering the canvas, not matching it: a menu's ground is often authored
  // well past the edges, and scaling one of those inward opens a gap at the
  // very edge it was oversized to reach.
  const bool one = IsOnePrimitive(primitiveType, vertexCount);
  const bool covers_x = one && min_x <= tol_x && max_x >= canvas_x - tol_x;
  const bool covers_y = one && min_y <= tol_y && max_y >= canvas_y - tol_y;
  const bool flush_x = one && (min_x <= tol_x || max_x >= canvas_x - tol_x);
  const bool flush_y = one && (min_y <= tol_y || max_y >= canvas_y - tol_y);
  const bool spans_x = covers_x || (covers_y && flush_x);
  const bool spans_y = covers_y || (covers_x && flush_y);
  const float scale_x = spans_x ? 1.0f : kx;
  const float scale_y = spans_y ? 1.0f : ky;
  if (scale_x == 1.0f && scale_y == 1.0f)
    return;

  const float mid_x = canvas_x * 0.5f;
  const float mid_y = canvas_y * 0.5f;
  for (u32 i = 0; i < vertexCount; ++i) {
    float *p = pos(i);
    p[0] = mid_x + (p[0] - mid_x) * scale_x;
    p[1] = mid_y + (p[1] - mid_y) * scale_y;
  }
}

u32 D3DDevice_DrawVerticesUP_hook(u32 device_guest, u32 primitiveType,
                                  u32 vertexCount, u32 pVertexData,
                                  u32 vertexStride) {
  InsetOverscanScreenSprite(pVertexData, primitiveType, vertexCount,
                            vertexStride);
  DrawArgs args{};
  args.vertexOrIndexCount = vertexCount;
  args.startVertex = 0;
  const UpVertices up{pVertexData, vertexCount, vertexStride};
  IssueDraw(device_guest, primitiveType, "DrawVerticesUP", args, &up);
  return 0;
}

// The streaming draw-up pair. Their recompiled bodies drive the PM4 ring buffer
// reblue stubs out, so an unhooked BeginVertices spins forever in
// D3DDevice_RingBufferFlush. EndVertices copies synchronously, so the grow-only
// scratch is free again for the next BeginVertices.
struct {
  u32 va = 0;       // guest VA of the scratch buffer, 0 until first use
  u32 capacity = 0; // bytes currently allocated
} g_begin_vertices_scratch;

struct {
  u32 device = 0;
  u32 primitive_type = 0;
  u32 vertex_count = 0;
  u32 stride = 0;
  u32 data_va = 0; // 0 when nothing is pending to draw
} g_begin_vertices_pending;

u32 D3DDevice_BeginVertices_hook(u32 device_guest, u32 primitiveType,
                                 u32 vertexCount, u32 vertexStride) {
  g_begin_vertices_pending = {};
  const u64 size =
      static_cast<u64>(vertexCount) * static_cast<u64>(vertexStride);
  // Nothing to draw: return null so the caller skips its memcpy + EndVertices
  // (Visual__DrawVerticesUP gates both on a non-null BeginVertices result).
  if (size == 0 || size > 0xFFFFFFFFull)
    return 0;

  auto *memory = REX_KERNEL_MEMORY();
  if (g_begin_vertices_scratch.capacity < size) {
    // Safe to free the old block here: EndVertices copies the bytes out
    // synchronously, so nothing references the previous scratch by now.
    const u32 new_capacity = static_cast<u32>(size);
    const u32 va = memory->SystemHeapAlloc(new_capacity, 0x20);
    if (!va)
      return 0;
    if (g_begin_vertices_scratch.va)
      memory->SystemHeapFree(g_begin_vertices_scratch.va);
    g_begin_vertices_scratch.va = va;
    g_begin_vertices_scratch.capacity = new_capacity;
  }

  g_begin_vertices_pending.device = device_guest;
  g_begin_vertices_pending.primitive_type = primitiveType;
  g_begin_vertices_pending.vertex_count = vertexCount;
  g_begin_vertices_pending.stride = vertexStride;
  g_begin_vertices_pending.data_va = g_begin_vertices_scratch.va;
  return g_begin_vertices_scratch.va;
}

u32 D3DDevice_EndVertices_hook(u32 /*device_guest*/) {
  const auto p = g_begin_vertices_pending;
  g_begin_vertices_pending = {}; // consume: a stray EndVertices must not redraw
  if (!p.data_va || !p.vertex_count)
    return 0;

  DrawArgs args{};
  args.vertexOrIndexCount = p.vertex_count;
  args.startVertex = 0;
  const UpVertices up{p.data_va, p.vertex_count, p.stride};
  IssueDraw(p.device, p.primitive_type, "BeginVertices", args, &up);
  return 0;
}

// All five params must be marshaled: a 4-arg signature drops the real
// IndexCount in r7 and submits zero count draws.
u32 D3DDevice_DrawIndexedVertices_hook(u32 device_guest, u32 primitiveType,
                                       u32 baseVertexIndex, u32 startIndex,
                                       u32 indexCount) {
  DrawArgs args{};
  args.indexed = true;
  args.vertexOrIndexCount = indexCount;
  args.baseVertexIndex = static_cast<i32>(baseVertexIndex);
  args.startIndex = startIndex;
  IssueDraw(device_guest, primitiveType, "DrawIndexedVertices", args);
  return 0;
}

u32 D3DDevice_Resolve_hook(u32 /*device_guest*/, u32 Flags, u32 /*pSourceRect*/,
                           u32 pDestTexture, u32 /*pDestPoint*/, u32 DestLevel,
                           u32 DestSliceOrFace, u32 /*pClearColor*/,
                           u32 /*ClearZHi*/, u32 /*ClearZLo*/,
                           u32 /*ClearStencil*/, u32 /*pParameters*/) {
  auto *dst =
      bd::gpu::HostResourceHeap::FromGuest<bd::gpu::GuestTexture>(pDestTexture);
  if (!dst) {
    static std::atomic<u32> s_miss{0};
    const u32 n = s_miss.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
      BD_WARN("D3DDevice_Resolve: destination guest VA 0x{:08X} not a "
              "host texture",
              pDestTexture);
    }
    return 0;
  }
  bd::gpu::rq::Run([=] {
    bd::gpu::Video::TrackResolveSource(Flags, dst, DestLevel, DestSliceOrFace);
    bd::gpu::Video::ResolveRtToTexture(dst);
  });
  return 0;
}

u32 D3DDevice_BeginTiling_hook(u32 /*device_guest*/, u32 /*Flags*/,
                               u32 /*Count*/, u32 /*pTileRects*/,
                               mapped_f32 pClearColor, f64 ClearZ,
                               u32 /*z_gpr_slot*/, u32 ClearStencil) {
  u32 color_argb = 0;
  if (const be_f32 *color_vec = pClearColor) {
    const auto pack = [](float v) -> u32 {
      return static_cast<u32>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    color_argb = (pack(color_vec[3]) << 24) | (pack(color_vec[0]) << 16) |
                 (pack(color_vec[1]) << 8) | (pack(color_vec[2]) << 0);
  }
  const float z = float(ClearZ);
  bd::gpu::rq::Run([=] {
    bd::gpu::Video::Clear(bd::gpu::kClearAll, color_argb, z, ClearStencil);
  });
  return 0;
}

u32 D3DDevice_EndTiling_hook(u32 /*device_guest*/, u32 ResolveFlags,
                             u32 /*pResolveRects*/, u32 pDestTexture,
                             u32 /*pClearColor*/, u32 /*ClearZ*/,
                             u32 /*ClearStencil*/, u32 /*pParameters*/) {
  if (!pDestTexture) {
    return 0;
  }
  auto *dst =
      bd::gpu::HostResourceHeap::FromGuest<bd::gpu::GuestTexture>(pDestTexture);
  if (!dst) {
    static std::atomic<u32> s_miss{0};
    const u32 n = s_miss.fetch_add(1, std::memory_order_relaxed);
    if (n < 8) {
      BD_WARN("D3DDevice_EndTiling: destination guest VA 0x{:08X} not a "
              "host texture",
              pDestTexture);
    }
    return 0;
  }
  bd::gpu::rq::Run([=] {
    bd::gpu::Video::TrackResolveSource(ResolveFlags, dst);
    bd::gpu::Video::ResolveRtToTexture(dst);
  });
  return 0;
}

u32 D3DDevice_DrawVertices_hook(u32 device_guest, u32 primitiveType,
                                u32 startVertex, u32 vertexCount) {
  DrawArgs args{};
  args.vertexOrIndexCount = vertexCount;
  args.startVertex = startVertex;
  IssueDraw(device_guest, primitiveType, "DrawVertices", args);
  return 0;
}

} // namespace

REX_HOOK(D3DDevice_DrawVertices, D3DDevice_DrawVertices_hook);
REX_HOOK(D3DDevice_DrawVerticesUP, D3DDevice_DrawVerticesUP_hook);
REX_HOOK(D3DDevice_DrawIndexedVertices, D3DDevice_DrawIndexedVertices_hook);
REX_HOOK(D3DDevice_BeginVertices, D3DDevice_BeginVertices_hook);
REX_HOOK(D3DDevice_EndVertices, D3DDevice_EndVertices_hook);
REX_HOOK(D3DDevice_Resolve, D3DDevice_Resolve_hook);
REX_HOOK(D3DDevice_BeginTiling, D3DDevice_BeginTiling_hook);
REX_HOOK(D3DDevice_EndTiling, D3DDevice_EndTiling_hook);
