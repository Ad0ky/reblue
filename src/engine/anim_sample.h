/**
 * @file    engine/anim_sample.h
 * @brief   The clip sampler of the animations, native and on two cores.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/hook.h>
#include <rex/types.h>

namespace bd::engine::pose {

// A main step starts.
void StepBegin();

// bdAnimationUpdate starts for an object (0: one the sampler should not tell
// the helper about), and ends; before == what the start returned.
u32 ObjectBegin(u8 *base, u32 object);
void ObjectEnd(u32 before);

// sub_82289888: true when the pose is in its buffer, false when the game's code
// has to make it.
bool Sample(PPCContext &ctx, u8 *base);

// After the game's code made it: compared, when Sample() asked for that.
void Sampled(u8 *base);

// Resources were taken out of the game's lists: what was read from them is
// read again.
void ResourcesRemoved();

} // namespace bd::engine::pose
