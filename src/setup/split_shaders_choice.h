// The launcher's "New renderer: separate shader modules" setting (GitHub #64; bots.toml key `n1_split_shaders`, also
// `--n1_split_shaders=on`). The new renderer reads BOTS_N1_SPLIT_ENTRIES (1 or 0), so the setting becomes that variable
// for the game process; one already in the environment is the player's own and wins (bots_app.h ApplySplitShaders).
// "Automatic" is decided by the renderer from the real GPU at start, so the renderer reports its decision and the game
// keeps it in bots.toml under a key that is not a setting (`n1_split_shaders_auto`, "on|reason"); the launcher reads it
// back to say what Automatic picked. Plain C++ so tests/split_shaders_choice_test.cpp can run it alone.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "settings.h"

namespace bots::setup {

// The bots.toml key the game writes the automatic decision to. Not a launcher setting: the settings page and the
// config migration (config_migrate.h) leave it alone, like the gyro preset's saved values.
inline constexpr const char* kSplitShadersAutoKey = "n1_split_shaders_auto";

// The BOTS_N1_SPLIT_ENTRIES value for a setting value: "1" (on), "0" (off), or nullptr (automatic; anything unrecognized,
// like a typo in bots.toml, is automatic too, never a silent "off").
inline const char* SplitShadersEnv(std::string_view setting) {
  if (setting == "on") return "1";
  if (setting == "off") return "0";
  return nullptr;
}

// What the renderer last decided for "Automatic" on this PC's GPU.
struct SplitShadersAuto {
  bool known = false;  // the game has started with the new renderer at least once and wrote it
  bool on = false;
  std::string reason;  // short, for the tooltip: "AMD driver without dynamic rendering"
};

// The stored text: "on|reason" or "off|reason".
inline std::string FormatSplitShadersAuto(bool on, std::string_view reason) {
  std::string text = on ? "on|" : "off|";
  for (const char c : reason) text += (c == '\n' || c == '\r' || c == '|') ? ' ' : c;
  return text;
}

inline SplitShadersAuto ParseSplitShadersAuto(std::string_view stored) {
  SplitShadersAuto out;
  const size_t bar = stored.find('|');
  const std::string_view word = stored.substr(0, bar);
  if (word != "on" && word != "off") return out;  // empty, or something a newer or older build wrote
  out.known = true;
  out.on = word == "on";
  if (bar != std::string_view::npos) out.reason = std::string(stored.substr(bar + 1));
  return out;
}

// The Automatic choice's label: "Automatic (on for this GPU)", or before the game has run with the new renderer
// "Automatic (decided at start)".
inline std::string SplitShadersAutoLabel(const SplitShadersAuto& a) {
  if (!a.known) return "Automatic (decided at start)";
  return std::string("Automatic (") + (a.on ? "on" : "off") + " for this GPU)";
}

// What to add to the setting's help text about the Automatic choice.
inline std::string SplitShadersAutoHelp(const SplitShadersAuto& a) {
  if (!a.known) return "The game decides Automatic from your graphics card the first time it starts with the new renderer.";
  std::string text = std::string("When the game last started, Automatic was ") + (a.on ? "on" : "off") + " for your graphics card";
  if (!a.reason.empty()) text += " (" + a.reason + ")";
  return text + ".";
}

// Puts the decision into the setting's Automatic choice (label) and help text. A catalog without the setting is left alone.
inline void ApplySplitShadersAuto(std::vector<Setting>& settings, std::string_view stored) {
  const SplitShadersAuto a = ParseSplitShadersAuto(stored);
  for (Setting& s : settings) {
    if (s.cvar != "n1_split_shaders") continue;
    for (Choice& c : s.choices)
      if (c.value == "auto") c.label = SplitShadersAutoLabel(a);
    s.help += " " + SplitShadersAutoHelp(a);
  }
}

}  // namespace bots::setup
