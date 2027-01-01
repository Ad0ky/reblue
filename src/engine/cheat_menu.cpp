/**
 * @file    engine/cheat_menu.cpp
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "engine/cheat_menu.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <utility>

#include <rex/cvar.h>

#include "core/i18n.h"
#include "core/logging.h"
#include "engine/cutscene_pause.h"
#include "engine/fast_forward.h"
#include "engine/game.h"
#include "engine/input/input_sources.h"
#include "engine/sofdec_player.h"
#include "platform/platform.h"

REXCVAR_DEFINE_BOOL(bd_cheats, true, "Cheats",
                    "L3 + R3 opens the cheats menu.");

namespace bd::engine {

namespace {

// The pad block's held word (engine/input/input_sources.cpp).
constexpr u32 kUp = (1u << 0) | 0x10000u;
constexpr u32 kDown = (1u << 1) | 0x20000u;
constexpr u32 kLeft = (1u << 2) | 0x80000u;
constexpr u32 kRight = (1u << 3) | 0x40000u;
constexpr u32 kL3 = 1u << 6;
constexpr u32 kR3 = 1u << 7;
constexpr u32 kA = 1u << 8;
constexpr u32 kB = 1u << 9;
constexpr u32 kMinus = 1u << 5;
constexpr u32 kLB = 0x2000u;
constexpr u32 kRB = 0x1000u;
constexpr u32 kNav = kUp | kDown | kLeft | kRight;
constexpr u32 kButtons = kNav | kL3 | kR3 | kA | kB | kLB | kRB;

constexpr double kRepeatDelay = 0.40;
constexpr double kRepeatEvery = 0.07;

constexpr u32 kGoldStep = 100000;
constexpr u32 kGoldSet = 9999999;
constexpr u32 kQuantities[] = {1, 10, 50, 99};
constexpr cheats::ItemGroup kGroups[] = {cheats::ItemGroup::Consumables,
                                         cheats::ItemGroup::Growth,
                                         cheats::ItemGroup::Accessories};
constexpr const char *kGroupKeys[] = {"cheats.group.consumables",
                                      "cheats.group.growth",
                                      "cheats.group.accessories"};
constexpr const char *kShadowKeys[kCharaClassCount] = {
    "cheats.shadow.white_magic",   "cheats.shadow.black_magic",
    "cheats.shadow.support_magic", "cheats.shadow.barrier_magic",
    "cheats.shadow.sword_master",  "cheats.shadow.monk",
    "cheats.shadow.guardian",      "cheats.shadow.assassin",
    "cheats.shadow.generalist"};

double Now() {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

int Wrap(int value, int count) {
  return count > 0 ? (value % count + count) % count : 0;
}

u32 FastForwardBit() {
  switch (fast_forward::TheButton()) {
  case fast_forward::Button::R3:
    return kR3;
  case fast_forward::Button::Minus:
    return kMinus;
  case fast_forward::Button::L3:
    break;
  }
  return kL3;
}

std::string OnOff(bool on) { return i18n::Text(on ? "opt.on" : "opt.off"); }

// 9999999 -> 9,999,999
std::string Grouped(u32 value) {
  std::string out = std::to_string(value);
  for (int i = static_cast<int>(out.size()) - 3; i > 0; i -= 3)
    out.insert(static_cast<size_t>(i), ",");
  return out;
}

} // namespace

CheatMenu &CheatMenu::Get() {
  static CheatMenu instance;
  return instance;
}

bool CheatMenu::Poll(PPCContext &ctx, u8 *base) {
  const u32 held = InputSources::Get().PadHeld();
  const u32 pressed = held & ~previous_;
  previous_ = held;

  const auto &pause = CutscenePause::Get();
  const bool busy = SofdecPlayer::Playing() || pause.Active();
  // Both sticks together are the menu's.
  const bool both = (held & kL3) && (held & kR3);
  fast_forward::Sample((held & FastForwardBit()) != 0 && !both,
                       !open_ && !busy);

  if (!open_) {
    if (draining_) {
      draining_ = (held & kButtons) != 0;
      return true;
    }
    // A movie cannot be held, and loading goes on by itself.
    if (!both || !(pressed & (kL3 | kR3)))
      return false;
    const char *refusal = !REXCVAR_GET(bd_cheats)          ? "bd_cheats is off"
                          : SofdecPlayer::Playing()        ? "a movie plays"
                          : pause.Active()                 ? "a scene is paused"
                          : Game::Get().LoadingScreenUp()  ? "loading"
                                                           : nullptr;
    if (refusal) {
      BD_INFO("[cheats] menu not opened: {}", refusal);
      return false;
    }
    BD_INFO("[cheats] menu opened");
  }

  // The edits call engine functions, which leave their result in r3.
  const auto r3 = ctx.r3;
  cheats::Guest guest{ctx, base};
  guest_ = &guest;
  if (!open_)
    Open();
  else
    Handle(pressed | Repeating(held));
  guest_ = nullptr;
  ctx.r3 = r3;
  return true;
}

void CheatMenu::Open() {
  open_ = true;
  fast_forward::Sample(false, false);
  picking_ = false;
  question_.clear();
  status_.clear();
  repeatAt_ = 0.0;
  items_ = GameTables::Get().Items();
  CutscenePause::Get().HoldForMenu(true);
  LoadTargets();
  Build();
}

void CheatMenu::Close() {
  open_ = false;
  draining_ = true;
  rows_.clear();
  CutscenePause::Get().HoldForMenu(false);
  if (std::exchange(dirtyConfig_, false))
    rex::cvar::SaveConfig(bd::platform::ConfigFilePath());
  Publish();
}

u32 CheatMenu::Repeating(u32 held) {
  const double now = Now();
  if (!(held & kNav)) {
    repeatAt_ = 0.0;
    return 0;
  }
  if (repeatAt_ == 0.0) {
    repeatAt_ = now + kRepeatDelay;
    return 0;
  }
  if (now < repeatAt_)
    return 0;
  repeatAt_ = now + kRepeatEvery;
  return held & kNav;
}

void CheatMenu::Handle(u32 pressed) {
  if (!pressed)
    return;

  if (!question_.empty()) {
    if (pressed & (kLeft | kRight)) {
      yes_ = !yes_;
    } else if (pressed & (kA | kB)) {
      const bool yes = yes_ && (pressed & kA);
      const auto action = std::exchange(onYes_, nullptr);
      question_.clear();
      if (yes && action)
        action();
    }
    Build();
    return;
  }

  if (((pressed & kL3) || (pressed & kR3)) &&
      (previous_ & (kL3 | kR3)) == (kL3 | kR3)) {
    Close();
    return;
  }
  if (pressed & kB) {
    if (!picking_) {
      Close();
      return;
    }
    picking_ = false;
    status_.clear();
  } else if (pressed & (kLB | kRB)) {
    tab_ = Wrap(tab_ + ((pressed & kRB) ? 1 : -1), kTabCount);
    picking_ = false;
    status_.clear();
  } else if (pressed & (kUp | kDown)) {
    int &cursor = Cursor();
    cursor = Wrap(cursor + ((pressed & kDown) ? 1 : -1),
                  static_cast<int>(rows_.size()));
  } else if (const int cursor = Cursor();
             cursor >= 0 && cursor < static_cast<int>(rows_.size())) {
    // Copied: the action may rebuild the rows it is part of.
    const Row row = rows_[static_cast<size_t>(cursor)];
    if ((pressed & (kLeft | kRight)) && row.step)
      row.step((pressed & kRight) ? 1 : -1);
    else if ((pressed & kA) && row.accept)
      row.accept();
    else if ((pressed & kA) && row.step)
      row.step(1);
  }
  Build();
}

CheatMenu::Row &CheatMenu::Add(std::string label, std::string value) {
  Row &row = rows_.emplace_back();
  row.line.label = std::move(label);
  row.line.value = std::move(value);
  return row;
}

bool CheatMenu::CanEdit(bool notInBattle) {
  const char *refusal = nullptr;
  if (!edits_)
    refusal = "cheats.status.edits_off";
  else if (!Game::Get().ItemSaveData() || !cheats::FindPlayer(0))
    refusal = "cheats.status.no_game";
  else if (notInBattle && cheats::InBattle())
    refusal = "cheats.status.in_battle";
  if (refusal)
    status_ = i18n::Text(refusal);
  return !refusal;
}

void CheatMenu::Ask(std::string question, std::function<void()> yes) {
  question_ = std::move(question);
  onYes_ = std::move(yes);
  yes_ = false;
  status_.clear();
}

std::string CheatMenu::ItemName(u32 id) const {
  if (!id)
    return i18n::Text("cheats.nothing");
  for (const auto &item : items_)
    if (item.id == id)
      return item.name;
  return "#" + std::to_string(id);
}

void CheatMenu::LoadTargets() {
  const Player player = cheats::FindPlayer(player_);
  exp_ = player ? std::max(cheats::ExpProgress(*guest_, player), 0) : 0;
  for (u32 i = 0; i < kCharaClassCount; ++i)
    ranks_[i] = static_cast<i32>(
        std::max(player.ClassRank(static_cast<CharaClass>(i)), 1u));
}

void CheatMenu::Build() {
  if (!open_)
    return;
  rows_.clear();
  switch (tab_) {
  case kCharacters:
    BuildCharacters();
    break;
  case kInventory:
    BuildInventory();
    break;
  case kEquipment:
    BuildEquipment();
    break;
  default:
    BuildQuick();
    break;
  }
  int &cursor = Cursor();
  const int count = static_cast<int>(rows_.size());
  cursor = std::clamp(cursor, 0, std::max(count - 1, 0));
  first_ = std::clamp(first_, cursor - kVisibleRows + 1, cursor);
  first_ = std::clamp(first_, 0, std::max(count - kVisibleRows, 0));
  Publish();
}

void CheatMenu::BuildQuick() {
  {
    Row &row = Add(i18n::Text("cheats.fast_forward"),
                   OnOff(fast_forward::Enabled()));
    row.step = [this](int) {
      fast_forward::SetEnabled(!fast_forward::Enabled());
      dirtyConfig_ = true;
    };
  }
  {
    constexpr const char *kButtonKeys[fast_forward::kButtonCount] = {
        "cheats.button.l3", "cheats.button.r3", "cheats.button.minus"};
    const int button = static_cast<int>(fast_forward::TheButton());
    Row &row = Add(i18n::Text("cheats.fast_forward_button"),
                   i18n::Text(kButtonKeys[button]));
    row.step = [this, button](int direction) {
      fast_forward::SetButton(static_cast<fast_forward::Button>(
          Wrap(button + direction, fast_forward::kButtonCount)));
      dirtyConfig_ = true;
    };
  }
  {
    Row &row = Add(i18n::Text("cheats.fast_forward_mode"),
                   i18n::Text(fast_forward::ToggleMode()
                                  ? "cheats.mode.toggle"
                                  : "cheats.mode.hold"));
    row.step = [this](int) {
      fast_forward::SetToggleMode(!fast_forward::ToggleMode());
      dirtyConfig_ = true;
    };
  }
  {
    Row &row = Add(i18n::Text("cheats.fast_forward_rate"),
                   std::to_string(fast_forward::Rate()) + "x");
    row.step = [this](int direction) {
      const auto &rates = fast_forward::kRates;
      const int count = static_cast<int>(std::size(rates));
      const int at = static_cast<int>(
          std::find(std::begin(rates), std::end(rates), fast_forward::Rate()) -
          std::begin(rates));
      fast_forward::SetRate(rates[Wrap(at + direction, count)]);
      dirtyConfig_ = true;
    };
  }
  {
    Row &row = Add(i18n::Text("cheats.memory_edits"), OnOff(edits_));
    row.step = [this](int) {
      if (edits_) {
        edits_ = false;
        status_.clear();
        return;
      }
      Ask(i18n::Text("cheats.ask.edits"), [this] { edits_ = true; });
    };
  }
  const auto gold = [this](u32 value) {
    if (!CanEdit(false))
      return;
    auto items = Game::Get().ItemSaveData();
    items.SetGold(value);
    status_ = i18n::Fmt("cheats.status.gold", Grouped(items.Gold()));
  };
  const u32 held = Game::Get().ItemSaveData().Gold();
  {
    Row &row = Add(i18n::Text("cheats.gold_add"), Grouped(held));
    row.line.enabled = edits_;
    row.accept = [gold, held] { gold(held + kGoldStep); };
  }
  {
    Row &row = Add(i18n::Text("cheats.gold_set"));
    row.line.enabled = edits_;
    row.accept = [gold] { gold(kGoldSet); };
  }
  {
    Row &row = Add(i18n::Text("cheats.heal_party"));
    row.line.enabled = edits_ && !cheats::InBattle();
    row.accept = [this] {
      if (!CanEdit(true))
        return;
      const u32 count = cheats::RestoreParty();
      status_ = i18n::Fmt("cheats.status.healed", count);
    };
  }
}

void CheatMenu::AddCharacterRow() {
  Row &row = Add(i18n::Text("cheats.character"), cheats::PlayerName(player_));
  row.step = [this](int direction) {
    player_ = static_cast<u32>(Wrap(static_cast<int>(player_) + direction,
                                    static_cast<int>(cheats::kPlayerCount)));
    status_.clear();
    LoadTargets();
  };
}

void CheatMenu::BuildCharacters() {
  AddCharacterRow();
  const Player player = cheats::FindPlayer(player_);
  if (!player) {
    Add(i18n::Text("cheats.not_joined")).line.enabled = false;
    return;
  }
  const bool editable = edits_ && !cheats::InBattle();
  {
    Row &row =
        Add(i18n::Text("cheats.restore"),
            i18n::Fmt("cheats.hp_mp", player.HP(), player.MaxHP(), player.MP(),
                      player.MaxMP()));
    row.line.enabled = editable;
    row.accept = [this, player] {
      if (CanEdit(true) && cheats::Restore(player))
        status_ = i18n::Text("cheats.status.done");
    };
  }
  {
    const i32 progress = cheats::ExpProgress(*guest_, player);
    const u32 level = player.Level();
    Row &row = Add(i18n::Fmt("cheats.exp", level, std::max(progress, 0)),
                   progress < 0 ? i18n::Text("cheats.max_level")
                                : std::to_string(exp_) + "%");
    row.line.enabled = editable && progress >= 0;
    if (progress >= 0) {
      row.step = [this](int direction) { exp_ = Wrap(exp_ + direction, 100); };
      row.accept = [this, player] {
        if (!CanEdit(true))
          return;
        status_ = i18n::Text(cheats::SetExpProgress(*guest_, player, exp_)
                                 ? "cheats.status.done"
                                 : "cheats.status.refused");
        LoadTargets();
      };
    }
  }
  const int max = static_cast<int>(cheats::MaxShadowRank());
  for (u32 i = 0; i < kCharaClassCount; ++i) {
    const auto shadow = static_cast<CharaClass>(i);
    if (!player.IsClassUnlocked(shadow))
      continue;
    const u32 rank = player.ClassRank(shadow);
    Row &row = Add(i18n::Fmt("cheats.shadow_rank", i18n::Text(kShadowKeys[i]),
                             rank),
                   std::to_string(ranks_[i]));
    row.line.enabled = editable;
    row.step = [this, i, max](int direction) {
      ranks_[i] = Wrap(ranks_[i] - 1 + direction, max) + 1;
    };
    row.accept = [this, i, shadow, player] {
      if (!CanEdit(true))
        return;
      status_ = i18n::Text(cheats::SetShadowRank(*guest_, player, shadow,
                                                 static_cast<u32>(ranks_[i]))
                               ? "cheats.status.done"
                               : "cheats.status.refused");
      LoadTargets();
    };
  }
}

void CheatMenu::BuildInventory() {
  {
    Row &row =
        Add(i18n::Text("cheats.item_group"), i18n::Text(kGroupKeys[group_]));
    row.step = [this](int direction) {
      group_ = Wrap(group_ + direction, static_cast<int>(std::size(kGroups)));
      status_.clear();
    };
  }
  const u32 quantity = kQuantities[quantity_];
  {
    Row &row = Add(i18n::Text("cheats.quantity"), std::to_string(quantity));
    row.step = [this](int direction) {
      quantity_ =
          Wrap(quantity_ + direction, static_cast<int>(std::size(kQuantities)));
    };
  }
  const cheats::ItemGroup group = kGroups[group_];
  {
    Row &row = Add(i18n::Fmt("cheats.set_all", quantity));
    row.line.enabled = edits_;
    row.accept = [this, group, quantity] {
      if (!CanEdit(false))
        return;
      Ask(i18n::Fmt("cheats.ask.set_all", quantity), [this, group, quantity] {
        u32 count = 0;
        for (const auto &item : items_)
          if (cheats::GroupOf(item) == group)
            count += cheats::SetItemCount(item.id, quantity) ? 1 : 0;
        BD_INFO("[cheats] {} items set to {}", count, quantity);
        status_ = i18n::Fmt("cheats.status.items", count);
      });
    };
  }

  const auto held = Game::Get().ItemSaveData();
  std::vector<std::pair<u32, u32>> counts;
  for (size_t i = 0; i < held.SlotCount(); ++i)
    if (const auto item = held.At(i); item.id)
      counts.emplace_back(item.id, item.count);
  std::sort(counts.begin(), counts.end());

  for (const auto &item : items_) {
    if (cheats::GroupOf(item) != group)
      continue;
    const auto at = std::lower_bound(counts.begin(), counts.end(),
                                     std::pair<u32, u32>{item.id, 0});
    const u32 count =
        at != counts.end() && at->first == item.id ? at->second : 0;
    Row &row = Add(item.name, count ? "x" + std::to_string(count) : "-");
    row.line.enabled = edits_;
    row.accept = [this, id = item.id, name = item.name, quantity] {
      if (!CanEdit(false))
        return;
      status_ = cheats::SetItemCount(id, quantity)
                    ? i18n::Fmt("cheats.status.item", name, quantity)
                    : i18n::Text("cheats.status.refused");
    };
  }
}

void CheatMenu::BuildEquipment() {
  const Player player = cheats::FindPlayer(player_);
  if (picking_ && player) {
    BuildAccessories(player);
    return;
  }
  picking_ = false;
  AddCharacterRow();
  if (!player) {
    Add(i18n::Text("cheats.not_joined")).line.enabled = false;
    return;
  }
  const u32 slots = std::min(player.EquipCount(), cheats::kEquipSlots);
  for (u32 slot = 0; slot < slots; ++slot) {
    const u32 worn = player.Equipment(slot);
    const bool locked = cheats::IsStoryAccessory(worn);
    Row &row = Add(i18n::Fmt("cheats.slot", slot + 1), ItemName(worn));
    row.line.enabled = edits_ && !locked && !cheats::InBattle();
    row.accept = [this, slot, locked] {
      if (!CanEdit(true))
        return;
      if (locked) {
        status_ = i18n::Text("cheats.status.story");
        return;
      }
      slot_ = slot;
      picking_ = true;
      cursor_[kTabCount] = 0;
      first_ = 0;
      status_.clear();
    };
  }
}

void CheatMenu::BuildAccessories(Player player) {
  const auto add = [this, player](u32 id, std::string name) {
    Row &row = Add(std::move(name));
    if (player.Equipment(slot_) == id)
      row.line.value = i18n::Text("cheats.worn");
    row.accept = [this, player, id] {
      if (!CanEdit(true))
        return;
      const bool ok = cheats::Equip(*guest_, player, slot_, id);
      status_ = i18n::Text(ok ? "cheats.status.done" : "cheats.status.no_fit");
      picking_ = !ok;
    };
  };
  add(0, i18n::Text("cheats.nothing"));
  for (const auto &item : items_)
    if (cheats::FitsSlot(player, slot_, item))
      add(item.id, item.name);
}

void CheatMenu::Publish() {
  Snapshot view;
  view.open = open_;
  if (open_) {
    view.tab = tab_;
    view.tabs = {i18n::Text("cheats.tab.quick"),
                 i18n::Text("cheats.tab.characters"),
                 i18n::Text("cheats.tab.inventory"),
                 i18n::Text("cheats.tab.equipment")};
    if (picking_)
      view.title =
          std::string(cheats::PlayerName(player_)) + " - " +
          i18n::Fmt("cheats.slot", slot_ + 1);
    view.total = static_cast<int>(rows_.size());
    view.first = first_;
    view.cursor = Cursor() - first_;
    const int last = std::min(first_ + kVisibleRows, view.total);
    for (int i = first_; i < last; ++i) {
      Line line = rows_[static_cast<size_t>(i)].line;
      line.adjustable =
          static_cast<bool>(rows_[static_cast<size_t>(i)].step);
      view.lines.push_back(std::move(line));
    }
    view.status = status_;
    view.question = question_;
    view.yes = yes_;
  }
  const std::lock_guard lock(mutex_);
  snapshot_ = std::move(view);
}

CheatMenu::Snapshot CheatMenu::View() const {
  const std::lock_guard lock(mutex_);
  return snapshot_;
}

} // namespace bd::engine
