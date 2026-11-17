/**
 * @file    gpu/output.h
 * @brief   The render rectangle BD targets, and the design canvas its 2D layer
 *          is authored against.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace rex::ui {
class Window;
}

namespace bd::gpu {

// Every HUD coordinate, debug text glyph position and 2D quad in the game is
// authored against these dims. Output res changes what the renderer targets,
// never this.
constexpr float kDesignCanvasWidth = 1280.0f;
constexpr float kDesignCanvasHeight = 720.0f;
constexpr double kDesignCanvasAspect = kDesignCanvasWidth / kDesignCanvasHeight;

// Ratios within this of each other count as the same. Wide enough for the
// multiple-of-8 rounding of the fit rect, far under the gap to the nearest real
// ratio (16:10 is 0.18 away).
constexpr double kDesignCanvasAspectEpsilon = 0.01;

class Output {
public:
  static void Init(rex::ui::Window *window);

  static bool Recompute();
  // Recompute at the next engine render target rebuild point
  // (bdCreateRenderTargetTextures), so the render rect and the targets change
  // together (dynamic resolution). ApplyRequestedRecompute is called there.
  static void RequestRecompute();
  static bool ApplyRequestedRecompute();
  static u32 Generation();
  // bd_switch_dynamic_diag: frames left to log after a render size change
  // ("[dr-diag]": every target bind, surface copy and the presented image, to
  // find a target left at the other size). DiagPresented: once per present.
  static int DiagFrames();
  static void DiagPresented();
  // Frames drawn at the old size after a render size change: the draw lists
  // the game built before the change still set viewports of the old render
  // size, now inside targets of the new one (the picture in the top-left
  // corner for a few frames at each change, 2026-11-17). NoteViewport: each
  // game viewport, with the size of its target; TakeStaleFrame: once per
  // present, true when that frame had one (it is not shown).
  static void NoteViewport(u32 target_w, u32 target_h, u32 vp_w, u32 vp_h);
  static bool TakeStaleFrame();
  // Marks the frame being drawn as not to be shown, within the presents
  // after a render size change; false outside them.
  static bool MarkStaleFrame();
  // The render size before the last change.
  static bool IsPreviousRenderSize(u32 w, u32 h);

  static bool RenderSize(u32 &w, u32 &h);

  static double RenderDensity();

  // What the views BD sizes from the design canvas (the scene view, the
  // field's depth-of-field view, event views) are scaled by. RenderDensity,
  // and on the Switch also below 1: the 960x540 handheld render would
  // otherwise still draw the field scene into 1280x720 views (two thirds of
  // the GPU time of a frame there).
  static double ViewScale();

  // The ratio bd_aspect_ratio asks for, or 0 to take whatever the window is.
  static double ConfiguredAspect();

  static bool StretchToFill();

  // The render rect's own ratio, not the configured one: multiple-of-8
  // rounding moves it, and a live bd_aspect_ratio change does not move the rect.
  static double RenderAspect();

  // The ratio the picture is composed for, which the projection is widened to
  // and the 2D fit works against. RenderAspect except in stretch mode, which
  // composes at the design canvas while the rasterizer covers the window.
  static double ProjectionAspect();

  // Whether the composed ratio is far enough off the design canvas to be worth
  // re-fitting the 2D layer into its centered sub-rect.
  static bool DesignFitActive();

  // What a design canvas coordinate is scaled by, about the canvas center, to
  // keep BD's authored 2D layout on a render rect of another ratio. 1 on the
  // axis the ratio left alone.
  static float DesignScaleX();
  static float DesignScaleY();

  // How far past the design canvas, in canvas units, an element has to be moved
  // for that scale to put it on the surface edge rather than the canvas edge.
  // Zero on the axis the ratio left alone.
  static float DesignOverscanX();
  static float DesignOverscanY();

  // fitW/fitH round down to a multiple of 8 for BD buffer alignment. An aspect
  // of 0 fills the rectangle, leaving no bars.
  static void ComputeFit(u32 swapW, u32 swapH, double aspect, u32 &fitW,
                         u32 &fitH, i32 &offX, i32 &offY);
};

} // namespace bd::gpu
