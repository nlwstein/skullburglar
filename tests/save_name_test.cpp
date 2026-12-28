// Plain-assert tests for src/save_name.h: saves from before 1.27.0 and from 1.27.0 are found under the fixed name.
// Run: c++ -std=c++20 -I src tests/save_name_test.cpp -o /tmp/t && /tmp/t
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "save_name.h"

namespace fs = std::filesystem;
namespace sn = bots::savename;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static const std::string kNew = "sam-3f2a";  // what 1.27.0 called the player
static const std::vector<std::string> kNames = {"", kNew};
static const std::string kStamp = "20261228-120000";

static void Write(const fs::path& p, const std::string& text, int age_min = 0) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << text;
  fs::last_write_time(p, fs::file_time_type::clock::now() - std::chrono::minutes(age_min));
}
static std::string Text(const fs::path& p) { return sn::ReadAll(p); }
static std::string SaveText(const std::string& map, const std::string& tag) { return "x" + map + "_GAMEa " + map + "_P " + tag; }
static fs::path Game(const fs::path& root) { return sn::GamesDir(root) / "default_checkpoint.sav"; }
static fs::path Settings(const fs::path& root, const std::string& name) { return sn::ProfilesDir(root) / name / "63E83FFF"; }
static bool Has(const fs::path& dir, const std::string& name) {  // exact case, also on Windows and macOS
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(dir, ec))
    if (e.path().filename() == name) return true;
  return false;
}
static int Files(const fs::path& dir) {
  int n = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) n += it->is_regular_file();
  return n;
}

int main() {
  const fs::path base = fs::temp_directory_path() / "bots_save_name_test";
  fs::remove_all(base);
  int k = 0;
  fs::path root, backups;
  auto fresh = [&] {
    root = base / std::to_string(++k) / "user", backups = root.parent_path() / "save-backups";
    fs::create_directories(root);
  };
  auto migrate = [&](std::vector<std::string> names = kNames) { return sn::Migrate(root, backups, names, kStamp); };
  auto settled = [&] {  // a second start changes nothing
    const int before = Files(root);
    const auto r = migrate();
    return !r.changed && r.error.empty() && Files(root) == before;
  };

  fresh();  // nothing there
  CHECK(!migrate().changed);
  CHECK(Files(root) == 0);

  fresh();  // a save from before 1.27.0: untouched
  Write(Game(root) / "Use", SaveText("TheTheatre", "old"), 60);
  Write(Settings(root, "User"), "old settings", 60);
  CHECK(!migrate().changed);
  CHECK(Text(Game(root) / "Use") == SaveText("TheTheatre", "old"));

  fresh();  // updated to 1.27.0, started it, saved nothing: the old save and settings stay in use
  Write(Game(root) / "Use", SaveText("TheTheatre", "old"), 60);
  Write(Settings(root, "User"), "old settings", 60);
  Write(Settings(root, kNew), "default settings", 1);
  CHECK(!migrate().changed);
  CHECK(Text(Game(root) / "Use") == SaveText("TheTheatre", "old"));
  CHECK(Text(Settings(root, "User")) == "old settings");

  fresh();  // first played on 1.27.0: its save and settings get the fixed name
  Write(Game(root) / "sam", SaveText("TheMall", "new"));
  Write(Settings(root, kNew), "new settings");
  {
    const auto r = migrate();
    CHECK(r.changed && r.error.empty() && r.from == "sam" && r.kept.empty());
    CHECK(sn::Message(r).empty());
    CHECK(Text(Game(root) / "Use") == SaveText("TheMall", "new"));
    CHECK(!Has(Game(root), "sam"));
    CHECK(Text(Settings(root, "User")) == "new settings");
    CHECK(settled());
  }

  fresh();  // started over on 1.27.0, whose first checkpoint removed the old save: it comes back from the backup
  Write(Game(root) / "sam", SaveText("Ambush", "new"));
  Write(Settings(root, kNew), "new settings");
  Write(Settings(root, "User"), "old settings", 60);
  Write(Game(backups / "20261220-100000") / "Use", SaveText("TheMall", "older"), 200);
  Write(Game(backups / "20261227-100000") / "Use", SaveText("TheTheatre", "old"), 100);
  Write(Settings(backups / "20261227-100000", "User"), "old settings", 100);
  Write(Game(backups / "20261228-110000") / "sam", SaveText("Ambush", "new"), 5);
  {
    const auto r = migrate();
    CHECK(r.changed && r.error.empty() && r.from == "Use" && r.from_backup);
    CHECK(Text(Game(root) / "Use") == SaveText("TheTheatre", "old"));
    CHECK(Text(Settings(root, "User")) == "old settings");
    CHECK(!Has(Game(root), "sam"));
    CHECK(Text(Game(r.kept) / "sam") == SaveText("Ambush", "new"));
    CHECK(Text(Settings(r.kept, kNew)) == "new settings");
    CHECK(!sn::Message(r).empty());
    CHECK(!bots::savebackup::IsStamp(bots::PathUtf8(r.kept.filename())));  // never pruned
    CHECK(settled());
  }

  fresh();  // played further on 1.27.0 than before: that save is used, the old one is kept for good
  Write(Game(root) / "sam", SaveText("Crib", "new"));
  Write(Settings(root, kNew), "new settings");
  Write(Settings(root, "User"), "old settings", 60);
  Write(Game(backups / "20261227-100000") / "Use", SaveText("TheTheatre", "old"), 100);
  Write(Settings(backups / "20261227-100000", "User"), "old settings", 100);
  {
    const auto r = migrate();
    CHECK(r.changed && r.from == "sam" && !r.from_backup);
    CHECK(Text(Game(root) / "Use") == SaveText("Crib", "new"));
    CHECK(Text(Settings(root, "User")) == "new settings");
    CHECK(Text(Game(r.kept) / "Use") == SaveText("TheTheatre", "old"));
    CHECK(Text(Settings(r.kept, "User")) == "old settings");
    CHECK(settled());
  }

  fresh();  // both side by side in the same mission: the later one
  Write(Game(root) / "Use", SaveText("TheMall", "old"), 60);
  Write(Settings(root, "User"), "old settings", 60);
  Write(Game(root) / "sam", SaveText("TheMall", "new"));
  Write(Settings(root, kNew), "new settings");
  {
    const auto r = migrate();
    CHECK(r.changed && r.from == "sam");
    CHECK(Text(Game(root) / "Use") == SaveText("TheMall", "new"));
    CHECK(Text(Settings(root, "User")) == "new settings");
    CHECK(Text(Game(r.kept) / "Use") == SaveText("TheMall", "old"));
    CHECK(Text(Settings(r.kept, "User")) == "old settings");
    CHECK(settled());
  }

  fresh();  // a name that is "Use" in another case (user name "user"): one file on Windows and macOS, two on Linux
  Write(Game(root) / "use", SaveText("TheMall", "new"));
  Write(Settings(root, "user-3f2a"), "new settings");
  {
    const auto r = migrate({"", "user-3f2a"});
    CHECK(r.changed && r.error.empty());
    CHECK(Has(Game(root), "Use") && !Has(Game(root), "use"));
    CHECK(Text(Game(root) / "Use") == SaveText("TheMall", "new"));
    CHECK(Text(Settings(root, "User")) == "new settings");
    CHECK(settled());
  }

  fresh();  // a name set by hand, no longer known: the settings folder is found by its first letters
  Write(Game(root) / "Bob", SaveText("TheMall", "bob"));
  Write(Settings(root, "Bobby"), "bob settings");
  {
    const auto r = migrate();
    CHECK(r.changed && Text(Game(root) / "Use") == SaveText("TheMall", "bob"));
    CHECK(Text(Settings(root, "User")) == "bob settings");
    CHECK(settled());
  }

  fresh();  // settings only, no save yet
  Write(Settings(root, kNew), "new settings");
  CHECK(migrate().changed);
  CHECK(Text(Settings(root, "User")) == "new settings");
  CHECK(settled());

  fresh();  // an empty file is not a save
  Write(Game(root) / "Use", SaveText("TheMall", "old"), 60);
  Write(Game(root) / "sam", "");
  CHECK(!migrate().changed);
  CHECK(Text(Game(root) / "Use") == SaveText("TheMall", "old"));

  CHECK(sn::StoryPosition(SaveText("Ambush", "")) == 0);
  CHECK(sn::StoryPosition(SaveText("DesertChase", "")) == 7);
  CHECK(sn::StoryPosition("junk") == -1);

  fs::remove_all(base);
  std::printf(failures ? "%d FAILED\n" : "save_name_test: all passed\n", failures);
  return failures != 0;
}
