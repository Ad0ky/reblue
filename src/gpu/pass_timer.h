/**
 * @file    gpu/pass_timer.h
 * @brief   GPU time per render pass from timestamp queries (Switch).
 *
 * One timestamp at the start of each frame's command list, one at every
 * render-target change (BindDrawFramebufferLocked), one before and one after
 * the present pass. Once the frame's fence has signalled, the gaps between them
 * are the GPU time of each pass, keyed by its targets (size and format). Every
 * 10 s the log gets a [gpu-passes] block: GPU time per frame and the passes that
 * cost the most.
 *
 * Shaders: one frame in kShaderFrameEvery also gets a timestamp at every draw
 * whose shaders differ from the draw before (MarkDraw), so the GPU time between
 * two such stamps belongs to the draws of one vertex/pixel shader pair. Every
 * 10 s the log gets a [gpu-shaders] block: the pixel shaders that cost the most
 * GPU time per frame, by shader cache hash (the name of the shader in the HLSL
 * dump), with their draws per frame, main vertex shader and render target.
 * On deko3d each stamp also records the pixel and vertex shader invocation
 * counters, so every row gets the pixels and vertices it shaded per frame and
 * its GPU time per draw and per thousand pixels: a shader whose time follows
 * its pixels is worth making cheaper per pixel, one whose time follows its
 * draws costs in the per-draw work around it.
 * Timestamps wait for the work before them, so the numbers rank shaders rather
 * than add up to the frame exactly. Off the Switch every call is a no-op.
 */
#pragma once

#include <rex/types.h>

namespace plume {
struct RenderCommandList;
struct RenderDevice;
} // namespace plume

namespace bd::gpu {

struct GuestShader;
struct GuestTexture;

namespace pass_timer {

// A draw's render state, for MarkDraw.
constexpr u32 kDrawAlphaTest = 1;    // the pixel shader may discard
constexpr u32 kDrawBlend = 2;        // alpha blending on
constexpr u32 kDrawNoColor = 4;      // no color channel written
constexpr u32 kDrawNoDepthTest = 8;  // depth test off (or ALWAYS)
constexpr u32 kDrawNoDepthWrite = 16;
constexpr u32 kDrawDepthEqual = 32;  // depth function EQUAL
constexpr u32 kDrawStencil = 64;     // stencil test on
// Provably opaque whatever the blending says: the base texture, the material
// and the vertex colour all give alpha 1; or all but a vertex colour in use.
constexpr u32 kDrawOpaque = 128;
constexpr u32 kDrawOpaqueButVertex = 1u << 24;
// With kDrawBlend: the color blend factors (plume::RenderBlend) in bits 8-15
// (source) and 16-23 (destination); blending with ONE and ZERO is no blend.

#if defined(__SWITCH__)
void BeginFrame(plume::RenderDevice *device, plume::RenderCommandList *list,
                u32 slot);
void MarkTargets(plume::RenderCommandList *list, u32 slot,
                 const GuestTexture *rt, const GuestTexture *ds);
void MarkPresent(plume::RenderCommandList *list, u32 slot);
// Right before a draw is recorded, with the shaders it draws with.
// vs_bool/ps_bool: the first bool constant word of each stage (BOOL_BIT 0..31
// and 128..159), counted per shader on the timed frames ([gpu-bools]).
// state: the kDraw* bits below, for the hidden-draw rows by render state
// ([gpu-hidden-by]).
void MarkDraw(plume::RenderCommandList *list, u32 slot, const GuestShader *vs,
              const GuestShader *ps, u32 vs_bool, u32 ps_bool, u32 state);
void EndFrame(plume::RenderCommandList *list, u32 slot);
// bd_gpu_profile 2: draws are counted one by one.
bool CountsHiddenDraws();
// After the slot's fence has signalled.
void Collect(u32 slot);
#else
inline void BeginFrame(plume::RenderDevice *, plume::RenderCommandList *, u32) {}
inline void MarkTargets(plume::RenderCommandList *, u32, const GuestTexture *,
                        const GuestTexture *) {}
inline void MarkPresent(plume::RenderCommandList *, u32) {}
inline void MarkDraw(plume::RenderCommandList *, u32, const GuestShader *,
                     const GuestShader *, u32, u32, u32) {}
inline void EndFrame(plume::RenderCommandList *, u32) {}
inline bool CountsHiddenDraws() { return false; }
inline void Collect(u32) {}
#endif

} // namespace pass_timer
} // namespace bd::gpu
