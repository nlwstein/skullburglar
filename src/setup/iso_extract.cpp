// See iso_extract.h.
#include "../path_utf8.h"
#include "iso_extract.h"
#include "game_swap.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <fstream>
#include <system_error>
#include <vector>

#include <fmt/format.h>

#include <rex/filesystem/devices/disc_image_device.h>
#include <rex/filesystem/devices/disc_image_entry.h>
#include <rex/filesystem/entry.h>
#include <rex/logging.h>

namespace bots::setup {
namespace fs = std::filesystem;
using rex::filesystem::DiscImageEntry;
using rex::filesystem::Entry;

namespace {

uint32_t Be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

bool IsDirectory(const Entry* e) {
  return (e->attributes() & rex::filesystem::kFileAttributeDirectory) != 0;
}

void Count(const Entry* dir, uint64_t& bytes, uint32_t& files) {
  for (const auto& child : dir->children()) {
    if (IsDirectory(child.get())) {
      Count(child.get(), bytes, files);
    } else {
      bytes += child->size();
      ++files;
    }
  }
}

bool SeekTo(std::FILE* f, uint64_t offset) {
#if defined(_WIN32)
  return _fseeki64(f, static_cast<long long>(offset), SEEK_SET) == 0;
#else
  return fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
}

// The disc image is read with ordinary reads (`image`), not through the SDK's memory mapping: a read the drive or card
// can't do is then an error to show, not a signal that ends the program. The mapping is the fallback for a path that
// can't be opened a second time.
bool ReadImage(std::FILE* image, const DiscImageEntry* e, uint64_t pos, uint8_t* out, size_t n) {
  if (!image) {
    std::memcpy(out, e->mmap()->data() + e->data_offset() + pos, n);
    return true;
  }
  return SeekTo(image, e->data_offset() + pos) && std::fread(out, 1, n, image) == n;
}

std::string ImageReadError(const std::string& name) {
  return fmt::format("Can't read the disc image ({}). The drive or card it is on may be failing, or the image was "
                     "moved or cut short.", name);
}

// Copies one file in 4 MB chunks so progress and cancel stay responsive.
bool CopyEntry(const DiscImageEntry* e, std::FILE* image, const fs::path& out_path, const std::string& name,
               ExtractProgress& progress, std::string& error) {
  const size_t size = e->data_size();
  if (e->data_offset() + size > e->mmap()->size()) {
    error = fmt::format("The disc image is truncated ({} is past its end). Re-dump the disc.",
                        e->name());
    return false;
  }
  std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
  if (!out) {
    error = fmt::format("Can't create {}", bots::PathUtf8(out_path));
    return false;
  }
  constexpr size_t kChunk = 4 << 20;
  std::vector<uint8_t> buffer(std::min(size, kChunk));
  FileHasher hash;
  for (size_t pos = 0; pos < size; pos += kChunk) {
    if (progress.cancel.load()) return false;
    size_t n = std::min(kChunk, size - pos);
    if (!ReadImage(image, e, pos, buffer.data(), n)) {
      error = ImageReadError(name);
      return false;
    }
    out.write(reinterpret_cast<const char*>(buffer.data()), std::streamsize(n));
    if (!out) {
      error = fmt::format("Write failed for {} (disk full?)", bots::PathUtf8(out_path));
      return false;
    }
    hash.Update(buffer.data(), n);
    progress.bytes_done += n;
  }
  out.close();  // the last of the file is written here: a failure the destructor would not report
  if (!out) {
    error = fmt::format("Write failed for {} (disk full?)", bots::PathUtf8(out_path));
    return false;
  }
  progress.facts[CheckKey(name)] = {size, hash.Final(), true, false};
  return true;
}

// `prefix`: the directory's path on the disc, "" or ending in '/'.
bool ExtractDir(const Entry* dir, std::FILE* image, const fs::path& out_dir, const std::string& prefix, ExtractProgress& progress,
                std::string& error) {
  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (ec) {
    error = fmt::format("Can't create folder {}: {}", bots::PathUtf8(out_dir), ec.message());
    return false;
  }
  for (const auto& child : dir->children()) {
    if (progress.cancel.load()) return false;
    fs::path out_path = out_dir / child->name();
    if (IsDirectory(child.get())) {
      if (!ExtractDir(child.get(), image, out_path, prefix + child->name() + "/", progress, error)) return false;
      continue;
    }
    progress.SetCurrent(child->path());
    if (!CopyEntry(static_cast<const DiscImageEntry*>(child.get()), image, out_path, prefix + child->name(), progress, error)) {
      return false;
    }
    ++progress.files_done;
  }
  return true;
}

}  // namespace

uint32_t XexTitleId(const uint8_t* data, size_t size) {
  if (size < 0x18 || Be32(data) != 0x58455832) return 0;  // 'XEX2'
  uint32_t count = Be32(data + 0x14);
  for (uint32_t i = 0; i < count; ++i) {
    size_t at = 0x18 + size_t(i) * 8;
    if (at + 8 > size) return 0;
    if (Be32(data + at) == 0x00040006) {  // execution info: media id, version, base version, title id
      uint32_t info = Be32(data + at + 4);
      return size_t(info) + 0x10 <= size ? Be32(data + info + 0x0C) : 0;
    }
  }
  return 0;
}

ExtractResult ExtractIso(const fs::path& iso, const fs::path& dest, ExtractProgress& progress, const JudgeFn& judge) {
  ExtractResult result;
  std::error_code ec;
#if defined(__ANDROID__)
  // A disc image picked on Android (src/android/android_app.cpp) is a descriptor the app holds, /proc/self/fd/<n>,
  // which stat may not be allowed to follow; the SDK maps the descriptor itself.
  if (!iso.native().starts_with("/proc/self/fd/") && !fs::is_regular_file(iso, ec)) {
#else
  if (!fs::is_regular_file(iso, ec)) {
#endif
    result.error = "That file doesn't exist.";
    return result;
  }
  rex::filesystem::DiscImageDevice device("\\SETUP", iso);
  if (!device.Initialize()) {
    result.error =
        "Not an Xbox 360 disc image (no XDVDFS filesystem found). Use a full ISO dump of the "
        "game disc.";
    return result;
  }
  auto* root = const_cast<Entry*>(device.root());
  auto* xex = root ? root->GetChild("default.xex") : nullptr;
  if (!xex || IsDirectory(xex)) {
    result.error = "This disc image has no default.xex, so it isn't a game disc.";
    return result;
  }
  auto* xex_entry = static_cast<DiscImageEntry*>(xex);
  const std::unique_ptr<std::FILE, int (*)(std::FILE*)> image(bots::OpenFile(iso, "rb"), [](std::FILE* f) {
    return f ? std::fclose(f) : 0;
  });
  std::vector<uint8_t> head(std::min<size_t>(xex_entry->data_size(), 0x10000));
  if (xex_entry->data_offset() + head.size() > xex_entry->mmap()->size() ||
      !ReadImage(image.get(), xex_entry, 0, head.data(), head.size())) {
    result.error = ImageReadError("default.xex");
    return result;
  }
  progress.xex = ReadXexIdentity(head.data(), head.size());
  const uint32_t title = XexTitleId(head.data(), head.size());
  // For the next "my files are damaged" report: which image this was, without naming or hashing it.
  REXLOG_INFO("setup: disc image: {} bytes, media id {:08X}, version {:08X} (base {:08X}), title id {:08X}",
              xex_entry->mmap()->size(), progress.xex.media_id, progress.xex.version, progress.xex.base_version, title);
  if (title != kTitleId) {
    result.error = fmt::format(
        "This is a different game (title id {:08X}). Use 50 Cent: Blood on the Sand ({:08X}).",
        title, kTitleId);
    return result;
  }

  uint64_t bytes = 0;
  uint32_t files = 0;
  Count(root, bytes, files);
  progress.bytes_total = bytes;
  progress.files_total = files;
  fs::path parent = dest.parent_path();
  fs::create_directories(parent, ec);
  auto space = fs::space(parent, ec);
  if (!ec && space.available < bytes + (256ull << 20)) {
    result.error = fmt::format("Not enough free space in {}: needs {:.1f} GB, {:.1f} GB free.",
                               bots::PathUtf8(parent), bytes / 1e9, space.available / 1e9);
    return result;
  }
  REXLOG_INFO("setup: extracting {} files ({:.2f} GB) from {} to {}", files, bytes / 1e9,
              bots::PathUtf8(iso), bots::PathUtf8(dest));

  const fs::path partial = PartialDir(dest);
  fs::remove_all(partial, ec);
  if (!ExtractDir(root, image.get(), partial, "", progress, result.error)) {
    fs::remove_all(partial, ec);
    if (progress.cancel.load()) result.error = "Cancelled.", result.cancelled = true;
    REXLOG_WARN("setup: extraction stopped: {}", result.error);
    return result;
  }
  if (progress.read_back) {
    result.error = ReadBackError(partial, progress);
    if (progress.cancel.load()) result.error = "Cancelled.", result.cancelled = true;
    if (!result.error.empty()) {
      fs::remove_all(partial, ec);
      REXLOG_WARN("setup: install stopped: {}", result.error);
      return result;
    }
  }
  if (judge && !judge(progress.facts, progress.xex)) {
    result.held = true;
    REXLOG_WARN("setup: install held: the disc image has damaged or missing files");
    return result;
  }
  // Swap in the finished tree; an older install's files are replaced only now, and only those (B-181).
  if (!SwapInGameFiles(partial, dest, result.error)) {
    fs::remove_all(partial, ec);
    REXLOG_WARN("setup: install stopped: {}", result.error);
    return result;
  }
  REXLOG_INFO("setup: extraction done ({} files)", progress.files_done.load());
  result.ok = true;
  return result;
}

}  // namespace bots::setup
