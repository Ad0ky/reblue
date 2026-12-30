/**
 * @file    ui/cheat_overlay.h
 * @brief   Draws the cheats menu and the fast-forward sign.
 *
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/ui/imgui_dialog.h>

struct ImGuiIO;

namespace rex::ui {
class ImGuiDrawer;
} // namespace rex::ui

namespace bd::ui {

class CheatOverlay final : public rex::ui::ImGuiDialog {
public:
  explicit CheatOverlay(rex::ui::ImGuiDrawer *drawer);
  ~CheatOverlay();

protected:
  void OnDraw(ImGuiIO &io) override;
};

} // namespace bd::ui
