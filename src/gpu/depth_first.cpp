/**
 * @file    gpu/depth_first.cpp
 * @brief   Which draws are solid (depth_first.h), and handing them to deko3d.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "gpu/depth_first.h"

#include <cstddef>

#include <rex/cvar.h>

#include <plume_render_interface.h>
#if defined(PLUME_DEKO3D)
#include <plume_deko3d.h>
#endif

#include "gpu/device.h"
#include "gpu/constant_buffers.h"
#include "gpu/format.h"
#include "gpu/frame.h"
#include "gpu/shaders/shader_constants.h"

REXCVAR_DEFINE_BOOL(bd_depth_first, true, "Switch",
                    "Draws the scene's solid walls and floors into the depth "
                    "buffer first, so the GPU does not shade what they hide "
                    "(the picture is the same; deko3d)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(bd_depth_first_pixels, 16, "Switch",
                     "bd_depth_first: a wall goes ahead when it covers at "
                     "least this many pixels for each of its vertices (0: "
                     "every wall)")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace bd::gpu::depth_first {

#if defined(PLUME_DEKO3D) && REBLUE_UBO_CONSTANTS
namespace {

// Draws whose alpha is proven, and which of them go ahead: the building pair
// (bd_mirror_vs_norm, bd_normal_ps), few vertices for the pixels it hides. The
// other lit surfaces matter only because the game leaves blending on for
// everything: one with alpha 1 replaces what is there, one without ends the
// part (plume's seesDepthFirst).
//
// Read in the shaders for this. Pixel: the output alpha is the base texture's
// (1 without one; for the toon shader x c10.w, or 1 with g_bIgnoreAlpha) x
// c3.w x COLOR0.w, and only the alpha test drops a pixel. Vertex: COLOR0.w out
// is the vertex colour's w with switch 4 on, 1 with it off; the wind shader's
// is always 1.
constexpr u64 kSolidVertexShader = 0xB5C88BB6295138CCull;
constexpr u64 kSolidPixelShader = 0xFB83DD3F5E67CEB7ull;
constexpr u64 kToonPixelShader = 0xDEE2B1556C478B0Cull;
constexpr u64 kWindPixelShader = 0xBEE9FB4516ADF0EFull;
constexpr u64 kWindVertexShader = 0x418517871596B755ull;

bool KnownVertexShader(u64 hash) {
  return hash == kSolidVertexShader || hash == kWindVertexShader ||
         hash == 0x941E04676ACE94C0ull || // bd_toon_vs_env
         hash == 0xC3E56C6F5E7B1BAFull || // bd_toon_vs_norm
         hash == 0x450D68C649F11047ull;   // bd_mirror_vs_env
}

constexpr u32 kSwitchIgnoreAlpha = 1u << 29; // pixel, toon: g_bIgnoreAlpha
constexpr u32 kToonTintRegister = 10;        // pixel, toon: g_vBindTexDiffuse0
constexpr u32 kSwitchTexture = 1u << 0;     // pixel: g_bTexture0
constexpr u32 kSwitchVertexColor = 1u << 4; // vertex: g_bVertexColor
constexpr u32 kWorldRegister = 20;          // vertex: g_mWorld
constexpr u32 kViewRegister = 32;           // vertex: g_mViewProj
constexpr u32 kMaterialRegister = 3;        // pixel: g_vObjectDiffuse

// Uncached reads the proofs may do in a frame (~0.15 us each).
constexpr u32 kReadsPerFrame = 3000;

Stats g_stats;
VertexAlphaProofs g_proofs;
u32 g_budget = kReadsPerFrame;
u64 g_budget_frame = ~0ull;

u64 HashOf(const GuestShader *shader) {
  return shader && shader->shaderCacheEntry ? shader->shaderCacheEntry->hash
                                            : 0;
}

// What a source of alpha 1 writes replaces what was there. The scene's draws
// write no alpha (color write 7); plume keeps the channels apart.
bool Replaces(const PipelineState &p) {
  using B = plume::RenderBlend;
  if ((p.colorWriteEnable & 0x7u) != 0x7u)
    return false;
  if (!p.alphaBlendEnable)
    return true;
  const auto one = [](B b) { return b == B::ONE || b == B::SRC_ALPHA; };
  const auto zero = [](B b) { return b == B::ZERO || b == B::INV_SRC_ALPHA; };
  return p.blendOp == plume::RenderBlendOperation::ADD &&
         one(p.srcBlend) && zero(p.destBlend) &&
         ((p.colorWriteEnable & 0x8u) == 0 ||
          (p.blendOpAlpha == plume::RenderBlendOperation::ADD &&
           one(p.srcBlendAlpha) && zero(p.destBlendAlpha)));
}

VertexAlphaProofs::Answer VertexColors(VideoState &s, u32 index_count,
                                       u32 start_index, i32 base_vertex,
                                       const Bounds **bounds) {
  using Answer = VertexAlphaProofs::Answer;
  const auto *decl = s.vertex_declaration;
  const GuestVertexElement *color = nullptr, *position = nullptr;
  if (decl)
    for (u32 i = 0; i < decl->vertexElementCount; ++i) {
      const auto &e = decl->vertexElements[i];
      // The end marker is counted too, and its usage reads as a position.
      if (D3DDeclType(u32(e.type)) == D3DDeclType::kUnused)
        break;
      if (e.usage == u8(D3DDeclUsage::kColor) && e.usageIndex == 0)
        color = &e;
      if (e.usage == u8(D3DDeclUsage::kPosition) && e.usageIndex == 0)
        position = &e;
    }
  if (!color || u32(color->stream) >= 16) {
    ++g_stats.noColors;
    return Answer::kNot;
  }
  switch (D3DDeclType(u32(color->type))) {
  case D3DDeclType::kD3DColor:
  case D3DDeclType::kUByte4N:
  case D3DDeclType::kUByte4NAlt:
    break; // w is the fourth byte of both host formats
  default:
    ++g_stats.noColors;
    return Answer::kNot;
  }
  const u32 stream = color->stream, offset = color->offset;
  const auto &vb = s.vertex_views[stream];
  const auto &ib = s.index_view;
  if (!vb.buffer.ref || !ib.buffer.ref || vb.size < offset + 4)
    return Answer::kNot;
  const bool wide = ib.format == plume::RenderFormat::R32_UINT;
  if (!wide && ib.format != plume::RenderFormat::R16_UINT)
    return Answer::kNot;
  VertexAlphaProofs::Draw d{};
  d.vertexSerial = plume::Deko3DFixedBufferSerial(vb.buffer.ref);
  d.indexSerial = plume::Deko3DFixedBufferSerial(ib.buffer.ref);
  if (!d.vertexSerial || !d.indexSerial) {
    ++g_stats.changing;
    return Answer::kNot;
  }
  d.colorOffset = u32(vb.buffer.offset) + offset;
  d.indexOffset = u32(ib.buffer.offset);
  d.colors = static_cast<const u8 *>(
                 const_cast<plume::RenderBuffer *>(vb.buffer.ref)->map()) +
             d.colorOffset;
  d.indices = static_cast<const u8 *>(
                  const_cast<plume::RenderBuffer *>(ib.buffer.ref)->map()) +
              d.indexOffset;
  d.vertexBytes = vb.size - offset;
  d.indexBytes = ib.size;
  // The pipeline's stride (a byte) is what the GPU steps by.
  d.stride = s.pipelineState.vertexStrides[stream];
  d.start = start_index;
  d.count = index_count;
  d.baseVertex = base_vertex;
  d.wide = wide;
  if (position && u32(position->stream) == stream &&
      (D3DDeclType(u32(position->type)) == D3DDeclType::kFloat3 ||
       D3DDeclType(u32(position->type)) == D3DDeclType::kFloat4) &&
      !decl->swappedPositions) {
    d.hasPosition = true;
    d.positionDelta = i32(u32(position->offset)) - i32(offset);
  }
  if (s.input_slots[stream].stride != d.stride) {
    ++g_stats.noColors;
    return Answer::kNot;
  }

  const u64 frame = s.frame.load(std::memory_order_relaxed);
  if (frame != g_budget_frame) {
    g_budget_frame = frame;
    g_budget = kReadsPerFrame;
  }
  const u32 before = g_budget;
  const Answer answer = g_proofs.Ask(d, g_budget, bounds);
  g_stats.verticesRead += before - g_budget;
  return answer;
}

} // namespace

bool Enabled() {
  static const bool on = REXCVAR_GET(bd_depth_first) && UsingDeko3D() &&
                         DeltaConstantsEnabled();
  return on;
}

void End(VideoState &s) {
  if (s.command_list && Enabled())
    plume::Deko3DEndDepthFirst(s.command_list);
}

namespace {

// Whether alpha is 1 at every pixel of the draw.
enum class Solid : u8 { kYes, kTexture, kMaterial, kVertex, kWaiting };
Solid SolidOf(VideoState &s, const GuestDrawState &guest,
              const HeldConstants &held, u64 ps, u64 vs, u32 index_count,
              u32 start_index, i32 base_vertex, const Bounds **bounds) {
  const auto alpha = [&](u32 reg) {
    float value;
    std::memcpy(&value, held.pixel + reg * 16 + 12, 4);
    return value;
  };
  const bool toon = ps == kToonPixelShader;
  if ((guest.psBool[0] & kSwitchTexture) != 0 &&
      !(toon && (guest.psBool[0] & kSwitchIgnoreAlpha) != 0)) {
    if (!s.textures[0] || !s.textures[0]->opaque ||
        s.textures[0]->sourceSurface)
      return Solid::kTexture;
    if (toon && alpha(kToonTintRegister) != 1.0f)
      return Solid::kMaterial;
  }
  if (alpha(kMaterialRegister) != 1.0f)
    return Solid::kMaterial;
  if (vs != kWindVertexShader && (guest.vsBool[0] & kSwitchVertexColor) != 0)
    switch (VertexColors(s, index_count, start_index, base_vertex, bounds)) {
    case VertexAlphaProofs::Answer::kWaiting:
      return Solid::kWaiting;
    case VertexAlphaProofs::Answer::kNot:
      return Solid::kVertex;
    case VertexAlphaProofs::Answer::kOpaque:
      break;
    }
  return Solid::kYes;
}

} // namespace

void BeforeIndexedDraw(VideoState &s, const GuestDrawState &guest,
                       u32 index_count, u32 start_index, i32 base_vertex) {
  if (!Enabled() || s.occlusion_counting) // that one: ended by the caller
    return;
  const PipelineState &p = s.pipelineState;
  const GuestTexture *rt = s.bound_fb_rt, *ds = s.bound_fb_ds;
  if (!rt || !ds || rt->width < 640 || rt->height < 360 || !p.zEnable ||
      !p.zWriteEnable)
    return;
  const u64 ps = HashOf(p.pixelShader), vs = HashOf(p.vertexShader);
  if ((ps != kSolidPixelShader && ps != kToonPixelShader &&
       ps != kWindPixelShader) ||
      !KnownVertexShader(vs) || (ps == kWindPixelShader) != (vs == kWindVertexShader))
    return;
  const bool ahead = ps == kSolidPixelShader && vs == kSolidVertexShader;
  const HeldConstants held = ConstantsHeld();
  const u32 vertex_bytes = FloatConstantBytes(p.vertexShader);
  if (!Replaces(p)) {
    g_stats.blend += ahead;
    return;
  }
  const u32 last_register =
      ps == kToonPixelShader ? kToonTintRegister : kMaterialRegister;
  if (held.pixelBytes < (last_register + 1) * 16 ||
      held.vertexBytes < vertex_bytes || !held.shared) {
    g_stats.constants += ahead;
    return;
  }
  const Bounds *bounds = nullptr;
  const Solid solid = SolidOf(s, guest, held, ps, vs, index_count, start_index,
                              base_vertex, &bounds);
  if (solid != Solid::kYes) {
    ++g_stats.seeThrough;
    if (ahead)
      ++(solid == Solid::kTexture    ? g_stats.texture
         : solid == Solid::kMaterial ? g_stats.material
         : solid == Solid::kVertex   ? g_stats.vertex
                                     : g_stats.waiting);
    return;
  }
  plume::Deko3DNextDrawReplaces(s.command_list);
  if (!ahead)
    return;
  // Worth its vertices a second time? ~3 us a draw and ~10 ns a vertex, against
  // ~4 us for every thousand pixels it hides, which is a part of those around it.
  static const u32 per_vertex = u32(REXCVAR_GET(bd_depth_first_pixels));
  g_stats.noBox += bounds == nullptr;
  if (per_vertex && bounds &&
      vertex_bytes >= (kViewRegister + 4) * sizeof(float[4])) {
    float world[4][4], view[4][4];
    std::memcpy(world, held.vertex + kWorldRegister * 16, sizeof(world));
    std::memcpy(view, held.vertex + kViewRegister * 16, sizeof(view));
    if (PixelsAround(*bounds, world, view, float(rt->width),
                     float(rt->height)) <
        float(per_vertex) * float(index_count + 250)) {
      ++g_stats.small;
      return;
    }
  }
  const bool test = (p.specConstants & kSpecConstantAlphaTest) != 0;
  constexpr u32 kFrom = u32(offsetof(SharedConstants, booleansArr));
  static_assert(kFrom % 16 == 0);
  if (p.zFunc == plume::RenderComparisonFunction::LESS_EQUAL &&
      !p.stencilEnable && p.fillMode == plume::RenderFillMode::SOLID &&
      (!test || Video::AlphaThreshold() <= 0.99f) &&
      plume::Deko3DDrawDepthFirst(
          s.command_list, held.vertex, vertex_bytes,
          reinterpret_cast<const u8 *>(held.shared) + kFrom, kFrom,
          u32(sizeof(SharedConstants)) - kFrom, index_count, start_index,
          base_vertex, held.changedForWalls)) {
    std::fill_n(held.changedForWalls, 4, 0ull);
    ++g_stats.solid;
  } else
    ++g_stats.state;
}

Stats TakeStats() {
  const Stats now = g_stats;
  g_stats = {};
  return now;
}
#else
bool Enabled() { return false; }
void End(VideoState &) {}
void BeforeIndexedDraw(VideoState &, const GuestDrawState &, u32, u32, i32) {}
Stats TakeStats() { return {}; }
#endif

} // namespace bd::gpu::depth_first
