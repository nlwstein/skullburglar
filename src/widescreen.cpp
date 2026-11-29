// Ultrawide (GitHub #1); see widescreen.h. The four mid-asm hooks (config/default.toml) are the same places the
// Xenia game patch for this title changes, with the aspect ratio worked out at run time instead of fixed at 21:9.
#include "widescreen.h"

#include "fov_math.h"
#include "hud_fit.h"
#include "renderer_choice.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ui/flags.h>
#include <rex/ui/window.h>

REXCVAR_DEFINE_STRING(aspect_ratio, "16:9", "bots/Display",
                      "Shape of the picture: 16:9 (the original), 16:10 (new renderer only), auto (match the window or screen), or a wider "
                      "ratio such as 21:9 or 32:9. Wider than 16:9 shows more at the sides; the HUD and menus "
                      "stretch. Applies when the game starts. Native renderer only");

REXCVAR_DEFINE_DOUBLE(fov_offset, 0.0, "bots/Display",
                      "Field of view: degrees added to the game's horizontal view (0 is as shipped, up to 40). Wider "
                      "shows more of the scene and makes things look smaller; the aiming zoom and scopes widen in the "
                      "same proportion. Applies live. Cutscenes and vehicle cameras keep the original view")
    .range(0.0, 40.0);

namespace bots {
namespace {

constexpr float kWidth = 1280.0f;
constexpr float k16x10 = 16.0f / 10.0f;
constexpr float k16x9 = 16.0f / 9.0f;
constexpr float kWidest = 32.0f / 9.0f;

std::atomic<rex::ui::Window*> g_window{nullptr};
std::once_flag g_once;
std::atomic<uint32_t> g_height{720};
std::atomic<bool> g_decided{false};

// "21:9", "2.37", "auto"; 0 when it can't be read.
float Requested() {
  std::string s = REXCVAR_GET(aspect_ratio);
  if (s == "auto") {
    rex::ui::Window* w = g_window.load();
    const uint32_t ww = w ? w->GetActualPhysicalWidth() : 0, wh = w ? w->GetActualPhysicalHeight() : 0;
    REXLOG_INFO("widescreen: auto, window {}x{}", ww, wh);
    return ww && wh ? float(ww) / float(wh) : 0.0f;
  }
  const size_t colon = s.find(':');
  if (colon == std::string::npos) return std::strtof(s.c_str(), nullptr);
  const float a = std::strtof(s.c_str(), nullptr), b = std::strtof(s.c_str() + colon + 1, nullptr);
  return b > 0 ? a / b : 0.0f;
}

void Decide() {
  struct Done {
    ~Done() { g_decided.store(true); }
  } done;
  if (rex::cvar::GetFlagByName("gpu_plugin") != "native") {  // the emulated GPU's presenter would squeeze it
    REXLOG_INFO("widescreen: 16:9 (aspect_ratio needs the native renderer)");
    return;
  }
  const float want = Requested();
  // Allow a little room for window sizing in Automatic.
  float aspect;
  if (std::fabs(want / k16x10 - 1.0f) < 0.02f) {
    // The pre-1.0 renderer draws black characters and a white band at 16:10 (its clears and resolves of the scene use
    // a 720-line layout while the passes in between use the taller one), so it stays at 16:9 there.
    if (!bots::UseN1()) {
      REXLOG_INFO("widescreen: 16:9 (aspect_ratio {} needs the new renderer{})", REXCVAR_GET(aspect_ratio),
                  bots::SplitForcesPre1Now() ? "; split-screen uses the pre-1.0 renderer" : "");
      return;
    }
    aspect = k16x10;
  } else if (want > k16x9 * 1.02f) {
    aspect = std::min(want, kWidest);
  } else {
    REXLOG_INFO("widescreen: 16:9 (aspect_ratio {})", REXCVAR_GET(aspect_ratio));
    return;
  }
  g_height = std::max(2u, uint32_t(std::lround(kWidth / aspect / 2.0f)) * 2);  // even, like every 360 target
  REXLOG_INFO("widescreen: {:.3f}:1 (aspect_ratio {}), back buffer 1280x{}", kWidth / float(g_height.load()),
              REXCVAR_GET(aspect_ratio), g_height.load());
}

bool Wide() { return GuestHeight() != 720; }

// Horizontal field of view at the same vertical field of view.
float FovScale() { return (kWidth / float(GuestHeight())) / k16x9; }

}  // namespace

void SetWidescreenWindow(rex::ui::Window* window) { g_window.store(window); }

uint32_t GuestHeight() {
  std::call_once(g_once, Decide);
  return g_height;
}

std::atomic<UiMode> g_ui_mode{UiMode::kStretched};
void SetUiMode(UiMode mode) { g_ui_mode.store(mode, std::memory_order_relaxed); }

bool HudFitOn() {
  static const bool on = [] {
    const char* v = std::getenv("BOTS_HUD_FIT");
    return !(v && v[0] == '0');
  }();
  return on;
}

void WindowToPicture(float x, float y, float w, float h, float& fx, float& fy) {
  float left = 0, top = 0, pw = w, ph = h;
  if (REXCVAR_GET(present_letterbox)) {  // off: the picture is stretched over the whole window
    // Not GuestHeight(): a pointer move before the window is known must not decide "auto" (16:9 until decided).
    const float aspect = kWidth / float(g_decided.load() ? g_height.load() : 720u);
    if (w > h * aspect) pw = h * aspect, left = (w - pw) / 2;
    else ph = w / aspect, top = (h - ph) / 2;
  }
  fx = std::clamp((x - left) / pw, 0.0f, 1.0f);
  fy = std::clamp((y - top) / ph, 0.0f, 1.0f);
  // 16:10: the UI is drawn squeezed into a 16:9 area, or the Music Player centred (game_hooks.cpp, sub_828AD748), so the
  // pointer maps back into the layout the UI was drawn for.
  if (g_decided.load()) {
    switch (g_ui_mode.load(std::memory_order_relaxed)) {
      case UiMode::kSqueezed: fy = hudfit::PointerSqueezed(fy, g_height.load()); break;
      case UiMode::kCentred: fy = hudfit::PointerCentred(fy, g_height.load()); break;
      case UiMode::kStretched: break;
    }
  }
}

}  // namespace bots

// 0x8256AC28 (stw r11,0x4060(r29)): the device setup stores the back buffer height (li r11,720) next to its width
// (1280). Every later reader (D3D device, render targets, viewport, the aspect below) follows the global.
void BotsWideBackBufferHeight(PPCRegister& r11) {
  if (r11.u32 == 720) r11.u32 = bots::GuestHeight();
}

// 0x82BC8FB8 (stfs f0,0x914(r31) follows): the viewport's aspect ratio, 16:9 from a constant when the console is in
// widescreen mode, else width / height of the back buffer. Both become the wide ratio.
void BotsWideAspect(PPCRegister& f0) {
  if (bots::Wide()) f0.f64 = double(1280.0f / float(bots::GuestHeight()));
}

// 0x825CDAF8 (beq to 0x825CDBAC): a camera that constrains its aspect ratio (cutscene cameras; +0x218 bit, ratio
// at +0x220) builds its own 16:9 projection, which would stretch across the frame. Take the normal
// projection like any other camera.
bool BotsWideSkipConstrainedCamera() { return bots::Wide(); }

// 0x82F62E5C: the end of the player's FOV function (sub_82F62DA0, degrees in f1; it already adapts the FOV to a
// split-screen viewport). Keep the vertical FOV of 16:9 and adjust the horizontal one, then apply the player's
// fov_offset (fov_math.h) the same way: a factor on tan(half angle), so the aiming zoom keeps its proportion.
// BOTS_FOV_TRACE=1 logs every distinct value the game asks for and what it became.
void BotsWideFov(PPCRegister& f1) {
  const double scale = (bots::Wide() ? double(bots::FovScale()) : 1.0) * bots::fov::Scale(REXCVAR_GET(fov_offset));
  const double before = f1.f64;
  if (scale != 1.0) f1.f64 = bots::fov::Apply(before, scale);
  static const bool trace = std::getenv("BOTS_FOV_TRACE") != nullptr;
  if (trace) {
    static std::atomic<double> last{-1.0};
    static std::atomic<int> lines{0};
    if (std::fabs(last.load() - before) > 0.01 && lines.fetch_add(1) < 4000) {
      last.store(before);
      REXLOG_INFO("fov: game {:.3f} -> {:.3f} (offset {:.1f}, wide {})", before, f1.f64, REXCVAR_GET(fov_offset),
                  bots::Wide());
    }
  }
}

