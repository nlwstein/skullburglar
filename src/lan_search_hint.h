// The Join COOP list's search hint (co-op L2): the game's list stays blank while it searches (about 2 s) and when it finds
// nobody. The overlay (lan_search_dialog.h) shows "Searching..." during the search and, if no other machine has sent
// anything by the end, "No games found" with what to check, for a few seconds. Pure, so tests/lan_search_hint_test.cpp can
// cover it.
#pragma once

#include <cstdint>

namespace bots::lan_search {

constexpr double kSearchSeconds = 2.5;   // the game's search runs 2 s; a beat more for the last answers
constexpr double kNoGamesSeconds = 12.0; // how long the "no games" note stays after a search

enum class Hint { kNone, kSearching, kNoGames };

struct Search {
  bool started = false;
  double at = 0;               // when the game started its last search (seconds, any steady clock)
  uint64_t datagrams_then = 0; // netplay::PeerDatagrams() at that moment
};

inline Search Begin(double now, uint64_t datagrams) { return Search{true, now, datagrams}; }

// `datagrams` is the count now. Something from another machine since the search began means somebody answered (or a game
// is running): the game's own list shows them, so no note.
inline Hint Current(const Search& s, double now, uint64_t datagrams) {
  if (!s.started || now < s.at) return Hint::kNone;
  const double age = now - s.at;
  if (age < kSearchSeconds) return Hint::kSearching;
  if (age < kSearchSeconds + kNoGamesSeconds && datagrams == s.datagrams_then) return Hint::kNoGames;
  return Hint::kNone;
}

inline const char* Text(Hint h) {
  switch (h) {
    case Hint::kSearching: return "Searching for games on your network...";
    case Hint::kNoGames:
      return "No games found. Check that the host is waiting in the lobby and is on the same network.\n"
             "On a VPN or virtual network, set \"Join by address\" in the launcher's Co-op page.";
    default: return "";
  }
}

}  // namespace bots::lan_search
