// The game's "Disc Read Error" (B-457). When UE3 can't read one of its files it calls the console's dirty disc screen,
// which the SDK draws as a small box about "unimplemented file IO calls" that a controller can't close, and then exits.
// disc_error.cpp takes the game's call instead and shows this: plain words, where to check the files, closed with a
// controller, keyboard or mouse. The log gets the last files the game opened, so a report names them.
#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include <imgui.h>

#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/window.h>

#include "setup/pad_nav.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace bots::disc_error {

#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
inline constexpr const char* kWhatToDo = "Import the game files again from your disc image.";  // no launcher there
#else
inline constexpr const char* kWhatToDo =
    "Start Skullburglar again. In the launcher, open Game files and choose Check the game files.";
#endif

// The last files the game opened (guest paths, such as D:\C1Game\...), the last few packages kept apart. A damaged file
// is read some time after it was opened, often with others opened in between, so these say where to look, not which
// file is bad: the launcher's check does that.
inline std::mutex g_mutex;
inline std::string g_last_file;
inline std::deque<std::string> g_packages;  // newest first
inline constexpr size_t kKeptPackages = 8;

inline void NoteOpen(std::string_view path) {
  std::string end(path.substr(path.size() > 4 ? path.size() - 4 : 0));
  for (char& c : end) c = char(std::tolower(static_cast<unsigned char>(c)));
  if (end == ".log") return;  // the game's own log, which it writes
  std::lock_guard lock(g_mutex);
  g_last_file.assign(path);
  if (end != ".xxx") return;
  g_packages.emplace_front(path);
  if (g_packages.size() > kKeptPackages) g_packages.pop_back();
}

inline std::atomic<bool> g_open{false}, g_closed{false};
// Registers the dialog with the ImGui drawer (UI thread); set by the dialog itself.
inline std::function<void()> g_wake;

class Dialog : public rex::ui::ImGuiDialog {
 public:
  // Registered with the drawer only once the error happens (see menu_notice.h).
  explicit Dialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {
    drawer->RemoveDialog(this);
    g_wake = [this, alive = alive_]() {
      if (rex::ui::Window* window = imgui_drawer()->window())
        window->app_context().CallInUIThread([this, alive]() {
          if (*alive) imgui_drawer()->AddDialog(this);
        });
    };
  }
  ~Dialog() override {
    *alive_ = false;
    g_wake = nullptr;
    g_closed = true;  // the window is closing: let the waiting thread go
  }
  bool captures_input() const override { return g_open.load(); }
  bool needs_continuous_repaint() const override { return g_open.load(); }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (!g_open) return imgui_drawer()->RemoveDialog(this), void();
    if (!pad_) {
      pad_ = std::make_unique<bots::setup::PadNav>();
      shown_at_ = ImGui::GetTime();
      if (rex::ui::Window* w = imgui_drawer()->window()) {  // mouse look holds the pointer
        w->SetRelativeMouseMode(false);
        w->ReleaseMouse();
        w->SetCursorVisibility(rex::ui::Window::CursorVisibility::kVisible);
      }
    }
    pad_->Update(io);
    TestPad(ImGui::GetTime() - shown_at_);
    const float scale = std::max(1.0f, std::min(io.DisplaySize.x / 1280.0f, io.DisplaySize.y / 720.0f)) * 1.6f;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 170));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(io.DisplaySize.x * 0.9f, 460.0f * scale), 0), ImGuiCond_Always);
    ImGui::SetNextWindowFocus();
    bool close = false;
    if (ImGui::Begin("##bots_disc_error", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                         ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove)) {
      ImGui::SetWindowFontScale(scale);
      ImGui::PushTextWrapPos(0.0f);
      ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "A game file is damaged or can't be read");
      ImGui::Spacing();
      ImGui::TextUnformatted("The game has to close. Progress since the last checkpoint is lost.");
      ImGui::Spacing();
      ImGui::TextUnformatted(kWhatToDo);
      ImGui::PopTextWrapPos();
      ImGui::Spacing();
      ImGui::Spacing();
      close = ImGui::Button("Close the game", ImVec2(-1.0f, 0));
      ImGui::TextDisabled("A on a controller, Enter on a keyboard, or click.");
    }
    ImGui::End();
    // Not in the first second: the player was in the middle of the game, with buttons going down.
    if (ImGui::GetTime() - shown_at_ > 1.0) {
      for (ImGuiKey key : {ImGuiKey_GamepadFaceDown, ImGuiKey_GamepadFaceRight, ImGuiKey_GamepadStart, ImGuiKey_Enter,
                           ImGuiKey_KeypadEnter, ImGuiKey_Escape, ImGuiKey_Space})
        close = close || ImGui::IsKeyPressed(key, false);
    } else {
      close = false;
    }
    if (close) {
      REXLOG_INFO("disc error: closed by the player");
      g_open = false;
      pad_.reset();
      imgui_drawer()->RemoveDialog(this);
      g_closed = true;
    }
  }

 private:
  // Test only (BOTS_TEST_DISC_ERROR_PAD=1): a virtual controller presses A after 4 s, through SDL as a real one does.
  void TestPad(double shown) {
    static const bool on = std::getenv("BOTS_TEST_DISC_ERROR_PAD") != nullptr;
    if (!on) return;
    if (!virtual_id_) {
      SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");  // a test window may not have focus
      SDL_VirtualJoystickDesc desc;
      SDL_INIT_INTERFACE(&desc);
      desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
      desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
      desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
      desc.name = "test pad";
      virtual_id_ = SDL_AttachVirtualJoystick(&desc);
      virtual_ = virtual_id_ ? SDL_OpenJoystick(virtual_id_) : nullptr;
      REXLOG_INFO("disc error: test pad {}", virtual_ ? "attached" : SDL_GetError());
    }
    if (virtual_) SDL_SetJoystickVirtualButton(virtual_, SDL_GAMEPAD_BUTTON_SOUTH, shown > 4.0);
  }

  std::unique_ptr<bots::setup::PadNav> pad_;
  double shown_at_ = 0;
  SDL_JoystickID virtual_id_ = 0;
  SDL_Joystick* virtual_ = nullptr;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

// Guest thread: shows the message and waits until the player closes it. False when there is no window to show it in.
bool ShowAndWait();
// Ends the game, as the SDK's box does after OK, but without running static destructors under a running game.
[[noreturn]] void Quit();
// Test only: BOTS_TEST_DISC_ERROR=<seconds> shows the message that long after start.
void StartTestHook();

}  // namespace bots::disc_error
