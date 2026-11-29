// The "summary: input:" line (the diagnostics file's answer to "what aim and input setup was this run really using?").
//
// One line with every Controls-page setting AS APPLIED: the value the game uses after an environment override
// (BOTS_MOUSE_GATE, BOTS_MOUSE_GATE_STRICT, BOTS_STICK_LOOK_SPEED, BOTS_WEAPON_KICK) and clamping, and the reason when a
// setting does nothing ("kbm_noise_gate_strict=on (no effect: the noise gate is off)"). Each field is named after the
// launcher's bots.toml key, so a report reads like the config the player edited. Key bindings are not in it.
// tests/input_summary_test.cpp fails when a Controls-page setting has no field here, and the other way round (the derived
// fields in kDerivedInputFields excepted).
//
// This header is the pure part (no SDK, no OS): src/input_summary.cpp gathers `InputApplied` from the cvars and logs
// `FormatInputSummary` through `GraphicsLogGate` (graphics_summary.h) whenever it changes, at most every 2 s, so dragging
// a slider in the launcher does not flood the log.
#pragma once

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "graphics_summary.h"
#include "setup/gyro_preset.h"

namespace bots::diag {

// Everything the line says. `*_setting` is the value in bots.toml, a flag or the environment's cvar mapping, whichever
// won; `*_env` says an environment variable overrides it; the unsuffixed value is what the game uses.
struct InputApplied {
  // Aiming.
  bool aim_assist = true;
  bool aim_toggle = false;
  double weapon_kick_setting = 100;  // percent
  bool weapon_kick_env = false;      // BOTS_WEAPON_KICK is set and wins
  double weapon_kick = 100;          // percent applied (0..100)
  // Controller.
  std::string pad_prompts = "auto";
  double right_stick_deadzone = 20;  // percent; 20 is the game's own
  bool stick_acceleration = true;
  std::string stick_response = "original";
  double stick_look_speed_setting = 1;
  bool stick_look_speed_env = false;  // BOTS_STICK_LOOK_SPEED is set and wins
  double stick_look_speed = 1;        // applied (1..3)
  bool vibration = true;
  // Keyboard and mouse.
  bool kbm = true;
  double kbm_sensitivity = 1;
  double kbm_aim_sensitivity = 1;  // while Aim is held ("ADS")
  bool kbm_invert_y = false;
  double kbm_noise_gate_setting = 0;
  bool kbm_noise_gate_env = false;  // BOTS_MOUSE_GATE is set and wins
  double kbm_noise_gate = 0;        // pixels applied (0..8)
  bool kbm_noise_gate_strict_setting = false;
  bool kbm_noise_gate_strict_env = false;  // BOTS_MOUSE_GATE_STRICT is set and wins
  bool kbm_noise_gate_strict = false;      // applied
  double kbm_rest_deadband_setting = 0;
  bool kbm_rest_deadband_env = false;  // BOTS_REST_DEADBAND is set (>= 0) and wins
  double kbm_rest_deadband = 0;        // degrees applied (0..2)
  bool kbm_prompts = true;
  bool gyro_preset_saved = false;  // bots.toml holds the Gyro preset's saved values (it was switched on in the launcher)
};

inline std::string WeaponKickInputText(const InputApplied& i) {
  std::string t = Num(i.weapon_kick) + "% of the game's own";
  if (i.weapon_kick_env) t += " (BOTS_WEAPON_KICK wins; setting is " + Num(i.weapon_kick_setting) + "%)";
  else if (i.weapon_kick != i.weapon_kick_setting) t += " (setting is " + Num(i.weapon_kick_setting) + "%, outside 0 to 100)";
  if (i.weapon_kick <= 0) t += ": kick and slide-back off";
  return t;
}

inline std::string DeadzoneText(const InputApplied& i) {
  std::string t = Num(i.right_stick_deadzone) + "%";
  if (i.right_stick_deadzone >= 20) t += " (the game's own)";
  else if (i.right_stick_deadzone <= 0) t += " (none: a stick that drifts moves the camera)";
  else t += " (round, smaller than the game's own 20%)";
  return t;
}

inline std::string StickAccelerationText(const InputApplied& i) {
  return i.stick_acceleration ? "on (the game's own)" : "off (constant turning speed)";
}

inline std::string StickResponseText(const InputApplied& i) {
  if (i.stick_response == "linear") return "linear";
  if (i.stick_response == "original") return "original curve";
  return i.stick_response + " (not a known curve, so original)";
}

inline std::string LookSpeedText(const InputApplied& i) {
  std::string t = Num(i.stick_look_speed) + "x";
  if (i.stick_look_speed_env) t += " (BOTS_STICK_LOOK_SPEED wins; setting is " + Num(i.stick_look_speed_setting) + "x)";
  else if (i.stick_look_speed != i.stick_look_speed_setting) t += " (setting is " + Num(i.stick_look_speed_setting) + "x, outside 1 to 3)";
  return t;
}

inline std::string NoiseGateText(const InputApplied& i) {
  std::string t = i.kbm_noise_gate > 0 ? Num(i.kbm_noise_gate) + " px" : std::string("off");
  if (i.kbm_noise_gate_env) t += " (BOTS_MOUSE_GATE wins; setting is " + Num(i.kbm_noise_gate_setting) + ")";
  else if (i.kbm_noise_gate != i.kbm_noise_gate_setting) t += " (setting is " + Num(i.kbm_noise_gate_setting) + ", outside 0 to 8)";
  return t;
}

inline std::string NoiseGateStrictText(const InputApplied& i) {
  std::string t = OnOff(i.kbm_noise_gate_strict);
  if (i.kbm_noise_gate_strict_env) t += " (BOTS_MOUSE_GATE_STRICT wins; setting is " + OnOff(i.kbm_noise_gate_strict_setting) + ")";
  if (i.kbm_noise_gate_strict && !(i.kbm_noise_gate > 0)) t += " (no effect: the noise gate is off)";
  return t;
}

inline std::string RestDeadbandText(const InputApplied& i) {
  std::string t = i.kbm_rest_deadband > 0 ? Num(i.kbm_rest_deadband) + " degrees" : "off";
  if (i.kbm_rest_deadband_env) t += " (BOTS_REST_DEADBAND wins; setting is " + Num(i.kbm_rest_deadband_setting) + ")";
  else if (i.kbm_rest_deadband_setting != i.kbm_rest_deadband) t += " (setting is " + Num(i.kbm_rest_deadband_setting) + ", outside 0 to 2)";
  return t;
}

// Derived, not a setting: is the launcher's Gyro preset switch On? It is On when bots.toml holds the values saved when it was
// switched on (`gyro_preset_saved`) and Mouse and Aiming sensitivity are still the preset's; a player who typed 0.10 by hand
// reads off. The launcher's own log line "setup: gyro preset on" says when it was switched.
inline bool GyroPresetOn(const InputApplied& i) {
  return i.gyro_preset_saved && std::fabs(i.kbm_sensitivity - setup::gyro::kPresetSensitivity) < 0.005 &&
         std::fabs(i.kbm_aim_sensitivity - setup::gyro::kPresetSensitivity) < 0.005;
}
inline std::string GyroPresetText(const InputApplied& i) {
  if (GyroPresetOn(i))
    return "on (Mouse and Aiming sensitivity are the preset's 0.10; Steam Input's Pixels Per 360 is " +
           std::to_string(setup::gyro::PixelsPer360(i.kbm_sensitivity)) + ")";
  return "off";
}

inline std::string KbmText(const InputApplied& i) { return i.kbm ? "on" : "off (a controller still works)"; }

// Fields that report something worked out from settings, not a setting of their own.
inline const std::vector<std::string> kDerivedInputFields = {"gyro_preset"};

// Every field, in the order the line shows them, named after the bots.toml key (the launcher writes these keys).
inline std::vector<std::pair<std::string, std::string>> InputFields(const InputApplied& i) {
  return {
      {"aim_assist", OnOff(i.aim_assist)},
      {"aim_toggle", OnOff(i.aim_toggle)},
      {"weapon_kick", WeaponKickInputText(i)},
      {"pad_prompts", i.pad_prompts},
      {"right_stick_deadzone", DeadzoneText(i)},
      {"stick_acceleration", StickAccelerationText(i)},
      {"stick_response", StickResponseText(i)},
      {"stick_look_speed", LookSpeedText(i)},
      {"vibration", OnOff(i.vibration)},
      {"kbm", KbmText(i)},
      {"kbm_sensitivity", Num(i.kbm_sensitivity) + "x"},
      {"kbm_aim_sensitivity", Num(i.kbm_aim_sensitivity) + "x while aiming"},
      {"gyro_preset", GyroPresetText(i)},  // derived from the two sensitivities; not a setting
      {"kbm_invert_y", OnOff(i.kbm_invert_y)},
      {"kbm_noise_gate", NoiseGateText(i)},
      {"kbm_noise_gate_strict", NoiseGateStrictText(i)},
      {"kbm_rest_deadband", RestDeadbandText(i)},
      {"kbm_prompts", OnOff(i.kbm_prompts)},
  };
}

// "summary: input: aim_assist=on; aim_toggle=off; ..." (one line, no newline).
inline std::string FormatInputSummary(const InputApplied& i) {
  std::string line = "summary: input: ";
  bool first = true;
  for (const auto& [key, value] : InputFields(i)) {
    if (!first) line += "; ";
    first = false;
    line += key + "=" + value;
  }
  return line;
}

}  // namespace bots::diag
