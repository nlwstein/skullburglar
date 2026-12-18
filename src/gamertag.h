// The default player name for LAN co-op (L3): two computers that both call their player "User" can't be told apart in
// the game list or in the game. The default is the computer's user name made safe for the game, or "Player-" and four hex
// digits when that is empty or too generic to tell two players apart. A name the player sets (launcher, bots.toml or
// --user_gamertag) always wins; this only picks the default. No SDK, no OS: tests/gamertag_test.cpp builds this alone;
// the OS lookup is in coop.cpp.
#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace bots {

// The longest name the profile keeps (UserProfile cuts the name at 15 bytes; 15 is also an Xbox gamertag's limit).
inline constexpr size_t kGamertagMax = 15;

// What a name looks like when it is made safe: ASCII letters, digits, space, underscore and hyphen only (the game's
// fonts and the 15-byte cut can't be trusted with anything else, and a cut in the middle of a UTF-8 character would
// leave junk), no leading or trailing spaces, runs of spaces folded to one, at most kGamertagMax bytes. Characters that
// are not allowed are dropped, so "Jos\xC3\xA9" becomes "Jos". May be empty.
inline std::string SanitizeGamertag(std::string_view name) {
  std::string out;
  for (const unsigned char c : name) {
    const bool ok = (c < 0x80) && (std::isalnum(c) || c == '_' || c == '-');
    if (ok) {
      out.push_back(char(c));
    } else if (c == ' ' || c == '\t' || c == '.') {
      if (!out.empty() && out.back() != ' ') out.push_back(' ');
    }  // everything else (accents, symbols, path characters) is dropped
    if (out.size() >= kGamertagMax + 1) break;  // one over, so a trailing space is seen and trimmed below
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  if (out.size() > kGamertagMax) out.resize(kGamertagMax);
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

// User names that many computers share, so they say nothing about who is playing.
inline bool GenericUserName(std::string_view name) {
  std::string lower;
  for (const unsigned char c : name) lower.push_back(char(std::tolower(c)));
  for (const char* g : {"user", "root", "deck", "admin", "administrator", "guest", "owner", "player", "default",
                        "pi", "ubuntu", "steam", "gamer", "pc", "home", "me", "mobile", "nobody"}) {
    if (lower == g) return true;
  }
  return false;
}

// "-XXXX" (hyphen and four hex digits from `seed`).
inline std::string GamertagSuffix(uint32_t seed) {
  char buf[8];
  std::snprintf(buf, sizeof(buf), "-%04X", unsigned(seed & 0xFFFF));
  return buf;
}

// The default name. os_user: the computer's user name (may be empty or not ASCII). seed: anything that stays the same
// for this computer and user between runs (a hash of the computer name and the user name), so the suffix doesn't
// change at every start.
inline std::string DefaultGamertag(std::string_view os_user, uint32_t seed) {
  const std::string name = SanitizeGamertag(os_user);
  if (name.empty()) return "Player" + GamertagSuffix(seed);
  if (GenericUserName(name)) {
    std::string base = name.substr(0, kGamertagMax - 5);  // room for the 5-byte suffix
    while (!base.empty() && base.back() == ' ') base.pop_back();
    return base + GamertagSuffix(seed);
  }
  return name;
}

// A stable 32-bit hash (FNV-1a) of the text, for the seed.
inline uint32_t GamertagSeed(std::string_view text) {
  uint32_t h = 2166136261u;
  for (const unsigned char c : text) h = (h ^ c) * 16777619u;
  return h;
}

}  // namespace bots
