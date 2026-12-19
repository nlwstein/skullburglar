// Split-screen co-op and the renderer (the 1.22.1 safeguard, lifted by this commit). The new renderer used to draw only
// the first view of the split-screen view family, so player 2's half stayed empty; hybrid.cpp now publishes every
// view's camera and the renderer draws each into its half (BOTS_N1_VIEWS=0 restores the first view only). With that,
// split-screen follows the `renderer` setting like everything else. BOTS_SPLIT_PRE1=1 brings the old safeguard back (a
// split-screen session uses the pre-1.0 renderer whatever the setting says). The saved setting is never changed.
// No SDK, no OS: tests/split_renderer_test.cpp builds this alone. The callers are renderer_choice.h (the decision),
// widescreen.cpp (16:10), graphics_summary.h (the log line) and the launcher (the notice).
#pragma once

#include <cstring>
#include <string_view>

namespace bots {

// The one-line notice the launcher shows on the split-screen setting, on the renderer card and next to Play.
inline constexpr const char* kSplitScreenRendererNotice =
    "Split-screen uses the Pre-1.0 renderer for now \xE2\x80\x94 the new renderer doesn't draw player 2 yet.";

// The switch: BOTS_SPLIT_PRE1=1 turns the safeguard back on (split-screen draws with the pre-1.0 renderer). Anything
// else, or unset, leaves the new renderer in charge of split-screen.
inline bool SplitPre1SafeguardOn(const char* env_value) { return env_value && std::strcmp(env_value, "1") == 0; }

// True when this session's split-screen forces the pre-1.0 renderer.
inline bool SplitForcesPre1(bool split_screen, bool safeguard_on) { return split_screen && safeguard_on; }

// Whether the new renderer draws: the build has it, the GPU backend is the native one, the player did not pick pre1, and
// split-screen is not forcing the pre-1.0 renderer.
inline bool ChooseN1(bool has_n1, bool native_gpu, std::string_view renderer_setting, bool split_forces_pre1) {
  if (!has_n1 || !native_gpu || split_forces_pre1) return false;
  return renderer_setting != "pre1";
}

// What the "summary: graphics:" line says for a forced renderer.
inline constexpr const char* kSplitForcedRendererText = "pre1 (forced: split-screen)";

}  // namespace bots
