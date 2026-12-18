// The Join COOP list's search hint: tests the timing in src/lan_search_hint.h.
#include <cstdio>
#include <cstring>

#include "lan_search_hint.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  using namespace bots::lan_search;
  Search none;
  CHECK(Current(none, 100, 0) == Hint::kNone);  // no search yet: nothing to say
  const Search s = Begin(100.0, 7);
  CHECK(Current(s, 100.0, 7) == Hint::kSearching);
  CHECK(Current(s, 102.4, 7) == Hint::kSearching);
  CHECK(Current(s, 102.4, 9) == Hint::kSearching);  // still searching, answers or not
  CHECK(Current(s, 103.0, 7) == Hint::kNoGames);    // nobody sent anything
  CHECK(Current(s, 103.0, 8) == Hint::kNone);       // somebody did: the game's list shows them
  CHECK(Current(s, 114.0, 7) == Hint::kNoGames);
  CHECK(Current(s, 115.0, 7) == Hint::kNone);       // the note goes away by itself
  CHECK(Current(s, 99.0, 7) == Hint::kNone);        // a clock that went backwards
  CHECK(Current(Begin(120.0, 7), 120.5, 7) == Hint::kSearching);  // a new search (refresh) starts over
  CHECK(std::strlen(Text(Hint::kSearching)) > 10 && std::strlen(Text(Hint::kNoGames)) > 40 && !*Text(Hint::kNone));
  if (failures) return 1;
  std::puts("lan_search_hint_test: ok");
}
