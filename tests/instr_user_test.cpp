// Unit test for the `user=N` command word of the instrumentation channel (src/instr_user.h).
#include <cstdio>
#include <string>

#include "instr_user.h"

static int failures = 0;
static void Check(const char* in, int want_user, const char* want_line) {
  std::string line = in;
  const int user = bots::instr::TakeUser(line);
  if (user != want_user || line != want_line) {
    std::printf("FAIL \"%s\": user %d (want %d), line \"%s\" (want \"%s\")\n", in, user, want_user, line.c_str(),
                want_line);
    ++failures;
  }
}

int main() {
  Check("press A", -1, "press A");
  Check("press A user=1", 1, "press A ");
  Check("user=1 stick L 1 0", 1, " stick L 1 0");
  Check("hold  RT   user=0", 0, "hold  RT   ");
  Check("inspect pawn user=3 Health", 3, "inspect pawn  Health");
  Check("press A user=4", -1, "press A user=4");
  Check("press A user=12", -1, "press A user=12");
  Check("press A xuser=1", -1, "press A xuser=1");
  Check("press A user=", -1, "press A user=");
  Check("", -1, "");
  Check("press A user=1 user=0", 1, "press A  user=0");
  if (!failures) std::printf("instr_user_test: ok\n");
  return failures ? 1 : 0;
}
