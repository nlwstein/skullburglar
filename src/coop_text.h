// Plain words for the game's co-op and Xbox wording (stage 1 of the co-op menus). The game's text lives in
// C1Game/Localization/Coalesced.<INT|DEU|FRA>, a container of the .INT files it loads at start-up:
//   u32 big-endian count (twice the number of files: it counts names and data blocks), then per file { u32 name length (with its NUL), name, i32 data length, data }.
// A negative data length is a count of UTF-16LE characters (the data then takes twice that many bytes); the 8-bit files
// are Latin-1. Each data block is an ini file: [Section] lines and Key=Value lines.
//
// Apply() rewrites chosen values of that container in memory, so players' own files are never changed (the SDK's
// read filter, rex/filesystem/read_filter.h, serves the result as the file's contents). A rule names the language, the
// file, the section, the key and the value the game ships; it applies only if the value still is exactly that, so a
// different game version or an edited file is left alone instead of being half-rewritten. Anything that does not parse
// as the container gives back nothing and the file is served as it is.
//
// Pure logic (tests/coop_text_test.cpp); the wiring to the file system is in bots_app.h.
#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace bots::coop_text {

// ---- the game's own check of the file ----
// The game hashes each file it loads (SHA-1 of the whole blob) and compares it with a hash it looks up by the file's name
// in a table of the disc's files; a mismatch ends in the SDK's "Disc Read Error" dialog. The table lookup writes the
// expected hash into the checker's object just before the comparison, so it cannot be changed beforehand. Instead the
// lookup is followed (game_hooks.cpp): when the blob being checked is one we served, the expected hash is replaced with
// that blob's own SHA-1. Every other file, and any blob we did not serve, is checked against the disc's hash as before.

using Sha1Digest = std::array<uint8_t, 20>;

inline Sha1Digest Sha1(const uint8_t* data, size_t len) {
  uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
  auto rol = [](uint32_t x, int n) { return x << n | x >> (32 - n); };
  auto block = [&](const uint8_t* p) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
      else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
      else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
      else f = b ^ c ^ d, k = 0xCA62C1D6u;
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
  };
  size_t i = 0;
  for (; i + 64 <= len; i += 64) block(data + i);
  uint8_t tail[128] = {};
  const size_t rest = len - i;
  if (rest) std::memcpy(tail, data + i, rest);
  tail[rest] = 0x80;
  const size_t total = rest + 1 + 8 <= 64 ? 64 : 128;
  const uint64_t bits = uint64_t(len) * 8;
  for (int k = 0; k < 8; ++k) tail[total - 1 - k] = uint8_t(bits >> (8 * k));
  for (size_t o = 0; o < total; o += 64) block(tail + o);
  Sha1Digest out;
  for (int k = 0; k < 5; ++k)
    for (int j = 0; j < 4; ++j) out[4 * k + j] = uint8_t(h[k] >> (24 - 8 * j));
  return out;
}

namespace detail {
struct Served {
  size_t len;
  Sha1Digest sha1;
};
inline std::mutex& ServedMutex() {
  static std::mutex m;
  return m;
}
inline std::vector<Served>& ServedList() {
  static std::vector<Served> v;
  return v;
}
}  // namespace detail

// Remember a blob we serve (the SDK's read filter calls this with the reworded bytes).
inline void RegisterServed(const std::vector<uint8_t>& data) {
  const detail::Served s{data.size(), Sha1(data.data(), data.size())};
  std::lock_guard<std::mutex> lock(detail::ServedMutex());
  for (const auto& e : detail::ServedList())
    if (e.len == s.len && e.sha1 == s.sha1) return;
  detail::ServedList().push_back(s);
}

// If these bytes are a blob we served, its SHA-1 (what the game's check should expect); otherwise nothing. Only blobs of a
// served length are hashed, so a check of any other file costs a comparison of numbers.
inline std::optional<Sha1Digest> ServedHash(const uint8_t* data, size_t len) {
  {
    std::lock_guard<std::mutex> lock(detail::ServedMutex());
    bool any = false;
    for (const auto& e : detail::ServedList()) any = any || e.len == len;
    if (!any) return std::nullopt;
  }
  const Sha1Digest h = Sha1(data, len);
  std::lock_guard<std::mutex> lock(detail::ServedMutex());
  for (const auto& e : detail::ServedList())
    if (e.len == len && e.sha1 == h) return h;
  return std::nullopt;
}

struct Rule {
  const char* lang;      // "INT", "DEU" or "FRA" (the container's extension)
  const char* file;      // the embedded file's name without extension ("C1Game", "Engine")
  const char* section;
  const char* key;
  const char* old_value;  // UTF-8; the value the game ships
  const char* new_value;  // UTF-8
};

// The wording. English first; German and French use each language's own words for the same places. Sections are named
// because keys repeat across them (Network_Lan is in [FE] and [Toggle]; Refreshing in [GameList] and [Leaderboard]).
// Rows nobody can reach on a PC (Xbox LIVE Gold, family settings, storage device dialogs) are not listed: the port never
// shows them. NoSaveGame is: it appears on Continue Story with no save.
inline const std::vector<Rule>& Rules() {
  static const std::vector<Rule> rules = {
      // English
      {"INT", "C1Game", "FE", "Network_Lan", "System Link", "LAN"},
      {"INT", "C1Game", "FE", "Network_Live", "LIVE", "Online"},
      {"INT", "C1Game", "Toggle", "Network_Lan", "System Link", "LAN"},
      {"INT", "C1Game", "Toggle", "Network_Type", "Xbox LIVE", "Online"},
      {"INT", "C1Game", "FindGame", "Option1b", "LIVE", "Online"},
      {"INT", "C1Game", "StoryMode", "Option4", "Join COOP", "Join Co-op (LAN)"},
      {"INT", "C1Game", "OnlineSettings", "Header_XBOX", "Xbox LIVE GAME", "CO-OP GAME"},
      {"INT", "C1Game", "ButtonBar", "Action_ViewGamerTag", "View Gamer Card", "View Player"},
      {"INT", "C1Game", "ButtonBar", "Action_LogIn", "Login to Xbox LIVE", "Sign in"},
      {"INT", "C1Game", "Leaderboard", "Name", "HOST GAMERTAG", "HOST NAME"},
      {"INT", "C1Game", "Leaderboard", "Refreshing", "Refreshing", "Searching..."},
      {"INT", "C1Game", "GameList", "Refreshing", "Refreshing", "Searching..."},
      {"INT", "C1Game", "Dialog", "NoSaveGame_Text", "A valid save game does not exist on the current storage device.",
       "No saved game was found for this profile."},
      {"INT", "Engine", "Errors", "ConnectionFailed", "Connection failed", "Host not found"},
      // German
      {"DEU", "C1Game", "FE", "Network_Lan", "System Link", "LAN"},
      {"DEU", "C1Game", "FE", "Network_Live", "LIVE", "Online"},
      {"DEU", "C1Game", "Toggle", "Network_Lan", "System Link", "LAN"},
      {"DEU", "C1Game", "Toggle", "Network_Type", "Xbox LIVE", "Online"},
      {"DEU", "C1Game", "FindGame", "Option1b", "LIVE", "Online"},
      {"DEU", "C1Game", "StoryMode", "Option4", "KOOP beitreten", "KOOP beitreten (LAN)"},
      {"DEU", "C1Game", "OnlineSettings", "Header_XBOX", "Xbox LIVE-SPIEL", "KOOP-SPIEL"},
      {"DEU", "C1Game", "ButtonBar", "Action_ViewGamerTag", "Spielerkarte ansehen", "Spieler ansehen"},
      {"DEU", "C1Game", "ButtonBar", "Action_LogIn", "Bei Xbox LIVE anmelden", "Anmelden"},
      {"DEU", "C1Game", "Leaderboard", "Name", "HOST-GAMERTAG", "HOST-NAME"},
      {"DEU", "C1Game", "Leaderboard", "Refreshing", "Aktualisieren ...", "Suche l\xC3\xA4uft ..."},
      {"DEU", "C1Game", "GameList", "Refreshing", "Aktualisieren ...", "Suche l\xC3\xA4uft ..."},
      {"DEU", "C1Game", "Dialog", "NoSaveGame_Text",
       "Auf dem aktuellen Speicherger\xC3\xA4t existiert kein g\xC3\xBCltiges gespeichertes Spiel.",
       "F\xC3\xBCr dieses Profil wurde kein gespeichertes Spiel gefunden."},
      {"DEU", "Engine", "Errors", "ConnectionFailed", "Fehler b. Verbinden", "Host nicht gefunden"},
      // French
      {"FRA", "C1Game", "FE", "Network_Lan", "Liaison multiconsole", "LAN"},
      {"FRA", "C1Game", "FE", "Network_Live", "LIVE", "En ligne"},
      {"FRA", "C1Game", "Toggle", "Network_Lan", "Liaison multiconsole", "LAN"},
      {"FRA", "C1Game", "Toggle", "Network_Type", "Xbox LIVE", "En ligne"},
      {"FRA", "C1Game", "FindGame", "Option1b", "LIVE", "En ligne"},
      {"FRA", "C1Game", "StoryMode", "Option4", "Rejoindre COOP", "Rejoindre COOP (LAN)"},
      {"FRA", "C1Game", "OnlineSettings", "Header_XBOX", "JEU Xbox LIVE", "JEU COOP"},
      {"FRA", "C1Game", "ButtonBar", "Action_ViewGamerTag", "Voir carte du joueur", "Voir le joueur"},
      {"FRA", "C1Game", "ButtonBar", "Action_LogIn", "Connexion \xC3\xA0 Xbox LIVE", "Connexion"},
      {"FRA", "C1Game", "Leaderboard", "Name", "Gamertag (h\xC3\xB4te)", "Nom (h\xC3\xB4te)"},
      {"FRA", "C1Game", "Leaderboard", "Refreshing", "Actualisation", "Recherche..."},
      {"FRA", "C1Game", "GameList", "Refreshing", "Actualisation", "Recherche..."},
      {"FRA", "C1Game", "Dialog", "NoSaveGame_Text",
       "Pas de sauvegarde d\xC3\xA9tect\xC3\xA9" "e sur le p\xC3\xA9riph\xC3\xA9rique de stockage actuel.",
       "Pas de sauvegarde d\xC3\xA9tect\xC3\xA9" "e pour ce profil."},
      {"FRA", "Engine", "Errors", "ConnectionFailed", "Echec connexion", "H\xC3\xB4te absent"},
  };
  return rules;
}

// "Join by address..." (the row stage 3 adds to Play Game), per language, UTF-8. English for anything else.
inline const char* AddressRowLabel(std::string_view lang) {
  if (lang == "DEU") return "Per Adresse beitreten...";
  if (lang == "FRA") return "Rejoindre par adresse...";
  return "Join by address...";
}

// ---- container parsing ----

namespace detail {

inline bool Be32(const std::vector<uint8_t>& d, size_t at, uint32_t& v) {
  if (at + 4 > d.size()) return false;
  v = uint32_t(d[at]) << 24 | uint32_t(d[at + 1]) << 16 | uint32_t(d[at + 2]) << 8 | d[at + 3];
  return true;
}

inline void PutBe32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(uint8_t(v >> 24)), out.push_back(uint8_t(v >> 16)), out.push_back(uint8_t(v >> 8)), out.push_back(uint8_t(v));
}

// UTF-8 <-> code points (the rules are UTF-8; Latin-1 and UTF-16 files are mapped to code points to compare and write).
inline std::u32string FromUtf8(std::string_view s) {
  std::u32string out;
  for (size_t i = 0; i < s.size();) {
    const uint8_t c = uint8_t(s[i]);
    uint32_t cp = c;
    int extra = 0;
    if (c >= 0xF0) cp = c & 0x07, extra = 3;
    else if (c >= 0xE0) cp = c & 0x0F, extra = 2;
    else if (c >= 0xC0) cp = c & 0x1F, extra = 1;
    ++i;
    for (; extra && i < s.size(); --extra, ++i) cp = cp << 6 | (uint8_t(s[i]) & 0x3F);
    out.push_back(cp);
  }
  return out;
}

// A block's text as code points, and back. `wide` = UTF-16LE (negative length), else Latin-1.
inline std::u32string Decode(const uint8_t* p, size_t bytes, bool wide) {
  std::u32string out;
  if (wide) {
    for (size_t i = 0; i + 1 < bytes; i += 2) out.push_back(uint32_t(p[i]) | uint32_t(p[i + 1]) << 8);
  } else {
    for (size_t i = 0; i < bytes; ++i) out.push_back(p[i]);
  }
  return out;
}

// False if a character does not fit the block's encoding (a rule's new text in a Latin-1 file must be Latin-1).
inline bool Encode(const std::u32string& s, bool wide, std::vector<uint8_t>& out) {
  for (const char32_t c : s) {
    if (wide) {
      if (c > 0xFFFF) return false;
      out.push_back(uint8_t(c)), out.push_back(uint8_t(c >> 8));
    } else {
      if (c > 0xFF) return false;
      out.push_back(uint8_t(c));
    }
  }
  return true;
}

inline std::string LowerAscii(std::string s) {
  for (char& c : s) c = char(std::tolower(uint8_t(c)));
  return s;
}

// "..\C1Game\Localization\INT\C1Game.INT" -> stem "c1game", extension "int" (lower case).
inline void SplitName(const std::string& name, std::string& stem, std::string& ext) {
  size_t slash = name.find_last_of("\\/");
  std::string base = name.substr(slash == std::string::npos ? 0 : slash + 1);
  while (!base.empty() && base.back() == '\0') base.pop_back();
  const size_t dot = base.rfind('.');
  stem = LowerAscii(dot == std::string::npos ? base : base.substr(0, dot));
  ext = LowerAscii(dot == std::string::npos ? "" : base.substr(dot + 1));
}

}  // namespace detail

struct Result {
  std::vector<uint8_t> data;  // the rewritten container
  int applied = 0;            // rules that changed a value
  int missing = 0;            // rules of this language that found no key with the shipped value
};

// Rewrites one language's container (lang = "INT", "DEU", "FRA"). Nothing if the bytes are not the container.
inline std::optional<Result> Apply(std::string_view lang, const std::vector<uint8_t>& in) {
  using namespace detail;
  std::vector<const Rule*> rules;
  for (const Rule& r : Rules())
    if (lang == r.lang) rules.push_back(&r);
  std::vector<bool> done(rules.size(), false);

  uint32_t count = 0;
  if (!Be32(in, 0, count) || count > 100000) return std::nullopt;
  Result result;
  result.data.assign(in.begin(), in.begin() + 4);
  size_t at = 4;
  while (at < in.size()) {  // the count is not the number of files, so read to the end
    uint32_t name_len = 0, raw_len = 0;
    if (!Be32(in, at, name_len) || name_len > 1024 || at + 8 + name_len > in.size()) return std::nullopt;
    const std::string name(reinterpret_cast<const char*>(in.data() + at + 4), name_len);
    at += 4 + name_len;
    if (!Be32(in, at, raw_len)) return std::nullopt;
    at += 4;
    const int32_t len = int32_t(raw_len);
    const bool wide = len < 0;
    const size_t bytes = wide ? size_t(-int64_t(len)) * 2 : size_t(len);
    if (at + bytes > in.size()) return std::nullopt;

    std::string stem, ext;
    SplitName(name, stem, ext);
    bool wanted = false;
    for (const Rule* r : rules) wanted |= LowerAscii(r->file) == stem;
    std::vector<uint8_t> block(in.begin() + long(at), in.begin() + long(at + bytes));
    at += bytes;
    if (wanted && ext == LowerAscii(std::string(lang))) {
      const std::u32string text = Decode(block.data(), block.size(), wide);
      std::u32string out;
      std::u32string section;
      size_t pos = 0;
      while (pos < text.size()) {
        size_t eol = pos;
        while (eol < text.size() && text[eol] != U'\n' && text[eol] != U'\r') ++eol;
        const std::u32string line = text.substr(pos, eol - pos);
        size_t trim = 0;
        while (trim < line.size() && (line[trim] == U' ' || line[trim] == U'\t')) ++trim;
        bool replaced = false;
        if (trim < line.size() && line[trim] == U'[' && line.back() == U']') {
          section = line.substr(trim + 1, line.size() - trim - 2);
        } else if (const size_t eq = line.find(U'='); eq != std::u32string::npos && !section.empty()) {
          const std::u32string key = line.substr(trim, eq - trim), value = line.substr(eq + 1);
          for (size_t k = 0; k < rules.size() && !replaced; ++k) {
            const Rule& r = *rules[k];
            if (LowerAscii(r.file) != stem || section != FromUtf8(r.section) || key != FromUtf8(r.key) ||
                value != FromUtf8(r.old_value))
              continue;
            out += line.substr(0, eq + 1) + FromUtf8(r.new_value);
            done[k] = true;
            ++result.applied;
            replaced = true;
          }
        }
        if (!replaced) out += line;
        // the line break (CR, LF or CRLF) as it was
        pos = eol;
        while (pos < text.size() && (text[pos] == U'\n' || text[pos] == U'\r')) out.push_back(text[pos++]);
      }
      // Same size as before: the game checks its files against the disc (a different size brought up "Disc Read Error"),
      // and the new wordings are mostly shorter. Trailing spaces at the end of an ini change nothing.
      if (out.size() < text.size()) out.append(text.size() - out.size(), U' ');
      std::vector<uint8_t> enc;
      if (!Encode(out, wide, enc)) return std::nullopt;
      block = std::move(enc);
    }
    // The same name, the new length (characters, negated, for UTF-16 blocks), the data.
    PutBe32(result.data, name_len);
    result.data.insert(result.data.end(), name.begin(), name.end());
    PutBe32(result.data, uint32_t(wide ? -int32_t(block.size() / 2) : int32_t(block.size())));
    result.data.insert(result.data.end(), block.begin(), block.end());
  }
  for (const bool d : done) result.missing += d ? 0 : 1;
  return result;
}

}  // namespace bots::coop_text
