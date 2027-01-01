/**
 * @file    gpu/frame.h
 * @brief   Shared by the TUs that record one frame: the command list ring,
 *          the draw path, the EDRAM resolve emulation, and present.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

#include <plume_render_interface.h>

#include "gpu/device.h"

namespace bd::gpu {

void BeginCommandList(VideoState &s);

void DrainSlot(VideoState &s, u32 slot);

void AdvanceAndWaitReused(VideoState &s);

void SubmitOpenListLocked(VideoState &s);

void ResolveEffectiveTargets(VideoState &s, GuestTexture *&rt,
                             GuestTexture *&ds);

plume::RenderFramebuffer *GetFramebuffer(VideoState &s, GuestTexture *rt,
                                         GuestTexture *ds);

bool CopySurfaceToTextureLocked(VideoState &s, GuestTexture *src,
                                GuestTexture *dst, const char *reason);
bool MaterializeOutboundLocked(VideoState &s, GuestTexture *source,
                               bool aliasable_only = false);
void MaterializeInboundLocked(VideoState &s, GuestTexture *dst);
void DetachSourceSurfaceLocked(VideoState &s, GuestTexture *texture);
bool FullscreenChainClassLocked(const VideoState &s, const GuestTexture *t);

// bd_skip_target_copies (deko3d): whole-target copies whose result nothing
// reads are left out (resolve.cpp, draw_framebuffer.cpp).
bool SkipTargetCopies();
// 'surface' is about to be written over whole. The one texture that still
// shows what was resolved from it takes its image, and the surface gets the
// texture's old one: what the copy would have given, without the copy. False
// when that is not possible (then the copy is made as before).
bool HandOverSurfaceLocked(VideoState &s, GuestTexture *surface);

// Why a draw into a fresh full-screen target still had the picture before it
// copied in.
enum class SeedReason : u32 {
  kNotQuad,   // not a few vertices given with the draw
  kShader,    // not the post effects' vertex shader, or a pixel shader unknown
  kState,     // blending, a test, a mask or a cull that could leave pixels
  kGeometry,  // the triangles do not cover the target
  kOther,     // not a draw's bind
  kCount,
};
struct TargetCopyStats {
  u64 seeds = 0, seedsSkipped = 0; // the picture before, into a fresh target
  u64 out = 0, handedOver = 0;     // a resolved picture out of its surface
  u64 in = 0, inSkipped = 0;       // and back into one
  u64 reasons[u32(SeedReason::kCount)] = {};
  // The last draw of each kind: its shaders, primitive, vertices, the blend
  // registers and what else could be in the way.
  struct Draw {
    u64 vs = 0, ps = 0;
    u32 primitive = 0, count = 0, color = 0, blend = 0;
    bool own = false, depth = false; // vertices given with it; a depth target
  } last[u32(SeedReason::kCount)];
};
extern TargetCopyStats g_target_copies; // under the renderer's lock
extern SeedReason g_seed_reason;        // of the draw being bound
extern TargetCopyStats::Draw g_seed_draw;

extern Video::OverlayDrawHook g_overlay_draw_hook;

} // namespace bd::gpu
