// Plain-assert tests for src/split_renderer.h: split-screen co-op forces the pre-1.0 renderer (the 1.22.1 safeguard).
// Run: c++ -std=c++20 -I src tests/split_renderer_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <cstring>

#include "split_renderer.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  using namespace bots;
  // The safeguard is on unless BOTS_SPLIT_PRE1 is exactly "0".
  CHECK(SplitPre1SafeguardOn(nullptr));
  CHECK(SplitPre1SafeguardOn(""));
  CHECK(SplitPre1SafeguardOn("1"));
  CHECK(SplitPre1SafeguardOn("off"));
  CHECK(!SplitPre1SafeguardOn("0"));

  // Split-screen forces pre-1.0 only when it is on and the safeguard is on.
  CHECK(SplitForcesPre1(true, true));
  CHECK(!SplitForcesPre1(true, false));
  CHECK(!SplitForcesPre1(false, true));
  CHECK(!SplitForcesPre1(false, false));

  // Split-screen off: the renderer choice is exactly what it was (single-player and LAN co-op unchanged).
  CHECK(ChooseN1(true, true, "new", false));
  CHECK(ChooseN1(true, true, "", false));
  CHECK(ChooseN1(true, true, "native", false));  // an old launcher's value lands on the new renderer
  CHECK(!ChooseN1(true, true, "pre1", false));
  CHECK(!ChooseN1(false, true, "new", false));   // a build without n1
  CHECK(!ChooseN1(true, false, "new", false));   // the emulated GPU backend

  // Split-screen on: pre-1.0 whatever the setting says.
  CHECK(!ChooseN1(true, true, "new", true));
  CHECK(!ChooseN1(true, true, "", true));
  CHECK(!ChooseN1(true, true, "pre1", true));
  // The safeguard lifted: the setting decides again.
  CHECK(ChooseN1(true, true, "new", SplitForcesPre1(true, SplitPre1SafeguardOn("0"))));

  // The notice: one line, the agreed wording.
  CHECK(std::strchr(kSplitScreenRendererNotice, '\n') == nullptr);
  CHECK(std::strcmp(kSplitScreenRendererNotice,
                    "Split-screen uses the Pre-1.0 renderer for now \xE2\x80\x94 the new renderer doesn't draw player 2 yet.") == 0);
  if (failures) return 1;
  std::printf("split_renderer_test: ok\n");
  return 0;
}
