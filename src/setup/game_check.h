// "Check the game files" (B-457): compares an install with the sizes and hashes of the supported disc's files
// (game_manifest.h, made by tools/game_manifest.py), so a player can find a damaged or missing file. A damaged package
// otherwise shows up as a crash or a stop in the middle of the game.
//
// Two ways in, one verdict (Evaluate): ScanGameFiles reads an installed folder (the launcher's button), and an install
// or copy hashes each file as it writes it (FileHasher into ExtractProgress::facts), so it needs no second read.
//
// Only the supported disc version can be checked. Another version of the disc has a default.xex this list doesn't know,
// and its other files may rightly differ, so the answer is "can't check this version", never "damaged".
//
// std only, so tests/game_check_test.cpp runs without the game or the SDK.
#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "../path_utf8.h"
#include "drive_read.h"

namespace bots::setup {

struct GameFile {
  const char* path;  // relative, '/' separated, as named on the disc
  uint64_t size;
  uint64_t hash;  // XXH64 of the contents, seed 0
};

// A XEX2's execution info: which disc (and pressing) an executable is from.
struct XexIdentity {
  uint32_t media_id = 0, version = 0, base_version = 0, title_id = 0;
  bool operator==(const XexIdentity&) const = default;
};

struct GameManifest {
  const GameFile* files = nullptr;
  size_t count = 0;
  XexIdentity xex;
};

// XXH64 (Yann Collet's xxHash, the 64-bit variant), seed 0, streaming. Not a security hash: it finds damaged files, and
// runs far faster than the disk can deliver them.
class FileHasher {
 public:
  void Update(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total_ += len;
    if (buffered_ + len < sizeof(buffer_)) {
      if (len) std::memcpy(buffer_ + buffered_, p, len);
      buffered_ += len;
      return;
    }
    if (buffered_) {
      const size_t take = sizeof(buffer_) - buffered_;
      std::memcpy(buffer_ + buffered_, p, take);
      p += take, len -= take;
      Stripe(buffer_);
      buffered_ = 0;
    }
    for (; len >= sizeof(buffer_); p += sizeof(buffer_), len -= sizeof(buffer_)) Stripe(p);
    if (len) std::memcpy(buffer_, p, len);
    buffered_ = len;
  }

  uint64_t Final() const {
    uint64_t h;
    if (total_ >= sizeof(buffer_)) {
      h = Rotl(v_[0], 1) + Rotl(v_[1], 7) + Rotl(v_[2], 12) + Rotl(v_[3], 18);
      for (uint64_t v : v_) h = (h ^ Round(0, v)) * kP1 + kP4;
    } else {
      h = kP5;
    }
    h += total_;
    const uint8_t* p = buffer_;
    size_t left = buffered_;
    for (; left >= 8; p += 8, left -= 8) h = Rotl(h ^ Round(0, Read64(p)), 27) * kP1 + kP4;
    if (left >= 4) h = Rotl(h ^ (uint64_t(Read32(p)) * kP1), 23) * kP2 + kP3, p += 4, left -= 4;
    for (; left; ++p, --left) h = Rotl(h ^ (*p * kP5), 11) * kP1;
    h ^= h >> 33, h *= kP2, h ^= h >> 29, h *= kP3, h ^= h >> 32;
    return h;
  }

 private:
  static constexpr uint64_t kP1 = 0x9E3779B185EBCA87ull, kP2 = 0xC2B2AE3D27D4EB4Full, kP3 = 0x165667B19E3779F9ull,
                            kP4 = 0x85EBCA77C2B2AE63ull, kP5 = 0x27D4EB2F165667C5ull;
  static uint64_t Rotl(uint64_t x, int n) { return (x << n) | (x >> (64 - n)); }
  static uint64_t Round(uint64_t acc, uint64_t input) { return Rotl(acc + input * kP2, 31) * kP1; }
  // Little-endian reads: every platform we build for is little-endian.
  static uint64_t Read64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
  }
  static uint32_t Read32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
  }
  void Stripe(const uint8_t* p) {
    for (int i = 0; i < 4; ++i) v_[i] = Round(v_[i], Read64(p + 8 * i));
  }
  uint64_t v_[4] = {kP1 + kP2, kP2, 0, 0 - kP1};
  uint8_t buffer_[32] = {};
  size_t buffered_ = 0;
  uint64_t total_ = 0;
};

// What is known about one file of an install.
struct FileFact {
  uint64_t size = 0;
  uint64_t hash = 0;
  bool hashed = false;      // false: the size already differs from the list, so it wasn't read
  bool unreadable = false;  // it is there but couldn't be opened or read
};
// Lower-case relative path -> fact. Names are matched without case, as the game opens them.
using FileFacts = std::map<std::string, FileFact>;

inline std::string CheckKey(std::string path) {
  for (char& c : path) c = c == '\\' ? '/' : char(std::tolower(static_cast<unsigned char>(c)));
  return path;
}

// The execution info of a XEX2 header; all zero when `data` isn't one.
inline XexIdentity ReadXexIdentity(const uint8_t* data, size_t size) {
  auto be = [data](size_t at) {
    return (uint32_t(data[at]) << 24) | (uint32_t(data[at + 1]) << 16) | (uint32_t(data[at + 2]) << 8) |
           uint32_t(data[at + 3]);
  };
  if (size < 0x18 || be(0) != 0x58455832) return {};  // 'XEX2'
  const uint32_t count = be(0x14);
  for (uint32_t i = 0; i < count; ++i) {
    const size_t at = 0x18 + size_t(i) * 8;
    if (at + 8 > size) return {};
    if (be(at) != 0x00040006) continue;
    const size_t info = be(at + 4);
    if (info + 0x10 > size) return {};
    return {be(info), be(info + 4), be(info + 8), be(info + 12)};
  }
  return {};
}

enum class CheckVerdict {
  kGood,            // every file of the list is there, with its size and contents
  kBad,             // the supported disc, with damaged or missing files
  kUnknownVersion,  // default.xex isn't the one the list was made from: nothing is judged
  kCancelled,
};

struct CheckReport {
  CheckVerdict verdict = CheckVerdict::kGood;
  std::vector<std::string> damaged;  // wrong size or contents, or unreadable
  std::vector<std::string> missing;
  size_t files = 0;  // files in the list
  uint64_t bytes_read = 0;
  double seconds = 0;
  size_t Bad() const { return damaged.size() + missing.size(); }
};

inline bool ListHas(const GameFile& file, const FileFacts& facts, bool& present) {
  const auto it = facts.find(CheckKey(file.path));
  present = it != facts.end();
  return present && !it->second.unreadable && it->second.size == file.size && it->second.hashed &&
         it->second.hash == file.hash;
}

// `xex` is the execution info of the install's default.xex (all zero when it has none or isn't readable).
//
// A default.xex that matches: the supported disc. One that doesn't, but says it is from the same disc (media id,
// versions and title id): a damaged or changed default.xex. Anything else, a missing one included, is a version this
// list can't judge: unless every other file matches, which only the supported disc does.
inline CheckReport Evaluate(const GameManifest& manifest, const FileFacts& facts, const XexIdentity& xex) {
  CheckReport out;
  out.files = manifest.count;
  bool xex_good = false;
  size_t others = 0, others_good = 0;
  for (size_t i = 0; i < manifest.count; ++i) {
    const GameFile& file = manifest.files[i];
    bool present = false;
    const bool good = ListHas(file, facts, present);
    if (CheckKey(file.path) == "default.xex") xex_good = good;
    else ++others, others_good += good;
    if (good) continue;
    (present ? out.damaged : out.missing).push_back(file.path);
  }
  const bool same_disc = xex_good || xex == manifest.xex || (others > 0 && others_good == others);
  if (!same_disc) {
    out.verdict = CheckVerdict::kUnknownVersion;
    out.damaged.clear();
    out.missing.clear();
  } else if (out.Bad() > 0) {
    out.verdict = CheckVerdict::kBad;
  }
  return out;
}

// Progress of a check, written by the worker and read by the UI thread.
struct CheckProgress {
  std::atomic<uint64_t> bytes_done{0};
  std::atomic<uint64_t> bytes_total{0};
  std::atomic<bool> cancel{false};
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

// The files below `root`, by lower-case relative path.
inline std::map<std::string, std::filesystem::path> ListFiles(const std::filesystem::path& root) {
  namespace fs = std::filesystem;
  std::map<std::string, fs::path> out;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    std::error_code e;
    if (it->is_directory(e)) continue;
    out.emplace(CheckKey(bots::PathUtf8(it->path().lexically_relative(root))), it->path());
  }
  return out;
}

// Reads the installed files in `root` and judges them. Blocking; run it on a worker thread; cancel through
// progress.cancel. Files the list doesn't name are ignored (a player's own disc image, a system update folder).
inline CheckReport ScanGameFiles(const std::filesystem::path& root, const GameManifest& manifest,
                                 CheckProgress& progress) {
  const auto found = ListFiles(root);
  uint64_t total = 0;
  for (size_t i = 0; i < manifest.count; ++i) total += manifest.files[i].size;
  progress.bytes_total = total;
  FileFacts facts;
  XexIdentity xex;
  uint64_t read = 0;
  for (size_t i = 0; i < manifest.count; ++i) {
    if (progress.cancel.load()) break;
    const GameFile& file = manifest.files[i];
    const std::string key = CheckKey(file.path);
    const uint64_t before = progress.bytes_done.load();
    const auto it = found.find(key);
    if (it != found.end()) {
      progress.SetCurrent(file.path);
      FileFact& fact = facts[key];
      std::error_code ec;
      fact.size = std::filesystem::file_size(it->second, ec);
      const bool is_xex = key == "default.xex";
      if (ec) {
        fact.unreadable = true;
      } else if (fact.size == file.size || is_xex) {  // a wrong size is already the answer; default.xex names the disc
        std::vector<uint8_t> head;
        FileHasher hash;
        DriveReader in(it->second);  // from the drive, not from what the system remembers of it
        for (size_t n; (n = in.Read()) > 0;) {
          if (progress.cancel.load()) break;
          hash.Update(in.data(), n);
          if (is_xex && head.size() < 0x10000)
            head.insert(head.end(), in.data(), in.data() + std::min(n, 0x10000 - head.size()));
          progress.bytes_done += n;
          read += n;
        }
        fact.unreadable = in.failed();
        fact.hash = hash.Final();
        fact.hashed = !fact.unreadable;
        if (is_xex) xex = ReadXexIdentity(head.data(), head.size());
      }
    }
    progress.bytes_done = before + file.size;  // the bar follows the list, whatever the file on disk holds
  }
  CheckReport out;
  if (progress.cancel.load()) out.verdict = CheckVerdict::kCancelled, out.files = manifest.count;
  else out = Evaluate(manifest, facts, xex);
  out.bytes_read = read;
  return out;
}

// Reads back what was just written under `root` and compares it with the hashes taken while writing (`written`): the
// names of the files the drive didn't keep. `done` counts the bytes read; stops when `cancel` is set.
inline std::vector<std::string> ReadBack(const std::filesystem::path& root, const FileFacts& written,
                                         std::atomic<uint64_t>& done, const std::atomic<bool>& cancel) {
  std::vector<std::string> bad;
  const auto found = ListFiles(root);
  for (const auto& [key, fact] : written) {
    if (cancel.load()) break;
    const auto it = found.find(key);
    if (it == found.end()) {
      bad.push_back(key);
      continue;
    }
    DriveReader in(it->second);
    FileHasher hash;
    uint64_t size = 0;
    for (size_t n; !cancel.load() && (n = in.Read()) > 0;) {
      hash.Update(in.data(), n);
      size += n;
      done += n;
    }
    if (!cancel.load() && (in.failed() || size != fact.size || hash.Final() != fact.hash)) bad.push_back(key);
  }
  return bad;
}

// The verdict in the player's words: a headline and what to do. `installed_now`: straight after an install or copy.
inline std::string CheckHeadline(const CheckReport& r) {
  switch (r.verdict) {
    case CheckVerdict::kGood: return "All " + std::to_string(r.files) + " game files are good.";
    case CheckVerdict::kUnknownVersion:
      return "Can't check this version of the game. The disc is a different version from the one the check knows.";
    case CheckVerdict::kCancelled: return "Check cancelled.";
    case CheckVerdict::kBad: break;
  }
  const size_t n = r.Bad();
  std::string what = r.missing.empty() ? "damaged" : r.damaged.empty() ? "missing" : "damaged or missing";
  return std::to_string(n) + (n == 1 ? " game file is " : " game files are ") + what + ".";
}

inline std::string CheckAdvice(const CheckReport& r, bool installed_now) {
  if (r.verdict != CheckVerdict::kBad) return {};
  if (installed_now)
    return "The disc image may be damaged. Make a new image from your disc, then use Reinstall from a disc image.";
  return "Use Reinstall from a disc image to fix this.";
}

// Up to `limit` of the bad files' names, one per line, damaged first.
inline std::vector<std::string> CheckNames(const CheckReport& r, size_t limit) {
  std::vector<std::string> out;
  for (const auto& n : r.damaged) out.push_back("Damaged: " + n);
  for (const auto& n : r.missing) out.push_back("Missing: " + n);
  if (out.size() > limit) {
    const size_t more = out.size() - (limit - 1);
    out.resize(limit - 1);
    out.push_back("... and " + std::to_string(more) + " more (the log lists them all).");
  }
  return out;
}

}  // namespace bots::setup
