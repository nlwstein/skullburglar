// The in-game achievement popup, in the launcher's look (setup/achievement_popup.h). It replaces the SDK's toast
// (BotsApp::CreateAchievementNotificationDialog) for two reasons:
//  - it looks like the rest of Skullburglar: the launcher's fonts, palette and corner radius, and the achievement's picture;
//  - it is a passive overlay (needs_continuous_repaint() false, SDK patch 0030). Its slide and fade follow the clock and are
//    redrawn with each frame the game outputs, so the presenter keeps presenting the game's frames directly. The SDK's toast
//    asked for a continuous UI repaint while it showed, which dropped a 60 fps game to about 40 fps for the toast's seconds.
// Like the SDK's toast it is registered with the ImGui drawer only while it has something to show: any registered dialog
// keeps the presenter in UI-thread painting.
#pragma once

#include <chrono>
#include <deque>
#include <memory>
#include <mutex>

#include <imgui.h>

#include <rex/ui/imgui_drawer.h>
#include <rex/ui/overlay/achievement_icon_cache.h>
#include <rex/ui/overlay/achievement_notification.h>
#include <rex/ui/window.h>

#include "setup/achievement_popup.h"
#include "setup/launcher_style.h"

namespace bots {

class AchievementPopupDialog : public rex::ui::AchievementNotificationDialog {
 public:
  AchievementPopupDialog(rex::ui::ImGuiDrawer* drawer, rex::ui::ImmediateDrawer* immediate_drawer, rex::Runtime* runtime)
      : AchievementNotificationDialog(drawer), icon_cache_(immediate_drawer, runtime) {
    drawer->RemoveDialog(this);  // idle until the first Push
  }
  ~AchievementPopupDialog() override { *alive_ = false; }

  // Safe from any thread, guest threads included.
  void Push(const rex::system::AchievementEvent& event) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back({event, {}, false});
    }
    if (rex::ui::Window* window = imgui_drawer()->window()) {
      window->app_context().CallInUIThread([this, alive = alive_]() {
        if (*alive) imgui_drawer()->AddDialog(this);  // UI thread only; a no-op if already registered
      });
    }
  }

  bool captures_input() const override { return false; }
  bool needs_continuous_repaint() const override { return false; }

 protected:
  void OnDraw(ImGuiIO& io) override {
    const auto now = std::chrono::steady_clock::now();
    Pending shown;
    float age = 0.0f;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      while (!queue_.empty()) {
        Pending& front = queue_.front();
        if (!front.started) front.since = now, front.started = true;
        age = std::chrono::duration<float>(now - front.since).count();
        if (age < bots::setup::kPopupSeconds) break;
        queue_.pop_front();
      }
      if (queue_.empty()) {
        imgui_drawer()->RemoveDialog(this);  // nothing left: let the presenter go back to the game's frames
        return;
      }
      shown = queue_.front();
    }
    const rex::ui::Window* window = imgui_drawer()->window();
    const float dpi = window ? float(window->GetDpi()) / float(window->GetMediumDpi()) : 1.0f;
    bots::setup::PopupContent content;
    content.name = shown.event.achievement.label;
    content.gamerscore = int(shown.event.achievement.gamerscore);
    if (rex::ui::ImmediateTexture* icon = icon_cache_.GetIcon(shown.event.achievement))
      content.icon = reinterpret_cast<ImTextureID>(icon);
    bots::setup::DrawAchievementPopup(ImGui::GetForegroundDrawList(), io.DisplaySize, dpi, bots::setup::LaunchFonts(), content, age);
  }

 private:
  struct Pending {
    rex::system::AchievementEvent event;
    std::chrono::steady_clock::time_point since;
    bool started = false;
  };

  std::mutex mutex_;
  std::deque<Pending> queue_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
  rex::ui::AchievementIconCache icon_cache_;
};

}  // namespace bots
