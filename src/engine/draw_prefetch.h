/**
 * @file    engine/draw_prefetch.h
 * @brief   Asks for a draw's data before the draw needs it (Draw Thread).
 *
 * The Draw Thread's hottest function, bdSceneNodeDrawSingle, waits on memory in
 * a few places (profile of 2026-12-31): the shape's record and its command
 * list, the vertex and index buffers' records, and the bones' matrices.
 *
 * The matrices need no guess: the command list gives the bones' numbers, and
 * they are asked for as soon as those are read (Bones(), called from the
 * localized copy: tools/switch/localize.py, INSERTS). The rest is guessed: the
 * scene is drawn in nearly the same order from one frame to the next, so what
 * the draw after this one used in the last frame is asked for now.
 *
 * Only prefetch instructions: a wrong or stale address costs one line of cache
 * and cannot fault, and nothing is read through it.
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>

namespace bd::engine::draw_prefetch {

// bd_draw_prefetch, read at the first draw.
extern bool g_on;

// A shape is about to be drawn.
void Draw(const u8 *base, u32 shape);
// The line read of a buffer a draw binds.
void NoteBuffer(const void *record);
// The frame's last draw was.
void FrameEnd();

// The nodes of the models' trees, walked in the same order every frame
// (bdSceneNodeCullTraverse): one leads to the next, so each would be waited for
// after the other.
struct Node {
  u32 node = 0, mesh = 0, index = 0;
};
constexpr u32 kNodes = 16384;
constexpr u32 kNodesAhead = 6;
struct NodeTrail {
  const Node *last = nullptr; // the last frame's, kNodesAhead empty ones after
  Node *now = nullptr;
  u32 at = 0, count = 0, lastCount = 0, misses = 0;
  u32 found = 0;
};
extern NodeTrail g_nodes;
// Where 'node' was in the last frame, from trail.at on; kNodes: not found.
u32 FindNode(NodeTrail &trail, u32 node);

// A node is walked: its mesh (0 for none) and the matrices its number is into.
inline void Walk(const u8 *base, u32 node, u32 mesh, u32 matrices) {
#if defined(__aarch64__)
  if (!g_on)
    return;
  auto &t = g_nodes;
  u32 at = t.at;
  if (t.last[at].node != node) [[unlikely]]
    at = FindNode(t, node);
  if (at < kNodes) {
    t.at = at + 1;
    ++t.found;
    const Node &next = t.last[at + kNodesAhead];
    // Its links lie at 56 and 60, often in the line after its start.
    __builtin_prefetch(base + next.node, 0, 3);
    __builtin_prefetch(base + next.node + 60, 0, 3);
    if (next.mesh) {
      __builtin_prefetch(base + next.mesh + 20, 0, 3);
      __builtin_prefetch(base + u32(matrices + (next.index << 6)), 0, 3);
    }
  }
  const u32 n = t.count;
  if (n < kNodes) {
    t.now[n] = {node, mesh,
                __builtin_bswap32(*reinterpret_cast<const u32 *>(base + node))};
    t.count = n + 1;
  }
#else
  (void)base, (void)node, (void)mesh, (void)matrices;
#endif
}

// 'count' bone numbers (words at 'list') and their 64-byte matrices from the
// address at 'palette': the Cortex-A57 has six line fill buffers, so the first
// ones go to the first cache and the rest to the second.
inline void Bones(const u8 *base, u32 list, u32 count, u32 palette) {
#if defined(__aarch64__)
  if (!g_on)
    return;
  const auto word = [&](u32 va) {
    return __builtin_bswap32(*reinterpret_cast<const u32 *>(base + va));
  };
  const u32 first = word(palette);
  for (u32 i = 0; i < count && i < 24; ++i) {
    const u8 *const m = base + u32(first + (word(list + 4 * i) << 6));
    if (i < 4)
      __builtin_prefetch(m, 0, 3);
    else
      __builtin_prefetch(m, 0, 2);
  }
#else
  (void)base, (void)list, (void)count, (void)palette;
#endif
}

} // namespace bd::engine::draw_prefetch
