// The launcher's menu without the game (B-387): draws src/setup/launcher_menu.h with the real settings list and the
// fonts in assets/fonts, at any size and display scaling, drives it with a script of key, controller and mouse events
// and writes PNG shots (src/setup/launcher_shot.h has the script steps). Built and run by tools/launcher_preview.sh;
// needs only a C++ compiler and Dear ImGui's sources.
//
//   launcher_preview [--out DIR] [--sizes LIST] [--script STEPS|@FILE] [--state NAME] [--check] [--fonts DIR]
//
// --state picks what the launcher knows: installed (default), check-idle / check-running / check-good / check-bad /
// check-unknown / install-held (the Game files check), first-run, installing, update, updating, locked
// (a setting set by a launch option), kbm-off, split-auto-on, split-auto-off, two-window (an old bots.toml with coop on), two-window-off (coop off, pads chosen: rows shown), peers (Join by address and a name set), firewall-vpn (allowed, but another network is Public), bad-config, bad-config-saves (B-409: the settings file had a mistake). --check exits 1 if any shot's layout check saw text cut off, prompts
// left out or the focused row out of view, or an expect: step failed. The values are the settings' built-in defaults
// (a copy of the cvar definitions; the game reads the real ones).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include <imgui.h>

#include "setup/achievement_popup.h"
#include "setup/analytics_text.h"
#include "setup/config_recover.h"
#include "setup/game_check.h"
#include "setup/launcher_menu.h"
#include "setup/launcher_shot.h"
#include "setup/local_addrs.h"
#include "setup/loading_screen.h"
#include "setup/settings.h"
#include "setup/split_shaders_choice.h"

using namespace bots::setup;

namespace bots::setup {
// The game build compiles ANALYTICS.md in; the preview reads it from the repository (the file next to tools/).
const char* AnalyticsMarkdown() {
  static const std::string text = [] {
    std::ifstream f(std::filesystem::path(__FILE__).parent_path().parent_path() / "ANALYTICS.md", std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
  }();
  return text.c_str();
}
}  // namespace bots::setup

namespace {

// The cvars' built-in values (REXCVAR_DEFINE_* in src/ and the SDK), for a realistic picture.
const std::map<std::string, std::string> kDefaults = {
    {"fullscreen", "true"}, {"intro_movies", "false"}, {"achievement_popups", "false"}, {"renderer", "new"},
    {"render_scale", "auto"}, {"aspect_ratio", "16:9"}, {"fov_offset", "0.00"}, {"vulkan_hdr", "false"},
    {"vulkan_hdr_paper_white", "203.00"}, {"vulkan_hdr_peak", "1000.00"}, {"vulkan_hdr_ui_white", "203.00"},
    {"vulkan_hdr_exposure", "0.00"}, {"vulkan_hdr_middle_gray", "0.180"}, {"vulkan_hdr_contrast", "1.00"},
    {"vulkan_hdr_highlights", "1.00"}, {"vulkan_hdr_shadows", "1.00"}, {"vulkan_hdr_saturation", "1.00"},
    {"motion_blur", "off"}, {"screen_shake", "100.00"}, {"movie_volume", "100.00"}, {"framerate_limit", "60"}, {"vertex_specular", "true"},
    {"anti_aliasing", "smaa"}, {"sharpening", "0.00"}, {"ambient_occlusion", "false"}, {"ambient_occlusion_strength", "3.00"}, {"pre1_occlusion", "auto"}, {"aim_toggle", "false"},
    {"present_vsync", "true"}, {"fps_counter", "false"}, {"pause_blur", "true"}, {"distortion", "true"}, {"god_rays", "on"}, {"check_updates", "true"}, {"diagnostic_logging", "false"},
    {"pad_prompts", "auto"}, {"aim_assist", "true"}, {"weapon_kick", "100.00"}, {"right_stick_deadzone", "20.00"},
    {"stick_acceleration", "true"}, {"stick_response", "original"}, {"stick_look_speed", "1.00"},
    {"vibration", "true"}, {"user_signin_live", "true"}, {"split_screen", "false"}, {"coop", "false"},
    {"coop_pads", "1,2"}, {"user_gamertag", "Alex"}, {"netplay_peers", ""}, {"kbm", "true"}, {"kbm_sensitivity", "1.00"}, {"kbm_aim_sensitivity", "1.00"},
    {"kbm_invert_y", "false"}, {"kbm_noise_gate", "0.00"}, {"kbm_noise_gate_strict", "false"}, {"kbm_rest_deadband", "0.00"}, {"kbm_prompts", "true"},
    {"kbm_move_forward", "W"}, {"kbm_move_back", "S"}, {"kbm_move_left", "A"}, {"kbm_move_right", "D"},
    {"kbm_right_trigger", "LMB"}, {"kbm_left_trigger", "RMB,Shift"}, {"kbm_accelerate", "W"}, {"kbm_brake", "S"},
    {"kbm_a", "Space"}, {"kbm_b", "E,F,Backspace"}, {"kbm_x", "R"}, {"kbm_y", "Q"}, {"kbm_right_shoulder", "G,MMB"},
    {"kbm_left_shoulder", "T"}, {"kbm_dpad_up", "1,Up,WheelUp"}, {"kbm_dpad_down", "3,Down,WheelDown"},
    {"kbm_dpad_left", "4,Left"}, {"kbm_dpad_right", "2,Right"}, {"kbm_left_thumb", "C"}, {"kbm_right_thumb", "V"},
    {"kbm_back", "Tab"}, {"kbm_start", "Escape"}, {"kbm_confirm", "Return"},
};

std::vector<char> ReadFile(const std::filesystem::path& p) {
  std::ifstream f(p, std::ios::binary);
  return std::vector<char>(std::istreambuf_iterator<char>(f), {});
}

// Every page at every size, scrolled to its end, plus the overlays: what --check looks at by default.
const char* kDefaultScript =
    "shot:main;page:graphics;shot:graphics;focus:fps_counter;shot:graphics-end;page:hdr;focus:vulkan_hdr_saturation;"
    "shot:hdr-end;page:game;shot:game;page:controls;shot:controls;focus:kbm_prompts;shot:controls-end;page:bindings;"
    "shot:bindings;focus:kbm_confirm;shot:bindings-end;page:coop;shot:coop;page:files;shot:files;page:updates;"
    "shot:updates;page:achievements;shot:achievements;page:about;shot:about;reset-confirm;shot:reset-confirm";

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path out = "launcher-shots";
  std::string sizes = "1280x800,1280x720,1920x1080,2560x1440,3840x2160,3840x2160@1.5,3840x2160@2,3440x1440,1024x768";
  std::string script = kDefaultScript;
  std::string state = "installed";
  std::filesystem::path fonts_dir = std::filesystem::path(__FILE__).parent_path().parent_path() / "assets" / "fonts";
  bool check = false, loading = false, popup = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
    if (a == "--out") out = next();
    else if (a == "--sizes") sizes = next();
    else if (a == "--script") script = next();
    else if (a == "--state") state = next();
    else if (a == "--fonts") fonts_dir = next();
    else if (a == "--check") check = true;
    else if (a == "--loading") loading = true;
    else if (a == "--popup") popup = true;
    else {
      std::fprintf(stderr, "usage: launcher_preview [--out DIR] [--sizes LIST] [--script STEPS] [--state NAME] "
                           "[--fonts DIR] [--check] [--loading] [--popup]\n");
      return 2;
    }
  }

  const auto inter_r = ReadFile(fonts_dir / "Inter-Regular.ttf");
  const auto inter_sb = ReadFile(fonts_dir / "Inter-SemiBold.ttf");
  const auto oswald = ReadFile(fonts_dir / "Oswald-SemiBold.ttf");
  if (inter_r.empty() || inter_sb.empty() || oswald.empty()) {
    std::fprintf(stderr, "launcher_preview: fonts not found in %s\n", fonts_dir.string().c_str());
    return 2;
  }

  if (loading) {  // the loading screen (setup/loading_screen.h) in each of its states, at every size
    LauncherFontData data;
    data.inter_regular = inter_r.data(), data.inter_regular_size = inter_r.size();
    data.inter_semibold = inter_sb.data(), data.inter_semibold_size = inter_sb.size();
    data.oswald_semibold = oswald.data(), data.oswald_semibold_size = oswald.size();
    ImGui::CreateContext();
    std::error_code lec;
    std::filesystem::create_directories(out, lec);
    std::filesystem::remove(out / "shots.txt", lec);
    const int bad = WriteLoadingScenarioShots(data, out, ParseShotSizes(sizes), "1.15.0",
                                              [](const std::string& line) { std::printf("%s\n", line.c_str()); });
    std::printf("launcher_preview: loading screen, %d problem(s)\n", bad);
    return (check && bad) ? 1 : 0;
  }

  if (popup) {  // the in-game achievement popup (setup/achievement_popup.h) over the launcher's backdrop, a few moments of its life
    LauncherFontData data;
    data.inter_regular = inter_r.data(), data.inter_regular_size = inter_r.size();
    data.inter_semibold = inter_sb.data(), data.inter_semibold_size = inter_sb.size();
    data.oswald_semibold = oswald.data(), data.oswald_semibold_size = oswald.size();
    std::filesystem::create_directories(out);
    struct Case { const char* name; const char* title; int score; float age; };
    const Case cases[] = {{"in", "Rolling Thunder", 20, 0.12f}, {"settled", "Rolling Thunder", 20, 2.0f},
                          {"out", "Rolling Thunder", 20, 3.75f}, {"long", "An Achievement With A Remarkably Long Name Indeed", 100, 2.0f}};
    int problems = 0;
    for (const ShotSize& size : ParseShotSizes(sizes)) {
      for (const Case& c : cases) {
        ImGuiContext* ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr, io.LogFilename = nullptr;
        const float lw = float(size.width) / size.dpi, lh = float(size.height) / size.dpi;
        io.DisplaySize = ImVec2(lw, lh);
        io.Fonts->AddFontDefault();
        LauncherFonts fonts;
        // Baked as the game bakes them (BotsApp::OnConfigureFonts: the menu's scale for the window), so the shot shows the
        // text the game draws; the check fails if the popup would draw from a bake of another size (a resampled bitmap).
        fonts.Build(io.Fonts, data, {LauncherMenuScale(lw, lh) * size.dpi});
        unsigned char* pixels = nullptr;
        int tw = 0, th = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &tw, &th);
        io.Fonts->SetTexID(ImTextureID(1));
        ImVec4 area;
        for (int i = 0; i < 2; ++i) {
          io.DeltaTime = 1.0f / 60.0f;
          ImGui::NewFrame();
          ImDrawList* dl = ImGui::GetForegroundDrawList();
          DrawDuskBackdrop(dl, io.DisplaySize, false);
          PopupContent pc;
          pc.name = c.title, pc.gamerscore = c.score;
          DrawAchievementPopup(dl, io.DisplaySize, size.dpi, fonts, pc, c.age, kPopupSeconds, &area);
          ImGui::Render();
        }
        std::vector<uint8_t> rgb(size_t(size.width) * size_t(size.height) * 3, 0);
        RasterizeDrawData(ImGui::GetDrawData(), size.dpi, size.width, size.height, io.Fonts->TexData, rgb);
        const bool ok = WritePng(out / (std::string("popup-") + c.name + "-" + size.Name() + ".png"), size.width, size.height, rgb);
        const bool inside = area.x >= 0 && area.z <= lw && area.w <= lh;
        const float mismatch = fonts.Mismatch(PopupScale(io.DisplaySize) * size.dpi);
        const bool exact = std::fabs(mismatch - 1.0f) < 0.01f;
        std::printf("popup %s %s: panel %.0fx%.0f at (%.0f,%.0f), %s, font bake %.2fx%s%s\n", c.name, size.Name().c_str(),
                    double(area.z - area.x), double(area.w - area.y), double(area.x), double(area.y), inside ? "inside" : "OUTSIDE",
                    double(mismatch), exact ? "" : " (NOT EXACT)", ok ? "" : " (NOT WRITTEN)");
        if (!ok || !inside || !exact) ++problems;
        ImGui::DestroyContext(ctx);
      }
    }
    return (check && problems) ? 1 : 0;
  }

  const std::vector<Setting> pristine = [&] {
    auto list = SettingsCatalog();
    for (auto& s : list) {
      const auto it = kDefaults.find(s.cvar);
      s.default_value = it != kDefaults.end() ? it->second : (s.choices.empty() ? "false" : s.choices[0].value);
      s.value = s.default_value;
      if (state == "locked" && s.cvar == "render_scale") s.locked = true, s.value = "2";
      if (state == "kbm-off" && s.cvar == "kbm") s.value = "false";
      if (state == "pre1" && s.cvar == "renderer") s.value = "pre1";
      if (state == "split" && s.cvar == "split_screen") s.value = "true";
      if (state == "two-window" && s.cvar == "coop") s.value = "true";  // an old bots.toml with coop = true: the rows stay
      if (state == "two-window-off" && s.cvar == "coop_pads") s.value = "2,1";  // coop is off but its pads were chosen: the rows still show
      if (state == "peers" && s.cvar == "netplay_peers") s.value = "26.1.2.3, buddy-pc";
      if (state == "peers" && s.cvar == "user_gamertag") s.value = "Alex";
    }
    // The renderer's automatic choice for "New renderer: separate shader modules" (the game keeps it in bots.toml): -on, -off, or
    // none (the game has not run with the new renderer yet).
    if (state == "split-auto-on") ApplySplitShadersAuto(list, FormatSplitShadersAuto(true, "AMD driver without dynamic rendering"));
    else if (state == "split-auto-off") ApplySplitShadersAuto(list, FormatSplitShadersAuto(false, "not needed on this GPU"));
    else ApplySplitShadersAuto(list, "");
    return list;
  }();
  std::vector<Setting> settings = pristine;
  if (state == "recomplauncher") std::erase_if(settings, [](const Setting& s) { return s.cvar == "check_updates"; });  // as LoadSettings

  char iso[1024] = "";
  LauncherStatus st;
  st.version = "1.13.0";
  st.installed = true;
  st.game_dir = "C:\\Users\\Player\\AppData\\Local\\bots-recomp\\game";
  st.config_path = "C:\\Users\\Player\\AppData\\Local\\bots-recomp\\bots.toml";
  st.log_folder = "C:\\Users\\Player\\AppData\\Local\\bots-recomp\\logs";
  st.iso_path = iso;
  st.iso_path_size = sizeof(iso);
  st.update_available_feature = true;
  st.firewall = 2;  // allowed
  st.local_addrs = bots::setup::DescribeAddresses({0xC0A80117u, 0x1A0E0203u, 0x64400C08u});  // 192.168.1.23, 26.14.2.3, 100.64.12.8
  if (state == "recomplauncher") st.update_available_feature = false, st.updates_managed = true;
  if (state == "bad-config" || state == "bad-config-saves")  // B-409: bots.toml didn't parse: a card and a line on About
    st.config_warning = BadConfigMessage(2, "bots.toml.bad");
  if (state == "bad-config-saves")
    st.saves_warning = "Your saves are in another folder than the one the game uses.", st.saves_can_move = true;
  if (state == "firewall-vpn") st.firewall = 7;  // allowed, but another active network is Public
  if (state == "first-run") st.installed = false;
  if (state == "misplaced" || state == "misplaced-repeat") {  // -repeat: "Move" and "Not now" leave the notice up, so a script can use it by keyboard, controller and mouse in turn
     // B-386: saves and settings in the portable data folder instead of user/
    st.portable_note = "Portable mode (portable.txt): saves, settings, shader cache and logs are in D:\\Games\\Skullburglar\\bots-data";
    st.saves_warning = "Your saves or settings are in D:\\Games\\Skullburglar\\bots-data (B13EBABEBABEBABE, bots.toml), but the game looks "
                       "for them in D:\\Games\\Skullburglar\\bots-data\\user. They won't be used there.";
    st.saves_can_move = true;
    st.saves_move_text = "This moves B13EBABEBABEBABE, bots.toml from D:\\Games\\Skullburglar\\bots-data into "
                         "D:\\Games\\Skullburglar\\bots-data\\user, where the game looks for them. Nothing is copied or deleted, "
                         "and nothing already in the user folder is replaced.";
  }
  if (state == "misnamed") {  // B-389: Windows hid the .txt ending of portable.txt
    st.saves_note = "Portable mode is off, so the bots-data folder is ignored: a file next to the game is named "
                    "\"portable.txt.txt\", but it must be named exactly portable.txt (Windows hides the .txt ending).";
    st.saves_note_is_error = true;
  }
  if (state == "installing" || state == "install-finish") {  // install-finish: the install ends by itself after a few frames
    st.installed = false, st.extracting = true, st.extract_fraction = 0.42f;
    st.extract_progress = "2.9 / 6.8 GB";
    st.extract_file = "File 311 of 737: C1Game/CookedXenon/Chapter_03.xxx";
    std::snprintf(iso, sizeof(iso), "D:\\Games\\Blood on the Sand.iso");
  }
  // Game files: the check of the installed files ("check" can be run and cancelled by a script).
  if (state.rfind("check-", 0) == 0 || state == "install-held") {
    if (state == "check-running") {
      st.checking = true, st.check_fraction = 0.42f, st.check_progress = "2.9 / 6.8 GB";
      st.check_file = "C1Game/CookedXenon/Chapter_03.xxx";
    } else if (state == "check-good") {
      st.check_state = CheckState::kGood, st.check_headline = "All 736 game files are good.";
    } else if (state == "check-bad" || state == "check-bad-install") {
      CheckReport r;
      r.verdict = CheckVerdict::kBad;
      r.damaged = {"C1Game/CookedXenon/Driving01_GAMEAmbush02.xxx", "C1Game/CookedXenon/Startup.xxx"};
      r.missing = {"C1Game/Movies/Intro_Cinematic.bik"};
      st.check_state = CheckState::kBad, st.check_headline = CheckHeadline(r);
      st.check_advice = CheckAdvice(r, state == "check-bad-install"), st.check_names = CheckNames(r, 8);
    } else if (state == "install-held") {
      CheckReport r;
      r.verdict = CheckVerdict::kBad;
      r.damaged = {"C1Game/CookedXenon/Driving01_GAMEAmbush02.xxx"};
      st.held = true, st.held_headline = "Not installed: " + CheckHeadline(r);
      st.held_advice = "The disc image is damaged. Make a new image from your disc, then install from it.";
      st.held_names = CheckNames(r, 8);
    } else if (state == "check-unknown") {
      CheckReport r;
      r.verdict = CheckVerdict::kUnknownVersion;
      st.check_state = CheckState::kNote, st.check_headline = CheckHeadline(r);
    }
  }
  if (state == "install-failed") {  // the red error, for contrast with "Cancelled."
    st.install_error = "Not an Xbox 360 disc image (no XDVDFS filesystem found). Use a full ISO dump of the game disc.";
    std::snprintf(iso, sizeof(iso), "D:\\Games\\notes.txt");
  }
  if (state == "update-failed") {  // the notes the window writes for failed downloads (UpdateFailureNote)
    st.update_newer = true, st.update_latest = "1.14.0", st.update_can_install = true, st.update_can_download = true;
    st.update_note = UpdateFailureNote("the download failed (curl 22)");
    st.update_note_is_error = true;
  }
  if (state == "update" || state == "updating") {
    st.update_newer = true, st.update_latest = "1.14.0", st.update_can_install = true, st.update_can_download = true;
  }
  if (state == "updating") st.update_busy = true, st.update_stage = 0, st.update_done_mb = 61.2, st.update_total_mb = 164.0;

  // Portable mode (B-400): the game files live in the portable folder.
  const std::string kShared = "C:\\Users\\Player\\AppData\\Local\\bots-recomp\\game";
  const std::string kPortable = "D:\\Games\\Skullburglar\\bots-data\\game";
  if (state.rfind("offer", 0) == 0 || state == "copying" || state.rfind("can-copy", 0) == 0 || state == "shared-note" ||
      state == "portable-installed") {
    st.portable_note = "Portable mode (portable.txt): saves, settings, shader cache, logs and (by default) the game files are in D:\\Games\\Skullburglar\\bots-data";
    st.shared_dir = kShared;
    st.game_dir = kPortable;
    st.portable_game_note = "Portable game folder: kept with your saves in D:\\Games\\Skullburglar\\bots-data.";
    st.installed = state == "shared-note" || state == "portable-installed";
  }
  if (state.rfind("offer", 0) == 0) {  // the copy offer; -prior: an existing portable user, -nospace: not enough room, -error: can't measure
    st.offer_open = true, st.offer_dest = kPortable;
    st.offer_size_text = "6.8 GB (737 files)", st.offer_free_text = "212.4 GB", st.offer_enough = true;
    if (state == "offer-prior") st.offer_prior_use = true;
    if (state == "offer-nospace") st.offer_free_text = "3.0 GB", st.offer_enough = false;
    if (state == "offer-error") st.offer_error = "Can't read the shared game folder to size it.", st.offer_enough = false;
  }
  if (state.rfind("portable-offer", 0) == 0) {  // B-408: the first-start offer on removable storage; -repeat keeps it up after each answer
    st.portable_offer_open = true;
    st.portable_offer_where = "/run/media/player/SD-card/Games/bots-data";
    st.installed = false;
    if (state == "portable-offer-error") st.portable_offer_error = "Can't create /run/media/player/SD-card/Games/portable.txt. Is the drive locked?";
  }
  if (state == "copying") {
    st.installed = false, st.extracting = true, st.copying = true, st.extract_fraction = 0.42f;
    st.extract_progress = "2.9 / 6.8 GB";
    st.extract_file = "File 311 of 737: C1Game/CookedXenon/Chapter_03.xxx";
  }
  if (state.rfind("can-copy", 0) == 0) st.can_copy_from_shared = true;  // after Not now, a cancelled copy or a failed one
  if (state == "shared-note") {
    st.game_dir = kShared;
    st.portable_game_note = "This is the shared folder, outside the portable folder: it won't move with it. \"Use the default folder\" goes back to " + kPortable + ".";
    st.shared_note = "Using the shared game folder. You can copy it into this portable folder from Game files at any time.";
    st.can_use_default = true;
  }
  // The Achievements page: "achievements" has some unlocked ("-repeat": Reset leaves them, so a script can press it by keyboard and controller in turn), "achievements-none" is a profile whose game hasn't run yet.
  // The list is invented text for the picture (the game's real list is read from the player's own files).
  if (state.rfind("achievements", 0) == 0 && state != "achievements-none") {
    const char* names[] = {"First Blood", "Rolling Thunder", "Sharpshooter", "Hustler", "Untouchable", "Crowd Control",
                           "Heavy Hitter", "Road Warrior", "Quiet Professional", "Bank Job", "Last Man Standing", "Big Fish"};
    const char* about[] = {"Take down your first enemy.", "Destroy five vehicles with explosives.",
                           "Land twenty headshots in a single mission with any rifle, from any range.", "Collect every cash stack in a chapter.",
                           "Finish a chapter without taking damage.", "Defeat ten enemies with a single grenade.",
                           "Win a melee fight with a heavy weapon.", "Drive the whole of the highway chapter without crashing.",
                           "Finish a mission using only a silenced weapon.", "Rob the bank.", "Survive the final wave.",
                           "Unlock all the other achievements."};
    for (int i = 0; i < 12; ++i) {
      AchievementLine a;
      a.name = names[i], a.description = about[i], a.gamerscore = i == 11 ? 100 : 15 + 5 * (i % 4), a.unlocked = i < 5 || i == 8;
      if (a.unlocked) a.date = i < 3 ? "2026-11-29" : "2026-12-04";
      st.ach_score_total += a.gamerscore, st.ach_unlocked += a.unlocked, st.ach_score += a.unlocked ? a.gamerscore : 0;
      st.ach_lines.push_back(a);
    }
    st.ach_total = 12, st.ach_records = st.ach_unlocked;
  }
  if (state.rfind("achievements", 0) == 0) st.ach_profile = "BigChunk";
  if (state == "saved") st.saved_flash = true;
  if (state == "save-failed") {
    st.save_failed = SaveErrorShort("Can't write C:\\Users\\Player\\AppData\\Local\\bots-recomp\\bots.toml (Access is denied.)");
    st.save_failed_full = "Can't write C:\\Users\\Player\\AppData\\Local\\bots-recomp\\bots.toml (Access is denied.)";
  }

  const LauncherStatus saves0 = st;  // the notices a size's run starts from
  int install_frames = 0;
  ShotHost host;
  host.fonts.inter_regular = inter_r.data(), host.fonts.inter_regular_size = inter_r.size();
  host.fonts.inter_semibold = inter_sb.data(), host.fonts.inter_semibold_size = inter_sb.size();
  host.fonts.oswald_semibold = oswald.data(), host.fonts.oswald_semibold_size = oswald.size();
  host.frame = [&](LauncherMenu& menu, const LauncherFonts& fonts, float dpi, PadKind pad) {
    st.dpi_scale = dpi;
    st.pad = pad;
    const LauncherAction a = menu.Draw(settings, st, fonts);
    if (state == "install-finish" && st.extracting && ++install_frames > 3) {  // done: installed, no error
      st.extracting = false, st.installed = true, st.install_error.clear();
    }
    if (state == "install-finish" && a == LauncherAction::kPlay) {  // run the install again for the next device
      st.extracting = true, st.installed = false, install_frames = 0;
    }
    if (state == "installing" && a == LauncherAction::kInstall) {  // start again, so the next device can cancel it too
      st.extracting = true, st.install_error.clear(), st.install_error_is_info = false;
    }
    if (a == LauncherAction::kCancelInstall) {  // the dialog's own result for a cancel
      st.extracting = false, st.install_error = "Cancelled.", st.install_error_is_info = true;
    }
    if (a == LauncherAction::kDiscardHeld || a == LauncherAction::kInstallAnyway) st.held = false;
    if (a == LauncherAction::kCheckFiles) {
      st.checking = true, st.check_fraction = 0.42f, st.check_progress = "2.9 / 6.8 GB";
      st.check_file = "C1Game/CookedXenon/Chapter_03.xxx", st.check_state = CheckState::kNone;
    }
    if (a == LauncherAction::kCancelCheck) {
      st.checking = false, st.check_state = CheckState::kNote, st.check_headline = "Check cancelled.";
    }
    if (a == LauncherAction::kResetAll) {
      for (auto& s : settings)
        if (!s.locked && s.cvar != "check_updates") s.value = s.default_value;
      st.reset_note = "Settings reset to this version's defaults.";
    }
    if (a == LauncherAction::kResetAchievements && state != "achievements-repeat") {  // the window's result: every record gone, the list stays
      for (auto& l : st.ach_lines) l.unlocked = false, l.date.clear();
      st.ach_note = "Cleared " + std::to_string(st.ach_records) + " unlocked achievements. Your save game was not touched.";
      st.ach_unlocked = st.ach_score = st.ach_records = 0;
    }
    if (a == LauncherAction::kSaveDiagnostics)  // the window's own result (setup_dialog.h)
      st.diagnostics_note = "Saved " + st.log_folder + "/skullburglar-diagnostics.txt. Attach it to your bug report.";
    if (a == LauncherAction::kMoveSaves && state != "misplaced-repeat") {
      st.saves_warning.clear(), st.saves_can_move = false;
      st.saves_note = "Moved. Your saves are used from now on.";
      st.saves_note_is_error = false;
    }
    if (a == LauncherAction::kDismissSaves && state != "misplaced-repeat") st.saves_warning.clear(), st.saves_can_move = false, st.saves_note.clear();
    // The offer's answers, as the window handles them (the preview keeps the offer up for the other devices in "offer-repeat").
    if (state == "portable-offer" && (a == LauncherAction::kPortableYes || a == LauncherAction::kPortableNo || a == LauncherAction::kPortableLater))
      st.portable_offer_open = false;
    if (state.rfind("offer", 0) == 0 && a != LauncherAction::kNone && state != "offer-repeat" && state != "offer-nospace") {
      if (a == LauncherAction::kOfferCopy) st.offer_open = false, st.installed = false, st.extracting = true, st.copying = true, st.extract_fraction = 0.1f;
      if (a == LauncherAction::kOfferDisc || a == LauncherAction::kOfferNotNow) st.offer_open = false;
    }
    if (a == LauncherAction::kCopyFromShared && state == "can-copy") st.can_copy_from_shared = false, st.extracting = true, st.copying = true;
    if (a == LauncherAction::kUseSharedInPlace && state == "can-copy") st.can_copy_from_shared = false, st.installed = true, st.shared_note = "Using the shared game folder.";
    if (a == LauncherAction::kShowReinstall) st.show_reinstall = true;
    if (a == LauncherAction::kHideReinstall) st.show_reinstall = false;
    return a;
  };
  host.value_of = [&](const std::string& cvar) {
    for (const auto& s : settings)
      if (s.cvar == cvar) return s.value;
    return std::string("(missing)");
  };
  host.reset = [&] {
    settings = pristine;
    st.reset_note.clear();
    install_frames = 0;
    st = saves0;
    st.saves_warning = saves0.saves_warning, st.saves_can_move = saves0.saves_can_move;
    st.saves_note = saves0.saves_note, st.saves_note_is_error = saves0.saves_note_is_error;
  };
  int problems = 0;
  host.log = [&](const std::string& line) {
    std::printf("%s\n", line.c_str());
    if (line.rfind("shot ", 0) == 0 &&
        (line.find("cut-off text 0,") == std::string::npos || line.find("prompts left out 0,") == std::string::npos ||
         line.find("OUT OF VIEW") != std::string::npos))
      ++problems;
  };
  std::error_code ec;
  std::filesystem::create_directories(out, ec);
  std::filesystem::remove(out / "shots.txt", ec);
  ImGui::CreateContext();  // RunShotScript makes its own per size and puts this one back
  const int failures = RunShotScript(host, out, ParseShotSizes(sizes), ParseShotScript(script));
  int changed = 0;
  std::string unchanged;
  for (const auto& s : settings) {
    if (!ValuesEqual(s.value, s.default_value)) ++changed;
    else unchanged += " " + s.cvar;
  }
  std::printf("launcher_preview: %d of %zu settings differ from their defaults after the script (last size)%s%s\n",
              changed, settings.size(), unchanged.empty() || changed * 2 < int(settings.size()) ? "" : "; unchanged:",
              changed * 2 < int(settings.size()) ? "" : unchanged.c_str());
  std::printf("launcher_preview: %d layout problem(s), %d failure(s)\n", problems, failures);
  return (failures || (check && problems)) ? 1 : 0;
}
