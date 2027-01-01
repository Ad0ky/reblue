/**
 * @file    engine/draw_prefetch.cpp
 * @brief   Asks for a draw's data before the draw needs it (Draw Thread).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "engine/draw_prefetch.h"

#include <chrono>
#include <cstring>

#include <rex/cvar.h>

#include "core/logging.h"

REXCVAR_DECLARE(bool, bd_frame_profile);
REXCVAR_DEFINE_BOOL(bd_draw_prefetch, true, "Switch",
                    "Ask for the next draw's data (shape, command list, "
                    "buffers, bone matrices) before it is needed, from the "
                    "order the last frame was drawn in. The same picture. "
                    "Read at start.");

namespace bd::engine::draw_prefetch {

bool g_on = false;
NodeTrail g_nodes;

namespace {

// Two more places than nodes a frame can have on either side of what Walk()
// reads: at most kNodes + kNodesAhead.
Node g_node_frames[2][kNodes + kNodesAhead + 1];

// One draw of a frame, in order. Indices are masked and the addresses only
// prefetched, so a second drawing thread could at worst spoil the guesses.
struct Record {
  u32 shape, stream;
  const void *buffers[2];
};
constexpr u32 kDraws = 8192;
constexpr u32 kLookAhead = 24;

Record g_frames[2][kDraws];
u32 g_now = 0;               // the frame being recorded
u32 g_count = 0, g_last = 0; // its draws, the last one's
u32 g_at = 0;                // where in the last frame this one is
u32 g_misses = 0;            // draws in a row not found there
u32 g_buffers = 0;           // noted for the current draw
bool g_started = false;
// This thread recorded draws since its last FrameEnd: the Main Thread calls the
// function that ends a frame too.
thread_local bool t_drew = false;

struct Stats {
  u64 frames = 0, draws = 0, found = 0, moved = 0, nodes = 0, nodesFound = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_stats;

inline u32 Ld32(const u8 *base, u32 va) {
  u32 v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}

} // namespace

void Draw(const u8 *base, u32 shape) {
  if (!g_started) [[unlikely]] {
    g_started = true;
    g_nodes.last = g_node_frames[0];
    g_nodes.now = g_node_frames[1];
#if defined(__aarch64__)
    g_on = REXCVAR_GET(bd_draw_prefetch);
#endif
  }
  if (!g_on)
    return;
  if (g_count == 0)
    t_drew = true;
  const Record *const last = g_frames[g_now ^ 1];
  ++g_stats.draws;
  // The place of this shape in the last frame: where expected, or a little
  // further on (draws that went); else the guess stays where it was (one new).
  u32 at = g_at;
  const u32 end = at + kLookAhead < g_last ? at + kLookAhead : g_last;
  while (at < end && last[at].shape != shape)
    ++at;
  bool here = at < end;
  if (!here && ++g_misses >= 8) { // lost: a part of the scene came or went
    g_misses = 0;
    for (at = 0; at < g_last && last[at].shape != shape;)
      ++at;
    here = at < g_last;
  }
  if (here) {
    g_misses = 0;
    g_stats.moved += at != g_at;
    ++g_stats.found;
    g_at = at + 1;
    if (g_at < g_last) {
      const Record &next = last[g_at];
      __builtin_prefetch(base + next.shape, 0, 3);
      __builtin_prefetch(base + next.stream, 0, 3);
      __builtin_prefetch(base + next.stream + 64, 0, 2);
      for (const void *b : next.buffers)
        if (b)
          __builtin_prefetch(b, 0, 2);
    }
  }
  if (g_count < kDraws)
    g_frames[g_now][g_count++] = {shape, Ld32(base, shape), {nullptr, nullptr}};
  g_buffers = 0;
}

u32 FindNode(NodeTrail &t, u32 node) {
  const u32 end = t.at + kLookAhead < t.lastCount ? t.at + kLookAhead
                                                  : t.lastCount;
  for (u32 i = t.at; i < end; ++i)
    if (t.last[i].node == node) {
      t.misses = 0;
      return i;
    }
  // Not there: a new one, and the guess stays; after a few, a part of the
  // scene came or went.
  if (++t.misses < 32)
    return kNodes;
  t.misses = 0;
  for (u32 i = 0; i < t.lastCount; ++i)
    if (t.last[i].node == node)
      return i;
  return kNodes;
}

void NoteBuffer(const void *record) {
  if (g_on && g_count && g_buffers < 2)
    g_frames[g_now][g_count - 1].buffers[g_buffers++] = record;
}

void FrameEnd() {
  if (!g_on || !t_drew)
    return;
  t_drew = false;
  g_last = g_count;
  g_now ^= 1;
  g_count = g_at = g_buffers = g_misses = 0;
  ++g_stats.frames;
  g_stats.nodes += g_nodes.count;
  g_stats.nodesFound += g_nodes.found;
  // The last frame's array becomes this one's; empty places end the other.
  Node *const recorded = g_nodes.now;
  for (u32 i = 0; i <= kNodesAhead; ++i)
    recorded[g_nodes.count + i] = Node{};
  g_nodes.now = const_cast<Node *>(g_nodes.last);
  g_nodes.last = recorded;
  g_nodes.lastCount = g_nodes.count;
  g_nodes.at = g_nodes.count = g_nodes.misses = g_nodes.found = 0;
  static const bool log = REXCVAR_GET(bd_frame_profile);
  const auto now = std::chrono::steady_clock::now();
  if (!log || now - g_stats.since < std::chrono::seconds(10))
    return;
  if (g_stats.draws)
    BD_INFO("[draw-prefetch] {:.0f} draws a frame, {:.1f} % where the last "
            "frame had them ({:.1f} % after a gap) | {:.0f} nodes, {:.1f} %",
            double(g_stats.draws) / double(g_stats.frames),
            100.0 * double(g_stats.found) / double(g_stats.draws),
            100.0 * double(g_stats.moved) / double(g_stats.draws),
            double(g_stats.nodes) / double(g_stats.frames),
            g_stats.nodes
                ? 100.0 * double(g_stats.nodesFound) / double(g_stats.nodes)
                : 0.0);
  g_stats = Stats{};
}

} // namespace bd::engine::draw_prefetch
