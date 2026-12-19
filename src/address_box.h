// The "Join by address..." box: our own ImGui overlay, opened from the game's Play Game menu (game_hooks.cpp coop_menu).
// The game has no text entry of its own (its Xbox keyboard call crashes in this port), so this draws one: a text field
// for keyboard and mouse, an on-screen keypad for a controller (D-pad to move, A to press), this computer's addresses so
// the player can read one out to a friend, and the same saved list the launcher's "Join by address" box edits
// (bots.toml `netplay_peers`). Logic: address_box_logic.h.
#pragma once

#include <atomic>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/imgui_dialog.h>

#include "address_box_logic.h"
#include "path_utf8.h"
#include "setup/local_addrs.h"
#include "setup/settings.h"

namespace bots::address_box {

inline std::filesystem::path g_config_path;  // bots.toml (BotsApp sets it)
inline void SetConfigPath(const std::filesystem::path& p) { g_config_path = p; }

inline std::atomic<bool> g_want_open{false}, g_is_open{false}, g_done{false}, g_joined{false};
inline std::atomic<uint32_t> g_pad_edges{0};  // controller buttons pressed since the dialog last looked (address_box_logic.h bits)
inline std::mutex g_mutex;
inline std::string g_prefill, g_saved;
// Registers the dialog with the ImGui drawer (UI thread) while the box is up; set by the dialog itself.
inline std::function<void()> g_wake;

// Game thread: show the box, with the saved list in the field.
inline void Open() {
  std::lock_guard lock(g_mutex);
  g_prefill = rex::cvar::Query<std::string>("netplay_peers");
  g_done = false;
  g_joined = false;
  g_want_open = true;
  if (g_wake) g_wake();
}

// The saved list (what the launcher's box shows), written to bots.toml and put in force for the running game.
inline void Save(const std::string& normalized) {
  if (!g_config_path.empty()) {
    if (const std::string err = bots::setup::SetConfigString(g_config_path, "netplay_peers", normalized); !err.empty())
      REXLOG_WARN("address box: could not save netplay_peers: {}", err);
  }
  rex::cvar::SetFlagByName("netplay_peers", normalized);
}

// Any thread: a controller button went down while the box is open (game_hooks.cpp reads the pad).
inline void PadEdge(uint16_t button) { g_pad_edges.fetch_or(button, std::memory_order_relaxed); }

class AddressDialog : public rex::ui::ImGuiDialog {
 public:
  // Registered with the drawer only while the box is open (a registered dialog keeps the presenter in UI-thread painting).
  explicit AddressDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {
    drawer->RemoveDialog(this);
    g_wake = [this, alive = alive_]() {
      if (rex::ui::Window* window = imgui_drawer()->window())
        window->app_context().CallInUIThread([this, alive]() {
          if (*alive) imgui_drawer()->AddDialog(this);
        });
    };
  }
  ~AddressDialog() override {
    *alive_ = false;
    g_wake = nullptr;
  }
  bool captures_input() const override { return g_is_open.load(); }
  bool needs_continuous_repaint() const override { return g_is_open.load() || g_want_open.load(); }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (g_want_open && !g_is_open) {
      std::lock_guard lock(g_mutex);
      std::memset(buffer_, 0, sizeof(buffer_));
      std::strncpy(buffer_, g_prefill.c_str(), sizeof(buffer_) - 1);
      own_ = bots::setup::DescribeAddresses(bots::setup::EnumerateLocalAddresses());
      own_plain_.clear();
      for (const std::string& line : own_) own_plain_.push_back(line.substr(0, line.find(' ')));
      error_.clear();
      cursor_ = 14;  // Join
      first_ = true;
      g_pad_edges = 0;
      g_is_open = true;
      g_want_open = false;
      REXLOG_INFO("address box: opened");
    }
    if (!g_is_open) {
      imgui_drawer()->RemoveDialog(this);
      return;
    }
    const float scale = std::max(1.0f, io.DisplaySize.y / 720.0f) * 1.3f;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.94f);
    bool join = false, cancel = false;
    if (ImGui::Begin("Join by address##bots", nullptr,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoNav)) {
      ImGui::SetWindowFontScale(scale);
      if (!own_.empty()) {
        ImGui::TextUnformatted("This computer's addresses (a friend types one of these):");
        for (const std::string& line : own_) ImGui::BulletText("%s", line.c_str());
        ImGui::Spacing();
      }
      ImGui::TextUnformatted("The host's address, or computer name (leave empty to search this network only):");
      if (first_) ImGui::SetKeyboardFocusHere();
      first_ = false;
      ImGui::SetNextItemWidth(330.0f * scale);
      if (ImGui::InputText("##addr", buffer_, sizeof(buffer_), ImGuiInputTextFlags_EnterReturnsTrue)) join = true;
      if (!error_.empty()) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "%s", error_.c_str());
      ImGui::Spacing();
      DrawKeypad(scale, join, cancel);
      ImGui::Spacing();
      ImGui::TextDisabled("Keyboard: Enter joins, Esc cancels.   Controller: D-pad moves, A presses, X deletes, Y clears, B cancels, Start joins.");
      if (ImGui::IsKeyPressed(ImGuiKey_Escape)) cancel = true;
    }
    ImGui::End();
    HandlePad(join, cancel);
    // test aid: BOTS_ADDRESS_BOX_AUTO=<text> submits that text 2 s after the box opens
    static const char* autoit = std::getenv("BOTS_ADDRESS_BOX_AUTO");
    if (autoit) {
      if (auto_at_ < 0) auto_at_ = ImGui::GetTime();
      if (ImGui::GetTime() - auto_at_ > 2.0) {
        std::strncpy(buffer_, autoit, sizeof(buffer_) - 1);
        join = true;
      }
    }
    if (join) {
      const Parsed p = Parse(buffer_, own_plain_);
      if (!p.ok) {
        error_ = p.error;
      } else {
        Save(p.normalized);
        {
          std::lock_guard lock(g_mutex);
          g_saved = p.normalized;
        }
        g_joined = true;
        Close("joined", p.normalized);
      }
    } else if (cancel) {
      Close("cancelled", "");
    }
  }

 private:
  void DrawKeypad(float scale, bool& join, bool& cancel) {
    const ImVec2 size(78.0f * scale, 30.0f * scale);
    for (int i = 0; i < kCols * kRows; ++i) {
      const bool highlight = i == cursor_;
      if (highlight) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.1f, 1.0f));
      if (ImGui::Button((std::string(kKeys[i].label) + "##k" + std::to_string(i)).c_str(), size)) Press_(i, join, cancel);
      if (highlight) ImGui::PopStyleColor();
      if (i % kCols != kCols - 1) ImGui::SameLine();
    }
  }
  void Press_(int i, bool& join, bool& cancel) {
    cursor_ = i;
    const KeySpec& key = kKeys[i];
    if (key.action == Action::kJoin) join = true;
    else if (key.action == Action::kCancel) cancel = true;
    else {
      const std::string text = Press(buffer_, key, sizeof(buffer_) - 8);
      std::memset(buffer_, 0, sizeof(buffer_));
      std::strncpy(buffer_, text.c_str(), sizeof(buffer_) - 1);
      error_.clear();
      ImGui::ClearActiveID();  // the text field keeps its own copy while it is being edited: let it read ours
    }
  }
  void HandlePad(bool& join, bool& cancel) {
    const uint32_t edges = g_pad_edges.exchange(0, std::memory_order_relaxed);
    if (!edges) return;
    if (edges & kPadUp) cursor_ = MoveCursor(cursor_, 0, -1);
    if (edges & kPadDown) cursor_ = MoveCursor(cursor_, 0, 1);
    if (edges & kPadLeft) cursor_ = MoveCursor(cursor_, -1, 0);
    if (edges & kPadRight) cursor_ = MoveCursor(cursor_, 1, 0);
    if (edges & kPadA) Press_(cursor_, join, cancel);
    if (edges & kPadX) Press_(3, join, cancel);   // Delete
    if (edges & kPadY) Press_(13, join, cancel);  // Clear
    if (edges & kPadB) cancel = true;
    if (edges & kPadStart) join = true;
  }
  void Close(const char* how, const std::string& text) {
    g_is_open = false;
    g_done = true;
    REXLOG_INFO("address box: {} ('{}')", how, text);
    imgui_drawer()->RemoveDialog(this);  // back to the game's own frames
  }

  char buffer_[128] = {};
  std::vector<std::string> own_, own_plain_;
  std::string error_;
  int cursor_ = 14;
  bool first_ = false;
  double auto_at_ = -1;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
};

}  // namespace bots::address_box
