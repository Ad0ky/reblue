/**
 * @file    engine/resource_index.cpp
 * @brief   An index over the game's lists of loaded resources.
 *
 * Textures, models, motions, sounds, packs... each kind has a manager with a
 * singly linked list of what is loaded (+140 the first item; an item has its
 * next at +8, its name at +156 and the name's CRC at +160). To find a name
 * bdSoundFindCueByName (every kind's, whatever its name says) reads two cache
 * lines an item from the first one on, and to add an item the constructors
 * walk the whole list for its end. In the castle street the two were 5-12 % of
 * the Main Thread (2026-12-30).
 *
 * This keeps, for each manager, its items in list order and a table from CRC to
 * item. It follows from what the game's code does with these lists:
 *  - items are only added at the end (thirteen constructors, each of which
 *    names the item right after linking it), so the index picks new ones up
 *    from the last item it knows;
 *  - items are only taken out by sub_8217D338, the once-a-frame pass over the
 *    managers, and only when the manager's flag 16 is set: the index of that
 *    manager is then dropped and made anew at the next use;
 *  - a listed item's name never changes.
 * A hit is read again from the item before it is given out. Only the thread
 * that runs the removal pass uses the index; any other gets the game's code.
 * The first calls, and one in 256 after that, also run the game's search: one
 * other answer and the index stays off for the session (the log says so).
 *
 * @copyright Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include <atomic>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/types.h>

#include "core/logging.h"
#include "engine/anim_sample.h"

REXCVAR_DECLARE(bool, bd_frame_profile);
REXCVAR_DEFINE_BOOL(bd_resource_index, true, "Switch",
                    "Find loaded resources by name, and the end of their "
                    "lists, through an index instead of walking the lists. "
                    "The same answers; checked against the game's own search "
                    "while playing. Read at start.");

REX_EXTERN(__imp__bdSoundFindCueByName);
REX_EXTERN(__imp__sub_8217AE90);
REX_EXTERN(__imp__sub_8217D338);
REX_EXTERN(bdCrc32);
REX_EXTERN(rexcrt_strstr);
REX_EXTERN(sub_8217D050);
REX_EXTERN(sub_8212EB50);
REX_EXTERN(sub_8217B050);

namespace {

constexpr u32 kFirst = 140, kFlags = 136;                       // manager
constexpr u32 kManager = 4, kNext = 8, kItemFlags = 16, kRefs = 20; // item
constexpr u32 kPath = 28, kName = 156, kCrc = 160;

constexpr u32 kVerifyCalls = 20000;
constexpr u32 kVerifyEvery = 256;

inline u32 Ld32(const u8 *base, u32 va) {
  u32 v;
  std::memcpy(&v, base + va, 4);
  return __builtin_bswap32(v);
}
inline void St32(u8 *base, u32 va, u32 x) {
  x = __builtin_bswap32(x);
  std::memcpy(base + va, &x, 4);
}

struct Index {
  struct Item {
    u32 va;
    i32 same; // the next item with this CRC, in list order, -1 none
  };
  struct Chain {
    i32 first, last;
  };
  std::vector<Item> items;
  std::unordered_map<u32, Chain> by_crc;

  void Clear() {
    items.clear();
    by_crc.clear();
  }
};

std::unordered_map<u32, Index> g_managers;
thread_local bool t_owner = false; // this thread runs the removal pass
std::atomic<bool> g_owned{false};
bool g_off = false;      // an answer differed, or two threads run the pass
bool g_removing = false; // inside the removal pass: the list is changing
u32 g_calls = 0;

struct Stats {
  u64 finds = 0, adds = 0, rebuilds = 0, walk = 0;
  size_t longest = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
} g_stats;

bool Enabled() {
  static const bool on = REXCVAR_GET(bd_resource_index);
  return on && t_owner && !g_off && !g_removing;
}

// Check this call against the game's own walk.
bool Verify() {
  const u32 n = g_calls++;
  if (n == kVerifyCalls)
    BD_INFO("[resource-index] {} calls identical to the game's: on", n);
  return n < kVerifyCalls || n % kVerifyEvery == 0;
}

void Mismatch(const char *what, u32 manager, u32 ours, u32 game) {
  g_off = true;
  g_managers.clear();
  BD_ERROR("[resource-index] {} of manager {:08X}: {:08X}, the game's is "
           "{:08X}: off for this session",
           what, manager, ours, game);
}

// The manager's index up to the list's present end. Null when an item has no
// name yet (it is being added): the caller then walks the list as the game does.
Index *Sync(const u8 *base, u32 manager) {
  Index &x = g_managers[manager];
  const u32 first = Ld32(base, manager + kFirst);
  if (!x.items.empty() && x.items.front().va != first)
    x.Clear();
  if (x.items.empty() && first)
    ++g_stats.rebuilds;
  for (u32 va = x.items.empty() ? first : Ld32(base, x.items.back().va + kNext);
       va; va = Ld32(base, va + kNext)) {
    if (Ld32(base, va + kName) == 0)
      return nullptr;
    const i32 at = i32(x.items.size());
    x.items.push_back({va, -1});
    const auto [it, fresh] =
        x.by_crc.try_emplace(Ld32(base, va + kCrc), Index::Chain{at, at});
    if (!fresh) {
      x.items[size_t(it->second.last)].same = at;
      it->second.last = at;
    }
  }
  if (x.items.size() > g_stats.longest)
    g_stats.longest = x.items.size();
  return &x;
}

void Report() {
  static const bool on = REXCVAR_GET(bd_frame_profile);
  if (!on)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now - g_stats.since < std::chrono::seconds(10))
    return;
  if (g_stats.finds || g_stats.adds)
    BD_INFO("[resource-index] {:.0f} s: {} searches, {} items added, {} list "
            "items not walked, {} indexes made, longest list {}",
            std::chrono::duration<double>(now - g_stats.since).count(),
            g_stats.finds, g_stats.adds, g_stats.walk, g_stats.rebuilds,
            g_stats.longest);
  g_stats = Stats{};
}

} // namespace

// r3 the manager, r4 a path; r3 the first item with the name after the last
// backslash, 0 none.
REX_HOOK_RAW(bdSoundFindCueByName) {
  Index *x = Enabled() ? Sync(base, ctx.r3.u32) : nullptr;
  if (!x) {
    __imp__bdSoundFindCueByName(ctx, base);
    return;
  }
  const u32 manager = ctx.r3.u32, path = ctx.r4.u32;
  const char *const text = reinterpret_cast<const char *>(base + path);
  const char *const slash = std::strrchr(text, '\\');
  const u32 name = slash ? path + u32(slash + 1 - text) : path;

  const u32 stack = ctx.r1.u32;
  ctx.r1.u32 = stack - 112;
  ctx.r3.u64 = name;
  bdCrc32(ctx, base);
  ctx.r1.u32 = stack;
  const u32 crc = ctx.r3.u32;

  u32 found = 0;
  size_t steps = x->items.size();
  if (const auto it = x->by_crc.find(crc); it != x->by_crc.end()) {
    for (i32 at = it->second.first; at >= 0; at = x->items[size_t(at)].same) {
      const u32 va = x->items[size_t(at)].va;
      const u32 own = Ld32(base, va + kName);
      if (own && Ld32(base, va + kCrc) == crc &&
          std::strcmp(reinterpret_cast<const char *>(base + own),
                      reinterpret_cast<const char *>(base + name)) == 0) {
        found = va;
        steps = size_t(at) + 1;
        break;
      }
    }
  }
  ++g_stats.finds;
  g_stats.walk += steps;

  if (Verify()) [[unlikely]] {
    ctx.r3.u64 = manager;
    ctx.r4.u64 = path;
    __imp__bdSoundFindCueByName(ctx, base);
    if (ctx.r3.u32 != found)
      Mismatch("a search", manager, found, ctx.r3.u32);
    return;
  }
  ctx.r3.u64 = found;
}

// The texture item's constructor (r3 the new item, r4 its path, r5 a texture or
// 0), the one that showed in the profile: the game's, with the list's end from
// the index.
REX_HOOK_RAW(sub_8217AE90) {
  constexpr u32 kTextures = 0x82777064;
  constexpr u32 kItemVtable = 0x8206BF00;
  constexpr u32 kFileVtable = 0x820653AC;
  constexpr u32 kFromFile = 0x8206B194; // in the path: loaded from a file

  Index *x = Enabled() ? Sync(base, kTextures) : nullptr;
  if (!x) {
    __imp__sub_8217AE90(ctx, base);
    return;
  }
  const u32 item = ctx.r3.u32, path = ctx.r4.u32, texture = ctx.r5.u32;
  const u32 last = x->items.empty() ? 0 : x->items.back().va;
  if (Verify()) [[unlikely]] {
    u32 end = 0;
    for (u32 va = Ld32(base, kTextures + kFirst); va; va = Ld32(base, va + kNext))
      end = va;
    if (end != last) {
      Mismatch("the end", kTextures, last, end);
      __imp__sub_8217AE90(ctx, base);
      return;
    }
  }
  ++g_stats.adds;
  g_stats.walk += x->items.size();

  const u32 stack = ctx.r1.u32;
  ctx.r1.u32 = stack - 128;
  St32(base, stack - 128, stack);

  const u32 file = item + 164;
  for (u32 at : {8u, 12u, 24u, kName, kCrc, kManager, kItemFlags, kRefs})
    St32(base, item + at, 0);
  std::memset(base + item + kPath, 0, 128);
  St32(base, item, kItemVtable);
  for (u32 at : {4u, 8u, 12u, 16u})
    St32(base, file + at, 0);
  St32(base, file, kFileVtable);
  St32(base, item + 184, 0);
  St32(base, item + 188, 0);

  St32(base, last ? last + kNext : kTextures + kFirst, item);
  St32(base, item + kManager, kTextures);
  St32(base, item + kRefs, Ld32(base, item + kRefs) + 1);
  ctx.r3.u64 = item;
  ctx.r4.u64 = path;
  sub_8217D050(ctx, base); // its name and CRC

  ctx.r3.u64 = path;
  ctx.r4.u64 = kFromFile;
  rexcrt_strstr(ctx, base);
  if (ctx.r3.u32) {
    ctx.r3.u64 = file;
    ctx.r4.u64 = path;
    ctx.r5.u64 = 1;
    ctx.r6.u64 = ctx.r7.u64 = ctx.r8.u64 = ctx.r9.u64 = 0;
    sub_8212EB50(ctx, base);
  } else if (texture) {
    ctx.r3.u64 = item;
    ctx.r4.u64 = texture;
    sub_8217B050(ctx, base);
  }

  const u32 owner = Ld32(base, item + kManager);
  St32(base, owner + kFlags, Ld32(base, owner + kFlags) | 0x10002);
  St32(base, item + kItemFlags, Ld32(base, item + kItemFlags) | 0x10002);
  ctx.r3.u64 = item;
  ctx.r1.u32 = stack;
}

// The removal pass over one manager (r3).
REX_HOOK_RAW(sub_8217D338) {
  if (!t_owner) {
    if (g_owned.exchange(true)) {
      if (!g_off)
        BD_ERROR("[resource-index] two threads take resources out: off");
      g_off = true;
    }
    t_owner = true;
  }
  const u32 manager = ctx.r3.u32;
  if ((Ld32(base, manager + kFlags) & 16) == 0) { // nothing to take out
    Report();
    return;
  }
  const bool outer = g_removing;
  g_removing = true;
  __imp__sub_8217D338(ctx, base);
  g_removing = outer;
  bd::engine::pose::ResourcesRemoved();
  if (const auto it = g_managers.find(manager); it != g_managers.end())
    it->second.Clear();
}
