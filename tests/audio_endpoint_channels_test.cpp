// Tests for the SDK's rex/audio/endpoint_channels.h (patches/rexglue-sdk/0042): when the game's 5.1 sound is mixed to
// stereo by us and when it goes out as six channels. Build it like audio_callback_gap_test.cpp.
#include <cstdio>

#include <rex/audio/endpoint_channels.h>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  using rex::audio::ChannelsToRequest;
#if defined(__linux__) && !defined(__ANDROID__)
  // Stereo and mono devices get our own fold (a Steam Deck's speakers and headphones, GitHub issue 51).
  CHECK(ChannelsToRequest("pipewire", 2, 6) == 2);
  CHECK(ChannelsToRequest("pulseaudio", 2, 6) == 2);
  CHECK(ChannelsToRequest("pulseaudio", 1, 6) == 2);
#endif
  // Surround devices keep all six channels.
  CHECK(ChannelsToRequest("pipewire", 6, 6) == 6);
  CHECK(ChannelsToRequest("pulseaudio", 8, 6) == 6);
  CHECK(ChannelsToRequest("coreaudio", 4, 6) == 6);
  // Unknown layout: as before.
  CHECK(ChannelsToRequest("pipewire", 0, 6) == 6);
  // These backends say 2 channels for every device before it is opened, so it proves nothing.
  CHECK(ChannelsToRequest("alsa", 2, 6) == 6);
  CHECK(ChannelsToRequest("wasapi", 2, 6) == 6);
  CHECK(ChannelsToRequest("dummy", 2, 6) == 6);
  // A stream that is stereo already (Android) stays stereo.
  CHECK(ChannelsToRequest("pipewire", 2, 2) == 2);
  CHECK(ChannelsToRequest("pipewire", 6, 2) == 2);
  if (failures == 0) std::printf("audio_endpoint_channels_test: ok\n");
  return failures != 0;
}
