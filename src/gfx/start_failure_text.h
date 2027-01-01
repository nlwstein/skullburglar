// Line breaking for the renderer start-failure box (native.cpp). Plain text in, plain text out, no dependencies, so
// tests/start_failure_text_test.cpp builds it alone.
//
// The box on Linux (SDL's own X11 dialog) doesn't wrap lines: a long one runs off the screen, and SDL builds before
// 3.6 loop forever on a line of more than 127 characters (their bidirectional-text pass counts with a signed byte).
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace bots::gfx {

// `text` with no line longer than `width` characters (UTF-8 code points). Lines break at a space; a word that is too
// long by itself (a path) breaks after its last '/' or '\' that fits, else at `width`.
inline std::string WrapLines(std::string_view text, size_t width) {
  std::string out;
  size_t start = 0, count = 0;      // of the line being built: its first byte and its length in code points
  size_t space = 0, separator = 0;  // the last break points in it (0: none), as byte offsets into `text`
  auto is_lead = [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; };
  auto length = [&](size_t from, size_t to) {
    size_t n = 0;
    for (size_t i = from; i < to; ++i) n += is_lead(text[i]);
    return n;
  };
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '\n') {
      out.append(text.substr(start, i + 1 - start));
      start = i + 1, count = 0, space = 0, separator = 0;
      continue;
    }
    if (!is_lead(c)) continue;
    if (count == width) {
      // The character at i doesn't fit: end the line before it.
      size_t end = i, next = i;
      if (c == ' ') {
        next = i + 1;
      } else if (space > start) {
        end = space, next = space + 1;
      } else if (separator > start) {
        end = next = separator;
      }
      out.append(text.substr(start, end - start));
      out += '\n';
      start = next, space = 0, separator = 0;
      count = start < i ? length(start, i) : 0;
      if (next > i) continue;
    }
    ++count;
    if (c == ' ') space = i;
    if (c == '/' || c == '\\') separator = i + 1;
  }
  if (start < text.size()) out.append(text.substr(start));
  return out;
}

}  // namespace bots::gfx
