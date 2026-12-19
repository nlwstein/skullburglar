// The Join COOP list shows every host that answers, not only the first one (coopl1d). The game's LAN search tells the
// list "search finished" on the FIRST answer it receives; the list then fills itself from the results it has at that
// moment (one) and a second host's answer, a few milliseconds later, arrives after the list was built. This keeps the
// search open for a short grace period after each answer, so answers that come close together land in one list.
// Pure logic: no SDK, no OS (tests/lan_gather_test.cpp builds this alone); the hooks are in game_hooks.cpp.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace bots::lan_gather {

inline constexpr int kDefaultGraceMs = 500;  // how long after the latest answer the search still waits for more
inline constexpr int kMaxGraceMs = 5000;

// BOTS_LAN_GRACE_MS: unset or not a number = the default; 0 = the old behavior (the first answer finishes the search);
// anything above kMaxGraceMs is cut to it. Negative = the default.
inline int GraceMs(const char* text) {
  if (!text || !*text) return kDefaultGraceMs;
  char* end = nullptr;
  const long v = std::strtol(text, &end, 10);
  if (end == text || *end != '\0' || v < 0) return kDefaultGraceMs;
  return v > kMaxGraceMs ? kMaxGraceMs : int(v);
}

// The grace period as the IEEE single (seconds) the game keeps in its LanQueryTimeout field.
inline uint32_t GraceSecondsBits(int ms) {
  const float s = float(ms) / 1000.0f;
  uint32_t bits;
  std::memcpy(&bits, &s, sizeof(bits));
  return bits;
}

// Whether the "search finished" notification is held back. It is when the call comes from the answer handler (not from
// the search timer, which is the one that may finish the search), is addressed to the subsystem's own FindOnlineGames
// complete delegates (subsystem + 1840), the search is running (state 2) and a grace period is set.
inline bool HoldCompletion(bool in_answer_handler, uint32_t subsystem, uint32_t delegates, uint32_t state, int grace_ms) {
  return grace_ms > 0 && in_answer_handler && state == 2 && delegates == subsystem + 1840u;
}

}  // namespace bots::lan_gather
