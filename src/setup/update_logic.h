// The pure half of the launcher's self-update (B-update): versions, the releases file, which download fits this
// install, SHA-256. No I/O beyond reading a file for the hash, so tests/update_test.cpp builds it alone.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace bots::setup {

// True when `v` starts with a dotted number ("0.4.0"); "dev" doesn't.
bool HasVersionNumber(const std::string& v);

// True when version `a` is newer than `b` (dotted numbers; a suffix such as "-dev.abc" is ignored).
bool IsNewerVersion(const std::string& a, const std::string& b);

// One player package from the releases file (tools/ci/publish_downloads.py writes it).
struct Asset {
  std::string file;    // file name, safe to join to a folder
  std::string url;     // absolute address, on the same site as the releases file
  std::string sha256;  // 64 lowercase hex digits
  uint64_t size = 0;
  std::string version;    // the release this package belongs to
  bool signed_ok = false; // the release's signature checked out against the build's public key
};

struct UpdateInfo {
  std::string latest;  // newest released version, empty when the check failed
  std::string page;    // its download page
  std::string error;   // why the check failed, for the log
  bool signed_ok = false;  // the newest release's entry carries a valid signature (see ParseReleases)
  // The newest release's packages by the releases file's key: windows, macos, linux_appimage, linux_tar. Only entries
  // that passed ParseReleases' checks are here.
  std::map<std::string, Asset> downloads;
};

// Reads the releases file `body`, fetched from `base_url`. Fills latest, page and downloads (error when `latest` is
// missing). A download is kept only when its file name is a plain name, its sha256 is 64 hex digits, its size is
// between 1 byte and 2 GB and its address (relative ones resolve against base_url) is on base_url's own site, over
// https unless base_url itself is plain http (a local test server).
//
// "Update now" needs authenticity as well as integrity (the checksum comes from the same site as the file), so the
// newest release's entry must carry "signature": 128 hex digits, an Ed25519 signature of SigningMessage() under
// `public_key_hex` (64 hex digits, compiled into the build). Without a key, or with a signature that doesn't verify,
// signed_ok is false and the packages are listed but marked unsigned: the launcher then offers "Download it" only.
UpdateInfo ParseReleases(const std::string& body, const std::string& base_url, const std::string& public_key_hex = {});

// The text that is signed for a release: its version and, one line "key file size sha256\n" per package, the
// packages (sorted). tools/ci/publish_downloads.py builds the same text.
std::string SigningMessage(const std::string& version, std::vector<std::string> package_lines);

// Windows: the setup program an update downloads runs from a stage folder in the temp folder, and the launcher keeps a
// small note naming it (and the version it installs). Once the new version is running, that folder is deleted.
// IsStageFolderName: whether `name` is exactly one of our own stage folder names ("skullburglar-update-" and then plain
// letters and digits, nothing else: no separators, no dots), the only kind of folder the clean-up may touch.
bool IsStageFolderName(const std::string& name);
std::string FormatStageNote(const std::string& version, const std::string& folder_name);
// False unless `text` is a note FormatStageNote wrote with a plain version and a valid stage folder name.
bool ParseStageNote(const std::string& text, std::string& version, std::string& folder_name);

// What kind of install this program runs from; decides which package replaces it.
enum class InstallKind {
  kNone,          // a build run from a source tree, a disk image, a read-only place, a phone: no self-update
  kWindowsSetup,  // the per-user setup program's install folder: the setup program, run silently
  kMacBundle,     // Skullburglar.app: the disk image's app replaces the bundle
  kLinuxAppImage, // a running AppImage: the new file replaces it
  kLinuxTarball,  // an unpacked .tar.xz (it carries an install-kind marker): the new folder is swapped in as a whole
};

// `os` is "windows", "macos" or "linux". `exe_dir` is the folder holding the executable, `appimage` is the AppImage
// file this process runs from (empty unless it really is one: update_install.cpp checks $APPIMAGE against $APPDIR).
// `windows_setup_install` says the folder was made by the setup program (it has uninstall.exe and the registry entry
// naming it): an unzipped copy must never have the setup run over it. A macOS app must be a bundle (Contents/MacOS)
// that isn't on a disk image or in App Translocation's random folder. `linux_tarball_marker` says the folder holds the
// install-kind marker file that only the tarball ships (update_install.cpp checks it): a dev or build tree, or any
// folder without it, never updates.
InstallKind InstallKindFor(const std::string& os, const std::string& exe_dir, const std::string& appimage,
                           bool windows_setup_install = false, bool linux_tarball_marker = false);

// Whether another launcher installs and updates this copy: RecompLauncher starts every game with RECOMPLAUNCHER=1 (pass
// that variable's value, null when unset) and replaces the program files itself. This copy then neither checks for
// updates nor installs them, which would change files under that launcher.
inline bool ManagedByRecompLauncher(const char* value) { return value && std::string_view(value) == "1"; }

// Checks the member list of a tarball before anything is unpacked. `names` is `tar -tJf` output (one name per line),
// `verbose` is `tar -tvJf` output for the same archive (same number of lines). Refuses absolute names, a ".."
// component, hard links, devices, pipes, symlinks that are absolute or contain "..", and more than one top-level
// folder. Empty on success (`top` then names the one top-level folder), else why not.
std::string CheckTarMembers(const std::string& names, const std::string& verbose, std::string* top = nullptr);

// macOS only: whether the app runs from a disk image or App Translocation's random folder, which is why it can't
// update itself; the launcher then says to move it to Applications first.
bool MacAppNeedsMove(const std::string& exe_dir);

// Every query field the update check can send, in order. ANALYTICS.md lists the same fields in its
// update-check-fields table, and tests/analytics_doc_test.cpp fails when this list, the address UpdateCheckUrl builds
// and that table disagree: change a field here and the privacy text must change with it.
inline constexpr const char* kUpdateCheckFields[] = {"v", "p", "r"};

// The renderer value the update check reports for the player's `renderer` setting: "pre1" or "new". Anything else
// (a missing or mistyped value) is "new", the same rule src/renderer_choice.h applies.
std::string UpdateCheckRenderer(const std::string& setting);

// The address the update check fetches: `base` plus "?v=<version>&p=<platform>&r=<renderer>" (or "&" when base already
// has a query). The version and platform are cut down to letters, digits, '.', '-' and '_' so they are URL-safe, and a
// value left empty is omitted; `renderer` is "new" or "pre1" (UpdateCheckRenderer) and is omitted when empty.
// Nothing else is ever added: no identifier, no machine information.
std::string UpdateCheckUrl(const std::string& base, const std::string& version, const std::string& platform,
                           const std::string& renderer = "");

// The User-Agent every platform's update check sends (WinHttpOpen on Windows, curl -A elsewhere): one fixed value, no
// version, no machine information. ANALYTICS.md names it and tests/analytics_doc_test.cpp checks that.
inline constexpr const char* kUpdateUserAgent = "Skullburglar";

// The shell command the macOS and Linux update check runs (output on stdout, errors dropped). `url` must not contain a
// single quote (the caller refuses those).
inline std::string UpdateCurlCommand(const std::string& curl, const std::string& url, long max_bytes, int max_seconds) {
  const std::string proto = url.rfind("https://", 0) == 0 ? "=https" : "=http";
  return curl + " -fsSL -A '" + kUpdateUserAgent + "' --proto " + proto + " --proto-redir " + proto + " --max-filesize " +
         std::to_string(max_bytes) + " --max-time " + std::to_string(max_seconds) + " '" + url + "' 2>/dev/null";
}

// The key in UpdateInfo::downloads for an install kind; empty for kNone.
const char* AssetKey(InstallKind kind);

// The package that updates an install of `kind`, or null (kNone, or the release has none for it).
const Asset* PickAsset(const UpdateInfo& info, InstallKind kind);

// Streaming SHA-256.
class Sha256 {
 public:
  Sha256();
  void Update(const void* data, size_t len);
  std::string Final();  // lowercase hex; the object can't be used afterwards

 private:
  void Block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buf_[64];
  size_t buf_len_ = 0;
  uint64_t total_ = 0;
};

std::string Sha256Hex(const std::string& data);
// Hex digest of a file; empty when it can't be read.
std::string Sha256File(const std::filesystem::path& path);

// The checks every download passes before anything is installed from it: exactly the listed size, and the listed hash.
// Empty on success, else why not.
std::string VerifyDownload(const std::filesystem::path& path, const Asset& asset);

}  // namespace bots::setup
