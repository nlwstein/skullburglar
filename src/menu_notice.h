// A short notice drawn over the game by our ImGui overlay, for things the game's own menus have no words for (stage 1 of
// the co-op menus: hosting could not start). Any thread calls Show(); the dialog draws it for a few seconds, on top of
// whatever screen is up, and takes no input. Same pattern as lan_search_dialog.h.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#include <imgui.h>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>

namespace bots::notice {

inline double SteadyNow() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

inline std::mutex g_mutex;
inline std::string g_text;
inline std::atomic<double> g_until{0.0};
// Where it goes: the middle near the top, or the top right corner for a notice that can show over the launcher or the
// loading screen, whose game title fills the top left (B-409).
enum class Place { kTop, kTopRight };
inline std::atomic<Place> g_place{Place::kTop};
// Registers the dialog with the ImGui drawer (UI thread) while a notice shows; set by the dialog itself.
inline std::function<void()> g_wake;

inline void Show(const std::string& text, double seconds = 10.0, Place place = Place::kTop) {
  g_place.store(place, std::memory_order_relaxed);
  {
    std::lock_guard lock(g_mutex);
    g_text = text;
  }
  g_until.store(SteadyNow() + seconds, std::memory_order_release);
  REXLOG_INFO("notice: {}", text);
  if (g_wake) g_wake();
}

inline bool Showing() { return SteadyNow() < g_until.load(std::memory_order_acquire); }

class NoticeDialog : public rex::ui::ImGuiDialog {
 public:
  // Registered with the drawer only while a notice shows: a registered dialog keeps the presenter in UI-thread painting
  // (about 5% fps on slow machines), the rule of lan_search_dialog.h.
  explicit NoticeDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {
    drawer->RemoveDialog(this);
    g_wake = [this, alive = alive_]() {
      if (rex::ui::Window* window = imgui_drawer()->window())
        window->app_context().CallInUIThread([this, alive]() {
          if (*alive) imgui_drawer()->AddDialog(this);
        });
    };
  }
  ~NoticeDialog() override {
    *alive_ = false;
    g_wake = nullptr;
  }
  bool captures_input() const override { return false; }
  bool needs_continuous_repaint() const override { return Showing() || !removed_; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (!Showing()) {
      imgui_drawer()->RemoveDialog(this);
      removed_ = true;
      return;
    }
    removed_ = false;
    std::string text;
    {
      std::lock_guard lock(g_mutex);
      text = g_text;
    }
    const float scale = std::max(1.0f, io.DisplaySize.y / 720.0f) * 1.3f;
    // In the corner it takes under half the width, clear of the title.
    const bool corner = g_place.load(std::memory_order_relaxed) == Place::kTopRight;
    const float edge = 12.0f * scale, width = io.DisplaySize.x * (corner ? 0.45f : 0.8f);
    if (corner)
      ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - edge, edge), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    else
      ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.12f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.8f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(width, io.DisplaySize.y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * scale, 8.0f * scale));
    if (ImGui::Begin("##bots_notice", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                         ImGuiWindowFlags_NoMove)) {
      ImGui::SetWindowFontScale(scale);
      ImGui::PushTextWrapPos(corner ? width - 24.0f * scale : io.DisplaySize.x * 0.7f);
      ImGui::TextUnformatted(text.c_str());
      ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
  }

 private:
  std::atomic<bool> removed_{true};
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace bots::notice
