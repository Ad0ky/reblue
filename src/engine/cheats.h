/**
 * @file    engine/cheats.h
 * @brief   The edits behind the cheats menu. Levels, shadow ranks and
 *          accessories go through the game's own functions, so the stats that
 *          depend on them are the game's as well.
 *
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/ppc.h>
#include <rex/types.h>

#include "engine/chara.h"
#include "engine/game_tables.h"

namespace bd::engine::cheats {

// What calling an engine function takes. Main Thread, from a hook only.
struct Guest {
  PPCContext &ctx;
  u8 *base;
};

inline constexpr u32 kPlayerCount = 5;
inline constexpr u32 kEquipSlots = 5;

const char *PlayerName(u32 index);

// Empty when the character has not joined.
Player FindPlayer(u32 index);

bool InBattle();

// Full HP and MP, and knocked out no longer.
bool Restore(Player player);
u32 RestoreParty();

// How far the character is to the next level, 0..99, or -1 at the last one.
i32 ExpProgress(Guest guest, const Player &player);
bool SetExpProgress(Guest guest, Player player, i32 percent);

u32 MaxShadowRank();
bool SetShadowRank(Guest guest, Player player, CharaClass shadow, u32 rank);

// The item's count becomes this. False when every slot is taken.
bool SetItemCount(u32 id, u32 count);

enum class ItemGroup { Consumables, Growth, Accessories, Other };
ItemGroup GroupOf(const GameTables::Item &item);

// The collars the story puts on: neither offered nor replaced.
bool IsStoryAccessory(u32 id);

// Whether the equip screen would list the accessory for this slot.
bool FitsSlot(const Player &player, u32 slot, const GameTables::Item &item);

// Puts the accessory on (0 takes the slot's off) without asking for one in the
// inventory. What was worn goes back there. False when the game refuses, as it
// does two of a kind.
bool Equip(Guest guest, Player player, u32 slot, u32 id);

} // namespace bd::engine::cheats
