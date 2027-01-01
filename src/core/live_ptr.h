/**
 * @file    core/live_ptr.h
 * @brief   try_at() for the per-object code of the Draw Thread: each guest page
 *          is validated once a frame instead of at every access.
 *
 * try_at() takes the heap's lock and looks its page up. The checks in front of
 * bdSceneNodeDrawSingle (small shadow casters, small objects in a reflection,
 * hidden objects) made 7-13 of them for every object drawn, ~4,700 a frame in
 * the castle street: about a tenth of the thread. A page found readable stays
 * so for the rest of the frame here; a page the game frees in between was no
 * safer before (freed after the check).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <atomic>

#include "core/memory_helpers.h"

namespace bd::mem {

namespace detail {
// Page number << 32 | the frame it was validated in, by the page's low bits.
inline std::atomic<u64> g_livePages[256]{};
inline std::atomic<u32> g_liveFrame{1};
} // namespace detail

// Everything is validated again from here on. Once a frame.
inline void LivePagesNextFrame() {
  detail::g_liveFrame.fetch_add(1, std::memory_order_relaxed);
}

// Like try_at(). For addresses looked at often within a frame.
template <typename T> inline T *live_at(u32 va) {
  if (!va || (va & (alignof(T) - 1)))
    return nullptr;
  const u32 page = va >> 12;
  const u64 tag = u64(page) << 32 |
                  detail::g_liveFrame.load(std::memory_order_relaxed);
  auto &slot = detail::g_livePages[page & 255];
  if (slot.load(std::memory_order_relaxed) == tag) [[likely]]
    return at<T>(va);
  T *const p = try_at<T>(va);
  if (p)
    slot.store(tag, std::memory_order_relaxed);
  return p;
}

} // namespace bd::mem
