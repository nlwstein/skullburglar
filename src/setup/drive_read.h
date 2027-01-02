// Reading a file from the drive, not from the system's memory of it, so a card or drive that didn't keep what was written
// is found (B-457). Linux: the file is flushed and its cached pages dropped. Windows: unbuffered reads. macOS: the
// cached pages are invalidated and caching is off for the reads.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace bots::setup {

class DriveReader {
 public:
  static constexpr size_t kChunk = 1 << 20;

  explicit DriveReader(const std::filesystem::path& path) {
#if defined(_WIN32)
    file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    // unbuffered reads need a page-aligned buffer and whole sectors: VirtualAlloc and 1 MiB give both
    buffer_ = static_cast<uint8_t*>(VirtualAlloc(nullptr, kChunk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    failed_ = file_ == INVALID_HANDLE_VALUE || !buffer_;
#else
    fd_ = ::open(path.c_str(), O_RDONLY);
    failed_ = fd_ < 0;
    if (failed_) return;
    Drop();
    memory_.resize(kChunk);
    buffer_ = memory_.data();
#endif
  }
  ~DriveReader() {
#if defined(_WIN32)
    if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    if (buffer_) VirtualFree(buffer_, 0, MEM_RELEASE);
#else
    if (fd_ >= 0) ::close(fd_);
#endif
  }
  DriveReader(const DriveReader&) = delete;
  DriveReader& operator=(const DriveReader&) = delete;

  // The next chunk: its size, 0 at the end or after a failure (failed() tells them apart).
  size_t Read() {
    if (failed_) return 0;
#if defined(_WIN32)
    DWORD got = 0;
    if (!ReadFile(file_, buffer_, DWORD(kChunk), &got, nullptr)) failed_ = true;
    return failed_ ? 0 : size_t(got);
#else
    for (;;) {
      const ssize_t got = ::read(fd_, buffer_, kChunk);
      if (got >= 0) return size_t(got);
      if (errno != EINTR) return failed_ = true, 0;
    }
#endif
  }
  const uint8_t* data() const { return buffer_; }
  bool failed() const { return failed_; }

 private:
#if !defined(_WIN32)
  // What is in memory goes to the drive, then leaves memory. Best effort: a system that refuses reads from memory.
  void Drop() {
    ::fsync(fd_);
#if defined(__APPLE__)
    struct stat st {};
    if (::fstat(fd_, &st) == 0 && st.st_size > 0) {
      void* map = ::mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_SHARED, fd_, 0);
      if (map != MAP_FAILED) {
        ::msync(map, size_t(st.st_size), MS_INVALIDATE);
        ::munmap(map, size_t(st.st_size));
      }
    }
    ::fcntl(fd_, F_NOCACHE, 1);
#elif defined(POSIX_FADV_DONTNEED)
    ::posix_fadvise(fd_, 0, 0, POSIX_FADV_DONTNEED);
#endif
  }
  int fd_ = -1;
  std::vector<uint8_t> memory_;
#else
  HANDLE file_ = INVALID_HANDLE_VALUE;
#endif
  uint8_t* buffer_ = nullptr;
  bool failed_ = false;
};

}  // namespace bots::setup
