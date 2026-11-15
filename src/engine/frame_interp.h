/**
 * @file    engine/frame_interp.h
 * @brief   Tick start entry point for the fps unlock's render interpolation.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

namespace bd::engine {

// Call once per bdMainGameStep iteration, before the engine's logic block:
// advances the tick clock and releases anything the interpolator deferred.
void OnGameStep();
// bd_frame_profile: around bdMainGameStep, for the [frame-phases] line.
void FrameProfileStepBegin();
void FrameProfileStepEnd();
void FrameProfileRenderEnd();

bool SparseFrame();

void MarkCameraSteered();

} // namespace bd::engine
