// Keyboard and mouse driver (backlog B-104); see mnk_input.h.
#include "mnk_input.h"
#include "win_accessibility.h"
#include "input_math.h"

#include "prompt_state.h"
#include "widescreen.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include <rex/input/input.h>

REXCVAR_DEFINE_BOOL(kbm, true, "bots/Input", "Keyboard and mouse controls (mouse look locks the pointer)");
REXCVAR_DEFINE_DOUBLE(kbm_sensitivity, 1.0, "bots/Input", "Mouse look sensitivity (not aiming)").range(0.05, 10.0);
REXCVAR_DEFINE_DOUBLE(kbm_aim_sensitivity, 1.0, "bots/Input",
                      "Mouse look sensitivity while the Aim key (kbm_left_trigger) is held; the game also scales look "
                      "speed by the field of view, so zooming in already slows it")
    .range(0.05, 10.0);
REXCVAR_DEFINE_DOUBLE(kbm_noise_gate, 0.0, "bots/Input",
                      "Mouse drift gate in pixels (0 = off): a sensor that creeps (gyro drift) is ignored. Motion has to "
                      "add up to this many pixels within about half a second before it counts as deliberate; slower "
                      "creep is dropped, and +1/-1 jitter cancels. BOTS_MOUSE_GATE=<px> overrides, BOTS_MOUSE_TRACE=1 "
                      "logs what it sees and passes.")
    .range(0.0, 8.0);
REXCVAR_DEFINE_BOOL(kbm_noise_gate_strict, false, "bots/Input",
                    "Stricter noise gate for a gyro with wide random jitter (a DualSense Edge): on top of kbm_noise_gate, "
                    "motion must also keep one direction (about 0.8 s) before it counts as deliberate. Turns and steady "
                    "drift are treated as before. Does nothing while kbm_noise_gate is 0. BOTS_MOUSE_GATE_STRICT=1 overrides.");
REXCVAR_DEFINE_DOUBLE(kbm_rest_deadband, 0.0, "bots/Input",
                      "Rest deadband in degrees (0 = off): for a gyro that ticks while it lies still. The view stays put "
                      "until motion adds up to this angle in one direction, whatever the mouse sensitivity (the noise "
                      "gate counts pixels instead). Uses the stricter gate. BOTS_REST_DEADBAND=<deg> overrides.")
    .range(0.0, 2.0);
REXCVAR_DEFINE_BOOL(aim_toggle, false, "bots/Input",
                    "Toggle aim: press Aim once to start aiming and again to stop, instead of holding it. Works with a "
                    "controller and with keyboard and mouse (aim_toggle.h). Taking cover or running (A) also ends it; menus, "
                    "pause and vehicles reset it");
REXCVAR_DEFINE_BOOL(kbm_invert_y, false, "bots/Input", "Invert mouse look up/down");
REXCVAR_DEFINE_BOOL(kbm_prompts, true, "bots/Input",
                    "Show keyboard/mouse button prompts while keyboard/mouse is the last device used");
REXCVAR_DEFINE_STRING(pad_prompts, "auto", "bots/Input",
                      "Controller button prompts: auto (match the controller used last: PlayStation buttons for a "
                      "DualShock 4 or DualSense), xbox, ps4 or ps5. Native renderer only");

REXCVAR_DEFINE_BOOL(windows_block_accessibility_shortcuts, true, "bots/Input",
                    "Windows: while the game has focus, turn off the Sticky Keys / Toggle Keys / Filter Keys keyboard "
                    "shortcuts (five quick Shift presses and so on), which would steal focus mid-game now that Shift aims. "
                    "Only for players who haven't turned those features on; the player's settings are put back when the "
                    "game loses focus or exits");

// Default layout follows Gears of War on PC, adapted to this game's actions. Each value is a
// comma-separated list of key names (rex/ui/keybinds.cpp; LMB RMB MMB, plus WheelUp WheelDown).
#define BOTS_KBM_BIND(name, keys, what) \
  REXCVAR_DEFINE_STRING(kbm_##name, keys, "bots/Input/Keys", what)
BOTS_KBM_BIND(move_forward, "W", "Move forward (left stick)");
BOTS_KBM_BIND(move_back, "S", "Move back (left stick)");
BOTS_KBM_BIND(move_left, "A", "Move left (left stick)");
BOTS_KBM_BIND(move_right, "D", "Move right (left stick)");
BOTS_KBM_BIND(right_trigger, "LMB", "Fire (RT)");
// Shift as well as the right button, for laptop players who can't comfortably hold a trackpad right-click (either Shift
// key). RMB stays first: the on-screen prompt shows the first key. On Windows, five quick Shift presses would open the
// Sticky Keys prompt, so the game turns that shortcut off while it has focus (win_accessibility.h).
BOTS_KBM_BIND(left_trigger, "RMB,Shift", "Aim (LT)");
// In a vehicle the triggers are the throttle (RT) and brake / reverse (LT) and you can't shoot: PC driving games put
// those on W / S (GTA IV, Saints Row 2), so while driving these replace the trigger keys and the stick's forward/back.
BOTS_KBM_BIND(accelerate, "W", "Accelerate while driving (RT)");
BOTS_KBM_BIND(brake, "S", "Brake / reverse while driving (LT)");
BOTS_KBM_BIND(a, "Space", "Cover / run / confirm (A)");
// E is Gears' use/interact key; BotS's contextual actions (counter-kills, special moves) are B, and
// the on-screen prompt shows the first key listed.
BOTS_KBM_BIND(b, "E,F,Backspace", "Action: special move / counter-kill / back (B)");
BOTS_KBM_BIND(x, "R", "Reload / pick up weapon (X)");
BOTS_KBM_BIND(y, "Q", "Gangsta Fury / skip (Y)");
BOTS_KBM_BIND(right_shoulder, "G,MMB", "Throw grenade (RB)");
BOTS_KBM_BIND(left_shoulder, "T", "Next grenade (LB)");
BOTS_KBM_BIND(dpad_up, "1,Up,WheelUp", "D-pad up");
BOTS_KBM_BIND(dpad_down, "3,Down,WheelDown", "D-pad down");
BOTS_KBM_BIND(dpad_left, "4,Left", "D-pad left");
BOTS_KBM_BIND(dpad_right, "2,Right", "D-pad right");
BOTS_KBM_BIND(left_thumb, "C", "Taunt (L3)");
BOTS_KBM_BIND(right_thumb, "V", "Right stick click (R3)");
BOTS_KBM_BIND(back, "Tab", "Objectives (Back)");
BOTS_KBM_BIND(start, "Escape", "Pause (Start)");
BOTS_KBM_BIND(confirm, "Return", "Menu confirm / Press START (the engine's Enter key, not a pad button)");
#undef BOTS_KBM_BIND

namespace bots {

namespace {

using rex::ui::VirtualKey;

// One wheel notch holds its D-pad direction this long: long enough for the game's 30 Hz-ish
// input sampling to see a press and a release.
constexpr auto kWheelTap = std::chrono::milliseconds(70);

// The one PromptState, published for the renderer plugin before main (prompt_state.h).
PromptState g_prompt_state;
const bool g_prompt_state_published = [] {
  char value[32];
  std::snprintf(value, sizeof(value), "%llx", static_cast<unsigned long long>(uintptr_t(&g_prompt_state)));
#ifdef _WIN32
  SetEnvironmentVariableA(kPromptStateEnv, value);
#else
  setenv(kPromptStateEnv, value, 1);
#endif
  return true;
}();

}  // namespace

void MouseKeyboardDriver::SetPromptDevice(PromptDevice device) {
  if (g_prompt_state.device.exchange(uint32_t(device)) == uint32_t(device)) return;
  g_prompt_state.generation.fetch_add(1);
  static constexpr const char* kNames[] = {"Xbox controller", "keyboard/mouse", "DualShock 4", "DualSense", "Xbox 360 controller"};
  REXLOG_INFO("prompts: {}", kNames[uint32_t(device)]);
}

void MouseKeyboardDriver::SetPromptMode(bool keyboard_mouse) {
  SetPromptDevice(keyboard_mouse && REXCVAR_GET(kbm_prompts) ? PromptDevice::kKeyboardMouse : PadPromptDevice());
}

PromptDevice MouseKeyboardDriver::PadPromptDevice() {
  const std::string setting = REXCVAR_GET(pad_prompts);  // a copy: the settings overlay can change it
  if (setting == "xbox") return PromptDevice::kXbox;
  if (setting == "ps4") return PromptDevice::kPlayStation4;
  if (setting == "ps5") return PromptDevice::kPlayStation5;
  switch (rex::input::LastActivePadStyle()) {
    case rex::input::PadStyle::kPlayStation4:
      return PromptDevice::kPlayStation4;
    case rex::input::PadStyle::kPlayStation5:
      return PromptDevice::kPlayStation5;
    default:
      return PromptDevice::kXbox;
  }
}

void MouseKeyboardDriver::NoteGuestPad(uint16_t buttons, uint8_t lt, uint8_t rt, int16_t lx, int16_t ly, int16_t rx,
                                       int16_t ry) {
  constexpr int kStickMove = 16000, kTriggerMove = 64;
  const int64_t now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
  if (g_prompt_state.Device() != PromptDevice::kKeyboardMouse) {
    // Remember controller use, so mouse motion right after it (gyro-as-mouse alongside the sticks) doesn't flip
    // the prompts to keys. Keys and clicks still do.
    if (buttons || lt > kTriggerMove || rt > kTriggerMove || std::abs(lx) > kStickMove || std::abs(ly) > kStickMove ||
        std::abs(rx) > kStickMove || std::abs(ry) > kStickMove)
      pad_active_ns_.store(now_ns, std::memory_order_relaxed);
    SetPromptDevice(PadPromptDevice());
    return;
  }
  rex::input::X_INPUT_STATE ours;
  {
    std::lock_guard lock(mutex_);
    ours = last_out_;
  }
  const auto& g = ours.gamepad;
  constexpr int kStick = 16000, kTrigger = 64;
  const bool pad = (buttons & ~g.buttons) || (lt > kTrigger && !g.left_trigger) ||
                   (rt > kTrigger && !g.right_trigger) || (!g.thumb_lx && std::abs(lx) > kStick) ||
                   (!g.thumb_ly && std::abs(ly) > kStick) || std::abs(rx) > kStick || std::abs(ry) > kStick;
  if (pad) {
    pad_active_ns_.store(now_ns, std::memory_order_relaxed);
    SetPromptMode(false);
  }
}

MouseKeyboardDriver::MouseKeyboardDriver() : InputDriver(nullptr, 0) {
  instance_.store(this, std::memory_order_release);
}

MouseKeyboardDriver::~MouseKeyboardDriver() {
  instance_.store(nullptr, std::memory_order_release);
  Detach();
}

bool MouseKeyboardDriver::Enabled() const { return REXCVAR_GET(kbm); }

void MouseKeyboardDriver::OnWindowAvailable(rex::ui::Window* window) {
  if (!window) return;
  {
    std::lock_guard lock(mutex_);
    window_ = window;
  }
  window->AddInputListener(this, window_z_order());
  window->AddListener(this);
  SetAccessibilityShortcutsBlocked(Enabled() && REXCVAR_GET(windows_block_accessibility_shortcuts));
  REXLOG_INFO("keyboard/mouse: attached (kbm={}, sensitivity {}, aiming {})", Enabled(), REXCVAR_GET(kbm_sensitivity),
              REXCVAR_GET(kbm_aim_sensitivity));
}

void MouseKeyboardDriver::Detach() {
  rex::ui::Window* window = window_;
  if (!window) return;
  window->app_context().CallInUIThreadSynchronous([this, window] {
    {
      std::lock_guard lock(mutex_);
      window_ = nullptr;
    }
    if (capture_queued_.load()) window->app_context().ExecutePendingFunctionsFromUIThread();
    ReleaseCaptureOnUIThread(window);
    window->RemoveInputListener(this);
    window->RemoveListener(this);
  });
}

uint16_t MouseKeyboardDriver::ButtonKey(rex::ui::MouseEvent& e) {
  switch (e.button()) {
    case rex::ui::MouseEvent::Button::kLeft: return uint16_t(VirtualKey::kLButton);
    case rex::ui::MouseEvent::Button::kRight: return uint16_t(VirtualKey::kRButton);
    case rex::ui::MouseEvent::Button::kMiddle: return uint16_t(VirtualKey::kMButton);
    default: return 0;
  }
}

bool MouseKeyboardDriver::MenuMode() const {
  // The HUD ticks every gameplay frame; a short gap (a hitch, a level stream) mustn't drop the pointer lock.
  constexpr int64_t kHudGapMs = 500;
  return paused_.load(std::memory_order_relaxed) || menu_scene_.load(std::memory_order_relaxed) ||
         Now() - hud_tick_.load(std::memory_order_relaxed) > kHudGapMs;
}

bool MouseKeyboardDriver::Pointer(float& x, float& y, uint32_t& moves) const {
  x = pointer_x_.load(std::memory_order_relaxed);
  y = pointer_y_.load(std::memory_order_relaxed);
  moves = pointer_moves_.load(std::memory_order_relaxed);
  return x >= 0 && y >= 0 && has_focus_ && Enabled() && MenuMode();
}

void MouseKeyboardDriver::TakeEnterEvents(std::vector<bool>& out, std::vector<bool>* from_mouse) {
  std::lock_guard lock(mutex_);
  out.swap(enter_events_);
  enter_events_.clear();
  if (from_mouse) from_mouse->swap(enter_mouse_);
  enter_mouse_.clear();
}

// Must be called with mutex_ held.
void MouseKeyboardDriver::PushEnter(uint16_t vk, bool down, bool mouse) {
  if (enter_down_[vk] == down) return;  // key repeat
  enter_down_[vk] = down;
  if (enter_events_.size() < 32) {
    enter_events_.push_back(down);
    enter_mouse_.push_back(mouse);
  }
}

void MouseKeyboardDriver::SetKey(uint16_t vk, bool down) {
  if (!vk || vk >= kKeyCount || !Enabled()) return;
  if (down && !has_focus_) return;
  {
    std::lock_guard lock(mutex_);
    if (vk == uint16_t(VirtualKey::kLButton)) {
      // A click that starts in a menu is Enter (confirm) until it is released, not the fire trigger.
      if (down && !key_down_[vk] && !enter_down_[vk]) click_is_enter_ = MenuMode();
      if (click_is_enter_) {
        PushEnter(vk, down, true);
        if (!down) click_is_enter_ = false;
        return;
      }
    }
    if (Lists(REXCVAR_GET(kbm_confirm), vk)) PushEnter(vk, down);
    key_down_[vk] = down;
  }
  if (down) SetPromptMode(true);
}

bool MouseKeyboardDriver::Lists(const std::string& keys, uint16_t vk) {
  std::string_view rest(keys);
  while (!rest.empty()) {
    const size_t comma = rest.find(',');
    std::string_view name = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
    while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
    if (!name.empty() && uint16_t(rex::ui::ParseVirtualKey(name)) == vk) return true;
  }
  return false;
}

void MouseKeyboardDriver::OnMouseMove(rex::ui::MouseEvent& e) {
  if (!Enabled() || !has_focus_) return;
  const int32_t x = e.x(), y = e.y();
  {
    std::lock_guard lock(mutex_);
    float dx = 0, dy = 0;
    diag_events_ += 1;
    if (!relative_ && !captured_) diag_dropped_ += 1;
    if (relative_) {
      dx = e.dx(), dy = e.dy();
    } else if (captured_) {
      dx = float(x - prev_x_), dy = float(y - prev_y_);
    }
    mouse_dx_ += dx;
    mouse_dy_ += dy;
    static const bool trace = [] { const char* v = std::getenv("BOTS_MOUSE_TRACE"); return v && *v == '1'; }();
    if (trace && (dx != 0 || dy != 0)) REXLOG_INFO("MOUSEEVT t={} d={:g},{:g}", Now(), dx, dy);
    if (std::abs(dx) + std::abs(dy) >= 3) human_events_.fetch_add(1, std::memory_order_relaxed);
    moved_ += std::abs(dx) + std::abs(dy);
  }
  if (moved_ > 40) {  // a deliberate move, not a nudged desk
    moved_ = 0;
    // Not within 3 s of controller input: gyro-as-mouse next to the sticks would flip the prompts back and forth.
    const int64_t since = std::chrono::steady_clock::now().time_since_epoch().count() -
                          pad_active_ns_.load(std::memory_order_relaxed);
    if (since > std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(3)).count())
      SetPromptMode(true);
  }
  prev_x_ = x;
  prev_y_ = y;
  if (!captured_ && window_) {
    const float w = float(window_->GetActualPhysicalWidth()), h = float(window_->GetActualPhysicalHeight());
    if (w > 0 && h > 0) {
      float fx, fy;
      WindowToPicture(float(x), float(y), w, h, fx, fy);
      pointer_x_.store(fx, std::memory_order_relaxed);
      pointer_y_.store(fy, std::memory_order_relaxed);
      pointer_moves_.fetch_add(1, std::memory_order_relaxed);
    }
  }
  // No pointer lock on this platform: keep the cursor off the window edges.
  if (captured_ && !relative_ && window_) {
    const int32_t w = int32_t(window_->GetActualPhysicalWidth()), h = int32_t(window_->GetActualPhysicalHeight());
    if (w > 0 && h > 0 && (std::abs(x - w / 2) >= w / 4 || std::abs(y - h / 2) >= h / 4)) {
      int32_t cx = 0, cy = 0;
      if (window_->WarpMouseToCenter(cx, cy)) {
        prev_x_ = cx;
        prev_y_ = cy;
      }
    }
  }
}

void MouseKeyboardDriver::OnMouseWheel(rex::ui::MouseEvent& e) {
  if (!Enabled() || !has_focus_ || !is_active()) return;
  // Trackpads send many fractional events; tap once per detent's worth of scrolling.
  static int32_t accum = 0;
  accum += e.scroll_y();
  const int32_t detent = rex::ui::MouseEvent::kScrollPerDetent;
  if (std::abs(accum) < detent) return;
  NoteHuman();
  std::lock_guard lock(mutex_);
  wheel_until_[accum > 0 ? 0 : 1] = std::chrono::steady_clock::now() + kWheelTap;
  accum = 0;
  SetPromptMode(true);
}

void MouseKeyboardDriver::OnGotFocus(rex::ui::UISetupEvent&) {
  has_focus_ = true;
  REXLOG_INFO("keyboard/mouse: window focus gained");
  SetAccessibilityShortcutsBlocked(Enabled() && REXCVAR_GET(windows_block_accessibility_shortcuts));
}

void MouseKeyboardDriver::OnLostFocus(rex::ui::UISetupEvent&) {
  has_focus_ = false;
  REXLOG_INFO("keyboard/mouse: window focus lost");
  SetAccessibilityShortcutsBlocked(false);  // the player's own settings back while another window has focus
  capture_wanted_ = false;
  {
    std::lock_guard lock(mutex_);
    std::memset(key_down_, 0, sizeof(key_down_));
    for (uint16_t vk = 0; vk < kKeyCount; ++vk) PushEnter(vk, false);
    click_is_enter_ = false;
    mouse_dx_ = mouse_dy_ = 0;
    gate_ = {};
  }
  if (window_) ReleaseCaptureOnUIThread(window_);
}

bool MouseKeyboardDriver::SetFeed(const std::string& spec) {
  std::lock_guard lock(mutex_);
  feeding_ = !spec.empty() && feed_.Parse(spec);
  if (!spec.empty()) REXLOG_INFO("mouse feed: '{}' {}", spec, feeding_ ? "on" : "not understood, off");
  return feeding_ || spec.empty();
}

void MouseKeyboardDriver::TakeMouseDelta(float& dx, float& dy) {
  std::lock_guard lock(mutex_);
  const bool aiming = !driving_.load(std::memory_order_relaxed) &&
                      (Pressed(REXCVAR_GET(kbm_left_trigger)) || aim_latched_.load(std::memory_order_relaxed));
  const float s = float(aiming ? REXCVAR_GET(kbm_aim_sensitivity) : REXCVAR_GET(kbm_sensitivity));
  static const double env_gate = [] {
    const char* v = std::getenv("BOTS_MOUSE_GATE");
    return v && *v ? std::atof(v) : -1.0;
  }();
  static const double env_tau = [] {  // experiments only
    const char* v = std::getenv("BOTS_MOUSE_GATE_TAU");
    return v && *v ? std::atof(v) : bots::input::MouseGate::kTau;
  }();
  static const bool trace = [] { const char* v = std::getenv("BOTS_MOUSE_TRACE"); return v && *v == '1'; }();
  static const bool env_feed = [this] {
    const char* v = std::getenv("BOTS_MOUSE_FEED");
    if (!v || !*v) return false;
    feeding_ = feed_.Parse(v);
    REXLOG_INFO("mouse feed: '{}' {}", v, feeding_ ? "on" : "not understood, off");
    return feeding_;
  }();
  (void)env_feed;
  static const int env_strict = [] {
    const char* v = std::getenv("BOTS_MOUSE_GATE_STRICT");
    return v && *v ? std::atoi(v) : -1;
  }();
  static const double env_cap = [] {  // 0 = release the whole held-back sum when the gate opens (1.15.0)
    const char* v = std::getenv("BOTS_MOUSE_GATE_CAP");
    return v && *v ? std::atof(v) : bots::input::MouseGate{}.backlog_cap;
  }();
  gate_.backlog_cap = env_cap;
  static const double env_rest = [] {
    const char* v = std::getenv("BOTS_REST_DEADBAND");
    return v && *v ? std::atof(v) : -1.0;
  }();
  const double rest_counts = bots::input::RestGateCounts(env_rest >= 0 ? env_rest : REXCVAR_GET(kbm_rest_deadband), s, aiming);
  const bool strict = rest_counts > 0 || (env_strict >= 0 ? env_strict != 0 : REXCVAR_GET(kbm_noise_gate_strict));
  const double gate = std::max(rest_counts, env_gate >= 0 ? env_gate : REXCVAR_GET(kbm_noise_gate));
  // Seconds of wall time since the last frame: motion arrives in wall time, whatever the game's clock does.
  const auto now_tp = std::chrono::steady_clock::now();
  const double dt = gate_last_ == std::chrono::steady_clock::time_point{}
                        ? 1.0 / 60
                        : std::clamp(std::chrono::duration<double>(now_tp - gate_last_).count(), 0.0, 0.25);
  gate_last_ = now_tp;
  if (feeding_) {
    const auto c = feed_.Next(dt);
    mouse_dx_ += float(c.x), mouse_dy_ += float(c.y);
  }
  const double in_x = mouse_dx_, in_y = mouse_dy_;
  // Counts that arrived since the last frame go through the drift gate (a pass-through when it is off).
  const auto pass = gate_.Step(in_x, in_y, dt, gate, env_tau, strict);
  mouse_dx_ = mouse_dy_ = 0;
  dx = float(pass.x * s);
  // Window y grows downward; the engine's MouseY is positive for "look up".
  dy = float((REXCVAR_GET(kbm_invert_y) ? pass.y : -pass.y) * s);
  diag_taken_ += std::abs(pass.x) + std::abs(pass.y);
  if (trace && (in_x != 0 || in_y != 0 || pass.x != 0 || pass.y != 0))
    REXLOG_INFO("MOUSETRACE t={} dt={:.4f} in={:g},{:g} out={:g},{:g} gate={:g} level={:.2f} open={}", Now(), dt, in_x,
                in_y, pass.x, pass.y, gate, std::hypot(gate_.x, gate_.y), int(gate_.open));
  // BOTS_MOUSE_LOG=1: once a second while the mouse moved, what reached the game (B-268 diagnostics).
  static const bool log = [] { const char* v = std::getenv("BOTS_MOUSE_LOG"); return v && *v == '1'; }();
  const int64_t now = Now();
  if (log && now - diag_logged_ms_ >= 1000) {
    if (diag_events_) {
      const double pad_ago = (std::chrono::steady_clock::now().time_since_epoch().count() -
                              pad_active_ns_.load(std::memory_order_relaxed)) / 1e9;
      REXLOG_INFO("mouse: {} events, {} with no pointer lock, {:.0f} px taken; captured {} relative {} menu {} focus {}; "
                  "controller used {:.1f} s ago", diag_events_, diag_dropped_, diag_taken_, bool(captured_), bool(relative_),
                  MenuMode(), bool(has_focus_), pad_ago);
    }
    diag_events_ = diag_dropped_ = 0;
    diag_taken_ = 0;
    diag_logged_ms_ = now;
  }
}

void MouseKeyboardDriver::TapButtons(uint16_t mask) {
  std::lock_guard lock(mutex_);
  const auto until = std::chrono::steady_clock::now() + kWheelTap;
  for (int bit = 0; bit < 16; ++bit)
    if (mask & (1u << bit)) tap_until_[bit] = until;
}

// Must be called with mutex_ held.
bool MouseKeyboardDriver::Pressed(const std::string& keys) const {
  const auto now = std::chrono::steady_clock::now();
  std::string_view rest(keys);
  while (!rest.empty()) {
    const size_t comma = rest.find(',');
    std::string_view name = rest.substr(0, comma);
    rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
    while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
    while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
    if (name == "WheelUp") {
      if (now < wheel_until_[0]) return true;
      continue;
    }
    if (name == "WheelDown") {
      if (now < wheel_until_[1]) return true;
      continue;
    }
    const auto vk = uint16_t(rex::ui::ParseVirtualKey(name));
    if (vk && vk < kKeyCount && key_down_[vk]) return true;
  }
  return false;
}

void MouseKeyboardDriver::EnumerateDevices(std::vector<rex::input::DeviceInfo>& out) {
  if (!Enabled()) return;
  rex::input::DeviceInfo info;
  info.id = kDevice;
  info.name = "Keyboard and Mouse";
  info.synthetic = true;
  out.push_back(info);
}

X_RESULT MouseKeyboardDriver::GetDeviceState(rex::input::DeviceId id, rex::input::X_INPUT_STATE* out) {
  if (!Enabled() || id != kDevice) return X_ERROR_DEVICE_NOT_CONNECTED;
  static const bool probe_force = std::getenv("BOTS_MENU_PROBE") != nullptr;  // test only: the probe's window is never the active app
  const bool live = has_focus_ && (is_active() || probe_force);
  const bool menu = MenuMode();
  if (menu != last_menu_) {
    last_menu_ = menu;
    REXLOG_INFO("keyboard/mouse: {}", menu ? "menu (pointer free, click = Enter)" : "gameplay (pointer locked)");
  }
  QueueCapture(live && !menu);
  if (!out) return X_ERROR_SUCCESS;
  std::memset(out, 0, sizeof(*out));
  if (live) {
    using namespace rex::input;
    static const struct {
      const std::string& (*keys)();
      uint16_t mask;
    } kButtons[] = {
        {[]() -> const std::string& { return REXCVAR_GET(kbm_a); }, X_INPUT_GAMEPAD_A},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_b); }, X_INPUT_GAMEPAD_B},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_x); }, X_INPUT_GAMEPAD_X},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_y); }, X_INPUT_GAMEPAD_Y},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_left_shoulder); }, X_INPUT_GAMEPAD_LEFT_SHOULDER},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_right_shoulder); }, X_INPUT_GAMEPAD_RIGHT_SHOULDER},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_dpad_up); }, X_INPUT_GAMEPAD_DPAD_UP},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_dpad_down); }, X_INPUT_GAMEPAD_DPAD_DOWN},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_dpad_left); }, X_INPUT_GAMEPAD_DPAD_LEFT},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_dpad_right); }, X_INPUT_GAMEPAD_DPAD_RIGHT},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_left_thumb); }, X_INPUT_GAMEPAD_LEFT_THUMB},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_right_thumb); }, X_INPUT_GAMEPAD_RIGHT_THUMB},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_back); }, X_INPUT_GAMEPAD_BACK},
        {[]() -> const std::string& { return REXCVAR_GET(kbm_start); }, X_INPUT_GAMEPAD_START},
    };
    std::lock_guard lock(mutex_);
    uint16_t buttons = 0;
    for (const auto& b : kButtons)
      if (Pressed(b.keys())) buttons |= b.mask;
    const auto now = std::chrono::steady_clock::now();
    for (int bit = 0; bit < 16; ++bit)
      if (now < tap_until_[bit]) buttons |= uint16_t(1u << bit);
    // Menu back keys (see SetMenuBack): Escape and the right button press B on the screens that asked for it.
    if (menu) {
      const uint16_t back = menu_back_accept_.load(std::memory_order_relaxed) ? X_INPUT_GAMEPAD_A : X_INPUT_GAMEPAD_B;
      const bool swallow = menu_back_swallow_.load(std::memory_order_relaxed);
      if (menu_back_esc_.load(std::memory_order_relaxed) && (buttons & X_INPUT_GAMEPAD_START)) {
        buttons = uint16_t(buttons & ~X_INPUT_GAMEPAD_START);
        if (!swallow) buttons |= back;
      }
      if (!swallow && menu_back_rmb_.load(std::memory_order_relaxed) && key_down_[uint16_t(VirtualKey::kRButton)]) {
        buttons |= back;
      }
    }
    out->gamepad.buttons = buttons;
    const bool driving = !menu && driving_.load(std::memory_order_relaxed);
    if (driving != last_driving_) {
      last_driving_ = driving;
      REXLOG_INFO("keyboard/mouse: {}", driving ? "driving (accelerate / brake keys are the triggers)" : "not driving");
    }
    const std::string& lt = driving ? REXCVAR_GET(kbm_brake) : REXCVAR_GET(kbm_left_trigger);
    const std::string& rt = driving ? REXCVAR_GET(kbm_accelerate) : REXCVAR_GET(kbm_right_trigger);
    out->gamepad.left_trigger = Pressed(lt) ? 0xFF : 0;
    // BOTS_KBM_TRACE=1 (test only): log each change of the left trigger (Aim, or Brake while driving).
    static const bool trace_lt = [] { const char* v = std::getenv("BOTS_KBM_TRACE"); return v && *v == '1'; }();
    if (trace_lt && (out->gamepad.left_trigger != 0) != trace_lt_down_) {
      trace_lt_down_ = out->gamepad.left_trigger != 0;
      REXLOG_INFO("keyboard/mouse: left trigger ({}) {}", driving ? "brake" : "aim", trace_lt_down_ ? "down" : "up");
    }
    out->gamepad.right_trigger = Pressed(rt) ? 0xFF : 0;
    int32_t lx = 0, ly = 0;
    if (Pressed(REXCVAR_GET(kbm_move_left))) lx -= 32767;
    if (Pressed(REXCVAR_GET(kbm_move_right))) lx += 32767;
    if (!driving && Pressed(REXCVAR_GET(kbm_move_forward))) ly += 32767;
    if (!driving && Pressed(REXCVAR_GET(kbm_move_back))) ly -= 32767;
    out->gamepad.thumb_lx = int16_t(lx);
    out->gamepad.thumb_ly = int16_t(ly);
  }
  const auto& g = out->gamepad;
  const uint64_t sig = g.buttons | uint64_t(g.left_trigger) << 16 | uint64_t(g.right_trigger) << 24 |
                       uint64_t(uint16_t(g.thumb_lx)) << 32 | uint64_t(uint16_t(g.thumb_ly)) << 48;
  if (sig != last_sig_) {
    last_sig_ = sig;
    ++packet_;
  }
  out->packet_number = packet_;
  std::lock_guard lock(mutex_);
  last_out_ = *out;
  return X_ERROR_SUCCESS;
}

X_RESULT MouseKeyboardDriver::GetDeviceCapabilities(rex::input::DeviceId id, uint32_t,
                                                    rex::input::X_INPUT_CAPABILITIES* caps) {
  if (!Enabled() || id != kDevice) return X_ERROR_DEVICE_NOT_CONNECTED;
  if (caps) {
    std::memset(caps, 0, sizeof(*caps));
    caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    caps->gamepad.buttons = 0xFFFF;
    caps->gamepad.left_trigger = 0xFF;
    caps->gamepad.right_trigger = 0xFF;
    caps->gamepad.thumb_lx = caps->gamepad.thumb_ly = int16_t(0x7FFF);
    caps->gamepad.thumb_rx = caps->gamepad.thumb_ry = int16_t(0x7FFF);
  }
  return X_ERROR_SUCCESS;
}

X_RESULT MouseKeyboardDriver::SetDeviceVibration(rex::input::DeviceId id, rex::input::X_INPUT_VIBRATION*) {
  return Enabled() && id == kDevice ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED;
}

X_RESULT MouseKeyboardDriver::GetDeviceKeystroke(rex::input::DeviceId id, uint32_t,
                                                 rex::input::X_INPUT_KEYSTROKE*) {
  return Enabled() && id == kDevice ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
}

// Called on the guest thread; the capture itself must happen on the UI thread (SDL).
void MouseKeyboardDriver::QueueCapture(bool want) {
  capture_wanted_.store(want, std::memory_order_relaxed);
  bool queued = false;
  if (!capture_queued_.compare_exchange_strong(queued, true)) return;
  std::lock_guard lock(mutex_);
  if (!window_) {
    capture_queued_ = false;
    return;
  }
  window_->app_context().CallInUIThreadDeferred([this] {
    capture_queued_ = false;
    ApplyCaptureOnUIThread();
  });
}

void MouseKeyboardDriver::ApplyCaptureOnUIThread() {
  rex::ui::Window* window = window_;
  if (!window) return;
  const bool want = capture_wanted_.load(std::memory_order_relaxed);
  if (want == captured_) return;
  if (!want) {
    ReleaseCaptureOnUIThread(window);
    return;
  }
  captured_ = true;
  saved_cursor_ = window->GetCursorVisibility();
  window->SetCursorVisibility(rex::ui::Window::CursorVisibility::kHidden);
  window->CaptureMouse();
  relative_ = window->SetRelativeMouseMode(true);
  if (!relative_) REXLOG_WARN("keyboard/mouse: no pointer lock, recentering the cursor instead");
  std::lock_guard lock(mutex_);
  mouse_dx_ = mouse_dy_ = 0;  // no jump on capture
  gate_ = {};
}

void MouseKeyboardDriver::ReleaseCaptureOnUIThread(rex::ui::Window* window) {
  if (!captured_) return;
  captured_ = false;
  window->SetCursorVisibility(saved_cursor_);
  window->SetRelativeMouseMode(false);
  relative_ = false;
  window->ReleaseMouse();
}

}  // namespace bots
