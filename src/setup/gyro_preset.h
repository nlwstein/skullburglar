// The launcher's "Gyro preset" (B-396): an opt-in action in Controls that sets Mouse and Aiming sensitivity to the
// starting point gyro players are told to use, and shows the Steam Input number that matches. Pure logic, no ImGui and no
// SDK, so tests/gyro_preset_test.cpp builds it alone.
//
// Nothing here runs on its own: no default changes, no detection, no first-launch prompt. The menu calls it only when the
// player chooses the action, and it keeps what the player had so Undo puts it back.
//
// What the preset sets, and why only that: gyro4 measured one mouse count at sensitivity 1 as 0.33 degrees, 5-15x what
// other games use, so a gyro (which Steam Input turns into mouse counts) moves in visible ticks. 0.10 makes each count
// 0.033 degrees, and Steam's Pixels Per 360 must then be 65536 / (60 x 0.10) = 10923 for 360 degrees of real turn to be 360 degrees
// in game; the reporter's own working setup (gyro5). The noise gate, its strict mode and the rest deadband are left alone: they
// answer one controller's jitter (the Deck's idle gyro needs none, a DualSense Edge needs a deadband of 0.3 to 0.6
// degrees), the strict gate made it worse for the reporter, and the deadband is in degrees so it needs no retuning
// when sensitivity changes. The panel names it as the next thing to try instead.
#pragma once

#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "settings.h"

namespace bots::setup::gyro {

inline constexpr double kPresetSensitivity = 0.10;

// The values the preset sets (the launcher's text form of the two sensitivity sliders).
inline std::vector<std::pair<std::string, std::string>> PresetValues() {
  return {{"kbm_sensitivity", "0.10"}, {"kbm_aim_sensitivity", "0.10"}};
}

// Steam Input's Gyro To Mouse "Pixels Per 360": the mouse counts that turn the view 360 degrees. One count is 360 / 65536
// x 60 = 0.3296 degrees at sensitivity 1 (gyro4), so the counts per turn are 65536 / (60 x sensitivity). 0 for a
// sensitivity that is not positive.
inline int PixelsPer360(double sensitivity) {
  if (!(sensitivity > 0)) return 0;
  return int(std::lround(65536.0 / (60.0 * sensitivity)));
}

inline double ParseSensitivity(const std::string& text) { return std::strtod(text.c_str(), nullptr); }

// True when the sensitivities are the preset's (compared as the launcher shows them: two decimals).
inline bool MatchesPreset(const std::string& mouse, const std::string& aim) {
  auto same = [](const std::string& a, double want) { return std::fabs(ParseSensitivity(a) - want) < 0.005; };
  return same(mouse, kPresetSensitivity) && same(aim, kPresetSensitivity);
}

// "Gyro To Mouse > Pixels Per 360 = 10923"
inline std::string SteamLine(const std::string& mouse_sensitivity) {
  return "Steam Input > Gyro To Mouse > Pixels Per 360 = " + std::to_string(PixelsPer360(ParseSensitivity(mouse_sensitivity)));
}

// JoyShockMapper's README: IN_GAME_SENS is the game's sensitivity so it can cancel it out.
inline std::string JoyShockLine(const std::string& mouse_sensitivity) {
  char v[32];
  std::snprintf(v, sizeof(v), "%.2f", ParseSensitivity(mouse_sensitivity));
  return std::string("JoyShockMapper: IN_GAME_SENS = ") + v + " (then calibrate REAL_WORLD_CALIBRATION with its flick-stick turn)";
}

// What the player had before the preset, so Undo can put it back. The menu keeps one of these; it is closed when the
// player leaves the page (the values stay as they are then).
class Preset {
 public:
  bool open() const { return open_; }
  void Close() { open_ = false; }
  const std::string& prev_mouse() const { return prev_mouse_; }
  const std::string& prev_aim() const { return prev_aim_; }

  // Applies the preset to the two sensitivity settings. Choosing it again keeps the first snapshot, so Undo goes back to what
  // the player had, not to the preset. Returns the log line.
  std::string Apply(Setting& mouse, Setting& aim) {
    if (!open_) prev_mouse_ = mouse.value, prev_aim_ = aim.value;
    open_ = true;
    mouse.value = PresetValues()[0].second;
    aim.value = PresetValues()[1].second;
    return "gyro preset applied (Mouse " + prev_mouse_ + " -> " + mouse.value + ", Aiming " + prev_aim_ + " -> " + aim.value + ")";
  }

  // Puts the snapshot back and closes. Returns the log line (empty if nothing was applied).
  std::string Undo(Setting& mouse, Setting& aim) {
    if (!open_) return {};
    mouse.value = prev_mouse_;
    aim.value = prev_aim_;
    open_ = false;
    return "gyro preset undone (Mouse " + mouse.value + ", Aiming " + aim.value + ")";
  }

 private:
  bool open_ = false;
  std::string prev_mouse_, prev_aim_;
};

}  // namespace bots::setup::gyro
