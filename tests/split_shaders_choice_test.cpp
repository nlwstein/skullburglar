// Plain-assert tests for src/setup/split_shaders_choice.h (GitHub #64). Run: c++ -std=c++20 -I src tests/split_shaders_choice_test.cpp src/setup/settings_catalog.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "setup/split_shaders_choice.h"

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); std::exit(1); } } while (0)

int main() {
  using namespace bots::setup;
  // The environment: exact words only.
  CHECK(SplitShadersEnv("on") && std::strcmp(SplitShadersEnv("on"), "1") == 0);
  CHECK(SplitShadersEnv("off") && std::strcmp(SplitShadersEnv("off"), "0") == 0);
  CHECK(SplitShadersEnv("auto") == nullptr);
  CHECK(SplitShadersEnv("") == nullptr);
  CHECK(SplitShadersEnv("Off") == nullptr);  // a typo is automatic, never a silent "off"
  CHECK(SplitShadersEnv("0") == nullptr);

  // The stored decision round-trips.
  const std::string on = FormatSplitShadersAuto(true, "AMD driver without dynamic rendering");
  CHECK(on == "on|AMD driver without dynamic rendering");
  const SplitShadersAuto a = ParseSplitShadersAuto(on);
  CHECK(a.known && a.on && a.reason == "AMD driver without dynamic rendering");
  const SplitShadersAuto b = ParseSplitShadersAuto(FormatSplitShadersAuto(false, "not needed on this GPU"));
  CHECK(b.known && !b.on && b.reason == "not needed on this GPU");
  CHECK(FormatSplitShadersAuto(true, "a|b\nc") == "on|a b c");  // one line, one separator
  CHECK(ParseSplitShadersAuto("on").known && ParseSplitShadersAuto("on").on && ParseSplitShadersAuto("on").reason.empty());
  CHECK(!ParseSplitShadersAuto("").known);
  CHECK(!ParseSplitShadersAuto("maybe|x").known);
  CHECK(!ParseSplitShadersAuto("|on").known);
  CHECK(!ParseSplitShadersAuto("onx|y").known);

  // The labels.
  CHECK(SplitShadersAutoLabel(a) == "Automatic (on for this GPU)");
  CHECK(SplitShadersAutoLabel(b) == "Automatic (off for this GPU)");
  CHECK(SplitShadersAutoLabel(ParseSplitShadersAuto("")) == "Automatic (decided at start)");
  CHECK(SplitShadersAutoHelp(a).find("AMD driver without dynamic rendering") != std::string::npos);
  CHECK(SplitShadersAutoHelp(a).find("was on") != std::string::npos);
  CHECK(SplitShadersAutoHelp(b).find("was off") != std::string::npos);
  CHECK(SplitShadersAutoHelp(ParseSplitShadersAuto("")).find("first time") != std::string::npos);

  // Applied to the catalog: only this setting's Automatic choice changes; On and Off keep their labels.
  for (const char* stored : {"on|AMD driver without dynamic rendering", "off|not needed on this GPU", ""}) {
    std::vector<Setting> list = SettingsCatalog();
    const std::vector<Setting> before = list;
    ApplySplitShadersAuto(list, stored);
    CHECK(list.size() == before.size());
    int found = 0;
    for (size_t i = 0; i < list.size(); ++i) {
      if (list[i].cvar != "n1_split_shaders") {
        CHECK(list[i].help == before[i].help);
        continue;
      }
      ++found;
      CHECK(list[i].choices.size() == 3);
      CHECK(list[i].choices[0].value == "auto" && list[i].choices[0].label == SplitShadersAutoLabel(ParseSplitShadersAuto(stored)));
      CHECK(list[i].choices[1].label == "On" && list[i].choices[2].label == "Off");
      CHECK(list[i].help.size() > before[i].help.size());
      CHECK(list[i].group == "Advanced" && list[i].page == LauncherPage::kGraphics);
    }
    CHECK(found == 1);
  }
  // Advanced is the last section on the Graphics page.
  {
    std::string last;
    for (const auto& s : SettingsCatalog())
      if (s.page == LauncherPage::kGraphics) last = s.group;
    CHECK(last == "Advanced");
  }
  std::printf("split_shaders_choice_test: ok\n");
  return 0;
}
