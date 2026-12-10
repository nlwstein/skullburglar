// The player's achievements as the launcher shows them: the game's list (written by the game at every start) joined
// with the unlock records the SDK keeps. No ImGui and no SDK, so tests/achievements_store_test.cpp builds it alone.
//
// Where things live, inside the user data root (the same folder as bots.toml and the saves):
//   achievements/<TITLEID>.toml   the SDK's unlock records, one `[unlocked.<id>]` table with a `filetime` each
//   achievements/catalog.toml     the list of achievements (name, description, gamerscore); written by the game, read here
//   B13EBABEBABEBABE/, 5451083B/  the saved games and the profile. Nothing here ever touches them.
// Reset rewrites each <TITLEID>.toml with no records (same temporary-file-and-rename the SDK uses) and leaves every
// other file alone, catalog.toml included.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace bots::achievements {

struct Info {
  uint32_t id = 0;
  std::string name;
  std::string description;         // shown once unlocked
  std::string locked_description;  // shown while locked (often the hint for a secret one); empty: the description
  uint32_t gamerscore = 0;
};

struct Unlock {
  uint32_t id = 0;
  uint64_t filetime = 0;  // Windows FILETIME: 100 ns ticks since 1601-01-01 UTC
};

inline const char* kCatalogFile = "catalog.toml";

// ---- Catalog (our own file: one [[achievement]] table per entry, strings in double quotes with \\ \" \n escapes) ----

inline std::string Quote(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') continue;
    else out += c;
  }
  return out + "\"";
}

inline std::string FormatCatalog(const std::vector<Info>& list) {
  std::string out = "# The game's achievements, written by Skullburglar every time the game starts. Safe to delete.\n\n";
  for (const Info& a : list) {
    out += "[[achievement]]\nid = " + std::to_string(a.id) + "\nname = " + Quote(a.name) +
           "\ndescription = " + Quote(a.description) + "\nlocked_description = " + Quote(a.locked_description) +
           "\ngamerscore = " + std::to_string(a.gamerscore) + "\n\n";
  }
  return out;
}

namespace detail {

inline std::string_view Trim(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

inline std::string Unquote(std::string_view v) {
  v = Trim(v);
  if (v.size() < 2 || v.front() != '"' || v.back() != '"') return std::string(v);
  std::string out;
  for (size_t i = 1; i + 1 < v.size(); ++i) {
    if (v[i] == '\\' && i + 2 < v.size()) {
      const char n = v[++i];
      out += n == 'n' ? '\n' : n;
    } else {
      out += v[i];
    }
  }
  return out;
}

// Calls fn(line) for each line of the text.
template <class Fn>
inline void ForEachLine(std::string_view text, Fn fn) {
  size_t at = 0;
  while (at <= text.size()) {
    size_t end = text.find('\n', at);
    if (end == std::string_view::npos) end = text.size();
    fn(Trim(text.substr(at, end - at)));
    at = end + 1;
  }
}

inline bool Number(std::string_view v, uint64_t* out) {
  v = Trim(v);
  if (v.empty()) return false;
  uint64_t n = 0;
  for (char c : v) {
    if (c < '0' || c > '9') return false;
    n = n * 10 + uint64_t(c - '0');
  }
  *out = n;
  return true;
}

}  // namespace detail

inline std::vector<Info> ParseCatalog(std::string_view text) {
  std::vector<Info> out;
  bool open = false;
  detail::ForEachLine(text, [&](std::string_view line) {
    if (line.empty() || line.front() == '#') return;
    if (line == "[[achievement]]") {
      open = true;
      out.emplace_back();
      return;
    }
    if (!open) return;
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) return;
    const std::string_view key = detail::Trim(line.substr(0, eq)), value = line.substr(eq + 1);
    Info& a = out.back();
    uint64_t n = 0;
    if (key == "id" && detail::Number(value, &n)) a.id = uint32_t(n);
    else if (key == "name") a.name = detail::Unquote(value);
    else if (key == "description") a.description = detail::Unquote(value);
    else if (key == "locked_description") a.locked_description = detail::Unquote(value);
    else if (key == "gamerscore" && detail::Number(value, &n)) a.gamerscore = uint32_t(n);
  });
  out.erase(std::remove_if(out.begin(), out.end(), [](const Info& a) { return a.id == 0; }), out.end());
  return out;
}

// ---- Unlock records (the SDK's format) ----

// `[unlocked.<id>]` followed by `filetime = <n>`. The SDK's older array form (`unlocked = [1, 2]`) is read too, with no time.
inline std::vector<Unlock> ParseUnlocks(std::string_view text) {
  std::vector<Unlock> out;
  bool open = false;
  detail::ForEachLine(text, [&](std::string_view line) {
    if (line.empty() || line.front() == '#') return;
    if (line.front() == '[') {
      open = false;
      constexpr std::string_view kHead = "[unlocked.";
      if (line.substr(0, kHead.size()) == kHead && line.back() == ']') {
        uint64_t id = 0;
        if (detail::Number(line.substr(kHead.size(), line.size() - kHead.size() - 1), &id) && id != 0) {
          out.push_back({uint32_t(id), 0});
          open = true;
        }
      }
      return;
    }
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) return;
    const std::string_view key = detail::Trim(line.substr(0, eq)), value = detail::Trim(line.substr(eq + 1));
    uint64_t n = 0;
    if (open && key == "filetime" && detail::Number(value, &n)) out.back().filetime = n;
    if (key == "unlocked" && value.size() >= 2 && value.front() == '[') {  // legacy array
      std::string_view inner = value.substr(1, value.size() - 2);
      while (!inner.empty()) {
        const size_t comma = inner.find(',');
        if (detail::Number(inner.substr(0, comma), &n) && n != 0) out.push_back({uint32_t(n), 0});
        if (comma == std::string_view::npos) break;
        inner.remove_prefix(comma + 1);
      }
    }
  });
  return out;
}

inline const char* kUnlockHeader = "# Achievement unlock state - managed by ReXGlue runtime\n\n";

inline std::string FormatUnlocks(const std::vector<Unlock>& list) {
  std::string out = kUnlockHeader;
  for (const Unlock& u : list) out += "[unlocked." + std::to_string(u.id) + "]\nfiletime = " + std::to_string(u.filetime) + "\n\n";
  return out;
}

// "2026-12-06" (UTC) for a FILETIME, or "" when there is none (or it is nonsense).
inline std::string FileTimeDate(uint64_t filetime) {
  if (filetime == 0) return "";
  const int64_t days_1601_to_1970 = 134774;
  const int64_t days = int64_t(filetime / 864000000000ULL) - days_1601_to_1970;
  if (days < 0 || days > 365 * 200) return "";
  // Civil from days (Howard Hinnant's algorithm).
  const int64_t z = days + 719468;
  const int64_t era = z / 146097;
  const int64_t doe = z - era * 146097;
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const int64_t mp = (5 * doy + 2) / 153;
  const int64_t d = doy - (153 * mp + 2) / 5 + 1;
  const int64_t m = mp < 10 ? mp + 3 : mp - 9;
  const int64_t y = yoe + era * 400 + (m <= 2);
  char text[32];
  std::snprintf(text, sizeof(text), "%04d-%02d-%02d", int(y), int(m), int(d));
  return text;
}

// A file name the SDK uses for unlock records: eight hex digits (the title id) and ".toml".
inline bool IsUnlockFileName(const std::string& name) {
  if (name.size() != 13 || name.compare(8, 5, ".toml") != 0) return false;
  return std::all_of(name.begin(), name.begin() + 8, [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

inline std::string ReadAll(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

inline std::vector<std::filesystem::path> UnlockFiles(const std::filesystem::path& user_root) {
  std::vector<std::filesystem::path> out;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(user_root / "achievements", ec), end; !ec && it != end; it.increment(ec)) {
    std::error_code fec;
    if (it->is_regular_file(fec) && IsUnlockFileName(it->path().filename().string())) out.push_back(it->path());
  }
  std::sort(out.begin(), out.end());
  return out;
}

inline std::vector<Unlock> LoadUnlocks(const std::filesystem::path& user_root) {
  std::vector<Unlock> out;
  for (const auto& p : UnlockFiles(user_root))
    for (const Unlock& u : ParseUnlocks(ReadAll(p)))
      if (std::none_of(out.begin(), out.end(), [&](const Unlock& o) { return o.id == u.id; })) out.push_back(u);
  return out;
}

inline std::vector<Info> LoadCatalog(const std::filesystem::path& user_root) {
  return ParseCatalog(ReadAll(user_root / "achievements" / kCatalogFile));
}

// Writes `text` to `path` by way of path.tmp. Returns an error text, or "".
inline std::string WriteAtomic(const std::filesystem::path& path, const std::string& text) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  {
    std::ofstream f(tmp, std::ios::binary);
    if (!f) return "Can't write " + tmp.string();
    f << text;
    if (!f) return "Can't write " + tmp.string();
  }
  std::filesystem::remove(path, ec);
  ec.clear();
  std::filesystem::rename(tmp, path, ec);
  return ec ? "Can't replace " + path.string() + " (" + ec.message() + ")" : std::string();
}

// Writes the catalog unless the file already holds exactly this. Returns an error text, or "".
inline std::string SaveCatalog(const std::filesystem::path& user_root, const std::vector<Info>& list) {
  if (list.empty()) return "";
  const std::filesystem::path path = user_root / "achievements" / kCatalogFile;
  const std::string text = FormatCatalog(list);
  if (ReadAll(path) == text) return "";
  return WriteAtomic(path, text);
}

// Reset: every unlock file loses its records. Returns how many records were cleared; `error` says what failed.
// Only the <TITLEID>.toml files are rewritten; nothing else is read, moved or deleted.
inline int ResetUnlocks(const std::filesystem::path& user_root, std::string* error) {
  int cleared = 0;
  error->clear();
  for (const auto& p : UnlockFiles(user_root)) {
    const size_t n = ParseUnlocks(ReadAll(p)).size();
    const std::string err = WriteAtomic(p, FormatUnlocks({}));
    if (!err.empty()) {
      *error = err;
      return cleared;
    }
    cleared += int(n);
  }
  return cleared;
}

// ---- What the launcher page shows ----

struct Row {
  Info info;
  bool unlocked = false;
  uint64_t filetime = 0;
};

struct View {
  std::vector<Row> rows;  // the game's list, in the game's order
  int unlocked = 0, total = 0;
  int score = 0, score_total = 0;  // gamerscore earned / available
  int records = 0;                 // unlock records on disk (what Reset clears); can exceed `unlocked` if the list is unknown
  bool catalog_known = false;      // the game has written its list
};

inline View BuildView(const std::vector<Info>& catalog, const std::vector<Unlock>& unlocks) {
  View v;
  v.catalog_known = !catalog.empty();
  v.records = int(unlocks.size());
  for (const Info& a : catalog) {
    Row r;
    r.info = a;
    for (const Unlock& u : unlocks)
      if (u.id == a.id) r.unlocked = true, r.filetime = u.filetime;
    v.rows.push_back(r);
    ++v.total;
    v.score_total += int(a.gamerscore);
    if (r.unlocked) ++v.unlocked, v.score += int(a.gamerscore);
  }
  return v;
}

}  // namespace bots::achievements
