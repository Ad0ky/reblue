/**
 * @file    engine/cheat_menu.h
 * @brief   The cheats menu (L3 + R3): its pages, its input, and the copy of
 *          it the overlay draws.
 *
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include <rex/ppc.h>
#include <rex/types.h>

#include "engine/cheats.h"

namespace bd::engine {

// Lives on the Main Thread: the pad poll drives it and every edit happens
// there, with the game standing still. The overlay reads View() from the UI
// thread.
class CheatMenu {
public:
  static constexpr int kVisibleRows = 11;

  struct Line {
    std::string label;
    std::string value;
    bool adjustable = false; // left and right change the value
    bool enabled = true;
  };

  struct Snapshot {
    bool open = false;
    int tab = 0;
    std::vector<std::string> tabs;
    std::string title;       // of a list opened from a page, else empty
    std::vector<Line> lines; // the visible ones
    int cursor = 0;          // within lines
    int first = 0;           // index of lines[0]
    int total = 0;
    std::string status;
    std::string question; // non-empty while a confirmation is up
    bool yes = false;
  };

  static CheatMenu &Get();

  // From the pad poll, after the pad was sampled. True while the menu takes
  // the game's input.
  bool Poll(PPCContext &ctx, u8 *base);

  Snapshot View() const;

private:
  enum Tab { kQuick, kCharacters, kInventory, kEquipment, kTabCount };

  struct Row {
    Line line;
    std::function<void(int)> step;  // -1 or +1
    std::function<void()> accept;
  };

  CheatMenu() = default;

  void Open();
  void Close();
  void Handle(u32 pressed);
  u32 Repeating(u32 held);

  void Build();
  void BuildQuick();
  void BuildCharacters();
  void BuildInventory();
  void BuildEquipment();
  void BuildAccessories(Player player);
  void Publish();

  Row &Add(std::string label, std::string value = {});
  void AddCharacterRow();
  void LoadTargets(); // the values the character page starts from
  bool CanEdit(bool notInBattle);
  void Ask(std::string question, std::function<void()> yes);
  std::string ItemName(u32 id) const;
  int &Cursor() { return cursor_[picking_ ? kTabCount : tab_]; }

  bool open_ = false;
  bool draining_ = false; // closed, waiting for its buttons to be let go
  bool dirtyConfig_ = false;
  bool edits_ = false; // memory edits allowed: this session only
  u32 previous_ = 0;
  double repeatAt_ = 0.0;

  int tab_ = kQuick;
  int cursor_[kTabCount + 1] = {};
  int first_ = 0;
  std::vector<Row> rows_;
  std::vector<GameTables::Item> items_;
  std::string status_;
  std::string question_;
  std::function<void()> onYes_;
  bool yes_ = false;

  u32 player_ = 0;
  i32 exp_ = 0;
  i32 ranks_[kCharaClassCount] = {};
  int group_ = 0;
  int quantity_ = 3;
  bool picking_ = false;
  u32 slot_ = 0;

  cheats::Guest *guest_ = nullptr;

  mutable std::mutex mutex_;
  Snapshot snapshot_;
};

} // namespace bd::engine
