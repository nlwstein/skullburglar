// Unit tests for src/setup/gyro_preset.h (the launcher's opt-in Gyro preset, B-396). CI `checks` builds and runs this:
// `c++ ... -I src tests/gyro_preset_test.cpp src/setup/settings_catalog.cpp`.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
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
  // Switching On sets Mouse and Aiming sensitivity to 0.10 and nothing else.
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

  // The switch. A stand-in for bots.toml (a key -> text map) shows the saved values survive a save and a load.
  using Store = std::map<std::string, std::string>;
  auto save = [](Store& file, const gyro::Preset& p) {  // what the launcher writes (empty = key removed)
    file.erase(gyro::kSavedMouseKey), file.erase(gyro::kSavedAimKey);
    if (p.saved()) file[gyro::kSavedMouseKey] = p.saved_mouse(), file[gyro::kSavedAimKey] = p.saved_aim();
  };
  auto load = [](const Store& file) {  // what the launcher reads at start
    gyro::Preset p;
    auto get = [&](const char* k) { auto it = file.find(k); return it == file.end() ? std::string() : it->second; };
    p.Load(get(gyro::kSavedMouseKey), get(gyro::kSavedAimKey));
    return p;
  };
  auto settings = [](const char* mouse, const char* aim) {
    Setting m, a;
    m.cvar = "kbm_sensitivity", a.cvar = "kbm_aim_sensitivity", m.value = mouse, a.value = aim;
    return std::make_pair(m, a);
  };

  // Fresh config: Off, nothing saved, nothing touched (Sync and TurnOff do nothing).
  {
    auto [mouse, aim] = settings("1.00", "1.00");
    gyro::Preset p;
    CHECK(!p.saved() && !p.On(mouse, aim));
    CHECK(p.Sync(mouse, aim).empty() && p.TurnOff(mouse, aim).empty());
    CHECK(mouse.value == "1.00" && aim.value == "1.00");
    gyro::Preset empty = load(Store{});
    CHECK(!empty.saved());
    Store half{{gyro::kSavedMouseKey, "0.5"}};  // one key alone is not a saved state
    CHECK(!load(half).saved());
    // A player who typed 0.10 by hand: Off (nothing was saved), and Sync leaves it alone.
    auto [m2, a2] = settings("0.10", "0.10");
    CHECK(!p.On(m2, a2) && p.Sync(m2, a2).empty());
  }

  // On then Off restores the exact values, also across a config save and load (a restart of the launcher or the game).
  {
    auto [mouse, aim] = settings("1.19", "0.75");
    Store file;
    gyro::Preset p;
    const std::string log = p.TurnOn(mouse, aim);
    CHECK(log == "gyro preset on (Mouse 1.19 -> 0.10, Aiming 0.75 -> 0.10)");
    CHECK(p.On(mouse, aim) && mouse.value == "0.10" && aim.value == "0.10");
    save(file, p);
    CHECK(file.size() == 2 && file[gyro::kSavedMouseKey] == "1.19" && file[gyro::kSavedAimKey] == "0.75");
    gyro::Preset restarted = load(file);  // restart: the sensitivities are 0.10 in bots.toml too
    CHECK(restarted.On(mouse, aim) && restarted.Sync(mouse, aim).empty());
    CHECK(gyro::SteamLine(mouse.value).find("= 10923") != std::string::npos);
    CHECK(restarted.TurnOff(mouse, aim) == "gyro preset off (Mouse 1.19, Aiming 0.75 restored)");
    CHECK(!restarted.On(mouse, aim) && mouse.value == "1.19" && aim.value == "0.75");
    save(file, restarted);
    CHECK(file.empty());  // cleared
    CHECK(!load(file).saved());
    CHECK(restarted.TurnOff(mouse, aim).empty() && mouse.value == "1.19");  // Off again: nothing to do
  }

  // Idempotent: On twice keeps the first snapshot (it does not save the preset's own 0.10 over the player's values).
  {
    auto [mouse, aim] = settings("1.00", "0.50");
    gyro::Preset p;
    p.TurnOn(mouse, aim);
    CHECK(p.TurnOn(mouse, aim).empty());
    CHECK(p.saved_mouse() == "1.00" && p.saved_aim() == "0.50");
    p.TurnOff(mouse, aim);
    CHECK(mouse.value == "1.00" && aim.value == "0.50");
    p.TurnOff(mouse, aim);  // and Off twice
    CHECK(mouse.value == "1.00" && aim.value == "0.50");
  }

  // Editing either sensitivity while On reads Off ("custom"): the saved values are discarded and the edit is kept.
  {
    for (int which = 0; which < 2; ++which) {
      auto [mouse, aim] = settings("1.00", "1.00");
      gyro::Preset p;
      p.TurnOn(mouse, aim);
      (which ? aim : mouse).value = "0.25";
      CHECK(!p.On(mouse, aim));  // reads Off at once
      const std::string log = p.Sync(mouse, aim);
      CHECK(!log.empty() && !p.saved());
      CHECK((which ? aim : mouse).value == "0.25" && (which ? mouse : aim).value == "0.10");  // nothing restored over the edit
      CHECK(p.TurnOff(mouse, aim).empty() && (which ? aim : mouse).value == "0.25");
      // Editing back to exactly 0.10 afterwards does not bring the switch back On.
      (which ? aim : mouse).value = "0.10";
      CHECK(!p.On(mouse, aim));
    }
    // An edit made while the launcher was closed (bots.toml edited by hand) is custom too.
    auto [mouse, aim] = settings("0.20", "0.10");
    Store file{{gyro::kSavedMouseKey, "1.00"}, {gyro::kSavedAimKey, "1.00"}};
    gyro::Preset p = load(file);
    CHECK(!p.On(mouse, aim) && !p.Sync(mouse, aim).empty() && !p.saved());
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
