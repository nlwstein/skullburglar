// Extract the game's files from the player's own Xbox 360 disc image (B-061).
// Reads the XDVDFS/GDFX filesystem with the SDK's DiscImageDevice, checks that default.xex is
// 50 Cent: Blood on the Sand (title id 5451083B), and copies every file into <dest>.partial,
// moved into <dest> only when complete, so an interrupted extraction never looks installed. A reinstall
// replaces only the disc's own entries in <dest> (game_swap.h); other files there are kept.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>

#include "game_check.h"

namespace bots::setup {

constexpr uint32_t kTitleId = 0x5451083B;

struct ExtractProgress {
  std::atomic<uint64_t> bytes_done{0};
  std::atomic<uint64_t> bytes_total{0};
  std::atomic<uint32_t> files_done{0};
  std::atomic<uint32_t> files_total{0};
  std::atomic<bool> cancel{false};
  // Hashed while it is written, for the check after an install (game_check.h). The worker fills them; read them only
  // once it has finished.
  FileFacts facts;
  XexIdentity xex;
  // Read the files back from the drive before they are installed (ReadBack). Set before the worker starts.
  bool read_back = false;
  std::atomic<bool> reading_back{false};  // bytes_done now counts the read-back

  void SetCurrent(std::string name) {
    std::lock_guard lock(mutex_);
    current_ = std::move(name);
  }
  std::string Current() const {
    std::lock_guard lock(mutex_);
    return current_;
  }

 private:
  mutable std::mutex mutex_;
  std::string current_;
};

struct ExtractResult {
  bool ok = false;
  std::string error;  // user-facing, when !ok
  bool cancelled = false;  // the player cancelled: error says "Cancelled.", which is not a failure
  // Copied but not installed: the judge found damaged files. They wait in <dest>.partial for InstallHeldFiles or
  // DiscardHeldFiles (game_swap.h); whatever was installed is untouched.
  bool held = false;
};

// Asked before the copied files replace anything: false holds them back. Runs on the worker thread.
using JudgeFn = std::function<bool(const FileFacts&, const XexIdentity&)>;

// The read-back of a finished copy under `partial`: "" when the drive kept everything, else what to tell the player.
inline std::string ReadBackError(const std::filesystem::path& partial, ExtractProgress& progress) {
  progress.bytes_done = 0;
  progress.reading_back = true;
  const std::vector<std::string> bad = ReadBack(partial, progress.facts, progress.bytes_done, progress.cancel);
  if (bad.empty()) return {};
  return std::to_string(bad.size()) + (bad.size() == 1 ? " file" : " files") + " read back differently from what was written (first: " +
         bad.front() + "). The card or drive may be failing. Nothing was changed.";
}

// Blocking; run it on a worker thread. Safe to cancel through progress.cancel.
// `judge`: see JudgeFn.
ExtractResult ExtractIso(const std::filesystem::path& iso, const std::filesystem::path& dest,
                         ExtractProgress& progress, const JudgeFn& judge = {});

// Title id from a XEX2 header (execution info optional header), 0 if not found.
uint32_t XexTitleId(const uint8_t* data, size_t size);

}  // namespace bots::setup
