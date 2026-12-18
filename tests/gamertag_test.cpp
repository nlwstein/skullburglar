// Plain-assert tests for src/gamertag.h: the default LAN co-op player name.
// Run: c++ -std=c++20 -Wall -Werror -I src tests/gamertag_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <string>

#include "gamertag.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  using namespace bots;
  // A normal user name is the name, as it is.
  CHECK(DefaultGamertag("sam", 0x1234) == "sam");
  CHECK(DefaultGamertag("Sam Jones", 0x1234) == "Sam Jones");
  CHECK(DefaultGamertag("sam_the-man", 1) == "sam_the-man");
  // Limits: at most 15 bytes, no trailing space left by the cut.
  CHECK(DefaultGamertag("abcdefghijklmnopqrstuvwxyz", 1) == "abcdefghijklmno");
  CHECK(DefaultGamertag("abcdefghijklmn pqrs", 1) == "abcdefghijklmn");
  CHECK(SanitizeGamertag("abcdefghijklmnopqrstuvwxyz").size() == kGamertagMax);
  // Characters the game can't show are dropped, never cut in half.
  CHECK(SanitizeGamertag("Jos\xC3\xA9") == "Jos");
  CHECK(SanitizeGamertag("DOMAIN\\user") == "DOMAINuser");
  CHECK(SanitizeGamertag("  a   b  ") == "a b");
  CHECK(SanitizeGamertag("first.last") == "first last");
  CHECK(SanitizeGamertag("\xE5\xBC\xA0\xE4\xBC\x9F") == "");  // all non-ASCII
  CHECK(SanitizeGamertag("") == "");
  CHECK(SanitizeGamertag("x\n\ty") == "x y");
  // Empty or all-unusable: Player-XXXX with the seed.
  CHECK(DefaultGamertag("", 0xABCD) == "Player-ABCD");
  CHECK(DefaultGamertag("\xE5\xBC\xA0\xE4\xBC\x9F", 0x1) == "Player-0001");
  CHECK(DefaultGamertag("   ", 0xFFFFF) == "Player-FFFF");
  // Generic names get the suffix so two such computers differ.
  CHECK(DefaultGamertag("root", 0x00AB) == "root-00AB");
  CHECK(DefaultGamertag("Administrator", 0x00AB) == "Administra-00AB");
  CHECK(DefaultGamertag("deck", 0x1F) == "deck-001F");
  CHECK(DefaultGamertag("User", 0x2) == "User-0002");
  CHECK(DefaultGamertag("root", 1).size() <= kGamertagMax);
  CHECK(DefaultGamertag("Administrator", 1).size() <= kGamertagMax);
  CHECK(DefaultGamertag("Administrator", 1) != DefaultGamertag("Administrator", 2));
  // The seed is stable and differs between texts.
  CHECK(GamertagSeed("a") == GamertagSeed("a"));
  CHECK(GamertagSeed("a") != GamertagSeed("b"));
  CHECK(GamertagSeed("") == 2166136261u);
  // Whatever goes in, the result is never empty and never longer than the limit.
  for (const char* in : {"", " ", "a", "root", "\xFF\xFE", "Very Long User Name Indeed", "ADMIN", "x.y.z"}) {
    const std::string n = DefaultGamertag(in, 0x9999);
    CHECK(!n.empty());
    CHECK(n.size() <= kGamertagMax);
    CHECK(n.front() != ' ' && n.back() != ' ');
  }
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("gamertag_test: ok\n");
  return 0;
}
