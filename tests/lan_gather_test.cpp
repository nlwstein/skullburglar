// Unit test for src/lan_gather.h: c++ -std=c++20 -Wall -Werror -I src tests/lan_gather_test.cpp
#include <cstdio>
#include <cstring>

#include "lan_gather.h"

using namespace bots::lan_gather;

static int g_fail = 0;
#define CHECK(c)                                          \
  do {                                                    \
    if (!(c)) {                                           \
      std::printf("FAIL line %d: %s\n", __LINE__, #c);    \
      ++g_fail;                                           \
    }                                                     \
  } while (0)

static float AsFloat(uint32_t bits) {
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

int main() {
  CHECK(GraceMs(nullptr) == kDefaultGraceMs);
  CHECK(GraceMs("") == kDefaultGraceMs);
  CHECK(GraceMs("abc") == kDefaultGraceMs);
  CHECK(GraceMs("12x") == kDefaultGraceMs);
  CHECK(GraceMs("-5") == kDefaultGraceMs);
  CHECK(GraceMs("0") == 0);  // the old behavior
  CHECK(GraceMs("250") == 250);
  CHECK(GraceMs("5000") == 5000);
  CHECK(GraceMs("999999") == kMaxGraceMs);

  CHECK(AsFloat(GraceSecondsBits(500)) == 0.5f);
  CHECK(AsFloat(GraceSecondsBits(2000)) == 2.0f);
  CHECK(GraceSecondsBits(0) == 0u);

  const uint32_t sub = 0x40A00000u;
  // from the answer handler, search running, the FindOnlineGames complete delegates: held
  CHECK(HoldCompletion(true, sub, sub + 1840u, 2, 500));
  // grace 0 = old behavior
  CHECK(!HoldCompletion(true, sub, sub + 1840u, 2, 0));
  // from the search timer (not the answer handler): never held, or the search could not end
  CHECK(!HoldCompletion(false, sub, sub + 1840u, 2, 500));
  // another delegate list, or a search that is not running (host side, finished, cancelled)
  CHECK(!HoldCompletion(true, sub, sub + 1744u, 2, 500));
  CHECK(!HoldCompletion(true, sub, sub + 1840u, 1, 500));
  CHECK(!HoldCompletion(true, sub, sub + 1840u, 0, 500));

  if (g_fail) return 1;
  std::printf("lan_gather_test: ok\n");
  return 0;
}
