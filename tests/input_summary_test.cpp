// Unit tests for src/input_summary.h (the "summary: input:" line). CI `checks` builds and runs this with the launcher's
// settings catalog: `c++ ... tests/input_summary_test.cpp src/setup/settings_catalog.cpp`.
#include <cstdio>
#include <algorithm>
#include <set>
#include <string>

#include "input_summary.h"
#include "setup/settings.h"

using namespace bots::diag;

static int failures = 0;
#define CHECK(c)                                                                       \
  do {                                                                                 \
    if (!(c)) std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c), ++failures;    \
  } while (0)
#define CHECK_HAS(text, part)                                                                                       \
  do {                                                                                                              \
    if ((text).find(part) == std::string::npos)                                                                     \
      std::fprintf(stderr, "FAIL line %d: %s\n  does not contain: %s\n  text: %s\n", __LINE__, #text, part, (text).c_str()), ++failures; \
  } while (0)

int main() {
  const InputApplied defaults;
  const std::string line = FormatInputSummary(defaults);
  CHECK(line.rfind("summary: input: ", 0) == 0);
  CHECK(line.find('\n') == std::string::npos);

  // Every setting on the launcher's Controls page has a field named after its key, and every field is such a setting: a
  // new Controls setting fails this until the line reports it (add it to InputFields). Key bindings are a separate page.
  {
    std::set<std::string> fields;
    for (const auto& [key, value] : InputFields(defaults)) {
      CHECK(!value.empty());
      CHECK(fields.insert(key).second);  // no key twice
    }
    std::set<std::string> launcher;
    for (const auto& s : bots::setup::SettingsCatalog())
      if (s.page == bots::setup::LauncherPage::kControls) launcher.insert(s.cvar);
    CHECK(launcher.size() >= 14);  // the catalog really was read
    for (const std::string& key : launcher) {
      if (!fields.count(key)) std::fprintf(stderr, "launcher Controls setting without a summary field: %s\n", key.c_str()), ++failures;
      CHECK_HAS(line, (key + "=").c_str());
    }
    for (const std::string& key : fields)
      if (!launcher.count(key) && std::find(kDerivedInputFields.begin(), kDerivedInputFields.end(), key) == kDerivedInputFields.end()) std::fprintf(stderr, "summary field that is not a launcher Controls setting: %s\n", key.c_str()), ++failures;
  }

  // The defaults say the game as shipped.
  CHECK_HAS(line, "aim_assist=on; aim_toggle=off; weapon_kick=100% of the game's own;");
  CHECK_HAS(line, "right_stick_deadzone=20% (the game's own)");
  CHECK_HAS(line, "kbm_sensitivity=1x; kbm_aim_sensitivity=1x while aiming");
  CHECK_HAS(line, "kbm_noise_gate=off; kbm_noise_gate_strict=off;");

  // The derived gyro_preset field: the game as shipped is off; it is on only when the launcher saved the previous values (the
  // switch was turned on) and the sensitivities are still the preset's, with the Steam number.
  CHECK_HAS(line, "gyro_preset=off; kbm_invert_y=off;");
  {
    InputApplied i;
    i.kbm_sensitivity = i.kbm_aim_sensitivity = 0.1;
    CHECK_HAS(FormatInputSummary(i), "gyro_preset=off;");  // typed by hand: nothing saved, so not the switch
    i.gyro_preset_saved = true;
    CHECK_HAS(FormatInputSummary(i), "gyro_preset=on (Mouse and Aiming sensitivity are the preset's 0.10; Steam Input's Pixels Per 360 is 10923)");
    i.kbm_aim_sensitivity = 0.25;  // edited while on: custom, reads off
    CHECK_HAS(FormatInputSummary(i), "gyro_preset=off;");
    i.kbm_aim_sensitivity = 0.1, i.gyro_preset_saved = false;
    CHECK_HAS(FormatInputSummary(i), "gyro_preset=off;");
  }

  // Aim scale (ADS) and invert as set.
  {
    InputApplied i;
    i.kbm_sensitivity = 1.5, i.kbm_aim_sensitivity = 0.6, i.kbm_invert_y = true;
    const std::string t = FormatInputSummary(i);
    CHECK_HAS(t, "kbm_sensitivity=1.5x");
    CHECK_HAS(t, "kbm_aim_sensitivity=0.6x while aiming");
    CHECK_HAS(t, "kbm_invert_y=on");
  }

  // The noise gate: setting, environment override, clamp, and a strict gate that does nothing.
  {
    InputApplied i;
    i.kbm_noise_gate_setting = i.kbm_noise_gate = 2;
    CHECK(NoiseGateText(i) == "2 px");
    i.kbm_noise_gate_env = true, i.kbm_noise_gate = 1;
    CHECK_HAS(NoiseGateText(i), "1 px (BOTS_MOUSE_GATE wins; setting is 2)");
    i = InputApplied{};
    i.kbm_noise_gate_setting = 20, i.kbm_noise_gate = 8;
    CHECK_HAS(NoiseGateText(i), "outside 0 to 8");
    i = InputApplied{};
    i.kbm_noise_gate_strict_setting = i.kbm_noise_gate_strict = true;
    CHECK_HAS(NoiseGateStrictText(i), "on (no effect: the noise gate is off)");
    i.kbm_noise_gate_setting = i.kbm_noise_gate = 1;
    CHECK(NoiseGateStrictText(i) == "on");
    i.kbm_noise_gate_strict_env = true, i.kbm_noise_gate_strict = false;
    CHECK_HAS(NoiseGateStrictText(i), "off (BOTS_MOUSE_GATE_STRICT wins; setting is on)");
  }

  // The gyro rest deadband: off by default, degrees as set, environment override, clamp.
  {
    InputApplied i;
    CHECK_HAS(FormatInputSummary(i), "kbm_rest_deadband=off;");
    i.kbm_rest_deadband_setting = i.kbm_rest_deadband = 0.5;
    CHECK(RestDeadbandText(i) == "0.5 degrees");
    i.kbm_rest_deadband_env = true, i.kbm_rest_deadband = 1;
    CHECK_HAS(RestDeadbandText(i), "1 degrees (BOTS_REST_DEADBAND wins; setting is 0.5)");
    i = InputApplied{};
    i.kbm_rest_deadband_setting = 5, i.kbm_rest_deadband = 2;
    CHECK_HAS(RestDeadbandText(i), "outside 0 to 2");
  }

  // Weapon kick, stick look speed and dead zone.
  {
    InputApplied i;
    i.weapon_kick_setting = i.weapon_kick = 0;
    CHECK_HAS(WeaponKickInputText(i), "0% of the game's own: kick and slide-back off");
    i.weapon_kick_env = true, i.weapon_kick = 50;
    CHECK_HAS(WeaponKickInputText(i), "BOTS_WEAPON_KICK wins; setting is 0%");
    i = InputApplied{};
    i.stick_look_speed_setting = 5, i.stick_look_speed = 3;
    CHECK_HAS(LookSpeedText(i), "3x (setting is 5x, outside 1 to 3)");
    i.stick_look_speed_env = true;
    CHECK_HAS(LookSpeedText(i), "BOTS_STICK_LOOK_SPEED wins");
    i = InputApplied{};
    i.right_stick_deadzone = 0;
    CHECK_HAS(DeadzoneText(i), "none");
    i.right_stick_deadzone = 10;
    CHECK_HAS(DeadzoneText(i), "round, smaller than the game's own 20%");
    i.stick_acceleration = false, i.stick_response = "linear", i.vibration = false, i.kbm = false;
    const std::string t = FormatInputSummary(i);
    CHECK_HAS(t, "stick_acceleration=off (constant turning speed)");
    CHECK_HAS(t, "stick_response=linear");
    CHECK_HAS(t, "vibration=off");
    CHECK_HAS(t, "kbm=off (a controller still works)");
    i.stick_response = "bogus";
    CHECK_HAS(StickResponseText(i), "not a known curve");
  }

  // The log gate is the graphics line's: the first line goes out at once, a repeat doesn't, a change waits out the gap.
  {
    GraphicsLogGate gate(2.0);
    InputApplied a, b;
    b.aim_toggle = true;
    CHECK(gate.ShouldLog(FormatInputSummary(a), 10.0));
    CHECK(!gate.ShouldLog(FormatInputSummary(a), 11.0));
    CHECK(!gate.ShouldLog(FormatInputSummary(b), 11.0));
    CHECK(gate.ShouldLog(FormatInputSummary(b), 12.0));
  }

  if (failures) return 1;
  std::puts("input_summary_test: ok");
  return 0;
}
