/**
 * @file    engine/fast_forward.h
 * @brief   Runs several 30Hz logic updates per drawn frame while LT is held
 *          (or toggled on), at 2 to 8 times the normal speed.
 *
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/ppc.h>
#include <rex/types.h>

namespace bd::engine::fast_forward {

inline constexpr i32 kRates[] = {2, 3, 4, 6, 8};

// The switch, the LT mode and the rate, all kept in the config file.
bool Enabled();
bool ToggleMode(); // false: while LT is held, true: LT turns it on and off
i32 Rate();
void SetEnabled(bool on);
void SetToggleMode(bool toggle);
void SetRate(i32 rate);

// Once per pad poll, Main Thread. RT held suspends it. Not allowed (a menu, a
// movie) stops it, and LT has to be let go before it can start again.
void Sample(bool lt, bool rt, bool allowed);

// Speeding up now. Any thread.
bool Active();

// The measured speed over the last half second, as a multiple of 30Hz. Behind
// Rate() when the CPU cannot keep up.
float MeasuredSpeed();

// bdMainGameStep is about to run with this object.
void StepBegin(u32 mainObject);

// Repeats the step's update section for the extra ticks. Called once per step,
// right after the Main Thread's wait for the Draw Thread: nothing is being
// drawn then, so an object a tick destroys is not in a list in use.
void RunExtraUpdates(PPCContext &ctx, u8 *base);

} // namespace bd::engine::fast_forward
