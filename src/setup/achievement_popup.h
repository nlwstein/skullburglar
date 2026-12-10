// The achievement popup, drawn in the launcher's look (launcher_style.h: its fonts, palette and corner radius): a small panel at
// the top of the screen that slides in, stays a few seconds and fades out. ImGui and the launcher's style only, so the
// preview tool can draw it too (tools/launcher_preview.cpp --popup); the in-game dialog is src/achievement_toast.h.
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
  ImTextureID icon = 0;  // the achievement's picture, if the game has one; otherwise a gold tick
};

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

// Draws the popup into `dl` over a display of `display` logical pixels. `dpi`: screen pixels per logical pixel (for
// picking the font bake). Returns the panel's rectangle in `*area` (for the layout checks) when asked.
inline void DrawAchievementPopup(ImDrawList* dl, ImVec2 display, float dpi, const LauncherFonts& fonts, const PopupContent& c,
                                 float age, float duration = kPopupSeconds, ImVec4* area = nullptr) {
  const float alpha = PopupAlpha(age, duration);
  if (alpha <= 0.0f) return;
  // A little smaller than the menu: it appears in the middle of play.
  const float scale = LauncherMenuScale(display.x, display.y, std::getenv("BOTS_UI_SCALE")) * 0.85f;
  const float pixel_scale = scale * std::max(dpi, 0.25f);
  auto S = [&](float px) { return px * scale; };
  auto font = [&](FontRole role) {
    ImFont* f = fonts.Ready() ? fonts.Font(role, pixel_scale) : nullptr;
    return f ? f : ImGui::GetFont();
  };
  auto size = [&](FontRole role) { return kRoleSize[int(role)] * scale; };
  auto measure = [&](FontRole role, const std::string& text) {
    return font(role)->CalcTextSizeA(size(role), FLT_MAX, 0.0f, text.c_str(), text.c_str() + text.size());
  };
  auto fade = [&](ImU32 col) {
    const ImU32 a = ImU32(float((col >> 24) & 0xFF) * alpha);
    return (col & 0x00FFFFFF) | (a << 24);
  };

  const std::string caption = "ACHIEVEMENT UNLOCKED";
  const std::string score = std::to_string(c.gamerscore) + " G";
  const float pad = S(14), icon = S(40), gap = S(14);
  const ImVec2 cap_size = measure(FontRole::kSubhead, caption), name_size = measure(FontRole::kLabel, c.name);
  const ImVec2 score_size = measure(FontRole::kBody, score);
  const float text_w = std::max(cap_size.x, name_size.x);
  float w = pad + icon + gap + text_w + gap + score_size.x + pad;
  w = std::clamp(w, std::min(S(300), display.x - S(32)), std::max(display.x - S(32), S(120)));
  const float h = S(66);
  const float slide = PopupSlide(age);
  const float top = S(18) - (1.0f - slide) * S(14);
  const ImVec2 min((display.x - w) * 0.5f, top), max(min.x + w, top + h);
  if (area) *area = ImVec4(min.x, min.y, max.x, max.y);

  dl->AddRectFilled(ImVec2(min.x + S(2), min.y + S(3)), ImVec2(max.x + S(2), max.y + S(4)), fade(color::Rgb(0, 0, 0, 90)), S(6));
  dl->AddRectFilled(min, max, fade(color::kPanel), S(6));
  dl->AddRect(min, max, fade(color::kGoldDim), S(6), 0, std::max(1.0f, S(1)));
  dl->AddRectFilled(min, ImVec2(min.x + S(4), max.y), fade(color::kGold), S(2));

  const ImVec2 ic(min.x + pad + S(2), min.y + (h - icon) * 0.5f);
  if (c.icon) {
    dl->AddImageRounded(c.icon, ic, ImVec2(ic.x + icon, ic.y + icon), ImVec2(0, 0), ImVec2(1, 1), fade(color::Rgb(255, 255, 255)),
                        S(4));
  } else {
    const ImVec2 mid(ic.x + icon * 0.5f, ic.y + icon * 0.5f);
    dl->AddCircleFilled(mid, icon * 0.5f, fade(color::kGold), 32);
    const ImVec2 tick[3] = {ImVec2(mid.x - icon * 0.2f, mid.y + icon * 0.01f), ImVec2(mid.x - icon * 0.05f, mid.y + icon * 0.18f),
                            ImVec2(mid.x + icon * 0.22f, mid.y - icon * 0.17f)};
    dl->AddPolyline(tick, 3, fade(color::kOnGold), ImDrawFlags_None, std::max(2.0f, S(3)));
  }

  const float tx = ic.x + icon + gap;
  const float text_h = cap_size.y + name_size.y + S(2);
  const float ty = min.y + (h - text_h) * 0.5f;
  const float text_right = max.x - pad - score_size.x - gap;
  dl->PushClipRect(ImVec2(tx, min.y), ImVec2(std::max(tx, text_right), max.y), true);
  dl->AddText(font(FontRole::kSubhead), size(FontRole::kSubhead), ImVec2(tx, ty), fade(color::kGold), caption.c_str());
  dl->AddText(font(FontRole::kLabel), size(FontRole::kLabel), ImVec2(tx, ty + cap_size.y + S(2)), fade(color::kText), c.name.c_str());
  dl->PopClipRect();
  dl->AddText(font(FontRole::kBody), size(FontRole::kBody), ImVec2(max.x - pad - score_size.x, min.y + (h - score_size.y) * 0.5f),
              fade(color::kGold), score.c_str());
}

}  // namespace bots::setup
