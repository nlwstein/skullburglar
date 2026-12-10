// The achievement popup, drawn in the launcher's look (launcher_style.h: its fonts, palette and corner radius): a small panel at
// the top of the screen that slides in, stays a few seconds and fades out. It is built like the launcher's status cards and
// achievement rows: the same panel color, gold-edged border and gold bar, the 4-pixel corner, the unlocked mark, and the same
// text roles at the same sizes. ImGui and the launcher's style only, so the preview tool can draw it too
// (tools/launcher_preview.cpp --popup); the in-game dialog is src/achievement_toast.h.
//
// Text is drawn at the menu's own scale, never scaled down: the game bakes the launcher's fonts for the menu's scale only
// (BotsApp::OnConfigureFonts), so any other size would be a resampled bitmap and come out softer than the launcher's text.
#pragma once

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <string>

#include <imgui.h>

#include "launcher_style.h"
#include "ui_scale.h"

namespace bots::setup {

inline constexpr float kPopupSeconds = 4.0f;

struct PopupContent {
  std::string name;
  int gamerscore = 0;
  ImTextureID icon = 0;  // the achievement's picture, if the game has one; otherwise the launcher's unlocked mark
};

// The popup's layout scale over a display of `display` logical pixels: the launcher menu's (so its fonts are an exact bake).
inline float PopupScale(ImVec2 display) { return LauncherMenuScale(display.x, display.y, std::getenv("BOTS_UI_SCALE")); }

// How far the popup has come in (0 hidden, 1 settled) and how visible it is, `age` seconds after it appeared.
inline float PopupSlide(float age) {
  const float t = std::clamp(age / 0.35f, 0.0f, 1.0f);
  return 1.0f - (1.0f - t) * (1.0f - t);  // ease out
}
inline float PopupAlpha(float age, float duration = kPopupSeconds) {
  const float in = std::clamp(age / 0.25f, 0.0f, 1.0f);
  const float out = std::clamp((duration - age) / 0.5f, 0.0f, 1.0f);
  return std::min(in, out);
}

// `text` cut to `max_w` with an ellipsis, as the launcher cuts a line that doesn't fit (LauncherMenu::Text).
inline std::string PopupFit(ImFont* font, float size, const std::string& text, float max_w, bool heading) {
  auto width = [&](const std::string& s) { return font->CalcTextSizeA(size, FLT_MAX, 0.0f, s.c_str(), s.c_str() + s.size()).x; };
  if (width(text) <= max_w) return text;
  const std::string dots = heading ? "..." : "\xE2\x80\xA6";
  std::string shown = text;
  while (!shown.empty() && width(shown + dots) > max_w) {
    shown.pop_back();
    while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80) shown.pop_back();
    if (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0x80)) shown.pop_back();
  }
  return shown + dots;
}

// Draws the popup into `dl` over a display of `display` logical pixels. `dpi`: screen pixels per logical pixel (for
// picking the font bake). Returns the panel's rectangle in `*area` (for the layout checks) when asked.
inline void DrawAchievementPopup(ImDrawList* dl, ImVec2 display, float dpi, const LauncherFonts& fonts, const PopupContent& c,
                                 float age, float duration = kPopupSeconds, ImVec4* area = nullptr) {
  const float alpha = PopupAlpha(age, duration);
  if (alpha <= 0.0f) return;
  dpi = std::max(dpi, 0.25f);
  const float scale = PopupScale(display);
  const float pixel_scale = scale * dpi;
  auto S = [&](float px) { return px * scale; };
  auto snap = [&](float v) { return std::round(v * dpi) / dpi; };  // to a whole screen pixel
  auto font = [&](FontRole role) {
    ImFont* f = fonts.Ready() ? fonts.Font(role, pixel_scale) : nullptr;
    return f ? f : ImGui::GetFont();
  };
  auto size = [&](FontRole role) { return kRoleSize[int(role)] * scale; };
  auto measure = [&](FontRole role, const std::string& text) {
    return font(role)->CalcTextSizeA(size(role), FLT_MAX, 0.0f, text.c_str(), text.c_str() + text.size());
  };
  auto fade = [&](ImU32 col) {
    const ImU32 a = ImU32(float((col >> 24) & 0xFF) * alpha + 0.5f);
    return (col & 0x00FFFFFF) | (a << 24);
  };

  // The launcher's status card (LauncherMenu::DrawStatusCards): S(14) padding, a kSubhead caption over a kLabel line; the
  // focused row's gold bar on the left (LauncherMenu::BeginRow); the gamerscore as the achievement rows show it.
  const std::string caption = "ACHIEVEMENT UNLOCKED";
  const std::string score = std::to_string(c.gamerscore) + " G";
  const float bar = S(4), pad = S(14), icon = S(36), gap = S(14), line_gap = S(2);
  const ImVec2 cap_size = measure(FontRole::kSubhead, caption), name_full = measure(FontRole::kLabel, c.name);
  const ImVec2 score_size = measure(FontRole::kBody, score);
  const float fixed = bar + pad + icon + gap + gap + score_size.x + pad;
  const float max_w = std::max(display.x - S(32), S(120));
  const float w = std::clamp(fixed + std::max(cap_size.x, name_full.x), std::min(S(280), max_w), max_w);
  const float text_w = std::max(w - fixed, S(20));
  const float h = snap(S(60));
  // Whole screen pixels for the panel, so its 1-pixel border stays sharp; the slide moves it a whole pixel at a time.
  const float x0 = snap((display.x - w) * 0.5f);
  const float top = snap(S(18) - (1.0f - PopupSlide(age)) * S(14));
  const ImVec2 min(x0, top), max(snap(x0 + w), top + h);
  if (area) *area = ImVec4(min.x, min.y, max.x, max.y);

  const float round = S(4), line = std::max(1.0f, S(1));
  dl->AddRectFilled(min, max, fade(color::kPanel), round);
  dl->AddRect(min, max, fade(color::kGoldDim), round, 0, line);
  dl->AddRectFilled(min, ImVec2(min.x + bar, max.y), fade(color::kGold), S(2));

  const ImVec2 ic(snap(min.x + bar + pad), snap(min.y + (h - icon) * 0.5f));
  if (c.icon) {
    dl->AddImageRounded(c.icon, ic, ImVec2(ic.x + icon, ic.y + icon), ImVec2(0, 0), ImVec2(1, 1), fade(color::Rgb(255, 255, 255)),
                        round);
  } else {
    DrawUnlockedMark(dl, ImVec2(ic.x + icon * 0.5f, ic.y + icon * 0.5f), icon * 0.5f, S(2) * icon / S(18), alpha);
  }

  const float tx = ic.x + icon + gap;
  const float text_h = size(FontRole::kSubhead) + line_gap + size(FontRole::kLabel);
  const float ty = snap(min.y + (h - text_h) * 0.5f);
  const std::string name = PopupFit(font(FontRole::kLabel), size(FontRole::kLabel), c.name, text_w, false);
  dl->AddText(font(FontRole::kSubhead), size(FontRole::kSubhead), ImVec2(tx, ty), fade(color::kGold), caption.c_str());
  dl->AddText(font(FontRole::kLabel), size(FontRole::kLabel), ImVec2(tx, snap(ty + size(FontRole::kSubhead) + line_gap)),
              fade(color::kText), name.c_str());
  dl->AddText(font(FontRole::kBody), size(FontRole::kBody), ImVec2(snap(max.x - pad - score_size.x), snap(min.y + (h - score_size.y) * 0.5f)),
              fade(color::kGold), score.c_str());
}

}  // namespace bots::setup
