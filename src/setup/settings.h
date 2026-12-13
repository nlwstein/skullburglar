// Player-facing settings shown by the setup window (B-061) and later the in-game overlay (B-050).
// Each one is an SDK cvar, so the usual precedence holds: bots.toml < REX_* env < --flag. The
// window edits values coming from the defaults or bots.toml. Values forced by env or a flag are
// shown locked. Saving writes the keys to bots.toml (other keys in the file are kept) and applies
// them as runtime values for this launch.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace bots::setup {

// The launcher's pages (launcher_logic.h: kPages gives each its title and order). Every catalog setting names the page it
// is on; kMain is "none" and is refused by the catalog test. kBindings opens from Controls and isn't in the menu.
enum class LauncherPage {
  kMain,
  kGraphics,
  kHdr,
  kGame,
  kControls,
  kCoop,
  kGameFiles,
  kUpdates,
  kAbout,
  kBindings,
  kAnalytics,  // opens from Updates and About & logs: ANALYTICS.md, scrolled; not in the menu, no settings
  kAchievements,  // the profile's achievements and Reset achievements; a menu section after Co-op, no settings
};

struct Choice {
  std::string value;  // cvar value as text
  std::string label;
};

struct Setting {
  std::string cvar;               // also the bots.toml key
  std::string also_cvar;          // second cvar kept equal (resolution scale y)
  std::string label;
  std::string help;
  std::vector<Choice> choices;    // empty = checkbox (bool cvar), unless slider_max is set
  double slider_min = 0, slider_max = 0;  // slider_max > 0: a slider for a double cvar
  bool slider_linear = false;     // linear instead of the default logarithmic slider
  double slider_step = 0;         // linear slider: one small step (0 = about a fiftieth of the range, SliderStep())
  std::string slider_format = "%.2f";  // printf format of the slider's value
  LauncherPage page = LauncherPage::kMain;  // the launcher page it is on (set by the catalog's add())
  std::string group;              // heading over it on that page; empty = none. The catalog keeps a group's settings together
  bool binding = false;           // a key binding (kbm_*: comma-separated key names), shown in the bindings table
  std::string default_value;      // the cvar's built-in value (Reset)
  // Live state for the window.
  std::string value;              // current value as text
  bool locked = false;            // set by env or command line: shown, not editable
};

// The curated list as data, without values (settings_catalog.cpp; no SDK needed).
std::vector<Setting> SettingsCatalog();

// The curated list, with current values read from the cvar registry.
std::vector<Setting> LoadSettings();

// The file the renderer leaves with the kind of GPU it ran on (gpu_class.txt, beside bots.toml). LoadSettings reads it to
// say in the God rays list what Automatic means on this machine (setup/god_rays_choice.h). Optional: without the file the
// label says it for both kinds of GPU.
void SetGpuHintFile(const std::filesystem::path& file);

// Applies every unlocked setting as a runtime cvar value and writes them to `config_path`.
// Returns an error message, empty on success.
std::string SaveSettings(const std::vector<Setting>& settings,
                         const std::filesystem::path& config_path);

// The same, but only for the settings whose value differs from `saved` (what was last written; the launcher's auto-save
// passes its baseline). The file is replaced atomically (temp file + rename). nullptr = every setting.
std::string SaveChangedSettings(const std::vector<Setting>& settings, const std::vector<Setting>* saved,
                                const std::filesystem::path& config_path);

// Puts every setting except the kept ones (settings_logic.h: ResetKeeps) back to this version's default: the value in
// `settings` (the window shows it at once), the running value, and the key is removed from `config_path`, so a future
// version's new default applies. Locked settings (a launch option set them) are left alone. `changed` gets how many
// values differed from their default. Returns an error message, empty on success.
std::string ResetSettings(std::vector<Setting>& settings, const std::filesystem::path& config_path, int* changed);

// The app's built-in value for a cvar it overrides at startup (BotsApp::SetCvarDefault), so Reset knows the real default.
void RegisterAppDefault(const std::string& cvar, const std::string& value);

// Marks a cvar whose REX_* env value is the app's own built-in default (BotsApp::SetCvarDefault),
// not a launch option, so the window still lets the player change it.
void MarkAppDefault(const std::string& cvar);

// True when bots.toml sets `key` (then the app's built-in env defaults must not override it).
bool ConfigHasKey(const std::filesystem::path& config_path, const std::string& key);

// A string value from bots.toml, empty if missing (game_data_root is read before the SDK loads
// the file).
std::string ConfigString(const std::filesystem::path& config_path, const std::string& key);

// Sets one string key in bots.toml, or removes it when `value` is empty, keeping the rest of the file. Returns an
// error message, empty on success.
std::string SetConfigString(const std::filesystem::path& config_path, const std::string& key,
                            const std::string& value);

// A folder in bots.toml. Text that is valid UTF-8 is stored under `key` as it is. A Linux folder name can hold bytes
// that aren't UTF-8 (a Latin-1 name from an old SD card), and toml++ would silently change them on save, so such a
// path goes under `<key>_hex` as the hex of its bytes instead. ConfigPath reads either; SetConfigPath removes both
// when `path` is empty.
std::filesystem::path ConfigPath(const std::filesystem::path& config_path, const std::string& key);
bool ConfigHasPath(const std::filesystem::path& config_path, const std::string& key);
std::string SetConfigPath(const std::filesystem::path& config_path, const std::string& key,
                          const std::filesystem::path& path);

}  // namespace bots::setup
