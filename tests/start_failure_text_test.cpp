// c++ -std=c++20 -I src tests/start_failure_text_test.cpp
#include <cstdio>
#include <string>

#include "gfx/start_failure_text.h"

static int failures = 0;

static void Check(const std::string& in, size_t width, const std::string& want) {
  const std::string got = bots::gfx::WrapLines(in, width);
  if (got == want) return;
  ++failures;
  std::printf("WrapLines(\"%s\", %zu)\n  got:  \"%s\"\n  want: \"%s\"\n", in.c_str(), width, got.c_str(), want.c_str());
}

// The longest line of `s`, in code points.
static size_t Longest(const std::string& s) {
  size_t best = 0, n = 0;
  for (char c : s) {
    if (c == '\n') n = 0;
    else if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++n;
    if (n > best) best = n;
  }
  return best;
}

int main() {
  Check("", 10, "");
  Check("short", 10, "short");
  Check("exactly te", 10, "exactly te");
  Check("one two three", 7, "one two\nthree");
  Check("one two three", 8, "one two\nthree");
  Check("a\n\nb\n", 10, "a\n\nb\n");
  Check("abcdefghij", 4, "abcd\nefgh\nij");
  Check("/opt/games/logs/game.log", 14, "/opt/games/\nlogs/game.log");
  Check("D:\\Games\\logs\\game.log", 16, "D:\\Games\\logs\\\ngame.log");
  Check("see /a/very/long/path", 10, "see\n/a/very/\nlong/path");
  Check("éééé éééé", 4, "éééé\néééé");  // counted in characters, not bytes
  Check("éééééé", 4, "éééé\néé");
  // Whatever goes in, no line is longer than the width.
  std::string mixed;
  for (int i = 0; i < 400; ++i) mixed += i % 37 == 0 ? " " : i % 91 == 0 ? "/" : i % 53 == 0 ? "é" : "x";
  for (size_t w : {1, 7, 72, 127}) {
    if (Longest(bots::gfx::WrapLines(mixed, w)) > w) ++failures, std::printf("a line is longer than %zu\n", w);
  }
  if (!failures) std::printf("ok\n");
  return failures != 0;
}
