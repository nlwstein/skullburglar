// Plain-assert tests for the SDK's rex/audio/callback_gap.h (patches/rexglue-sdk/0041). Needs a patched SDK checkout:
//   SUBMODULES=0 tools/ci/sdk.sh /tmp/sdk && c++ -std=c++20 -I /tmp/sdk/include tests/audio_callback_gap_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>

#include <rex/audio/callback_gap.h>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  using namespace rex::audio;
  constexpr double kCallback = 1024.0 / 48000.0;  // one SDL buffer at 48 kHz, 21.3 ms
  // The first callback has no gap; normal callbacks are far below both thresholds.
  {
    CallbackGap g;
    CHECK(g.Note(100.0) == 0.0);
    double worst = 0;
    for (int i = 1; i <= 1000; ++i) {
      const double gap = g.Note(100.0 + i * kCallback);
      worst = gap > worst ? gap : worst;
    }
    CHECK(worst < kCallbackGapLogS);
  }
  // Gaps seen in normal play on a Mac (up to 1.8 s at the main menu) are logged but never reopen the output.
  {
    CallbackGap g;
    g.Note(10.0);
    const double gap = g.Note(11.8);
    CHECK(gap >= kCallbackGapLogS && gap < kCallbackGapReopenS);
  }
  // A stop (120 s process suspend; a 1h48m sleep) reopens it, and the callback right after is normal again.
  {
    CallbackGap g;
    g.Note(10.0);
    CHECK(g.Note(130.0) >= kCallbackGapReopenS);
    CHECK(g.Note(130.0 + kCallback) < kCallbackGapLogS);
    CHECK(g.Note(130.0 + kCallback + 6485.2) >= kCallbackGapReopenS);
  }
  // Time spent inside our own callback is not a gap: a callback that blocked 2.3 s on a log write to a stalling disk
  // (a Mac during the cold pipeline warm-up) must not reopen. Done reports how long it took instead.
  {
    CallbackGap g;
    g.Note(10.0);
    CHECK(g.Done(10.0 + 0.0001) < kCallbackGapLogS);
    g.Note(10.0 + kCallback);
    CHECK(g.Done(10.0 + kCallback + 2.25) >= kCallbackGapLogS);
    CHECK(g.Note(10.0 + 2 * kCallback + 2.25) < kCallbackGapLogS);
    CHECK(g.Done(10.0 + 2 * kCallback + 2.2501) < kCallbackGapLogS);
    // A stop between callbacks (after Done) is still measured in full.
    CHECK(g.Note(10.0 + 2 * kCallback + 2.2501 + 120.0) >= kCallbackGapReopenS);
    // Done before any Note is harmless.
    CallbackGap h;
    CHECK(h.Done(5.0) == 0.0);
    CHECK(h.Note(6.0) == 0.0);
  }
  // A clock going backwards never reads as a gap.
  {
    CallbackGap g;
    g.Note(50.0);
    CHECK(g.Note(40.0) == 0.0);
    CHECK(g.Note(40.0 + kCallback) < kCallbackGapLogS);
  }
  // Only CoreAudio (SDL's macOS/iOS/tvOS backend, the AudioQueue) catches up a stop, so only it reopens. On PipeWire a
  // reopen after a 120 s stop left the game silent; 1.24.0's stream survives the same stop.
  CHECK(ReopenAfterStopApplies("coreaudio"));
  for (const char* other : {"pipewire", "pulseaudio", "alsa", "wasapi", "directsound", "aaudio", "opensles", "dummy", "disk", ""}) {
    CHECK(!ReopenAfterStopApplies(other));
  }
  // The thresholds keep their order: every reopen is also logged.
  CHECK(kCallbackGapLogS < kCallbackGapReopenS);
  if (failures) return 1;
  std::printf("audio_callback_gap_test: ok\n");
  return 0;
}
