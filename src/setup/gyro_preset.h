// The launcher's "Gyro preset" (B-396): an opt-in switch in Controls that sets Mouse and Aiming sensitivity to the
// starting point gyro players are told to use, and shows the Steam Input number that matches. Pure logic, no ImGui and no
// SDK, so tests/gyro_preset_test.cpp builds it alone.
//
// Nothing here runs on its own: no default changes, no detection, no first-launch prompt. It is a switch in Controls,
// Off by default; On keeps what the player had (in bots.toml) so Off puts it back, also after a restart.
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

// bots.toml keys that hold what the player had before the preset was switched on (text, exactly as the launcher showed it).
// They exist only while the preset is On; switching it Off, or editing either sensitivity, removes them.
inline constexpr const char* kSavedMouseKey = "gyro_preset_saved_kbm_sensitivity";
inline constexpr const char* kSavedAimKey = "gyro_preset_saved_kbm_aim_sensitivity";

// The Gyro preset switch. It is On exactly when the saved values exist (bots.toml) AND Mouse and Aiming sensitivity are
// still the preset's: editing either one while On makes it "custom", which reads Off and drops the saved values (the player
// chose something else; restoring over that would undo their choice). Off restores exactly the saved text and clears it.
// Nothing here runs on its own; a fresh config has no saved values, so it is Off and nothing is touched.
class Preset {
 public:
  // Called once at start with what bots.toml holds (empty strings when the keys are absent).
  void Load(const std::string& saved_mouse, const std::string& saved_aim) {
    saved_ = !saved_mouse.empty() && !saved_aim.empty();
    saved_mouse_ = saved_ ? saved_mouse : std::string();
    saved_aim_ = saved_ ? saved_aim : std::string();
  }
  bool saved() const { return saved_; }
  const std::string& saved_mouse() const { return saved_mouse_; }
  const std::string& saved_aim() const { return saved_aim_; }

  // The state as the row shows it.
  bool On(const Setting& mouse, const Setting& aim) const { return saved_ && MatchesPreset(mouse.value, aim.value); }

  // Edit while On (or a reset that moved the values): the saved values are dropped. Call every frame the row is drawn.
  // Returns the log line, empty when nothing changed.
  std::string Sync(const Setting& mouse, const Setting& aim) {
    if (!saved_ || MatchesPreset(mouse.value, aim.value)) return {};
    Clear();
    return "gyro preset off: sensitivity was changed (Mouse " + mouse.value + ", Aiming " + aim.value + "), saved values discarded";
  }

  // Switches On: keeps what the player has now and sets the preset's values. Already On is a no-op (the first snapshot stays).
  std::string TurnOn(Setting& mouse, Setting& aim) {
    if (On(mouse, aim)) return {};
    saved_ = true, saved_mouse_ = mouse.value, saved_aim_ = aim.value;
    mouse.value = PresetValues()[0].second;
    aim.value = PresetValues()[1].second;
    return "gyro preset on (Mouse " + saved_mouse_ + " -> " + mouse.value + ", Aiming " + saved_aim_ + " -> " + aim.value + ")";
  }

  // Switches Off: puts the saved values back and forgets them. Already Off is a no-op.
  std::string TurnOff(Setting& mouse, Setting& aim) {
    if (!saved_) return {};
    mouse.value = saved_mouse_;
    aim.value = saved_aim_;
    Clear();
    return "gyro preset off (Mouse " + mouse.value + ", Aiming " + aim.value + " restored)";
  }

  void Clear() { saved_ = false, saved_mouse_.clear(), saved_aim_.clear(); }

 private:
  bool saved_ = false;
  std::string saved_mouse_, saved_aim_;
};

}  // namespace bots::setup::gyro
