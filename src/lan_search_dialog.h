// The Join COOP list's search hint as an overlay (co-op L2); the timing rules are in lan_search_hint.h. The game's
// FindOnlineGames hook (game_hooks.cpp) calls NoteSearch(); this dialog draws, in the middle of the screen where the empty list is, when
// a search found nobody, a note saying what to check (the game's list says "Refreshing" while it searches). Takes no input.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <string>

#include <imgui.h>

#include "lan_search_hint.h"

#include <rex/logging.h>
#include <rex/system/xsocket.h>
#include <rex/ui/imgui_dialog.h>

namespace bots::lan_search {

inline double SteadyNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

inline std::atomic<double> g_started_at{-1.0};
inline std::atomic<uint64_t> g_datagrams_then{0};

// Game thread: the game began a LAN search.
inline void NoteSearch() {
  g_datagrams_then.store(rex::system::netplay::PeerDatagrams(), std::memory_order_relaxed);
  g_started_at.store(SteadyNow(), std::memory_order_release);
}

inline Hint CurrentHint() {
  const double at = g_started_at.load(std::memory_order_acquire);
  if (at < 0) return Hint::kNone;
  Search s{true, at, g_datagrams_then.load(std::memory_order_relaxed)};
  return Current(s, SteadyNow(), rex::system::netplay::PeerDatagrams());
}

class SearchHintDialog : public rex::ui::ImGuiDialog {
 public:
  explicit SearchHintDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}
  bool captures_input() const override { return false; }
  // Repaints only while there is something to show (the note's timer runs out by itself).
  bool needs_continuous_repaint() const override { return CurrentHint() != Hint::kNone; }  // the note appears when the search ends

 protected:
  void OnDraw(ImGuiIO& io) override {
    const Hint h = CurrentHint();
    if (h != shown_) {
      shown_ = h;
      REXLOG_INFO("lan search hint: {}", h == Hint::kNoGames ? "no games found (note shown)" : h == Hint::kSearching ? "searching" : "cleared");
    }
    if (h != Hint::kNoGames) return;  // while it searches the game's own list says "Refreshing"
    const float scale = std::max(1.0f, io.DisplaySize.y / 720.0f) * 1.5f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));  // in the middle of the game's empty list
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * scale, 6.0f * scale));
    if (ImGui::Begin("##bots_lan_search_hint", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoMove)) {
      ImGui::SetWindowFontScale(scale);
      ImGui::TextUnformatted(Text(h));
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
  }

 private:
  Hint shown_ = Hint::kNone;
};

}  // namespace bots::lan_search
