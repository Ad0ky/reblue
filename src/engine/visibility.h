/**
 * @file    engine/visibility.h
 * @brief   Draws left out because nobody can see them: objects whose bounds
 *          were hidden in the last frames (bd_occlusion_skip) and sun shadow
 *          casters whose shadow cannot reach the view (bd_shadow_cull_unseen).
 *          Both off by default; see visibility.cpp.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/ppc.h>
#include <rex/types.h>

namespace bd::engine::vis {

// Either feature is on (read once). Everything below returns at once if not.
bool Active();

// Draw Thread, D3DDevice_SetVertexShaderConstantFN: registers 32..35
// (g_mViewProj) were written from the big-endian floats at 'rows'.
void NoteViewProj(u32 rows);

// Draw Thread, bdRenderViewSubmit: the view object being rendered (0: none).
void SetRenderView(u32 view_object);

// Draw Thread, once a frame (D3DDevice_ReleaseThreadOwnership).
void RenderFrameEnd();

// Draw Thread, around the outermost bdCameraRender of an object.
void ObjectBegin(u32 object);
void ObjectEnd();

// Draw Thread, bdSceneNodeDrawSingle (shape r3, world matrix r5, view r6):
// notes the node's bounds for its object's test; true if the node is to be
// left out.
bool NodeHidden(const PPCContext &ctx);

// Draw Thread, when the sun shadow pass opens with its camera object.
void ShadowPassOpen(u32 camera);

// Draw Thread, bdSceneNodeDrawSingle in a shadow depth pass: true if the
// caster's shadow cannot fall inside the camera's view. world_radius as the
// engine culls it, texel: one shadow map texel in world units.
bool ShadowCasterUnseen(const PPCContext &ctx, double world_radius,
                        double texel);

// Draw Thread: an object was drawn into a plane reflection this frame.
void NoteReflectionDraw();

// bd_anim_far_half_rate (2026-11-24): characters that look smaller than that
// share of the screen's height are posed every other frame (frame_interp.cpp's
// bdAnimationUpdate and sub_82289888 hooks). AnimLodOn: the setting is on.
// AnimFar (Main Thread): the object was drawn in the last frames and at most
// that size in every view that drew it.
bool AnimLodOn();
bool AnimFar(u32 object);

} // namespace bd::engine::vis
