/**
 * @file    ui/cheat_overlay.cpp
 * @copyright Copyright (c) 2026 Ad0ky
 *            All rights reserved.
 * @license   BSD 3-Clause License
 *            See LICENSE file in the project root for full license text.
 */
#include "ui/cheat_overlay.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <string>

#include <imgui.h>
#include <rex/types.h>

#include "core/i18n.h"
#include "engine/cheat_menu.h"
#include "engine/fast_forward.h"
#include "ui/pause_overlay.h"

namespace bd::ui {

namespace {

using bd::engine::CheatMenu;

// In a 1280x720 canvas.
constexpr float kCanvasW = 1280.0f;
constexpr float kCanvasH = 720.0f;
constexpr float kBoxW = 1000.0f;
constexpr float kPad = 28.0f;
constexpr float kTabH = 52.0f;
constexpr float kRowH = 42.0f;
constexpr float kFootH = 84.0f;
constexpr float kBoxH =
    kPad + kTabH + kRowH * CheatMenu::kVisibleRows + kFootH;
constexpr float kText = 26.0f;
constexpr float kSmall = 20.0f;

constexpr ImU32 kWindow = IM_COL32(0, 0, 0, 216);
constexpr ImU32 kEdge = IM_COL32(192, 192, 192, 255);
constexpr ImU32 kSelected = IM_COL32(64, 112, 200, 200);
constexpr ImU32 kTrack = IM_COL32(255, 255, 255, 40);
constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kDim = IM_COL32(255, 255, 255, 110);
constexpr ImU32 kStatus = IM_COL32(255, 220, 120, 255);
constexpr ImU32 kShadow = IM_COL32(0, 0, 0, 200);

class Canvas {
public:
  explicit Canvas(const ImGuiIO &io)
      : dl_(ImGui::GetForegroundDrawList()),
        font_(PauseOverlay::Font() ? PauseOverlay::Font() : ImGui::GetFont()),
        scale_(std::min(io.DisplaySize.x / kCanvasW,
                        io.DisplaySize.y / kCanvasH)),
        x_((io.DisplaySize.x - kCanvasW * scale_) * 0.5f),
        y_((io.DisplaySize.y - kCanvasH * scale_) * 0.5f) {}

  void Fill(float x, float y, float w, float h, ImU32 color) {
    dl_->AddRectFilled(At(x, y), At(x + w, y + h), color);
  }
  void Frame(float x, float y, float w, float h) {
    dl_->AddRect(At(x, y), At(x + w, y + h), kEdge, 0.0f, 0, 2.0f * scale_);
  }
  float Width(const std::string &text, float size) const {
    return font_
               ->CalcTextSizeA(size * scale_, FLT_MAX, 0.0f, text.c_str())
               .x /
           scale_;
  }
  void Text(float x, float y, float size, ImU32 color,
            const std::string &text) {
    dl_->AddText(font_, size * scale_, At(x, y), color, text.c_str());
  }
  void TextRight(float x, float y, float size, ImU32 color,
                 const std::string &text) {
    Text(x - Width(text, size), y, size, color, text);
  }
  void TextCentered(float x, float y, float size, ImU32 color,
                    const std::string &text) {
    Text(x - Width(text, size) * 0.5f, y, size, color, text);
  }

private:
  ImVec2 At(float x, float y) const {
    return ImVec2(x_ + x * scale_, y_ + y * scale_);
  }

  ImDrawList *dl_;
  ImFont *font_;
  float scale_;
  float x_;
  float y_;
};

void DrawQuestion(Canvas &canvas, const CheatMenu::Snapshot &view) {
  constexpr float kW = 900.0f;
  constexpr float kH = 170.0f;
  constexpr float kX = (kCanvasW - kW) * 0.5f;
  constexpr float kY = (kCanvasH - kH) * 0.5f;
  canvas.Fill(kX, kY, kW, kH, IM_COL32(0, 0, 0, 244));
  canvas.Frame(kX, kY, kW, kH);
  // Long questions shrink to one line.
  const float width = canvas.Width(view.question, kText);
  const float size = std::min(kText, kText * (kW - 40.0f) / width);
  canvas.TextCentered(kCanvasW * 0.5f, kY + 32.0f, size, kWhite,
                      view.question);
  constexpr float kButtonW = 200.0f;
  const struct {
    float x;
    const char *key;
    bool selected;
  } buttons[] = {{kCanvasW * 0.5f - kButtonW - 20.0f, "cheats.cancel",
                  !view.yes},
                 {kCanvasW * 0.5f + 20.0f, "common.yes", view.yes}};
  for (const auto &button : buttons) {
    canvas.Fill(button.x, kY + 96.0f, kButtonW, 46.0f,
                button.selected ? kSelected : kTrack);
    canvas.TextCentered(button.x + kButtonW * 0.5f, kY + 105.0f, kText, kWhite,
                        i18n::Text(button.key));
  }
}

void DrawMenu(Canvas &canvas, const CheatMenu::Snapshot &view) {
  constexpr float kX = (kCanvasW - kBoxW) * 0.5f;
  constexpr float kY = (kCanvasH - kBoxH) * 0.5f;
  constexpr float kLeft = kX + kPad;
  constexpr float kRight = kX + kBoxW - kPad;
  canvas.Fill(kX, kY, kBoxW, kBoxH, kWindow);
  canvas.Frame(kX, kY, kBoxW, kBoxH);

  float y = kY + kPad * 0.6f;
  if (!view.title.empty()) {
    canvas.Text(kLeft, y, kText, kWhite, view.title);
  } else if (!view.tabs.empty()) {
    const float w = (kRight - kLeft) / static_cast<float>(view.tabs.size());
    for (size_t i = 0; i < view.tabs.size(); ++i) {
      const bool selected = static_cast<int>(i) == view.tab;
      const float x = kLeft + w * static_cast<float>(i);
      if (selected)
        canvas.Fill(x, y - 5.0f, w, 40.0f, kSelected);
      canvas.TextCentered(x + w * 0.5f, y, kText, selected ? kWhite : kDim,
                          view.tabs[i]);
    }
  }

  y = kY + kPad + kTabH - 10.0f;
  const float top = y;
  for (size_t i = 0; i < view.lines.size(); ++i, y += kRowH) {
    const CheatMenu::Line &line = view.lines[i];
    const bool selected = static_cast<int>(i) == view.cursor;
    if (selected)
      canvas.Fill(kLeft - 8.0f, y, kRight - kLeft + 4.0f, kRowH - 2.0f,
                  kSelected);
    const ImU32 color = line.enabled ? kWhite : kDim;
    canvas.Text(kLeft, y + 6.0f, kText, color, line.label);
    if (!line.value.empty())
      canvas.TextRight(kRight - 16.0f, y + 6.0f, kText, color,
                       line.adjustable ? "<  " + line.value + "  >"
                                       : line.value);
  }
  if (view.total > CheatMenu::kVisibleRows) {
    constexpr float kTrackH = kRowH * CheatMenu::kVisibleRows;
    const float total = static_cast<float>(view.total);
    canvas.Fill(kRight + 4.0f, top, 6.0f, kTrackH, kTrack);
    canvas.Fill(kRight + 4.0f,
                top + kTrackH * static_cast<float>(view.first) / total, 6.0f,
                kTrackH * CheatMenu::kVisibleRows / total, kEdge);
  }

  y = kY + kBoxH - kFootH + 12.0f;
  if (!view.status.empty())
    canvas.Text(kLeft, y, kSmall, kStatus, view.status);
  canvas.Text(kLeft, y + 32.0f, kSmall, kDim, i18n::Text("cheats.help"));

  if (!view.question.empty())
    DrawQuestion(canvas, view);
}

} // namespace

CheatOverlay::CheatOverlay(rex::ui::ImGuiDrawer *drawer)
    : rex::ui::ImGuiDialog(drawer) {}

CheatOverlay::~CheatOverlay() = default;

void CheatOverlay::OnDraw(ImGuiIO &io) {
  if (bd::engine::fast_forward::Active()) {
    // What the console manages, not what was asked for.
    char text[32];
    std::snprintf(text, sizeof(text), ">> %.1fx",
                  bd::engine::fast_forward::MeasuredSpeed());
    Canvas canvas(io);
    canvas.Text(26.0f, 22.0f, kText, kShadow, text);
    canvas.Text(24.0f, 20.0f, kText, kWhite, text);
  }
  const CheatMenu::Snapshot view = CheatMenu::Get().View();
  if (!view.open)
    return;
  Canvas canvas(io);
  DrawMenu(canvas, view);
}

} // namespace bd::ui
