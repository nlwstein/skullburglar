// bots - ReXGlue Recompiled Project
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include "path_utf8.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <cstring>
#include <ctime>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include <signal.h>
#if defined(__APPLE__)
#include <execinfo.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <sys/resource.h>
#include <unistd.h>
#elif defined(__linux__)
#include <dlfcn.h>
#if !defined(__ANDROID__)
#include <execinfo.h>
#endif
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/rex_app.h>
#include <rex/system.h>
#include <rex/system/xmemory.h>

#include "thread_stats.h"
#include "diagnostics.h"
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_video.h>
#include "instr.h"
#include <rex/ui/presenter.h>
#include <rex/input/input_system.h>
#include <rex/kernel/xam/module.h>
#include <rex/cvar.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/overlay/achievement_notification.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/runtime.h>
#include <rex/filesystem/read_filter.h>

#include "app_quit.h"
#include "disc_error.h"
#include "mnk_input.h"
#include "coop.h"
#include "coop_text.h"
#include "widescreen.h"
#include "hybrid_state.h"
#include "renderer_choice.h"
#include "script_input.h"
#include "achievement_toast.h"
#include "setup/achievements_store.h"
#include "setup/config_recover.h"
#include "setup/portable.h"
#include "setup/portable_io.h"
#include "setup/game_location.h"
#include "setup/occlusion_choice.h"
#include "setup/split_shaders_choice.h"
#include "save_backup.h"
#include "save_name.h"
#include "setup/app_paths.h"
#include "setup/update_check.h"
#include "setup/settings.h"
#include "setup/gyro_preset.h"
#include "setup/config_migrate.h"
#include "setup/setup_dialog.h"
#include "fps_counter.h"
#include "lan_search_dialog.h"
#include "menu_notice.h"
#include "address_box.h"
#include "shader_progress.h"

#if defined(_WIN32)
void InstallWindowsCrashLogger();  // src/crash_win.cpp
void SetWindowsCrashDumpFolder(const std::filesystem::path& dir);  // src/crash_win.cpp (B-408: portable mode)
void SetWindowsCrashArchive(const std::filesystem::path& dir, const std::string& stamp,
                            const std::filesystem::path& log);  // src/crash_win.cpp (B-065)
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__ANDROID__)
#include <SDL3/SDL_system.h>
#include "ios/touch_input.h"  // the iOS on-screen controller's input driver; src/android/android_app.cpp feeds it
#endif
#if TARGET_OS_IPHONE  // iOS and tvOS
#include "ios/ios_app.h"
#if TARGET_OS_TV
#include <SDL3/SDL_hints.h>
#else
#include "ios/touch_input.h"
#endif
#endif

namespace bots::hybrid {
void InstallOpenHooks();  // hybrid.cpp (B-199 level preload)
}
namespace bots::levelstream {
void Start(const std::filesystem::path& user_root);  // level_stream.cpp (B-226 level-start prefetch)
}

// Keeps HybridState's window size and fullscreen flag current for the graphics summary line (graphics_summary.h): the
// renderer plugin only knows the size of the picture it draws, not the window it is shown in.
class WindowSizeNote final : public rex::ui::WindowListener {
 public:
  explicit WindowSizeNote(rex::ui::Window* window) : window_(window) {}
  void Publish() const {
    bots::HybridState* hs = bots::FindHybridState();
    if (!hs || !window_) return;
    hs->window_w.store(window_->GetActualPhysicalWidth(), std::memory_order_relaxed);
    hs->window_h.store(window_->GetActualPhysicalHeight(), std::memory_order_relaxed);
    hs->window_fullscreen.store(window_->IsFullscreen(), std::memory_order_relaxed);
  }
  void OnOpened(rex::ui::UISetupEvent&) override { Publish(); }
  void OnResize(rex::ui::UISetupEvent&) override { Publish(); }
  void OnDpiChanged(rex::ui::UISetupEvent&) override { Publish(); }

 private:
  rex::ui::Window* window_;
};

class BotsApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

 private:
  std::filesystem::path config_path_;  // bots.toml (OnConfigurePaths)
  bool game_root_given_ = false;       // --game_data_root on the command line: skip the launcher
  bots::setup::DisplayDialog* display_dialog_ = nullptr;

 public:

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<BotsApp>(new BotsApp(ctx, "bots",
        PPCImageConfig));
  }

  // Data patches applied to the loaded image (code patches would need codegen changes).
  // GTilingMode = 4: fixes black/garbled dynamically-lit characters (light environments vs
  // MSAA tiling) — the player renders solid black in level 1 without it. From the
  // xenia-canary game-patches "Dynamic Lighting & Shadows Shading Fix" (author: boma).
  // Disable with BOTS_NO_TILING_FIX=1.
  void ApplyDataPatches() {
    auto* mem = runtime()->memory();
    const char* off = std::getenv("BOTS_NO_TILING_FIX");
    if (!(off && *off == '1')) {
      auto* p = mem->TranslateVirtual<uint8_t*>(0x83777F4F);
      REXLOG_INFO("patch GTilingMode @83777F4F: {} -> 4", *p);
      *p = 4;
    }
  }

  // BOTS_DUMP_IMAGE=<path>: write the loaded (decrypted, decompressed) XEX image as a
  // flat big-endian blob based at PPCImageConfig.image_base. Used for string/RTTI/symbol
  // analysis (backlog B-011..B-013). Output is game data — keep it out of git.
  // First-run setup (B-061). Settings live in <user data root>/bots.toml, next to the saves, unless a
  // bots.toml sits next to the executable (dev). Without --game_data_root the game files are the
  // ones the setup window installed: bots.toml's game_data_root, else a portable install's game folder next to the
  // executable, else the per-user default folder.
  // No launcher on iOS, tvOS and Android: if the new renderer can't start, its failure box offers the pre-1.0 renderer
  // (HybridState::pick_pre1), saved as renderer = "pre1" in bots.toml for the next start. An explicit pick, never an
  // automatic fallback.
  static void OfferPre1Pick(const std::filesystem::path& config_path) {
    static std::filesystem::path path;
    path = config_path;
    if (bots::HybridState* hs = bots::FindHybridState())
      hs->pick_pre1.store(+[] { bots::setup::SetConfigString(path, "renderer", "pre1"); });
  }

  // The launcher's "New renderer: separate shader modules" setting (GitHub #64) becomes BOTS_N1_SPLIT_ENTRIES for this process,
  // which the new renderer reads when it starts (n1ffi vkr.rs). One already in the environment is the player's own and stays;
  // BOTS_N1_SPLIT_ENTRIES_FROM=setting tells the renderer's log line which of the two it was.
  static void ApplySplitShaders() {
    static bool set_here = false;
    const char* value = bots::setup::SplitShadersEnv(rex::cvar::GetFlagByName("n1_split_shaders"));
    if (set_here) {  // ours from an earlier call (the launcher may have changed the setting since): start clean
#if defined(_WIN32)
      _putenv_s("BOTS_N1_SPLIT_ENTRIES", "");  // removes it
      _putenv_s("BOTS_N1_SPLIT_ENTRIES_FROM", "");
#else
      unsetenv("BOTS_N1_SPLIT_ENTRIES");
      unsetenv("BOTS_N1_SPLIT_ENTRIES_FROM");
#endif
      set_here = false;
    }
    if (value && !std::getenv("BOTS_N1_SPLIT_ENTRIES")) {
      SetEnvDefault("BOTS_N1_SPLIT_ENTRIES", value);
      SetEnvDefault("BOTS_N1_SPLIT_ENTRIES_FROM", "setting");
      set_here = true;
    }
  }

  // The new renderer's automatic choice for this GPU, kept in bots.toml for the launcher (split_shaders_choice.h). Written only
  // when it changed. Static: the renderer's callback has no state.
  static inline std::filesystem::path split_auto_path_;
  static void SaveSplitAuto(const char* text) {
    if (split_auto_path_.empty()) return;
    if (bots::setup::ConfigString(split_auto_path_, bots::setup::kSplitShadersAutoKey) != text)
      bots::setup::SetConfigString(split_auto_path_, bots::setup::kSplitShadersAutoKey, text);
  }

  void OnConfigurePaths(rex::PathConfig& paths) override {
    namespace fs = std::filesystem;
    std::error_code ec;
#if TARGET_OS_IPHONE
    // iOS and tvOS (experimental): everything lives in the app container. The game files go in <data>/game (imported
    // over the local network, see OnFinalizePaths), saves in <data>/user, the shader cache in Caches; <data> is
    // Documents on iOS and Caches on tvOS (bots::ios::DataDir). No launcher.
    {
#if TARGET_OS_TV
      // SDL lists the Siri Remote as a gamepad, and it connects first, so a real controller lands on the second
      // user slot, which has no signed-in profile ("no gamer profile is signed in" at the pay phones). The game
      // needs a real controller anyway. A hint, not setenv: SDL has already copied the environment by now.
      SDL_SetHint(SDL_HINT_TV_REMOTE_AS_JOYSTICK, "0");
#endif
      const fs::path docs = bots::ios::DataDir();
      if (paths.game_data_root.empty()) paths.game_data_root = docs / "game";
      if (rex::cvar::Query<std::string>("user_data_root").empty()) paths.user_data_root = docs / "user";
      if (rex::cvar::Query<std::string>("cache_root").empty()) paths.cache_root = bots::ios::CachesDir() / "bots";
      paths.config_path = paths.user_data_root / "bots.toml";
      bots::setup::CheckConfig(paths.config_path);  // B-409
      config_path_ = paths.config_path;
      game_root_given_ = true;
      OfferPre1Pick(config_path_);
      fs::create_directories(paths.user_data_root, ec);
      fs::create_directories(paths.cache_root, ec);
      if (rex::cvar::Query<std::string>("log_file").empty()) {
        fs::create_directories(docs / "logs", ec);
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
        rex::cvar::SetFlagByName("log_file", bots::PathUtf8(docs / "logs" / ("bots-" + std::string(stamp) + ".log")));
      }
      return;
    }
#endif
#if defined(__ANDROID__)
    // Android (experimental): everything lives in the app's own storage, and there is no launcher. <data> is the app's
    // external files folder (Android/data/<package>/files), which a computer can write over USB (adb push): the game
    // files go in <data>/game, saves in <data>/user, logs in <data>/logs; the shader cache in the internal storage.
    {
      const char* external = SDL_GetAndroidExternalStoragePath();
      const char* internal = SDL_GetAndroidInternalStoragePath();
      const fs::path data = external ? fs::path(external) : fs::path(internal ? internal : ".");
      if (paths.game_data_root.empty()) paths.game_data_root = data / "game";
      if (rex::cvar::Query<std::string>("user_data_root").empty()) paths.user_data_root = data / "user";
      if (rex::cvar::Query<std::string>("cache_root").empty())
        paths.cache_root = fs::path(internal ? internal : data.c_str()) / "cache";
      paths.config_path = paths.user_data_root / "bots.toml";
      bots::setup::CheckConfig(paths.config_path);  // B-409
      config_path_ = paths.config_path;
      game_root_given_ = true;
      OfferPre1Pick(config_path_);
      fs::create_directories(paths.user_data_root, ec);
      fs::create_directories(paths.cache_root, ec);
      if (rex::cvar::Query<std::string>("log_file").empty()) {
        fs::create_directories(data / "logs", ec);
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
        rex::cvar::SetFlagByName("log_file", bots::PathUtf8(data / "logs" / ("bots-" + std::string(stamp) + ".log")));
      }
      return;
    }
#endif
    ApplyPortableMode(paths);
    // A folder 260+ characters deep only works in the extended-length form (path_utf8.h; B-291): the settings and
    // saves under the user data root, the shader cache, and the game files below. Short paths are left as they are.
    paths.user_data_root = bots::LongPath(paths.user_data_root);
    paths.cache_root = bots::LongPath(paths.cache_root);
    paths.config_path = bots::LongPath(paths.config_path);
    if (!fs::exists(paths.config_path, ec)) paths.config_path = paths.user_data_root / "bots.toml";
    bots::setup::CheckConfig(paths.config_path);  // a file that doesn't parse is moved aside, not read (B-409)
    config_path_ = paths.config_path;
    bots::address_box::SetConfigPath(config_path_);
    bots::setup::MigrateOldDefaults(config_path_);  // before the SDK reads the file (B-360)
    UseBundleLogDir();
    game_root_given_ = !paths.game_data_root.empty();
    // Which game folder (B-400, setup/game_location.h): --game_data_root, a folder chosen in the launcher, then in
    // portable mode <data folder>/game, else a game folder next to the program, else the per-user default.
    {
      namespace su = bots::setup;
      const su::DataRoot& data = su::ActiveDataRoot();
      su::GameLocationInput in;
      in.command_line = paths.game_data_root;
      in.configured = su::ConfigPath(config_path_, "game_data_root");
      in.portable = data.source != su::DataSource::kDefault;
      in.data_root = data.root;
      in.next_to_program = su::PortableGameDir(rex::filesystem::GetExecutableFolder());
      in.shared = su::DefaultGameDir();
      su::GameLocation loc = su::ResolveGameLocation(in, [](const fs::path& p) { return su::IsGameDir(p); });
      paths.game_data_root = loc.dir;
      su::ActiveGameLocation() = loc;
    }
    paths.game_data_root = bots::LongPath(paths.game_data_root);
  }

  // Portable mode (B-357, setup/portable.h): BOTS_DATA_DIR, else a portable.txt next to the program, moves the saves and
  // settings (user/), the shader cache (cache/) and the logs (logs/) into one folder. A flag on the command line
  // (--user_data_root, --cache_root, --log_file) still wins for the thing it names. The folder must be writable: if it
  // isn't, say so and quit, rather than save somewhere the player didn't pick. Runs before the SDK reads anything.
  static void ApplyPortableMode(rex::PathConfig& paths) {
    namespace fs = std::filesystem;
    namespace su = bots::setup;
    std::error_code ec;
    const char* appimage = std::getenv("APPIMAGE");
    su::DataRoot data = su::ResolveDataRoot(
        bots::PathUtf8(bots::EnvPath("BOTS_DATA_DIR")), rex::filesystem::GetExecutableFolder(),
        appimage ? appimage : "", fs::current_path(ec), [](const fs::path& p) {
          std::error_code e;
          return fs::is_regular_file(p, e);
        });
    su::ActiveDataRoot() = data;
    if (data.source == su::DataSource::kDefault) {  // B-389: a portable.txt that Windows named portable.txt.txt, say
      su::ActiveMarkerHint() = su::FindMarkerHint(data, rex::filesystem::GetExecutableFolder(), appimage ? appimage : "",
                                                  paths.user_data_root);
      return;
    }
    const su::DataLayout layout = su::LayoutFor(data.root);
    const bool user_given = !rex::cvar::Query<std::string>("user_data_root").empty();
    const bool cache_given = !rex::cvar::Query<std::string>("cache_root").empty();
    const bool log_given = !rex::cvar::Query<std::string>("log_file").empty();
    std::string why;
    for (const auto& [given, dir] : {std::pair{user_given, layout.user}, std::pair{cache_given, layout.cache},
                                     std::pair{log_given, layout.logs}}) {
      if (!given && why.empty()) why = su::CheckWritable(dir);
    }
    if (!why.empty()) {
      const std::string message = su::PortableErrorMessage(data, why);
      std::fprintf(stderr, "%s\n", message.c_str());
      rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, message);
      std::exit(2);
    }
    // B-408: scratch files (update downloads, disk image mounts) and driver shader caches go in the data folder too,
    // so nothing but the player's own copy of existing game files is ever written outside it.
    if (!su::ApplyPortableEnvironment(data.root)) std::fprintf(stderr, "portable: couldn't prepare tmp/ and cache/drivers/ in %s\n", bots::PathUtf8(data.root).c_str());
    if (!user_given) {
      paths.user_data_root = layout.user;
      paths.config_path = layout.user / "bots.toml";
    }
    if (!cache_given) paths.cache_root = layout.cache;
    if (!log_given) UseLogDir(layout.logs);
#if defined(_WIN32)
    if (su::PortableIsolationOn()) SetWindowsCrashDumpFolder(layout.logs);  // B-408: the minidump goes with the logs, not next to bots.exe
#endif
  }

  // In the macOS app bundle, log to ~/Library/Logs/Skullburglar/bots-<time>.log (newest 10 kept) unless --log_file
  // is given. Runs before the SDK opens the log file.
  static void UseBundleLogDir() {
    UseLogDir(bots::setup::BundleLogDir(rex::filesystem::GetExecutableFolder()));
  }

  // One bots-<time>.log per launch in `dir`, newest 10 kept, unless --log_file is given (or `dir` is empty).
  static void UseLogDir(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    if (dir.empty() || !rex::cvar::Query<std::string>("log_file").empty()) return;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::vector<fs::path> old;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      const auto name = bots::PathUtf8(entry.path().filename());
      if (name.starts_with("bots-") && entry.path().extension() == ".log") old.push_back(entry.path());
    }
    std::sort(old.begin(), old.end());  // the names sort by time
    for (size_t i = 0; i + 9 < old.size(); ++i) fs::remove(old[i], ec);
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
    rex::cvar::SetFlagByName("log_file", bots::PathUtf8(dir / ("bots-" + std::string(stamp) + ".log")));
  }

  // B-065: before anything can touch the saves, copy the user data root (without the shader cache) to
  // save-backups/<stamp> beside it, newest 10 kept (save_backup.h). Nothing to back up: nothing happens. A failure is
  // logged and the launch goes on; the live save is only read. Crash archives are pruned here too.
  static void BackUpSaves(const std::filesystem::path& root) {
    if (root.empty()) return;
    try {
      const auto stamp = bots::savebackup::Timestamp(std::time(nullptr));
      std::string error;
      const auto dir = bots::savebackup::BackUp(root, bots::savebackup::SiblingDir(root, "save-backups"), stamp, &error);
      if (!error.empty()) REXLOG_WARN("save backup failed: {}", error);
      else if (!dir.empty()) REXLOG_INFO("save backup: {}", bots::PathUtf8(dir));
      std::error_code ec;
      const auto crashes = bots::savebackup::SiblingDir(root, "crashes");
      if (std::filesystem::is_directory(crashes, ec)) bots::savebackup::Prune(crashes);
    } catch (const std::exception& e) {
      REXLOG_WARN("save backup failed: {}", e.what());
    }
  }

  // Saves are kept under one fixed name whatever the player's co-op name is (save_name.h). Brings over the ones 1.27.0
  // made under the computer's name, after the backup above. Player 1 only: player 2's window has its own folder and name.
  static void MigrateSaveNames(const std::filesystem::path& root) {
    if (root.empty() || bots::CoopPlayer() == 2 || !rex::cvar::Query<std::string>("user_xuid").empty()) return;
    try {
      const auto r = bots::savename::Migrate(root, bots::savebackup::SiblingDir(root, "save-backups"),
                                             {rex::cvar::Query<std::string>("user_gamertag"), bots::DefaultPlayerName()},
                                             bots::savebackup::Timestamp(std::time(nullptr)));
      if (!r.error.empty()) REXLOG_WARN("save name: {}", r.error);
      if (r.changed)
        REXLOG_INFO("save name: using the save made as \"{}\"{}{}", r.from, r.from_backup ? " from a startup backup" : "",
                    r.kept.empty() ? std::string() : "; the other one is kept in " + bots::PathUtf8(r.kept));
      bots::savename::ActiveMessage() = bots::savename::Message(r);
      bots::savename::ActiveMessageIsError() = !r.error.empty();
    } catch (const std::exception& e) {
      REXLOG_WARN("save name: {}", e.what());
    }
  }

  // Where this session's log goes: --log_file, else the newest numbered log in logs/ next to the executable.
  static std::filesystem::path SessionLog() {
    const std::string given = rex::cvar::Query<std::string>("log_file");
    if (!given.empty()) return bots::PathFromUtf8(given);
    return bots::savebackup::NewestLog(rex::filesystem::GetExecutableFolder() / "logs", "bots_");
  }

  // B-402: a game folder moved to another drive is often reached through links (the whole folder, or the folders and
  // files in it). Says where the files really are, so a log from such a setup shows it: the folder's real path when it
  // differs, and the links directly in the folder, in C1Game and in CookedXenon (the first few by name, then a count).
  static void LogGameFolderLinks(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path real = fs::canonical(dir, ec);
    if (!ec && real.lexically_normal() != fs::absolute(dir, ec).lexically_normal())
      REXLOG_INFO("game folder is a link: the files are in {}", bots::PathUtf8(real));
    int links = 0;
    for (const fs::path& sub : {fs::path{}, fs::path{"C1Game"}, fs::path{"C1Game"} / "CookedXenon"}) {
      std::error_code e;
      for (fs::directory_iterator it(dir / sub, e), end; !e && it != end; it.increment(e)) {
        std::error_code e2;
        if (!it->is_symlink(e2)) continue;
        if (++links <= 8) {
          const fs::path target = fs::canonical(it->path(), e2);
          REXLOG_INFO("game folder: {} is a link to {}", bots::PathUtf8(sub / it->path().filename()),
                      e2 ? std::string("(nothing: ") + e2.message() + ")" : bots::PathUtf8(target));
        }
      }
    }
    if (links > 8) REXLOG_INFO("game folder: {} links in all (8 listed)", links);
  }

  // The first lines of the log: which build this is (B-125). On the desktop, also say where a crash will be archived.
  void LogBuildInfo() {
    REXLOG_INFO("Skullburglar {} (commit {})", bots::setup::AppVersion(), bots::setup::AppCommit());
    if (const auto& data = bots::setup::ActiveDataRoot(); data.source != bots::setup::DataSource::kDefault) {
      REXLOG_INFO("data folder: {} ({})", bots::PathUtf8(data.root),
                  data.source == bots::setup::DataSource::kEnv ? "BOTS_DATA_DIR" : "portable.txt");
      if (const auto misplaced = bots::setup::FindMisplacedGameData(data); !misplaced.empty())
        REXLOG_WARN("{}", bots::setup::MisplacedMessage(data, misplaced));  // B-386; the launcher offers to move them
    }
    {  // B-400: which game folder this run uses, and why (the launcher may change it; it logs that itself)
      const auto& loc = bots::setup::ActiveGameLocation();
      if (!loc.dir.empty())
        REXLOG_INFO("game folder: {} ({}{})", bots::PathUtf8(loc.dir), bots::setup::WhyText(loc.why),
                    loc.portable && loc.why == bots::setup::GameDirWhy::kShared ? ", outside the portable folder" : "");
      if (!loc.dir.empty()) LogGameFolderLinks(loc.dir);
    }
    {  // B-390, B-403: the BOTS_*/REX_* switches in effect and the "summary:" block (diagnostics.h), probed off this thread
      bots::diag::StartInfo info;
      info.version = std::string(bots::setup::AppVersion()) + " (commit " + bots::setup::AppCommit() + ")";
      if (const auto& data = bots::setup::ActiveDataRoot(); data.source != bots::setup::DataSource::kDefault) {
        info.data_root = data.root;
        info.data_source = data.source == bots::setup::DataSource::kEnv ? "BOTS_DATA_DIR" : "portable.txt";
      }
      info.program = rex::filesystem::GetExecutablePath();
      bots::diag::StartStartupSummary(info, [](const std::string& line) { REXLOG_INFO("{}", line); });
    }
    if (!bots::setup::ActiveMarkerHint().empty()) REXLOG_WARN("{}", bots::setup::ActiveMarkerHint());  // B-389
    if (!user_data_root().empty()) {  // B-389: which folder the saves are read from and whether any are there
      REXLOG_INFO("saves: {} ({} saved game(s) found)", bots::PathUtf8(user_data_root()),
                  bots::setup::CountSaves(user_data_root()));
    }
#if !TARGET_OS_IPHONE && !defined(__ANDROID__)
    try {
      if (user_data_root().empty()) return;
      const auto stamp = bots::savebackup::Timestamp(std::time(nullptr));
      const auto crashes = bots::savebackup::SiblingDir(user_data_root(), "crashes");
      const auto log = SessionLog();
#if defined(_WIN32)
      SetWindowsCrashArchive(crashes, stamp, log);
#else
      bots::savebackup::Arm(crashes, stamp, log);
#endif
    } catch (const std::exception& e) {
      REXLOG_WARN("crash archive not set up: {}", e.what());
    }
#endif
  }

  // The launcher opens on every start and starts the runtime when the player presses Play. Skipped
  // with --launcher=false (or bots.toml / REX_LAUNCHER) or BOTS_LAUNCHER=0, and by default when the
  // game files are given on the command line (dev and test launches). Missing game files always
  // open it.
  std::optional<rex::PathConfig> OnFinalizePaths(
      const rex::PathConfig& defaults, std::function<void(rex::PathConfig)> resume) override {
#if TARGET_OS_IPHONE
    // No launcher on iOS and tvOS. Without game files, the import screen takes the player's disc image over the local
    // network; the files stay in the app's data folder across app updates.
    MigrateSaveNames(defaults.user_data_root);
    if (bots::setup::IsGameDir(defaults.game_data_root)) {
      bots::ios::ExcludeFromBackup(defaults.game_data_root);
      return defaults;
    }
    bots::ios::ImportGame(defaults.game_data_root, [defaults, resume] { resume(defaults); });
    return std::nullopt;
#endif
#if defined(__ANDROID__)
    // No launcher on Android: the app's import screen (tools/android ImportActivity) installs the game files into
    // <data>/game before the game starts, or they are copied there by hand (OnConfigurePaths).
    MigrateSaveNames(defaults.user_data_root);
    return defaults;
#endif
    // Logging wasn't up yet when CheckConfig ran, so the log says it here.
    if (!bots::setup::g_bad_config_message.empty()) REXLOG_WARN("setup: {}", bots::setup::g_bad_config_message);
    BackUpSaves(defaults.user_data_root);
    MigrateSaveNames(defaults.user_data_root);
    bool requested = !game_root_given_;
    if (rex::cvar::GetFlagSource("launcher") != rex::cvar::Source::kDefault)
      requested = rex::cvar::Query<bool>("launcher");
    if (const char* env = std::getenv("BOTS_LAUNCHER"); env && *env)
      requested = std::string_view(env) != "0";
    if (!requested && bots::setup::IsGameDir(defaults.game_data_root)) return defaults;
    if (!imgui_drawer()) return defaults;  // no UI: fail the usual way (missing game files)
    REXLOG_INFO("setup: showing the setup window ({})",
                requested ? "requested" : "no game files");
    bool intro_before = rex::cvar::Query<bool>("intro_movies");
    SetPickerHost();
    new bots::setup::SetupDialog(
        imgui_drawer(), defaults.game_data_root,
        bots::setup::ActiveGameLocation().default_dir, game_root_given_, config_path_,
        [defaults, resume, intro_before](const std::filesystem::path& dir) {
          // The UE3 command line was set in OnPreSetup; follow a changed intro-movies choice.
          bool intro = rex::cvar::Query<bool>("intro_movies");
          const auto cl_source = rex::cvar::GetFlagSource("cl");
          if (intro != intro_before && cl_source != rex::cvar::Source::kCommandLine &&
              cl_source != rex::cvar::Source::kEnvironment) {
            rex::cvar::SetFlagByName("cl", intro ? "" : "-nostartupmovies");
          }
          ApplyVsync();  // the game's swapchain doesn't exist yet
          ApplyDiagnosticLogging();  // switched on or off in the launcher
          ApplyPre1Occlusion();
          ApplySplitShaders();
          bots::ApplyCoopDefaults();  // co-op may have been switched on in the launcher
          rex::PathConfig paths = defaults;
          paths.game_data_root = dir;
          resume(paths);
        },
        [this]() { app_context().QuitFromUIThread(); });
    return std::nullopt;
  }

  // The launcher's file dialogs (file_picker.h) belong to the game window, and a fullscreen window steps out of
  // fullscreen while one is open: a fullscreen window kept them out of sight. macOS keeps its own panel in front.
  void SetPickerHost() {
#if !defined(__APPLE__)
    bots::setup::SetPickerHost({window() ? window()->GetNativeWindowHandle() : nullptr, [this](bool open) {
                                  rex::ui::Window* w = window();
                                  if (!w) return;
                                  if (open) {
                                    picker_left_fullscreen_ = w->IsFullscreen();
                                    if (picker_left_fullscreen_) w->SetFullscreen(false);
                                  } else if (picker_left_fullscreen_) {
                                    picker_left_fullscreen_ = false;
                                    w->SetFullscreen(true);
                                  }
                                }});
#endif
  }
  bool picker_left_fullscreen_ = false;

  // The launcher's own fonts (launcher_style.h), baked for the window's size and for the whole display (fullscreen), as
  // the SDK's renderer can't add font sizes once the atlas is uploaded.
  void OnConfigureFonts(ImFontAtlas* atlas) override {
#if defined(_WIN32)
    MergeSegoeUi(atlas);  // first: it keeps Greek and Cyrillic out of every font already in the atlas
#endif
#if !TARGET_OS_IPHONE && !defined(__ANDROID__)
    std::vector<float> scales;
    auto add = [&scales](float physical_w, float physical_h, float dpi) {
      if (physical_w > 0 && physical_h > 0 && dpi > 0)
        scales.push_back(bots::setup::LauncherMenuScale(physical_w / dpi, physical_h / dpi, std::getenv("BOTS_UI_SCALE")) *
                         dpi);
    };
    float dpi = 1.0f;
    if (rex::ui::Window* w = window()) {
      dpi = float(w->GetDpi()) / float(w->GetMediumDpi());
      add(float(w->GetActualPhysicalWidth()), float(w->GetActualPhysicalHeight()), dpi);
    }
    if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay())) {
      const float density = mode->pixel_density > 0 ? mode->pixel_density : 1.0f;
      add(float(mode->w) * density, float(mode->h) * density, dpi);
    }
    if (scales.empty()) scales.push_back(1.0f);
    const bool ok = bots::setup::LaunchFonts().Build(atlas, bots::setup::EmbeddedLauncherFontData(), scales);
    REXLOG_INFO("setup: launcher fonts {} for {} size(s)", ok ? "baked" : "missing", scales.size());
#endif
  }

#if defined(_WIN32)
  // The SDK's overlay font covers Latin-1 and Japanese, so a Cyrillic or Greek folder name (a Russian "Documents")
  // drew as "?" in the overlays. Merge Segoe UI's Greek and Cyrillic glyphs into it; without the file the "?" stays.
  // (The launcher has its own fonts, which cover them.)
  void MergeSegoeUi(ImFontAtlas* atlas) {
    wchar_t windir[MAX_PATH];
    const UINT n = GetWindowsDirectoryW(windir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    const std::filesystem::path font = std::filesystem::path(windir) / L"Fonts" / L"segoeui.ttf";
    std::error_code ec;
    if (!std::filesystem::exists(font, ec)) return;
    static const ImWchar kRanges[] = {0x0370, 0x03FF,   // Greek and Coptic
                                      0x0400, 0x052F,   // Cyrillic and its supplement
                                      0x2DE0, 0x2DFF,   // Cyrillic extended-A
                                      0xA640, 0xA69F,   // Cyrillic extended-B
                                      0};
    // The first source that has a glyph draws it. The SDK's Japanese font (MS Gothic) has Greek and Cyrillic too, as
    // full-width glyphs, so with only the merge below the letters come out double-spaced. Keep them out of the
    // sources the SDK added; the ranges are copied with ImGui's allocator because the atlas frees them.
    for (int i = 0; i < atlas->Sources.Size; ++i) {
      ImFontConfig& other = atlas->Sources[i];
      if (other.GlyphExcludeRanges) continue;
      constexpr int kCount = sizeof(kRanges) / sizeof(kRanges[0]);
      ImWchar* ranges = static_cast<ImWchar*>(IM_ALLOC(sizeof(ImWchar) * kCount));
      for (int k = 0; k < kCount; ++k) ranges[k] = kRanges[k];
      other.GlyphExcludeRanges = ranges;
    }
    ImFontConfig config;
    config.MergeMode = true;
    config.OversampleH = config.OversampleV = 1;
    config.PixelSnapH = true;
    // ImGui opens the file by a UTF-8 name, so a non-ASCII Windows folder works.
    int len = WideCharToMultiByte(CP_UTF8, 0, font.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string path(len > 0 ? len - 1 : 0, '\0');
    if (len > 1) WideCharToMultiByte(CP_UTF8, 0, font.c_str(), -1, path.data(), len, nullptr, nullptr);
    // 15 against the base font's 10: sizes of merged fonts are relative to the first source, and this makes the
    // letters as tall as the Latin ones next to them.
    atlas->AddFontFromFileTTF(path.c_str(), 15.0f, &config, kRanges);
  }
#endif

  // Shader precompile progress (B-053); the dialog deletes itself when done.
  void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {
    new ShaderProgressDialog(
        drawer, [this]() { return runtime() ? runtime()->graphics_system() : nullptr; },
        [this]() {
          return runtime() ? static_cast<rex::input::InputSystem*>(runtime()->input_system())
                           : nullptr;
        });
    if (rex::cvar::Query<bool>("fps_counter")) new FpsCounterDialog(drawer);  // B-279; lives for the whole run
    new bots::address_box::AddressDialog(drawer);  // "Join by address..." on Play Game (address_box.h)
    new bots::notice::NoticeDialog(drawer);        // short notices over the game's menus (menu_notice.h)
    new bots::disc_error::Dialog(drawer);          // "a game file is damaged" (disc_error.h); idle until then
    bots::disc_error::StartTestHook();
    if (!bots::setup::g_bad_config_message.empty()) bots::notice::Show(bots::setup::g_bad_config_message, 20.0, bots::notice::Place::kTopRight);  // B-409
    new bots::lan_search::SearchHintDialog(drawer);  // the Join COOP list's "Searching..." / "No games found" (draws nothing otherwise)
  }

  // Our own popup (achievement_toast.h), in the launcher's look and a passive overlay: it costs the presenter nothing while it
  // shows. The SDK's toast kept the presenter repainting continuously, which dropped the frame rate for its few seconds.
  // `achievement_popups` turns it off (unlocks are still recorded, listed in the launcher and in the F7 overlay).
  std::unique_ptr<rex::ui::AchievementNotificationDialog> CreateAchievementNotificationDialog() override {
    if (!rex::cvar::Query<bool>("achievement_popups")) return nullptr;
    // Test switch (never set by the launcher): BOTS_ACH_SDK_TOAST=1 shows the SDK's own toast, to compare frame pacing.
    if (const char* sdk = std::getenv("BOTS_ACH_SDK_TOAST"); sdk && *sdk == '1')
      return rex::ReXApp::CreateAchievementNotificationDialog();
    if (!imgui_drawer() || !immediate_drawer() || !runtime()) return nullptr;
    auto popup = std::make_unique<bots::AchievementPopupDialog>(imgui_drawer(), immediate_drawer(), runtime());
    achievement_popup_ = popup.get();  // owned by the SDK app until shutdown; used only to load the pictures at game start
    return popup;
  }
  bots::AchievementPopupDialog* achievement_popup_ = nullptr;

  void OnPostLoadXexImage() override {
    ApplyDataPatches();
    bots::hybrid::InstallOpenHooks();  // B-199: see the packages the game opens from the first one
    const char* path = std::getenv("BOTS_DUMP_IMAGE");
    if (!path || !*path) return;
    const auto* src = runtime()->memory()->TranslateVirtual<const char*>(
        PPCImageConfig.image_base);
    std::ofstream out(path, std::ios::binary);
    out.write(src, PPCImageConfig.image_size);
    REXLOG_INFO("Dumped XEX image {:08X}+{:X} to {}", PPCImageConfig.image_base,
                PPCImageConfig.image_size, path);
  }

  // On SIGABRT (REX_FATAL, or an unhandled host fault: the SDK's handler aborts) or SIGBUS, write the raw
  // host backtrace + image slide to stderr (lands in logs/run-N.out). Resolve offline:
  //   macOS: atos -o out/build/mac-arm64-relwithdebinfo/bots -l <load addr> <addrs...>
  //   Linux: frames print as module(+offset); addr2line -f -C -e <module> <offset>
  // Recompiled frames resolve to sub_XXXXXXXX, i.e. this doubles as a guest call stack.
  // Windows: the SDK's own unhandled-exception path. Android: none (no backtrace() before API 33); the system's
  // crash report (logcat, tombstones) has the native backtrace.
#if defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
  static void CrashHandler(int sig) {
    void* frames[96];
    int n = backtrace(frames, 96);
    char buf[64];
#if defined(__APPLE__)
    const unsigned long load = (unsigned long)_dyld_get_image_header(0);
#else
    Dl_info info{};
    dladdr(reinterpret_cast<void*>(&CrashHandler), &info);
    const unsigned long load = (unsigned long)info.dli_fbase;
#endif
    int len = snprintf(buf, sizeof(buf), "\n=== bots crash: signal %d, load addr 0x%lx ===\n", sig, load);
    write(2, buf, len);
    const char* vk = bots::diag::VulkanLayersCrashLine();  // which Vulkan layers were loaded (third-party ones crash us too)
    const size_t vk_len = strlen(vk);
    if (vk_len) {
      write(2, vk, vk_len);
      write(2, "\n", 1);
    }
    backtrace_symbols_fd(frames, n, 2);
    // B-065: the same backtrace and this session's log, kept under crashes/<stamp> beside the user data root.
    if (const int fd = bots::savebackup::OpenBacktrace(); fd >= 0) {
      write(fd, buf, len);
      if (vk_len) {
        write(fd, vk, vk_len);
        write(fd, "\n", 1);
      }
      backtrace_symbols_fd(frames, n, fd);
      close(fd);
      bots::savebackup::CopyLog();
    }
    // B-408: in portable mode the crash archive above is the report. Dying by the signal would also make the system
    // write its own (macOS: ~/Library/Logs/DiagnosticReports, Linux: a core file or the distribution's crash
    // reporter), outside the portable folder, so the program just ends with the signal's exit status.
    if (bots::setup::ActiveDataRoot().source != bots::setup::DataSource::kDefault && bots::setup::PortableIsolationOn())
      _exit(128 + sig);
    signal(sig, SIG_DFL);
    raise(sig);
  }
  void OnPostInitLogging() override {
    LogBuildInfo();
    signal(SIGABRT, CrashHandler);
#if defined(__linux__)
    signal(SIGBUS, CrashHandler);  // the SDK claims SIGBUS on macOS only
#endif
  }
#elif defined(_WIN32)
  void OnPostInitLogging() override {
    LogBuildInfo();
    InstallWindowsCrashLogger();
  }
#else
  void OnPostInitLogging() override { LogBuildInfo(); }
#endif

  // A built-in default for an SDK cvar, as REX_<NAME> (see OnPreSetup): skipped when bots.toml
  // sets the cvar, since env outranks config and would otherwise hide the player's setting.
  void SetCvarDefault(const char* cvar, const char* env, const char* value) {
    bots::setup::RegisterAppDefault(cvar, value);
    if (bots::setup::ConfigHasKey(config_path_, cvar)) return;
    if (std::getenv(env)) return;  // a real launch option
    SetEnvDefault(env, value);
    bots::setup::MarkAppDefault(cvar);
  }

  // The same for a cvar the SDK registered before this hook (REX_* is not replayed for those): set it unless the
  // command line, the environment or bots.toml chose a value.
  void SetCoreCvarDefault(const char* cvar, const char* value) {
    bots::setup::RegisterAppDefault(cvar, value);
    if (bots::setup::ConfigHasKey(config_path_, cvar)) return;
    if (rex::cvar::GetFlagSource(cvar) != rex::cvar::Source::kDefault) return;
    rex::cvar::SetFlagByName(cvar, value);
    bots::setup::MarkAppDefault(cvar);
  }

  // The present_vsync setting (bots.toml / launcher, default on) picks the Vulkan present mode through the SDK's
  // vulkan_allow_present_mode_* cvars, read when the swapchain is created: on = FIFO (the SDK then paints on the UI
  // thread at each vblank, so the guest thread never waits for the display), off = IMMEDIATE (can tear). A present
  // mode cvar given on the command line or as REX_* wins. Not the SDK's `vsync`, which paces the guest's vblank.
  static void ApplyVsync() {
    const bool on = rex::cvar::Query<bool>("present_vsync");
    for (const char* cvar : {"vulkan_allow_present_mode_immediate", "vulkan_allow_present_mode_mailbox",
                             "vulkan_allow_present_mode_fifo_relaxed"}) {
      const auto source = rex::cvar::GetFlagSource(cvar);
      if (source == rex::cvar::Source::kEnvironment || source == rex::cvar::Source::kCommandLine) continue;
      rex::cvar::SetFlagByName(cvar, on ? "false" : "true");
    }
    REXLOG_INFO("vsync {}", on ? "on (FIFO)" : "off (immediate)");
  }

  // The launcher's "Diagnostic logging" setting (B-301) becomes BOTS_DIAG=1 for this process, which src/diag.h reads when
  // the game starts. A BOTS_DIAG already in the environment is the player's own and stays as it is.
  static void ApplyDiagnosticLogging() {
    static bool set_here = false;
    if (rex::cvar::Query<bool>("diagnostic_logging")) {
      if (!std::getenv("BOTS_DIAG")) {
        SetEnvDefault("BOTS_DIAG", "1");
        set_here = true;
      }
    } else if (set_here) {
#if defined(_WIN32)
      _putenv_s("BOTS_DIAG", "");  // removes it
#else
      unsetenv("BOTS_DIAG");
#endif
      set_here = false;
    }
  }

  // The launcher's "Pre-1.0 renderer: hide objects behind walls" setting (B-333) becomes BOTS_GFX_OCCLUSION for this process,
  // which the renderer reads when it starts (gfx/native.cpp). One already in the environment is the player's own and stays.
  static void ApplyPre1Occlusion() {
    static bool set_here = false;
    const char* value = bots::setup::Pre1OcclusionEnv(rex::cvar::GetFlagByName("pre1_occlusion"));
    if (value && !std::getenv("BOTS_GFX_OCCLUSION")) {
      SetEnvDefault("BOTS_GFX_OCCLUSION", value);
      set_here = true;
    } else if (!value && set_here) {
#if defined(_WIN32)
      _putenv_s("BOTS_GFX_OCCLUSION", "");  // removes it
#else
      unsetenv("BOTS_GFX_OCCLUSION");
#endif
      set_here = false;
    }
    if (const char* env = std::getenv("BOTS_GFX_OCCLUSION"))
      REXLOG_INFO("pre-1.0 renderer: occlusion setting {} (BOTS_GFX_OCCLUSION={}{})",
                  rex::cvar::GetFlagByName("pre1_occlusion"), env, set_here ? ", set from the setting" : ", from the environment");
  }

  // setenv(name, value, 0): set only if not already set.
  static void SetEnvDefault(const char* name, const char* value) {
    if (std::getenv(name)) return;
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 0);
#endif
  }

  // Per-game GPU defaults. Set as REX_* env vars (overwrite=0) because the GPU plugin's
  // cvars register after this hook and replay env values then; an explicit env var or
  // --flag still wins. (A bots.toml config value loses to these — use the flag instead.)
  //  - gpu_plugin=native: our own Vulkan renderer (src/gfx). xenos, the SDK's emulated Xbox 360
  //    GPU, is only on the command line (--gpu_plugin=xenos); the launcher's "Renderer" is new vs pre-1.0 (renderer_choice.h).
  //  - depth_float24_convert_in_pixel_shader: the game's D24FS8 shadow/light-environment
  //    depth compares need exact 24-bit float depth; without it the player renders black
  //    in level 1 (B-035, sweep 2026-10-01).
  // Closing the window (or Cmd-Q) while the launcher is replacing the program's files could leave an install half done:
  // refuse until the swap has finished.
  bool OnWindowCloseRequested() override {
    bots::setup::FlushLauncherSettings();  // the launcher writes each change as it is made; this catches one still pending
    return !bots::setup::UpdateSwapInProgress();
  }

  // Plain words for the game's co-op and Xbox wording (coop_text.h): the game's text files are served reworded, from
  // memory, while the files on disk stay as they are. BOTS_COOP_TEXT=0 serves them untouched.
  static void InstallCoopText() {
    if (const char* v = std::getenv("BOTS_COOP_TEXT"); v && v[0] == '0') {
      REXLOG_INFO("coop text: off (BOTS_COOP_TEXT=0)");
      return;
    }
    rex::filesystem::SetReadFilter([](const std::filesystem::path& path) -> rex::filesystem::FileContents {
      std::string name = bots::PathUtf8(path.filename());
      for (char& c : name) c = char(std::toupper(uint8_t(c)));
      if (name.rfind("COALESCED.", 0) != 0) return nullptr;
      const std::string lang = name.substr(10);
      if (lang != "INT" && lang != "DEU" && lang != "FRA") return nullptr;
      std::ifstream in(path, std::ios::binary);
      const std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const auto result = bots::coop_text::Apply(lang, data);
      if (!result) {
        REXLOG_WARN("coop text: {} is not the layout we know, served as it is", name);
        return nullptr;
      }
      bots::coop_text::RegisterServed(result->data);
      REXLOG_INFO("coop text: {}: {} wordings changed, {} not found", name, result->applied, result->missing);
      return std::make_shared<const std::vector<uint8_t>>(result->data);
    });
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    // The Gyro preset switch is On when the launcher saved the previous sensitivities (for "summary: input:").
    bots::diag::SetGyroPresetSaved(!bots::setup::ConfigString(config_path_, bots::setup::gyro::kSavedMouseKey).empty() &&
                                   !bots::setup::ConfigString(config_path_, bots::setup::gyro::kSavedAimKey).empty());
    bots::ApplyCoopDefaults();  // --coop: before the window, input and profile read their cvars
    InstallCoopText();
    // The menus' Quit option (game_hooks.cpp) runs on a guest thread. Quit the way closing the window does
    // (ReXApp::OnClosing terminates the title and exits); QuitFromUIThread alone leaves the guest threads running.
    bots::SetQuitHandler([this] {
      app_context().CallInUIThreadDeferred([this] {
        if (window()) window()->RequestClose();
        else app_context().QuitFromUIThread();
      });
    });
#if defined(__APPLE__) || defined(__linux__)
    // Open files: package files stay open across level loads (~14 more per LoadChapter; whether the game or the SDK's
    // handle closing keeps them is still open). At macOS's
    // default soft limit of 256 (any app started from Finder or launchd) every open fails after ~60 loads, and the game
    // shows its dirty-disc screen. Raise the soft limit to the hard one (macOS caps it at OPEN_MAX).
    if (rlimit lim; getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < lim.rlim_max) {
      rlim_t want = lim.rlim_max;
#if defined(__APPLE__)
      want = std::min<rlim_t>(want, OPEN_MAX);
#endif
      if (want > lim.rlim_cur) {
        lim.rlim_cur = want;
        setrlimit(RLIMIT_NOFILE, &lim);
      }
    }
#endif
    // The native backend, always. Only --gpu_plugin / REX_GPU_PLUGIN pick the emulated one (xenos, kept for the
    // README's emulation numbers); a gpu_plugin in bots.toml, which older launchers wrote ("native", or "xenos" for
    // the emulated choice they offered), is ignored. The player's choice of renderer is the `renderer` setting.
    {
      const auto source = rex::cvar::GetFlagSource("gpu_plugin");
      const bool explicit_choice =
          source == rex::cvar::Source::kCommandLine || source == rex::cvar::Source::kEnvironment;
      if (config.gpu_plugin.empty() || !explicit_choice) {
        config.gpu_plugin = "native";
        rex::cvar::SetFlagByName("gpu_plugin", "native");
      }
    }
    SetCvarDefault("depth_float24_convert_in_pixel_shader", "REX_DEPTH_FLOAT24_CONVERT_IN_PIXEL_SHADER", "true");
    // The graphics summary line reports HDR as asked for next to HDR as applied, so keep what the player chose.
    if (bots::HybridState* hs = bots::FindHybridState()) hs->hdr_requested.store(rex::cvar::Query<bool>("vulkan_hdr"));
    if (!bots::UseN1()) rex::cvar::SetFlagByName("vulkan_hdr", "false");
    // MoltenVK: plain Metal binding instead of Metal3 argument buffers for descriptor sets —
    // gameplay 18.4 → 22.1 fps on M2 Pro (B-032, run 38). Read at VkInstance creation, which
    // happens in the GPU plugin after this hook.
    SetEnvDefault("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "0");
    // The front end never waits for vblank (130-250 swaps/s, B-038) and gameplay runs 32-52 fps
    // since upload hoisting. Cap at 60 (SDK patch 0004 cvar; same default as xenia-canary).
    SetCvarDefault("framerate_limit", "REX_FRAMERATE_LIMIT", "60");
    // LAN co-op (B-057): the game's co-op menus are Live-only, and the system-link hooks turn every session into a LAN
    // one, so a "Live" sign-in is what lets Join COOP find another computer's story (and gives a host's story the slots
    // a joiner needs). On by default so LAN co-op needs no setup; the launcher's "LAN co-op" setting turns it off. A core
    // SDK cvar, registered before this hook, so it is set directly rather than through REX_* like the ones above.
    SetCoreCvarDefault("user_signin_live", "true");
    // The player's name for LAN co-op (L3): the computer's user name instead of "User" on every computer, so the two
    // players can be told apart. A name set in the launcher, bots.toml or --user_gamertag (and Player2 of --coop) wins.
    // The game also names its saves after the player, so player 1's are kept under the fixed name they always had
    // (save_name.h): a new or changed name must never hide them.
    if (bots::CoopPlayer() != 2) {
      SetCoreCvarDefault("user_gamertag", bots::DefaultPlayerName().c_str());
      SetCoreCvarDefault("user_save_name", bots::savename::kName);
    }
    ApplyVsync();
    ApplyDiagnosticLogging();
    ApplyPre1Occlusion();
    ApplySplitShaders();
    // D3D12 (Windows): the ROV render-target path does exact 24-bit float depth in the shader, the
    // D3D12 counterpart of the float24 fix above. The default host-RTV path renders characters black
    // like B-035. RTX 3090: locked 60 fps either way (2026-10-01).
    SetCvarDefault("render_target_path_d3d12", "REX_RENDER_TARGET_PATH_D3D12", "rov");
#if defined(__linux__)
    // Vulkan counterpart on Linux: the host-RT (fbo) path draws the player as a dark-red silhouette on NVIDIA
    // (GTX 1070, B-063); fragment shader interlock is correct and faster. The SDK falls back to fbo where
    // interlock is missing. Not on macOS: MoltenVK's path and its shader master (fbo.vk) stay as they are.
    SetCvarDefault("render_target_path_vulkan", "REX_RENDER_TARGET_PATH_VULKAN", "fsi");
#endif
    // Vulkan's async mode otherwise drops whole frames that used a not-yet-created pipeline (no
    // flashing, but the picture freezes while shaders compile). D3D12 just skips those draws;
    // do the same so the background shader precompile (B-053) never freezes the screen.
    SetCvarDefault("vulkan_async_skip_incomplete_frames", "REX_VULKAN_ASYNC_SKIP_INCOMPLETE_FRAMES", "false");
    // Skip the Legal / THQ / Swordfish logo movies: UE3's own -nostartupmovies switch, passed on the
    // guest command line (SDK cvar `cl` -> ExLoadedCommandLine). The intro_movies setting (bots.toml,
    // setup window) or BOTS_INTRO_MOVIES=1 plays them. Set on the cvar itself: `cl` is a static cvar whose REX_CL was
    // read before this hook, so an env default here would be ignored. A --cl or REX_CL given by hand wins.
    // The shader precompile (OnCreateDialogs) doesn't depend on this; it runs either way.
    const char* v = std::getenv("BOTS_INTRO_MOVIES");
    const auto cl_source = rex::cvar::GetFlagSource("cl");
    if (!rex::cvar::Query<bool>("intro_movies") && !(v && std::string_view(v) == "1") &&
        cl_source != rex::cvar::Source::kCommandLine && cl_source != rex::cvar::Source::kEnvironment) {
      rex::cvar::SetFlagByName("cl", "-nostartupmovies");
    }
    // Co-op on one PC (B-057): with --pad, this instance's pad must keep working while the other
    // instance's window has focus (--coop sets it in ApplyCoopDefaults). SDL reads the hint when it
    // opens the joystick subsystem.
    if (bots::CoopPad() > 0) SetEnvDefault("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
  }

  // BOTS_CMDLINE="<args>": UE3 command line. The game reads XAM launch data as an ANSI string
  // and uses "dummy " + data as appCmdLine (sub_82359E38, stock UE3 Xenon startup), so this
  // takes a map URL and/or switches, e.g. "Ambush_P?LoadChapter=11010" (debug/testing aid).
  void SetLaunchCommandLine() {
    const char* cmdline = std::getenv("BOTS_CMDLINE");
    if (!cmdline || !*cmdline || !runtime() || !runtime()->kernel_state()) return;
    auto xam = runtime()->kernel_state()->GetKernelModule<rex::kernel::xam::XamModule>("xam.xex");
    if (!xam) return;
    auto& loader_data = xam->loader_data();
    loader_data.launch_data.assign(cmdline, cmdline + std::strlen(cmdline) + 1);
    loader_data.launch_data_present = true;
    REXLOG_INFO("launch data command line: {}", cmdline);
  }

  // F11 (rebindable: bind_fullscreen) toggles the SDK's `fullscreen` cvar; its change callback
  // (ReXApp::SetupPresentation) switches the window live. Start windowed with --fullscreen=false.
  void RegisterFullscreenBind() {
    rex::ui::RegisterBind("bind_fullscreen", "F11", "Toggle fullscreen", [] {
      bool on = rex::cvar::Query<bool>("fullscreen");
      rex::cvar::SetFlagByName("fullscreen", on ? "false" : "true");
    });
  }

  void RegisterDisplayBind() {
    rex::ui::RegisterBind("bind_display_settings", "F6", "Display settings", [this] {
      if (display_dialog_) {
        display_dialog_->RequestClose();
        return;
      }
      display_dialog_ = new bots::setup::DisplayDialog(runtime()->imgui_drawer(), config_path_, [this] {
#if defined(REX_HAS_VULKAN)
        if (bots::UseN1()) {
          using Presenter = rex::ui::vulkan::VulkanPresenter;
          if (Presenter::GuestOutputFormat() != VK_FORMAT_R16G16B16A16_SFLOAT) {
            return Presenter::HdrRequested() ? "Output: SDR (HDR unavailable on this display)."
                                             : "Output: SDR (HDR is off for this run).";
          }
          auto* p = runtime() && runtime()->graphics_system() ? runtime()->graphics_system()->presenter() : nullptr;
          return p && static_cast<Presenter*>(p)->is_hdr_output() ? "Output: HDR scRGB (linear Rec.709)"
                                                                : "Output: SDR fallback (no HDR surface available)";
        }
#endif
        return "HDR requires the new renderer.";
      }, [this] { display_dialog_ = nullptr; });
    });
  }

  // Keyboard and mouse (mnk_input.h), and BOTS_INPUT=<script>: scripted controller as guest user 0
  // (script_input.h). --pad=N: only pad N drives this instance; --coop: player 1 starts player 2 here,
  // once the launcher (if any) has settled the game files and before the shader cache opens (coop.h).
  // One log line with the launcher settings this run plays with that differ from the defaults, from the cvars as the game
  // sees them after the launcher's Play (or bots.toml / the command line): what a bug report and the launcher's
  // end-to-end test check.
  static void LogSettingsInEffect() {
    std::string changed;
    int differ = 0, total = 0;
    for (const auto& s : bots::setup::LoadSettings()) {
      ++total;
      if (bots::setup::ValuesEqual(s.value, s.default_value)) continue;
      changed += (differ++ ? ", " : "") + s.cvar + "=" + s.value;
    }
    REXLOG_INFO("settings in effect: {} of {} differ from the defaults{}{}", differ, total, differ ? ": " : "", changed);
  }

  // B-390: the second half of the "summary:" block, once the game folder is final and the window exists (the first half,
  // OS / CPU / memory / how the game was started, comes from LogBuildInfo). Cheap questions only; the folder's
  // filesystem and links are looked at off this thread (diagnostics.cpp).
  void LogGameSummary() {
#if !TARGET_OS_IPHONE && !defined(__ANDROID__)
    bots::diag::GameInfo g;
    g.game_dir = game_data_root();
    g.renderer = bots::UseN1() ? "new (n1)" : bots::SplitForcesPre1Now() ? "pre-1.0 (forced: split-screen)" : (bots::kHasN1 ? "pre-1.0 (the old renderer)" : "pre-1.0 (this build has no new renderer)");
    {
      std::string d;
      rex::ui::Window* w = window();
      const bool full = w ? w->IsFullscreen() : rex::cvar::Query<bool>("fullscreen");
      uint32_t pw = w ? w->GetActualPhysicalWidth() : 0, ph = w ? w->GetActualPhysicalHeight() : 0;
      if (!pw || !ph) pw = uint32_t(std::max(0, int(rex::cvar::Query<int32_t>("window_width")))), ph = uint32_t(std::max(0, int(rex::cvar::Query<int32_t>("window_height"))));
      d = pw && ph ? std::to_string(pw) + "x" + std::to_string(ph) : std::string("size not known yet");
      d += full ? " fullscreen" : " windowed";
      if (w) d += ", display scale " + std::to_string(int(100.0 * w->GetDpi() / w->GetMediumDpi() + 0.5)) + "%";
      std::string os_hdr = "unknown";  // SDL's answer where it has a display (not on every platform at this point)
      if (const SDL_DisplayID display = SDL_GetPrimaryDisplay()) {
        const char* name = SDL_GetDisplayName(display);
        if (name && *name) d += std::string(", display \"") + name + "\"";
        if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(display))
          d += ", desktop " + std::to_string(mode->w) + "x" + std::to_string(mode->h) + " at " +
               std::to_string(int(mode->refresh_rate + 0.5f)) + " Hz";
        os_hdr = SDL_GetBooleanProperty(SDL_GetDisplayProperties(display), SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false) ? "on" : "off";
      }
      const bool want = rex::cvar::Query<bool>("vulkan_hdr");
      g.hdr = std::string(want ? "game HDR on" : "game HDR off") + ", SDL reports display HDR " + os_hdr;
      if (want)
        g.hdr += ", paper white " + std::to_string(int(rex::cvar::Query<double>("vulkan_hdr_paper_white") + 0.5)) +
                 " nits, peak " + std::to_string(int(rex::cvar::Query<double>("vulkan_hdr_peak") + 0.5)) + " nits";
      g.display = d;
    }
    {
      int count = 0;
      SDL_JoystickID* ids = SDL_GetGamepads(&count);
      std::string pads;
      for (int i = 0; ids && i < count && i < 4; ++i) {
        static const char* const kTypes[] = {"unknown", "standard", "Xbox 360", "Xbox One", "PS3", "PS4", "PS5", "Switch Pro", "Joy-Con left", "Joy-Con right", "Joy-Con pair", "Switch"};
        const int type = int(SDL_GetGamepadTypeForID(ids[i]));
        const char* name = SDL_GetGamepadNameForID(ids[i]);
        pads += std::string(i ? "; " : "") + std::to_string(i + 1) + ": " + (type >= 0 && type < int(sizeof(kTypes) / sizeof(*kTypes)) ? kTypes[type] : "?") + " (" + (name ? name : "unnamed") + ")";
      }
      SDL_free(ids);
      g.controllers = pads.empty() ? "none connected at startup (they can be plugged in later)" : std::to_string(count) + " connected: " + pads;
    }
    bots::diag::AddGameSummary(g, [](const std::string& line) { REXLOG_INFO("{}", line); });
#endif
  }

  void OnPostSetup() override {
    if (bots::HybridState* hs = bots::FindHybridState())  // the renderer's "summary: graphics:" line, for the diagnostics file
      hs->graphics_summary.store(+[](const char* line) { bots::diag::SetGraphicsSummary(line); });
    if (bots::HybridState* hs = bots::FindHybridState()) {
      split_auto_path_ = config_path_;
      hs->n1_split_auto.store(&SaveSplitAuto);
    }
    if (rex::ui::Window* window = runtime() ? runtime()->display_window() : nullptr) {
      auto* note = new WindowSizeNote(window);  // lives as long as the window
      window->AddListener(note);
      note->Publish();
    }
    LogGameSummary();
    bots::StartThreadStats();
    SetLaunchCommandLine();
    LogSettingsInEffect();
    RegisterFullscreenBind();
    RegisterDisplayBind();
    bots::SpawnPlayerTwo(game_data_root(), user_data_root(), cache_root());
    bots::levelstream::Start(user_data_root());  // level_stream.cpp: level-start prefetch (B-226)
    if (runtime()) bots::SetWidescreenWindow(runtime()->display_window());
    // BOTS_INSTR: status stream and control channel for tests and agents (instr.h).
    if (bots::instr::Enabled())
      bots::instr::Start([this] { return runtime() ? runtime()->graphics_system() : nullptr; });
    if (!runtime() || !runtime()->input_system()) return;
    auto* input = static_cast<rex::input::InputSystem*>(runtime()->input_system());
    if (auto assignment = bots::MakePadAssignment()) {
      REXLOG_INFO("input: pad {} drives player one", bots::CoopPad());
      input->SetDeviceAssignment(std::move(assignment));
    }
    // Added after the SDK attached the window and its overlay callback to the drivers it had, so do
    // both here. ImGui dialogs (settings/console/debug overlays, shader progress) exist only while
    // shown: release the pointer while any that takes input is up. Passive ones (achievement toast,
    // backgrounded shader progress bar) don't count, or each toast froze keyboard/mouse play.
    auto kbm = std::make_unique<bots::MouseKeyboardDriver>();
    kbm->set_is_active_callback([drawer = runtime()->imgui_drawer()] { return !drawer || !drawer->HasInputDialogs(); });
    if (auto* window = runtime()->display_window()) kbm->OnWindowAvailable(window);
    input->AddDriver(std::move(kbm));
    const char* script = std::getenv("BOTS_INPUT");
    if (script && *script) input->AddDriver(std::make_unique<bots::ScriptInputDriver>(script));
    if (bots::instr::Enabled()) input->AddDriver(bots::instr::MakeInputDriver());
    if (bots::instr::Enabled())
      if (auto p2 = bots::instr::MakePlayer2Driver()) input->AddDriver(std::move(p2));
#if TARGET_OS_IPHONE
#if !TARGET_OS_TV
    // On-screen controller, shown while no game controller is connected.
    input->AddDriver(std::make_unique<bots::ios::TouchInputDriver>());
#endif
    bots::ios::InstallAppUI();
#endif
#if defined(__ANDROID__)
    // On-screen controller (tools/android TouchPadView), shown while no game controller is connected.
    input->AddDriver(std::make_unique<bots::ios::TouchInputDriver>());
#endif
  }

  // The launcher's Achievements page lists the game's achievements, which only the loaded game knows (they come from the
  // game's own resources): write them to <user data root>/achievements/catalog.toml at every start (unchanged: no write).
  void WriteAchievementCatalog() {
    if (!runtime() || !runtime()->kernel_state()) return;
    std::vector<bots::achievements::Info> list;
    const auto loaded = runtime()->kernel_state()->loaded_achievements();
    for (const auto& a : loaded) list.push_back({a.id, a.label, a.description, a.unachieved_description, a.gamerscore});
    if (achievement_popup_) achievement_popup_->Prewarm(loaded);  // the popup's pictures, now rather than mid-play
    const std::string err = bots::achievements::SaveCatalog(runtime()->user_data_root(), list);
    REXLOG_INFO("achievements: {} in the game's list{}{}", list.size(), err.empty() ? "" : ", catalog not written: ", err);
  }

  // Test switch (never set by the launcher): BOTS_ACH_DEMO=<seconds> fires an unlock popup for the game's next achievement
  // every <seconds> seconds, without recording it. BOTS_ACH_DEMO_UNLOCK=1 records each one for real (so a run on a test
  // root can show Reset achievements, then unlocking afresh) and logs whether the unlock was new. BOTS_ACH_DEMO_COUNT=<n>
  // stops after n.
  void StartAchievementDemo() {
    const char* every = std::getenv("BOTS_ACH_DEMO");
    if (!every || !*every || !runtime() || !runtime()->kernel_state()) return;
    const int secs = std::max(1, std::atoi(every));
    const char* unlock_env = std::getenv("BOTS_ACH_DEMO_UNLOCK");
    const bool unlock = unlock_env && std::strcmp(unlock_env, "1") == 0;
    const char* count_env = std::getenv("BOTS_ACH_DEMO_COUNT");
    const int count = count_env ? std::atoi(count_env) : 1 << 30;
    std::thread([this, secs, unlock, count] {
      for (int n = 0; n < count; ++n) {
        for (int s = 0; s < secs * 10; ++s) {
          if (shutting_down_.load()) return;
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        auto* ks = runtime() ? runtime()->kernel_state() : nullptr;
        if (!ks) return;
        const auto list = ks->loaded_achievements();
        if (list.empty()) {
          REXLOG_INFO("achievements demo: the game has no achievements");
          return;
        }
        const auto& a = list[size_t(n) % list.size()];
        if (unlock) {
          const auto r = ks->achievements().UnlockAchievement(a.id, rex::system::AchievementNotification::kShow);
          REXLOG_INFO("achievements demo: unlock {} ({}) -> {}", a.id, a.label,
                      r == rex::system::AchievementUnlockResult::kUnlocked           ? "unlocked"
                      : r == rex::system::AchievementUnlockResult::kAlreadyUnlocked ? "already unlocked"
                                                                                     : "unknown");
          if (r == rex::system::AchievementUnlockResult::kAlreadyUnlocked) ks->achievements().ShowAchievementNotification(a.id);
        } else {
          ks->achievements().ShowAchievementNotification(a.id);
          REXLOG_INFO("achievements demo: popup {} ({})", a.id, a.label);
        }
      }
    }).detach();
  }
  void OnShutdown() override { shutting_down_.store(true); }
  std::atomic<bool> shutting_down_{false};

  // BOTS_CAPTURE_DIR=<dir> [BOTS_CAPTURE_SECS=5]: periodically save the guest output
  // (what the game presented) as <dir>/frame-NNNN.ppm — lets an unattended agent see
  // whether anything renders without screenshotting the desktop. Debug aid only.
  void OnPostLaunchModule(rex::system::XThread*) override {
    WriteAchievementCatalog();
    StartAchievementDemo();
    const char* dir = std::getenv("BOTS_CAPTURE_DIR");
    if (!dir || !*dir) return;
    const char* secs_env = std::getenv("BOTS_CAPTURE_SECS");
    int secs = secs_env ? std::max(1, std::atoi(secs_env)) : 5;
    std::filesystem::create_directories(dir);
    std::thread([this, dir = std::string(dir), secs] {
      for (int n = 0;; ++n) {
        std::this_thread::sleep_for(std::chrono::seconds(secs));
        auto* gfx = runtime() ? runtime()->graphics_system() : nullptr;
        auto* presenter = gfx ? gfx->presenter() : nullptr;
        rex::ui::RawImage img;
        if (!presenter || !presenter->CaptureGuestOutput(img) || !img.width) {
          REXLOG_INFO("capture {}: no guest output", n);
          continue;
        }
        char name[32];
        std::snprintf(name, sizeof(name), "/frame-%04d.ppm", n);
        std::ofstream out(dir + name, std::ios::binary);
        out << "P6\n" << img.width << " " << img.height << "\n255\n";
        for (uint32_t y = 0; y < img.height; ++y) {
          const uint8_t* row = img.data.data() + y * img.stride;
          for (uint32_t x = 0; x < img.width; ++x) out.write(reinterpret_cast<const char*>(row + x * 4), 3);
        }
        REXLOG_INFO("capture {}: {}x{} -> {}{}", n, img.width, img.height, dir, name);
      }
    }).detach();
  }

  // Override virtual hooks for customization:
  // void OnPostInitLogging() override {}
  // void OnPreSetup(rex::RuntimeConfig& config) override {}
  // void OnLoadXexImage(std::string& xex_image) override {}
  // void OnPostSetup() override {}
  // void OnCreateDialogs(rex::ui::ImGuiDrawer* drawer) override {}
  // std::unique_ptr<rex::ui::ImGuiDialog> CreateAchievementsOverlay() override;
    // void OnConfigurePaths(rex::PathConfig& paths) override {}
};
