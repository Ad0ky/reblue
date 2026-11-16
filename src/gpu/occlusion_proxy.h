/**
 * @file    gpu/occlusion_proxy.h
 * @brief   Hidden-object test (bd_occlusion_skip, deko3d): a rectangle drawn
 *          over an object's bounds with the depth test on and nothing written,
 *          and the number of its fragments that passed, read back a frame or
 *          two later.
 *
 * @license BSD 3-Clause License
 *          See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace plume {
struct RenderCommandList;
}

namespace bd::gpu::occlusion_proxy {

struct Result {
  u32 token = 0;   // the caller's, from Submit
  u32 samples = 0; // fragments of the rectangle that passed the depth test
};

// bd_occlusion_skip, on deko3d, and the counters have not failed their check.
bool Enabled();

// From the thread that issues the draws, right after an object's draws:
// the rectangle (normalized device coordinates, y up) at depth z is tested
// against the depth buffer those draws went to, with their viewport, once
// that target is about to be left (everything its pass draws is in it then).
// near_is_less: a smaller depth is nearer. The result arrives under 'key'
// with 'token'.
void Submit(u64 key, u32 token, float x0, float y0, float x1, float y1,
            float z, bool near_is_less);

// Render thread, gpu/hooks/state.cpp: the guest is about to bind another
// render target or depth buffer. Runs the tests waiting on the bound one.
void BeforeTargetChange(const void *new_rt, const void *new_ds);

// The newest result for the key, from any thread. False if there is none.
bool Latest(u64 key, Result &out);

// The render thread's frame ring (frame_ring.cpp, present.cpp).
void BeginFrame(u32 slot);
void EndFrame(plume::RenderCommandList *list, u32 slot);
void Collect(u32 slot);

} // namespace bd::gpu::occlusion_proxy
