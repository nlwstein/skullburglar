// Unit tests for src/setup/gyro_preset.h (the launcher's opt-in Gyro preset, B-396). CI `checks` builds and runs this:
// `c++ ... -I src tests/gyro_preset_test.cpp src/setup/settings_catalog.cpp`.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "setup/gyro_preset.h"
#include "setup/settings.h"

using namespace bots::setup;

static int failures = 0;
#define CHECK(c)                                                                       \
  do {                                                                                 \
    if (!(c)) std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c), ++failures;    \
  } while (0)

// The cvar's built-in default as written in src/mnk_input.cpp (the source is the one place it is defined).
static std::string SourceDefault(const std::string& source, const std::string& name) {
  const std::string key = "REXCVAR_DEFINE_";
  size_t at = 0;
  while ((at = source.find(key, at)) != std::string::npos) {
    const size_t open = source.find('(', at), comma = source.find(',', open), comma2 = source.find(',', comma + 1);
    if (source.substr(open + 1, comma - open - 1) == name) {
      size_t b = comma + 1;
      while (source[b] == ' ') ++b;
      return source.substr(b, comma2 - b);
    }
    at = open;
  }
  return "<missing>";
}

int main() {
  // The preset sets Mouse and Aiming sensitivity to 0.10 and nothing else.
  {
    const auto v = gyro::PresetValues();
    CHECK(v.size() == 2);
    CHECK(v[0].first == "kbm_sensitivity" && v[0].second == "0.10");
    CHECK(v[1].first == "kbm_aim_sensitivity" && v[1].second == "0.10");
    CHECK(gyro::MatchesPreset("0.10", "0.1"));
    CHECK(!gyro::MatchesPreset("0.10", "0.25"));
    CHECK(!gyro::MatchesPreset("1.00", "1.00"));
  }

  // Steam Input's Pixels Per 360 = 65536 / (60 x sensitivity), at several sensitivities (gyro4's table: 0.1 -> 10923).
  {
    CHECK(gyro::PixelsPer360(0.10) == 10923);
    CHECK(gyro::PixelsPer360(0.05) == 21845);
    CHECK(gyro::PixelsPer360(0.25) == 4369);   // the value gyro4 recommended for 0.25
    CHECK(gyro::PixelsPer360(0.5) == 2185);
    CHECK(gyro::PixelsPer360(1.0) == 1092);
    CHECK(gyro::PixelsPer360(2.0) == 546);
    CHECK(gyro::PixelsPer360(4.0) == 273);
    CHECK(gyro::PixelsPer360(0.0) == 0 && gyro::PixelsPer360(-1.0) == 0);
    // One count turns 0.3296 degrees x sensitivity, so Pixels Per 360 counts make 360 degrees (to rounding).
    for (double s : {0.05, 0.1, 0.25, 1.0, 4.0}) CHECK(std::fabs(gyro::PixelsPer360(s) * 0.32959 * s - 360.0) < 0.2);
    CHECK(gyro::SteamLine("0.10") == "Steam Input > Gyro To Mouse > Pixels Per 360 = 10923");
    CHECK(gyro::SteamLine("0.25").find("= 4369") != std::string::npos);  // follows a changed sensitivity
    CHECK(gyro::JoyShockLine("0.10").find("IN_GAME_SENS = 0.10") != std::string::npos);
  }

  // Apply and Undo: Undo restores exactly what the player had; applying again keeps the first snapshot; Close (leaving
  // the page) keeps the values and drops Undo.
  {
    Setting mouse, aim;
    mouse.cvar = "kbm_sensitivity", aim.cvar = "kbm_aim_sensitivity";
    mouse.value = "1.00", aim.value = "0.75";
    gyro::Preset p;
    CHECK(!p.open());
    CHECK(p.Undo(mouse, aim).empty() && mouse.value == "1.00");  // nothing to undo before the player chose it
    const std::string log = p.Apply(mouse, aim);
    CHECK(p.open() && mouse.value == "0.10" && aim.value == "0.10");
    CHECK(log == "gyro preset applied (Mouse 1.00 -> 0.10, Aiming 0.75 -> 0.10)");
    mouse.value = "0.25";  // the player changes sensitivity afterwards
    CHECK(gyro::SteamLine(mouse.value).find("= 4369") != std::string::npos);
    p.Apply(mouse, aim);  // choosing it again: the snapshot is still the original
    CHECK(p.prev_mouse() == "1.00" && p.prev_aim() == "0.75");
    CHECK(p.Undo(mouse, aim) == "gyro preset undone (Mouse 1.00, Aiming 0.75)");
    CHECK(!p.open() && mouse.value == "1.00" && aim.value == "0.75");
    p.Apply(mouse, aim);
    p.Close();
    CHECK(!p.open() && mouse.value == "0.10");
    CHECK(p.Undo(mouse, aim).empty() && mouse.value == "0.10");
  }

  // Opt-in only: the defaults are the ones 1.21.0 shipped, and the catalog reaches no preset value by itself.
  {
    std::ifstream f(std::string(__FILE__).substr(0, std::string(__FILE__).rfind('/')) + "/../src/mnk_input.cpp");
    const std::string src((std::istreambuf_iterator<char>(f)), {});
    CHECK(!src.empty());
    CHECK(SourceDefault(src, "kbm_sensitivity") == "1.0");
    CHECK(SourceDefault(src, "kbm_aim_sensitivity") == "1.0");
    CHECK(SourceDefault(src, "kbm_noise_gate") == "0.0");
    CHECK(SourceDefault(src, "kbm_noise_gate_strict") == "false");
    CHECK(SourceDefault(src, "kbm_rest_deadband") == "0.0");
    CHECK(SourceDefault(src, "kbm") == "true");
    for (const auto& s : SettingsCatalog())  // a fresh catalog carries no values: the cvar defaults apply
      CHECK(s.value.empty() || s.binding);
  }

  if (failures) std::fprintf(stderr, "%d failure(s)\n", failures);
  else std::printf("gyro_preset_test: ok\n");
  return failures ? 1 : 0;
}
