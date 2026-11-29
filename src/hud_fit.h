// Pure maths for keeping the 2D picture (HUD, menus, subtitles, prompts) at its 16:9 shape on a taller back buffer
// (16:10: 1280x800). The UI lays itself out in fractions of the screen, so on 800 lines it stretches 800 / 720 =
// 11% vertically (round icons become ovals). Drawing it through a vertical squeeze about the screen's middle by
// 720 / height gives the 16:9 layout back, in a 16:9 area centred vertically; the 3D scene still fills the frame.
// No game or SDK types, so tests/hud_fit_test.cpp can run it alone.
#pragma once

#include <cstdint>
#include <string_view>

namespace bots::hudfit {

constexpr uint32_t kUiHeight = 720;  // the lines the UI is drawn for

// The vertical factor for a back buffer `height` lines tall (1280 wide): 720 / height when taller than 16:9, else 1
// (16:9 and the shorter ultrawide buffers keep drawing as before).
inline float Factor(uint32_t height) {
  return height > kUiHeight ? float(kUiHeight) / float(height) : 1.0f;
}

// Left-multiplies the row-vector matrix m[16] (canvas space -> screen, translation in the last row) by the squeeze
// y' = cy + (y - cy) * k, x unchanged: rows 1 and 3 change, so the squeeze happens in canvas space before m.
inline void SqueezeY(float (&m)[16], float k, float cy) {
  const float dy = cy * (1.0f - k);
  for (int c = 0; c < 4; ++c) {
    const float row1 = m[4 + c];
    m[4 + c] = k * row1;
    m[12 + c] += dy * row1;
  }
}

// Full-bleed art, not HUD: while one of these scenes is up, the whole frame's UI keeps the stretch (a squeeze would
// leave bars around the backdrop). The front end's backdrop and title screen (FE_BKG, FE_TitleScreen; every front-end
// menu sits on FE_BKG) and the death menu (DeathMenu_Server, a red backdrop) are the cases found; only art is stretched
// 11% there, as in the PR. Not FE_MessageBox: that is a dialog, and it also opens over the game (tutorial hints).
inline bool FullFrameScreen(std::string_view scene) {
  return scene == "FE_BKG" || scene == "FE_TitleScreen" || scene.substr(0, 9) == "DeathMenu";
}

// A single scene that is a screen overlay (fcTeleport: always active, drawn with the HUD, apparently the teleport
// fade): never squeezed, so it keeps covering the whole frame.
inline bool FullFrameOverlay(std::string_view scene) { return scene.substr(0, 10) == "fcTeleport"; }

// The Music Player (scene MusicPlayerFEScene) lays itself out in 720-line pixels, not fractions of the screen, so it
// does not stretch at 800 lines: it is drawn at its own size, centred (moved down by CenterShift) instead of squeezed.
inline bool Fixed720Layout(std::string_view scene) { return scene == "MusicPlayerFEScene"; }

// Lines to move a 720-line layout down to centre it in a `height`-line frame: 40 at 800, 0 at 720 and below.
inline float CenterShift(uint32_t height) {
  return height > kUiHeight ? float(height - kUiHeight) / 2.0f : 0.0f;
}

// The same matrix convention as SqueezeY: y' = y + dy in canvas space, x unchanged (only the translation row changes).
inline void ShiftY(float (&m)[16], float dy) {
  for (int c = 0; c < 4; ++c) m[12 + c] += dy * m[4 + c];
}

// Menu pointer: a vertical position as a fraction of the frame (0..1) back into the fraction of the layout the UI was
// laid out in. Squeezed UI: undo the squeeze about the middle. Centred 720-line layout: take off the centring shift.
inline float PointerSqueezed(float fy, uint32_t height) {
  const float v = 0.5f + (fy - 0.5f) / Factor(height);
  return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}
inline float PointerCentred(float fy, uint32_t height) {
  const float v = fy - CenterShift(height) / float(height);
  return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
}

}  // namespace bots::hudfit
