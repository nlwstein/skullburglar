// The launcher's achievements data (src/setup/achievements_store.h): catalog and unlock files, dates, the page's counts,
// and what Reset touches. Built alone: c++ -std=c++20 -I src tests/achievements_store_test.cpp
#include <cassert>
#include <cstdio>
#include <fstream>

#include "setup/achievements_store.h"

namespace fs = std::filesystem;
using namespace bots::achievements;

static void Write(const fs::path& p, const std::string& text) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << text;
}

int main() {
  // Catalog round trip, with quotes, backslashes and a newline in the text.
  std::vector<Info> list = {{1, "First \"Blood\"", "Kill one\nenemy", "Kill one", 10}, {2, "Path C:\\x", "d", "", 25}};
  const auto back = ParseCatalog(FormatCatalog(list));
  assert(back.size() == 2);
  assert(back[0].name == "First \"Blood\"" && back[0].description == "Kill one\nenemy" && back[0].locked_description == "Kill one");
  assert(back[1].name == "Path C:\\x" && back[1].gamerscore == 25 && back[1].locked_description.empty());
  assert(ParseCatalog("garbage\nid = 5\n").empty());

  // The SDK's unlock file format, and its older array form.
  const auto u = ParseUnlocks("# c\n\n[unlocked.7]\nfiletime = 133800000000000000\n\n[unlocked.9]\nfiletime = 0\n");
  assert(u.size() == 2 && u[0].id == 7 && u[0].filetime == 133800000000000000ULL && u[1].id == 9);
  assert(ParseUnlocks(FormatUnlocks(u)).size() == 2);
  const auto legacy = ParseUnlocks("unlocked = [3, 4]\n");
  assert(legacy.size() == 2 && legacy[1].id == 4 && legacy[1].filetime == 0);
  assert(ParseUnlocks("# nothing\n").empty());

  // FILETIME to a date: 2026-12-06 00:00 UTC is 134 100 ... compute it from the Unix time.
  const uint64_t unix_secs = 1796515200;  // 2026-12-06 00:00:00 UTC
  assert(FileTimeDate((unix_secs + 11644473600ULL) * 10000000ULL + 5) == "2026-12-06");
  assert(FileTimeDate(11644473600ULL * 10000000ULL) == "1970-01-01");
  assert(FileTimeDate(0).empty());

  assert(IsUnlockFileName("4D5307D2.toml") && !IsUnlockFileName("catalog.toml") && !IsUnlockFileName("4D5307D2.toml.tmp"));

  // The page's numbers.
  const View v = BuildView(list, {{2, 1}, {99, 1}});
  assert(v.total == 2 && v.unlocked == 1 && v.records == 2 && v.score == 25 && v.score_total == 35 && v.catalog_known);
  assert(!v.rows[0].unlocked && v.rows[1].unlocked);
  assert(!BuildView({}, {}).catalog_known);

  // Reset: only <TITLEID>.toml files are rewritten; the catalog, the saves and a stray file are byte for byte the same.
  const fs::path root = fs::temp_directory_path() / "bots_ach_store_test";
  fs::remove_all(root);
  Write(root / "achievements" / "4D5307D2.toml", FormatUnlocks({{1, 5}, {2, 6}, {3, 7}}));
  Write(root / "achievements" / "catalog.toml", FormatCatalog(list));
  Write(root / "achievements" / "notes.txt", "keep me");
  Write(root / "B13EBABEBABEBABE" / "save.bin", "SAVE");
  Write(root / "5451083B" / "profile.bin", "PROFILE");
  Write(root / "bots.toml", "fullscreen = true\n");
  assert(LoadUnlocks(root).size() == 3);
  assert(SaveCatalog(root, list).empty());  // identical: nothing to write
  std::string err;
  assert(ResetUnlocks(root, &err) == 3 && err.empty());
  assert(LoadUnlocks(root).empty());
  assert(ReadAll(root / "achievements" / "4D5307D2.toml") == kUnlockHeader);
  assert(LoadCatalog(root).size() == 2);
  assert(ReadAll(root / "achievements" / "notes.txt") == "keep me");
  assert(ReadAll(root / "B13EBABEBABEBABE" / "save.bin") == "SAVE" && ReadAll(root / "5451083B" / "profile.bin") == "PROFILE");
  assert(ReadAll(root / "bots.toml") == "fullscreen = true\n");
  assert(!fs::exists(root / "achievements" / "4D5307D2.toml.tmp"));
  assert(ResetUnlocks(root, &err) == 0);
  // No achievements folder at all: nothing to do, nothing created.
  fs::remove_all(root / "achievements");
  assert(ResetUnlocks(root, &err) == 0 && !fs::exists(root / "achievements"));
  fs::remove_all(root);
  std::puts("achievements_store_test: ok");
  return 0;
}
