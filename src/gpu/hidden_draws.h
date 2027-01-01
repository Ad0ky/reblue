/**
 * @file    gpu/hidden_draws.h
 * @brief   Parts of the scene's characters that show no pixel, left out by the
 *          GPU in the frame it finds that out (bd_hidden_draws, deko3d).
 *
 * On castle main street two thirds of the characters' draws keep no pixel:
 * parts behind walls, on the far side, or smaller than a pixel. Each costs its
 * whole vertex shader. Which ones those are is known from the last frames; a
 * draw expected to be hidden is first tried with only its position against the
 * walls' depth, and the GPU draws it only if that keeps a sample (plume's
 * Deko3DTestDraw). So the last frames only decide what is tried: a wrong guess
 * costs a little time and never a pixel.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <vector>

#include <rex/types.h>

namespace bd::gpu {

struct VideoState;
struct PipelineState;

namespace hidden_draws {

bool Enabled();

// Whether a pipeline's draws are ones to try (its test shader is made then).
bool Wants(const PipelineState &state);

// The render thread, right before an indexed draw is recorded, all state set
// and after depth_first::BeforeIndexedDraw.
void BeforeIndexedDraw(VideoState &s, u32 index_count, u32 start_index,
                       i32 base_vertex);
// A frame slot's list begins; its last results are in (the GPU is done).
void BeginFrame(u32 slot);
void Collect(VideoState &s, u32 slot);

// What to do with a draw, from what its earlier ones came to.
class Watch {
public:
  enum class Do : u8 { kDraw, kMeasure, kTry };

  Do Next(u32 frame, u32 stagger) {
    if (hidden_)
      return Do::kTry;
    if (rest_) {
      --rest_;
      return Do::kDraw;
    }
    return (frame + stagger) % kEvery == 0 ? Do::kMeasure : Do::kDraw;
  }
  void Measured(u64 samples) { hidden_ = hidden_ || samples == 0; }
  // Visible in a try: hidden behind something that is not a wall, or come into
  // view. Drawn as ever for a while.
  void Tried(u64 samples) {
    if (samples == 0 || !hidden_)
      return;
    hidden_ = false;
    rest_ = kRest;
  }

private:
  static constexpr u32 kEvery = 8;
  static constexpr u8 kRest = 60;
  bool hidden_ = false;
  u8 rest_ = 0;
};

struct Stats {
  u64 seen = 0;     // draws looked at
  u64 tried = 0;    // tried first
  u64 hidden = 0;   // of those, left out
  u64 hiddenIndices = 0;
  u64 measured = 0; // counted as they were drawn
  u64 empty = 0;    // of those, no sample
  u64 unready = 0;  // to be tried, but not possible (its shader not made yet)
  u64 good = 0, bad = 0; // proofs of the conditional draw, in all
  bool on = false;
};
Stats TakeStats();

} // namespace hidden_draws
} // namespace bd::gpu
