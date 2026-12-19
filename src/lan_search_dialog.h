// The Join COOP list's search hint as an overlay (co-op L2); the timing rules are in lan_search_hint.h. The game's
// FindOnlineGames hook (game_hooks.cpp) calls NoteSearch(); this dialog draws, in the middle of the screen where the empty list is, when
// a search found nobody, a note saying what to check (the game's list says "Refreshing" while it searches). Takes no input.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include <imgui.h>

#include "lan_search_hint.h"

#include <rex/logging.h>
#include <rex/system/xsocket.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/window.h>

namespace bots::lan_search {

inline double SteadyNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

inline std::atomic<double> g_started_at{-1.0};
inline std::atomic<uint64_t> g_datagrams_then{0};

// Registers the dialog with the ImGui drawer (UI thread) for the seconds a note can show; set by the dialog itself.
inline std::function<void()> g_wake;

// Game thread: the game began a LAN search.
inline void NoteSearch() {
  g_datagrams_then.store(rex::system::netplay::PeerDatagrams(), std::memory_order_relaxed);
  g_started_at.store(SteadyNow(), std::memory_order_release);
  if (g_wake) g_wake();
}

inline Hint CurrentHint() {
  const double at = g_started_at.load(std::memory_order_acquire);
  if (at < 0) return Hint::kNone;
  Search s{true, at, g_datagrams_then.load(std::memory_order_relaxed)};
  return Current(s, SteadyNow(), rex::system::netplay::PeerDatagrams());
}

class SearchHintDialog : public rex::ui::ImGuiDialog {
 public:
  // Registered with the drawer only from a search until its note is gone (about 15 s): any registered dialog keeps the
  // presenter in UI-thread painting instead of presenting the game's frames directly, about 5% fps on the T480 (lanperf).
  explicit SearchHintDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {
    drawer->RemoveDialog(this);  // idle until the first search
    g_wake = [this, alive = alive_]() {
      if (rex::ui::Window* window = imgui_drawer()->window())
        window->app_context().CallInUIThread([this, alive]() {
          if (*alive) imgui_drawer()->AddDialog(this);  // UI thread only; a no-op if already registered
        });
    };
  }
  ~SearchHintDialog() override {
    *alive_ = false;
    g_wake = nullptr;
  }
  bool captures_input() const override { return false; }
  // Repaints only while there is something to show (the note's timer runs out by itself).
  bool needs_continuous_repaint() const override { return CurrentHint() != Hint::kNone; }  // the note appears when the search ends

 protected:
  void OnDraw(ImGuiIO& io) override {
    const Hint h = CurrentHint();
    if (h == Hint::kNone) {
      imgui_drawer()->RemoveDialog(this);  // the note is gone: let the presenter go back to the game's frames
      if (shown_ != Hint::kNone) {
        shown_ = Hint::kNone;
        REXLOG_INFO("lan search hint: cleared");
      }
      return;
    }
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
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace bots::lan_search
