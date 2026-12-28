// The name saves are kept under, and the one-time move of saves made under another name. Plain C++ with no SDK
// dependency, so tests/save_name_test.cpp runs it on its own.
//
// The game names two things after the player: the file inside a saved game (the first 3 characters of the gamertag:
// "User" -> default_checkpoint.sav/Use) and the profile settings folder (5451083B/profile/<gamertag>). 1.27.0 gave every
// computer its own default gamertag for LAN co-op, so the game looked for saves under a new name and found none. The
// name on disk is now fixed ("User", as before 1.27.0) whatever the gamertag is: the user_save_name setting (SDK patches
// 0018 and 0020). Migrate() brings saves made under another name back to it.
//
// The game deletes and recreates default_checkpoint.sav at every checkpoint, so a checkpoint saved by 1.27.0 has removed
// the older save from the folder; it is then only in the startup backups (save_backup.h). Migrate() looks there as well.
// When there are two saves, the one further into the story is used (the later one if both are in the same mission) and
// the other is kept in <save backups>/kept-<stamp>, which is never pruned. A save is never deleted without a copy there.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "path_utf8.h"
#include "save_backup.h"

namespace bots::savename {

namespace fs = std::filesystem;

inline constexpr const char* kName = "User";  // the name saves are kept under for player 1
inline constexpr size_t kPrefix = 3;          // how much of a name the game uses for the file in a saved game
inline constexpr const char* kTitle = "5451083B";
inline constexpr const char* kProfileId = "B13EBABEBABEBABE";  // player 1's profile id

struct Result {
  bool changed = false;
  std::string error;     // set when something could not be moved; the saves are then as they were
  std::string from;      // the name the save in use was made under
  bool from_backup = false;  // the save in use came from a startup backup
  fs::path kept;         // where the save (and settings) not in use were put, empty when there was only one
};

inline std::string FilePrefix(std::string_view name) { return std::string(name.substr(0, kPrefix)); }

// How far into the story a save is: the position of its map in story order, from the map name in the save ("Ambush_P").
// -1 when it can't be told.
inline int StoryPosition(std::string_view save) {
  static constexpr std::array<std::string_view, 8> kMaps = {"Ambush_P",     "TheMall_P",      "TheFlyover_P", "TheTheatre_P",
                                                            "Helicopter_P", "MountainCity_P", "Crib_P",       "DesertChase_P"};
  for (size_t i = 0; i < kMaps.size(); ++i)
    if (save.find(kMaps[i]) != std::string_view::npos) return int(i);
  return -1;
}

inline std::string ReadAll(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

struct Save {
  fs::path root;     // the user data root it is in (the live one or a backup's)
  fs::path file;     // <root>/<profile id>/<title>/00000001/<saved game>/<prefix>
  std::string name;  // the file's name
  fs::file_time_type time{};
  int story = -1;
  bool found() const { return !file.empty(); }
};

// a is the save to use rather than b.
inline bool Better(const Save& a, const Save& b) {
  if (a.story >= 0 && b.story >= 0 && a.story != b.story) return a.story > b.story;
  return a.time > b.time;
}

inline fs::path GamesDir(const fs::path& root) { return root / kProfileId / kTitle / "00000001"; }
inline fs::path ProfilesDir(const fs::path& root) { return root / kTitle / "profile"; }

// The saves in one saved-game folder: files named by a name's first characters, not empty.
inline std::vector<Save> SavesIn(const fs::path& root, const fs::path& dir) {
  std::vector<Save> out;
  std::error_code ec;
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e;
    const std::string n = bots::PathUtf8(it->path().filename());
    if (n.empty() || n.size() > kPrefix || !it->is_regular_file(e) || it->file_size(e) == 0 || e) continue;
    const auto time = it->last_write_time(e);
    if (e) continue;
    out.push_back({root, it->path(), n, time, StoryPosition(ReadAll(it->path()))});
  }
  return out;
}

// The newest startup backup that has this saved game under the fixed name.
inline Save FromBackups(const fs::path& backups, const fs::path& game) {
  std::error_code ec;
  std::vector<std::string> stamps;
  for (fs::directory_iterator it(backups, ec), end; !ec && it != end; it.increment(ec))
    if (const std::string n = bots::PathUtf8(it->path().filename()); savebackup::IsStamp(n)) stamps.push_back(n);
  std::sort(stamps.rbegin(), stamps.rend());
  for (const auto& s : stamps)
    for (const Save& save : SavesIn(backups / s, GamesDir(backups / s) / game))
      if (save.name == FilePrefix(kName)) return save;
  return {};
}

// The profile settings folder that goes with a save: the one whose name starts like the save's file. `names` (the
// gamertags this computer uses) are tried first, then the newest match. Empty when there is none.
inline fs::path ProfileFor(const Save& save, const std::vector<std::string>& names) {
  std::error_code ec;
  const fs::path dir = ProfilesDir(save.root);
  if (save.name == FilePrefix(kName)) return fs::is_directory(dir / kName, ec) ? dir / kName : fs::path();
  for (const auto& n : names)
    if (!n.empty() && FilePrefix(n) == save.name && fs::is_directory(dir / bots::PathFromUtf8(n), ec))
      return dir / bots::PathFromUtf8(n);
  fs::path best;
  fs::file_time_type best_time{};
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code e;
    const std::string n = bots::PathUtf8(it->path().filename());
    if (n == kName || FilePrefix(n) != save.name || !it->is_directory(e)) continue;
    const auto time = it->last_write_time(e);
    if (best.empty() || time > best_time) best = it->path(), best_time = time;
  }
  return best;
}

inline bool CopyTree(const fs::path& from, const fs::path& to, std::string& error) {
  std::error_code ec;
  fs::create_directories(to.parent_path(), ec);
  if (!ec) fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
  if (ec) error = "copying " + bots::PathUtf8(from) + ": " + ec.message();
  return !ec;
}

// Puts a copy of `from` at `to`, replacing what is there only once the copy is complete.
inline bool Replace(const fs::path& from, const fs::path& to, std::string& error) {
  std::error_code ec;
  const fs::path tmp = to.parent_path() / bots::PathFromUtf8(bots::PathUtf8(to.filename()) + ".migrating");
  const fs::path old = to.parent_path() / bots::PathFromUtf8(bots::PathUtf8(to.filename()) + ".replaced");
  fs::remove_all(tmp, ec);
  if (!CopyTree(from, tmp, error)) return fs::remove_all(tmp, ec), false;
  fs::remove_all(old, ec);
  ec.clear();
  const bool had = fs::exists(to, ec);
  if (had) fs::rename(to, old, ec);
  if (!ec) {
    fs::rename(tmp, to, ec);
    std::error_code back;
    if (ec && had) fs::rename(old, to, back);
  }
  std::error_code ignore;
  if (ec) {
    error = "replacing " + bots::PathUtf8(to) + ": " + ec.message();
    fs::remove_all(tmp, ignore);
    return false;
  }
  fs::remove_all(old, ignore);
  return true;
}

// Brings player 1's saves under `root` to the fixed name. `names`: the gamertags this computer has used, as far as is
// known (the one set and the default). `backups`: the startup backups' folder, may be missing. Does nothing when every
// save already has the fixed name, so it can run at every start.
inline Result Migrate(const fs::path& root, const fs::path& backups, const std::vector<std::string>& names,
                      const std::string& stamp) {
  Result r;
  std::error_code ec;
  const std::string want = FilePrefix(kName);
  const fs::path kept = backups / ("kept-" + stamp);
  std::vector<fs::path> games;
  for (fs::directory_iterator it(GamesDir(root), ec), end; !ec && it != end; it.increment(ec))
    if (std::error_code e; it->is_directory(e)) games.push_back(it->path().filename());
  std::sort(games.begin(), games.end());

  bool any_save = false;
  for (const fs::path& game : games) {
    const fs::path dir = GamesDir(root) / game;
    Save ours, other;
    std::vector<Save> all = SavesIn(root, dir);
    any_save = any_save || !all.empty();
    for (const Save& s : all) {
      if (s.name == want) ours = s;
      else if (!other.found() || Better(s, other)) other = s;
    }
    if (!other.found()) continue;
    if (!ours.found()) ours = FromBackups(backups, game);
    const bool use_other = !ours.found() || Better(other, ours);
    const Save& use = use_other ? other : ours;

    // Copies first: every save in the folder that won't be in use, and the settings that go with it.
    bool keep_any = false;
    for (const Save& s : all) {
      if (s.name == use.name && s.root == use.root) continue;
      keep_any = true;
      if (!CopyTree(s.file, GamesDir(kept) / game / bots::PathFromUtf8(s.name), r.error)) return r;
      if (const fs::path p = ProfileFor(s, names); !p.empty() && !CopyTree(p, ProfilesDir(kept) / p.filename(), r.error))
        return r;
    }
    // The backup the older save is in will be pruned one day; keep it for good.
    if (use_other && ours.found() && ours.root != root) {
      keep_any = true;
      if (!CopyTree(ours.file, GamesDir(kept) / game / bots::PathFromUtf8(ours.name), r.error)) return r;
      if (const fs::path p = ProfileFor(ours, names); !p.empty() && !CopyTree(p, ProfilesDir(kept) / p.filename(), r.error))
        return r;
    }

    const fs::path use_profile = ProfileFor(use, names);
    const fs::path our_profile = ProfilesDir(root) / kName;
    if (!use_profile.empty() && use_profile != our_profile && !Replace(use_profile, our_profile, r.error)) return r;
    // A name that differs only in case ("use") is the same file on Windows and macOS: Replace() goes through a new file.
    if (use.file != dir / want && !Replace(use.file, dir / want, r.error)) return r;
    for (const Save& s : all) {
      if (s.name == want) continue;
      std::error_code e;
      if (!fs::equivalent(s.file, dir / want, e)) fs::remove(s.file, e);
    }
    r.changed = true;
    r.from = use.name;
    r.from_backup = use.root != root;
    if (keep_any) r.kept = kept;
  }

  // Settings without a save (the game writes them before the first checkpoint): only when there are none under the
  // fixed name yet, so a fresh 1.27.0 start never replaces older settings.
  if (!any_save && !fs::is_directory(ProfilesDir(root) / kName, ec))
    for (const auto& n : names) {
      const fs::path p = ProfilesDir(root) / bots::PathFromUtf8(n);
      if (n.empty() || n == kName || !fs::is_directory(p, ec)) continue;
      if (!Replace(p, ProfilesDir(root) / kName, r.error)) return r;
      r.changed = true, r.from = n;
      break;
    }
  return r;
}

// For the launcher's saves notice; empty when there is nothing the player needs to know.
inline std::string Message(const Result& r) {
  if (!r.error.empty())
    return "Some saves made with another player name could not be brought over (" + r.error + "). Nothing was deleted.";
  if (!r.changed || r.kept.empty()) return "";
  return std::string("Two saves were found, one made with an earlier version. Continue Story uses the one further into "
                     "the story. The other is kept in ") + bots::PlainPathUtf8(r.kept) + ".";
}

// What this run's Migrate() has to tell the player (set once at startup; the launcher reads it).
inline std::string& ActiveMessage() {
  static std::string m;
  return m;
}
inline bool& ActiveMessageIsError() {
  static bool e = false;
  return e;
}

}  // namespace bots::savename
