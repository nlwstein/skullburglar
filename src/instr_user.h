// The "user=N" word of an instrumentation command (BOTS_INSTR control channel): which local player it is for.
// Pure string logic, unit tested in tests/instr_user_test.cpp.
#pragma once

#include <string>

namespace bots::instr {

// Removes the first whole word "user=N" (N 0..3) from `line` and returns N; -1 (line unchanged) when there is none.
// Only a whole word counts: "xuser=1" and "user=12" are left alone.
inline int TakeUser(std::string& line) {
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t j = i;
    while (j < line.size() && line[j] != ' ' && line[j] != '\t') ++j;
    if (j - i == 6 && line.compare(i, 5, "user=") == 0 && line[i + 5] >= '0' && line[i + 5] <= '3') {
      const int user = line[i + 5] - '0';
      line.erase(i, 6);
      return user;
    }
    i = j;
  }
  return -1;
}

}  // namespace bots::instr
