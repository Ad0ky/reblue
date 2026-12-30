/**
 * @file    engine/cheats.cpp
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "engine/cheats.h"

#include <algorithm>

#include <rex/hook.h>

#include "core/logging.h"
#include "core/memory_helpers.h"
#include "engine/game.h"
#include "engine/stat_breakdown.h"

REX_EXTERN(Player_RecalcParams); // (player, player's params)
REX_EXTERN(sub_823B3DD8);        // (player, level): total EXP the level takes
REX_EXTERN(sub_823B4600);        // (class, rank): total SP the rank takes
REX_EXTERN(sub_823B46E0);        // (player, class, rank): rebuild the class
                                 // record for the rank, keeping its SP
REX_EXTERN(sub_82368D00);        // (slot, accessory, player, 0): equip it and
                                 // recompute, or 0 when it may not go there

namespace bd::engine::cheats {

namespace addr {
inline constexpr u32 kMaxClassRank = 0x8276FCB4;
// What each accessory slot takes (GameTables::Item::kind), from the equip
// screen's list (sub_822E4B40).
inline constexpr u32 kSlotKinds = 0x8205D410;
} // namespace addr

namespace {

constexpr u32 kCategoryAccessory = 4;
constexpr u32 kCategoryGrowth = 3;
constexpr u32 kCategoryLastConsumable = 2;
// Magic books: they teach on pickup, so owning one does nothing by itself.
constexpr u32 kGrowthKindMagic = 2;
constexpr u32 kConsumableKinds = 4;

// The fifth slot takes these besides its own kind.
constexpr u32 kFreeSlot = 4;
constexpr u32 kFreeSlotKinds[] = {3, 5, 6};

constexpr u32 kFirstCollar = 201;
constexpr u32 kLastCollar = 204;

// Accessories one character alone wears, from the same list.
struct OwnedAccessory {
  u32 id;
  u32 player;
};
constexpr OwnedAccessory kOwned[] = {{216, 4}, {217, 2}, {218, 2}};

u32 Call(Guest g, void (*fn)(PPCContext &__restrict, u8 *), u32 r3, u32 r4 = 0,
         u32 r5 = 0, u32 r6 = 0) {
  g.ctx.r3.u64 = r3;
  g.ctx.r4.u64 = r4;
  g.ctx.r5.u64 = r5;
  g.ctx.r6.u64 = r6;
  fn(g.ctx, g.base);
  return g.ctx.r3.u32;
}

void Recalc(Guest guest, Player &player) {
  Call(guest, Player_RecalcParams, player.Address(), player.ParamsAddress());
  // Clamps to the new maxima.
  player.SetHP(player.HP());
  player.SetMP(player.MP());
}

} // namespace

const char *PlayerName(u32 index) {
  // namelist_chr: pc01 to pc05.
  constexpr const char *kNames[kPlayerCount] = {"Shu", "Jiro", "Kluke",
                                                "Marumaro", "Zola"};
  return index < kPlayerCount ? kNames[index] : "?";
}

Player FindPlayer(u32 index) {
  const u32 slotId = (index + 1) * kSlotIdStride;
  const auto entity = Game::Get().FieldPlayerEntity();
  for (const auto &list : {entity.Party(), entity.Roster()})
    for (const auto &member : list) {
      const Player player = member.Chara();
      if (player && player.SlotId() == slotId)
        return player;
    }
  return {};
}

bool InBattle() {
  return static_cast<bool>(Game::Get().BattleCameraTask());
}

bool Restore(Player player) {
  if (!player || !player.MaxHP())
    return false;
  player.ClearStatus(CharaStatus::kKnockedOut);
  return player.SetHP(player.MaxHP()) && player.SetMP(player.MaxMP());
}

u32 RestoreParty() {
  u32 count = 0;
  for (const auto &member : Game::Get().FieldPlayerEntity().Party())
    count += Restore(member.Chara()) ? 1 : 0;
  return count;
}

i32 ExpProgress(Guest guest, const Player &player) {
  const u32 level = player.Level();
  const u32 low = Call(guest, sub_823B3DD8, player.Address(), level);
  const u32 high = Call(guest, sub_823B3DD8, player.Address(), level + 1);
  if (high <= low)
    return -1;
  const u32 exp = std::max(player.Exp(), low);
  return static_cast<i32>(
      std::min<u64>(u64(exp - low) * 100 / (high - low), 99));
}

bool SetExpProgress(Guest guest, Player player, i32 percent) {
  const u32 level = player.Level();
  const u32 low = Call(guest, sub_823B3DD8, player.Address(), level);
  const u32 high = Call(guest, sub_823B3DD8, player.Address(), level + 1);
  if (high <= low)
    return false;
  // Rounded up so it reads back as the percentage asked for, and never the
  // next level's own total.
  const u64 part =
      (u64(high - low) * static_cast<u32>(std::clamp(percent, 0, 99)) + 99) /
      100;
  const u32 exp = low + static_cast<u32>(std::min<u64>(part, high - low - 1));
  BD_INFO("[cheats] {} exp {} -> {} (level {}: {} to {})",
          PlayerName(player.SlotIndex()), player.Exp(), exp, level, low, high);
  return player.SetExp(exp);
}

u32 MaxShadowRank() {
  const u32 max = mem::try_load<u32>(addr::kMaxClassRank);
  return max >= 1 && max <= 99 ? max : 99;
}

bool SetShadowRank(Guest guest, Player player, CharaClass shadow, u32 rank) {
  // The rebuild belongs to the tables the released game uses. With the older
  // ones a record is only ever raised, a rank at a time.
  if (!player.IsClassUnlocked(shadow) ||
      !StatBreakdown::For(player).UsesNewTables())
    return false;
  rank = std::clamp<u32>(rank, 1, MaxShadowRank());
  const u32 classId = static_cast<u32>(shadow);
  const u32 before = player.ClassRank(shadow);
  const u32 sp = Call(guest, sub_823B4600, classId, rank);
  // As a rank-raising item does it (sub_82368680): the SP first, since the
  // rebuild keeps it.
  if (!player.SetClassSP(shadow, sp))
    return false;
  Call(guest, sub_823B46E0, player.Address(), classId, rank);
  Recalc(guest, player);
  BD_INFO("[cheats] {} {} rank {} -> {} (sp {})",
          PlayerName(player.SlotIndex()), ToString(shadow), before,
          player.ClassRank(shadow), sp);
  return player.ClassRank(shadow) == rank;
}

bool SetItemCount(u32 id, u32 count) {
  auto items = Game::Get().ItemSaveData();
  if (!items || !id)
    return false;
  size_t slot = items.SlotCount();
  size_t empty = items.SlotCount();
  for (size_t i = 0; i < items.SlotCount(); ++i) {
    const u32 held = items.At(i).id;
    if (held == id) {
      slot = i;
      break;
    }
    if (!held && empty == items.SlotCount())
      empty = i;
  }
  if (slot == items.SlotCount())
    slot = empty;
  return slot != items.SlotCount() && items.SetAt(slot, id, count);
}

ItemGroup GroupOf(const GameTables::Item &item) {
  if (item.category == kCategoryAccessory)
    return IsStoryAccessory(item.id) ? ItemGroup::Other
                                     : ItemGroup::Accessories;
  if (item.category == kCategoryGrowth)
    return item.kind == kGrowthKindMagic ? ItemGroup::Other
                                         : ItemGroup::Growth;
  if (item.category <= kCategoryLastConsumable && item.kind < kConsumableKinds)
    return ItemGroup::Consumables;
  return ItemGroup::Other;
}

bool IsStoryAccessory(u32 id) {
  return id >= kFirstCollar && id <= kLastCollar;
}

bool FitsSlot(const Player &player, u32 slot, const GameTables::Item &item) {
  if (GroupOf(item) != ItemGroup::Accessories || slot >= kEquipSlots)
    return false;
  for (const OwnedAccessory &owned : kOwned)
    if (owned.id == item.id && owned.player != player.SlotIndex())
      return false;
  if (item.kind == mem::try_load<u32>(addr::kSlotKinds + slot * 4, ~0u))
    return true;
  return slot == kFreeSlot &&
         std::find(std::begin(kFreeSlotKinds), std::end(kFreeSlotKinds),
                   item.kind) != std::end(kFreeSlotKinds);
}

bool Equip(Guest guest, Player player, u32 slot, u32 id) {
  if (!player || slot >= kEquipSlots || IsStoryAccessory(id))
    return false;
  const u32 worn = player.Equipment(slot);
  if (IsStoryAccessory(worn))
    return false;
  if (worn == id)
    return true;
  if (!Call(guest, sub_82368D00, slot, id, player.Address(), 0))
    return false;
  player.SetHP(player.HP());
  player.SetMP(player.MP());
  if (worn) {
    const auto items = Game::Get().ItemSaveData();
    u32 held = 0;
    for (size_t i = 0; i < items.SlotCount(); ++i)
      if (items.At(i).id == worn)
        held = items.At(i).count;
    SetItemCount(worn, held + 1);
  }
  BD_INFO("[cheats] {} slot {}: accessory {} -> {}",
          PlayerName(player.SlotIndex()), slot, worn, id);
  return player.Equipment(slot) == id;
}

} // namespace bd::engine::cheats
