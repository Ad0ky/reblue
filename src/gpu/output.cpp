/**
 * @file    gpu/output.cpp
 * @brief   Output geometry: the render size, the aspect the frame is built
 *          for, and the fit that centers one inside the other.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include <rex/cvar.h>
#include "gpu/output.h"

#include <algorithm>
#include <atomic>
#include <cmath>

#include <rex/graphics/video_mode_util.h>
#include <rex/ui/window.h>

#include "core/logging.h"
#include "gpu/device.h"
#include "gpu/settings.h"
#include "platform/switch_tuning.h"


REXCVAR_DEFINE_BOOL(bd_switch_dynamic_diag, false, "Switch",
                    "Log every render target bind, surface copy and presented "
                    "image for 8 frames after each render size change "
                    "([dr-diag]), to find what stays at the other size.");

namespace bd::gpu {

namespace {

std::atomic<u64> g_render_size{0};
std::atomic<u32> g_generation{0};

bool ConfiguredResolution(u32 &w, u32 &h) {
  i32 cfg_w = 0;
  i32 cfg_h = 0;
  if (!rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(cfg_w,
                                                                      cfg_h))
    // Switch: 960x540 in handheld mode (bd_switch_handheld_height), the
    // swapchain staying at the screen's 1280x720.
    return bd::platform::SwitchHandheldRenderSize(w, h);
  w = std::clamp<u32>(static_cast<u32>(cfg_w), 320u, 16384u);
  h = std::clamp<u32>(static_cast<u32>(cfg_h), 240u, 16384u);
  return true;
}

u64 FitInside(u32 sw, u32 sh) {
  i32 off_x = 0;
  i32 off_y = 0;
  u32 fit_w = 0;
  u32 fit_h = 0;
  Output::ComputeFit(sw, sh, Output::ConfiguredAspect(), fit_w, fit_h, off_x,
                     off_y);
  return (fit_w && fit_h) ? ((u64(fit_w) << 32) | fit_h) : 0;
}

} // namespace

void Output::Init(rex::ui::Window *window) {
  u32 sw = 0;
  u32 sh = 0;
  if (!ConfiguredResolution(sw, sh) &&
      (!window->IsFullscreen() || !window->GetDisplayPixelSize(sw, sh))) {
    sw = window->GetActualPhysicalWidth();
    sh = window->GetActualPhysicalHeight();
  }
  g_render_size.store(FitInside(sw, sh), std::memory_order_relaxed);
}

namespace {
// After a render size change, the presents during which a game viewport of
// the old size inside a target of the new size makes the frame not shown.
constexpr int kStaleWindow = 12;
std::atomic<u64> g_previous_size{0};
std::atomic<int> g_stale_presents{0};
std::atomic<bool> g_stale_frame{false};
std::atomic<u32> g_stale_held{0};
} // namespace

bool Output::Recompute() {
  const u64 current = g_render_size.load(std::memory_order_relaxed);
  if (!current)
    return false;

  u32 sw = 0;
  u32 sh = 0;
  if (!ConfiguredResolution(sw, sh)) {
    sw = Video::OutputWidth();
    sh = Video::OutputHeight();
  }
  const u64 next = FitInside(sw, sh);
  if (!next || next == current)
    return false;
  g_previous_size.store(current, std::memory_order_relaxed);
  g_stale_presents.store(kStaleWindow, std::memory_order_relaxed);
  g_render_size.store(next, std::memory_order_relaxed);
  g_generation.fetch_add(1, std::memory_order_release);
  BD_INFO("[output-res] render rect -> {}x{}", u32(next >> 32), u32(next));
  return true;
}

namespace {
std::atomic<bool> g_recompute_requested{false};
}

void Output::RequestRecompute() {
  g_recompute_requested.store(true, std::memory_order_release);
}

bool Output::ApplyRequestedRecompute() {
  if (!g_recompute_requested.exchange(false, std::memory_order_acq_rel))
    return false;
  return Recompute();
}

namespace {
std::atomic<int> g_diag_frames{0};
std::atomic<u32> g_diag_generation{0};
std::atomic<u32> g_diag_frame{0};
} // namespace

int Output::DiagFrames() { return g_diag_frames.load(std::memory_order_relaxed); }

void Output::DiagPresented() {
  static const bool on = REXCVAR_GET(bd_switch_dynamic_diag);
  if (!on)
    return;
  const u32 gen = Generation();
  const int left = g_diag_frames.load(std::memory_order_relaxed);
  if (left > 0) {
    BD_INFO("[dr-diag] ---- end of frame {} after the change ----",
            g_diag_frame.fetch_add(1, std::memory_order_relaxed));
    g_diag_frames.store(left - 1, std::memory_order_relaxed);
  }
  if (gen != g_diag_generation.exchange(gen, std::memory_order_relaxed)) {
    u32 w = 0, h = 0;
    RenderSize(w, h);
    BD_INFO("[dr-diag] ==== render size {}x{} (generation {}): logging 8 "
            "frames ====",
            w, h, gen);
    g_diag_frame.store(0, std::memory_order_relaxed);
    g_diag_frames.store(8, std::memory_order_relaxed);
  }
}

void Output::NoteViewport(u32 target_w, u32 target_h, u32 vp_w, u32 vp_h) {
  if (DiagFrames() > 0 && (vp_w != target_w || vp_h != target_h))
    BD_INFO("[dr-diag] game viewport {}x{} in a {}x{} target", vp_w, vp_h,
            target_w, target_h);
  if (g_stale_presents.load(std::memory_order_relaxed) <= 0)
    return;
  const u64 size = g_render_size.load(std::memory_order_relaxed);
  const u64 previous = g_previous_size.load(std::memory_order_relaxed);
  if (target_w != u32(size >> 32) || target_h != u32(size))
    return;
  if (vp_w != u32(previous >> 32) || vp_h != u32(previous))
    return;
  if (!g_stale_frame.exchange(true, std::memory_order_relaxed) &&
      DiagFrames() > 0)
    BD_INFO("[dr-diag] viewport {}x{} (the old size) in a {}x{} target", vp_w,
            vp_h, target_w, target_h);
}

bool Output::IsPreviousRenderSize(u32 w, u32 h) {
  const u64 previous = g_previous_size.load(std::memory_order_relaxed);
  return previous != 0 && w == u32(previous >> 32) && h == u32(previous);
}

bool Output::MarkStaleFrame() {
  if (g_stale_presents.load(std::memory_order_relaxed) <= 0)
    return false;
  g_stale_frame.store(true, std::memory_order_relaxed);
  return true;
}

bool Output::TakeStaleFrame() {
  const int left = g_stale_presents.load(std::memory_order_relaxed);
  // The presented image is copied from the composite before the frame draws
  // it again ([dr-diag] Materialize, then present), so it is the previous
  // frame's: the present after a stale frame is not shown either.
  static bool s_carry = false;
  const bool drawn_stale =
      g_stale_frame.exchange(false, std::memory_order_relaxed);
  if (left <= 0) {
    s_carry = false;
    return false;
  }
  const bool stale = drawn_stale || s_carry;
  s_carry = drawn_stale;
  g_stale_presents.store(left - 1, std::memory_order_relaxed);
  if (stale) {
    g_stale_held.fetch_add(1, std::memory_order_relaxed);
  } else if (const u32 held = g_stale_held.exchange(0)) {
    BD_INFO("[output-res] {} frame(s) drawn with old-size content were not shown",
            held);
  }
  return stale;
}

u32 Output::Generation() {
  return g_generation.load(std::memory_order_acquire);
}

bool Output::RenderSize(u32 &w, u32 &h) {
  const u64 packed = g_render_size.load(std::memory_order_relaxed);
  if (!packed)
    return false;
  w = static_cast<u32>(packed >> 32);
  h = static_cast<u32>(packed);
  return true;
}

double Output::RenderDensity() {
  u32 w = 0;
  u32 h = 0;
  if (!RenderSize(w, h))
    return 1.0;
  return std::max(1.0, h / static_cast<double>(kDesignCanvasHeight));
}

double Output::ViewScale() {
#if defined(__SWITCH__)
  u32 w = 0;
  u32 h = 0;
  if (!RenderSize(w, h))
    return 1.0;
  return std::clamp(h / static_cast<double>(kDesignCanvasHeight), 0.25, 16.0);
#else
  return RenderDensity();
#endif
}

double Output::ConfiguredAspect() {
  switch (static_cast<AspectMode>(Settings::Get().AspectRatio())) {
  case AspectMode::Standard:
    return 4.0 / 3.0;
  case AspectMode::Wide:
    return 16.0 / 10.0;
  case AspectMode::Ultrawide:
    return 64.0 / 27.0;
  case AspectMode::SuperUltrawide:
    return 32.0 / 9.0;
  case AspectMode::Auto:
  case AspectMode::Stretch:
    return 0.0;
  case AspectMode::Original:
    break;
  }
  return 16.0 / 9.0;
}

bool Output::StretchToFill() {
  return static_cast<AspectMode>(Settings::Get().AspectRatio()) ==
         AspectMode::Stretch;
}

double Output::RenderAspect() {
  u32 w = 0, h = 0;
  // Dynamic resolution: every size keeps the aspect of the configured one as
  // rendered (960x540 is rounded to 960x536, 1.791, while 768x432 is exactly
  // 16:9), so the projection, the 2D layout fit and the present fit stay the
  // same at every size: with each its own, the HUD and the picture moved and
  // changed size at each change (video of 2026-11-17).
  if (bd::platform::SwitchHandheldBaseRenderSize(w, h)) {
    if (const u64 base = FitInside(w, h))
      return static_cast<double>(u32(base >> 32)) /
             static_cast<double>(u32(base));
  }
  if (RenderSize(w, h) && h)
    return static_cast<double>(w) / static_cast<double>(h);
  return 16.0 / 9.0;
}

double Output::ProjectionAspect() {
  return StretchToFill() ? kDesignCanvasAspect : RenderAspect();
}

bool Output::DesignFitActive() {
  return std::fabs(ProjectionAspect() - kDesignCanvasAspect) >
         kDesignCanvasAspectEpsilon;
}

float Output::DesignScaleX() {
  const double ar = ProjectionAspect();
  if (!DesignFitActive() || ar <= kDesignCanvasAspect)
    return 1.0f;
  return static_cast<float>(kDesignCanvasAspect / ar);
}

float Output::DesignScaleY() {
  const double ar = ProjectionAspect();
  if (!DesignFitActive() || ar >= kDesignCanvasAspect)
    return 1.0f;
  return static_cast<float>(ar / kDesignCanvasAspect);
}

float Output::DesignOverscanX() {
  const double ar = ProjectionAspect();
  if (!DesignFitActive() || ar <= kDesignCanvasAspect)
    return 0.0f;
  return static_cast<float>(kDesignCanvasWidth * 0.5 *
                            (ar / kDesignCanvasAspect - 1.0));
}

float Output::DesignOverscanY() {
  const double ar = ProjectionAspect();
  if (!DesignFitActive() || ar >= kDesignCanvasAspect)
    return 0.0f;
  return static_cast<float>(kDesignCanvasHeight * 0.5 *
                            (kDesignCanvasAspect / ar - 1.0));
}

void Output::ComputeFit(u32 swapW, u32 swapH, double aspect, u32 &fitW,
                        u32 &fitH, i32 &offX, i32 &offY) {
  u32 w = swapW;
  u32 h = swapH;
  if (swapW && swapH && aspect > 0.0) {
    const double ar = aspect;
    if (static_cast<double>(swapW) >= static_cast<double>(swapH) * ar) {
      // Wider than the target ratio, so limit by height and pillarbox.
      h = swapH;
      w = static_cast<u32>(static_cast<double>(swapH) * ar + 0.5);
    } else {
      // Narrower, so limit by width and letterbox.
      w = swapW;
      h = static_cast<u32>(static_cast<double>(swapW) / ar + 0.5);
    }
  }
  w = (w & ~7u);
  h = (h & ~7u);
  if (w > swapW)
    w = swapW & ~7u;
  if (h > swapH)
    h = swapH & ~7u;
  fitW = w;
  fitH = h;
  offX = static_cast<i32>((swapW - w) / 2);
  offY = static_cast<i32>((swapH - h) / 2);
}

} // namespace bd::gpu
