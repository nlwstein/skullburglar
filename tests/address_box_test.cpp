// Unit test for src/address_box_logic.h, built against the patched SDK's headers like netplay_addr_test.cpp:
//   c++ -std=c++20 -Wall -Werror -I src -I <patched sdk>/include tests/address_box_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>

#include "address_box_logic.h"

using namespace bots::address_box;

static int g_fail = 0;
#define CHECK(c)                                       \
  do {                                                 \
    if (!(c)) {                                        \
      std::printf("FAIL line %d: %s\n", __LINE__, #c); \
      ++g_fail;                                        \
    }                                                  \
  } while (0)

int main() {
  // empty is fine (clears the list)
  CHECK(Parse("").ok && Parse("").normalized.empty() && Parse("   ").ok);
  // one address, several, with the launcher's separators; a port and a scheme are dropped
  CHECK(Parse("192.168.1.20").normalized == "192.168.1.20");
  CHECK(Parse("10.0.0.2, buddy.example;10.0.0.3").normalized == "10.0.0.2, buddy.example, 10.0.0.3");
  CHECK(Parse("10.0.0.2:8000").normalized == "10.0.0.2");
  CHECK(Parse("10.0.0.2 10.0.0.2").count == 1);
  // not an address, not a name
  CHECK(!Parse("10.0.0.256").ok);
  CHECK(!Parse("10.0.0").ok);
  CHECK(!Parse("not an address!").ok);
  CHECK(!Parse("1.2.3.4, 999.1.1.1").ok);
  CHECK(!Parse("10.0.0.256").error.empty());
  // this computer's own address is refused
  CHECK(!Parse("192.168.1.5", {"192.168.1.5", "26.1.2.3"}).ok);
  CHECK(Parse("192.168.1.6", {"192.168.1.5"}).ok);
  // keypad: wraps both ways
  CHECK(MoveCursor(0, -1, 0) == 3 && MoveCursor(3, 1, 0) == 0);
  CHECK(MoveCursor(0, 0, -1) == 12 && MoveCursor(12, 0, 1) == 0);
  CHECK(MoveCursor(5, 1, 1) == 10);
  // keypad keys
  std::string t;
  t = Press(t, kKeys[0]);  // 1
  t = Press(t, kKeys[7]);  // .
  t = Press(t, kKeys[12]);  // 0
  CHECK(t == "1.0");
  t = Press(t, kKeys[3]);  // delete
  CHECK(t == "1.");
  t = Press(t, kKeys[13]);  // clear
  CHECK(t.empty());
  CHECK(Press("", kKeys[3]).empty());                  // delete on nothing
  CHECK(Press("abc", kKeys[14]) == "abc");             // Join leaves the text
  CHECK(Press(std::string(120, '1'), kKeys[0]).size() == 120);  // a limit
  // every key has a label and the action kinds are where the pad hints say
  CHECK(kKeys[14].action == Action::kJoin && kKeys[15].action == Action::kCancel);
  if (g_fail) return 1;
  std::printf("address_box_test: ok\n");
  return 0;
}
