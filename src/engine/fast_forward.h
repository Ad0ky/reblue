/**
 * @file    engine/fast_forward.h
 * @brief   Runs several 30Hz logic updates per drawn frame while its button
 *          is held (or toggled on), at 2 to 8 times the normal speed.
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

// The buttons the game leaves alone in normal play. It reads the stick clicks
// in its debug screens only, and Minus (Back) also in the camp menu.
enum class Button : i32 { L3, R3, Minus };
inline constexpr i32 kButtonCount = 3;

// The switch, the button, its mode and the rate, all kept in the config file.
bool Enabled();
Button TheButton();
bool ToggleMode(); // false: while it is held, true: it turns it on and off
i32 Rate();
void SetEnabled(bool on);
void SetButton(Button button);
void SetToggleMode(bool toggle);
void SetRate(i32 rate);

// Once per pad poll, Main Thread. Not allowed (a menu, a movie) stops it, and
// the button has to be let go before it can start again.
void Sample(bool held, bool allowed);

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
