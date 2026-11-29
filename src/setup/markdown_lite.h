// A small Markdown reader for the launcher's own text (ANALYTICS.md), not a general one. No ImGui, no I/O, so
// tests/markdown_lite_test.cpp builds it alone.
//
// Supported: "#", "##", "###" headings; "-" or "*" bullets (two spaces of indent = one level); paragraphs (lines run
// together); **bold**; `code` (shown as plain text); [text](url) (shown as "text (url)", never a link); pipe tables
// (each row becomes a bullet, the first cell bold, the second cell after " - ", any more in parentheses; the header and "|---|" rows are
// dropped); HTML comments and blank lines are skipped. Anything else is a paragraph.
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace bots::setup {

struct MdSpan {
  std::string text;
  bool bold = false;
};

enum class MdKind { kHeading1, kHeading2, kHeading3, kParagraph, kBullet };

struct MdBlock {
  MdKind kind = MdKind::kParagraph;
  int level = 0;  // bullets: 0, 1, ...
  std::vector<MdSpan> spans;
};

namespace md_detail {

inline std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

inline void Push(std::vector<MdSpan>& out, std::string text, bool bold) {
  if (text.empty()) return;
  if (!out.empty() && out.back().bold == bold) out.back().text += text;
  else out.push_back({std::move(text), bold});
}

// Inline: **bold**, `code`, [text](url).
inline std::vector<MdSpan> Inline(std::string_view in, bool bold = false) {
  std::vector<MdSpan> out;
  std::string cur;
  for (size_t i = 0; i < in.size();) {
    if (in.compare(i, 2, "**") == 0) {
      Push(out, std::move(cur), bold);
      cur.clear();
      bold = !bold;
      i += 2;
    } else if (in[i] == '`') {
      const size_t end = in.find('`', i + 1);
      if (end == std::string_view::npos) {
        cur += in[i++];
      } else {
        cur += in.substr(i + 1, end - i - 1);
        i = end + 1;
      }
    } else if (in[i] == '[') {
      const size_t close = in.find(']', i + 1);
      const size_t url_end = close != std::string_view::npos && close + 1 < in.size() && in[close + 1] == '('
                                 ? in.find(')', close + 2)
                                 : std::string_view::npos;
      if (url_end == std::string_view::npos) {
        cur += in[i++];
      } else {
        cur += in.substr(i + 1, close - i - 1);
        cur += " (";
        cur += in.substr(close + 2, url_end - close - 2);
        cur += ")";
        i = url_end + 1;
      }
    } else {
      cur += in[i++];
    }
  }
  Push(out, std::move(cur), bold);
  return out;
}

inline std::vector<std::string_view> Cells(std::string_view row) {
  row = Trim(row);
  if (!row.empty() && row.front() == '|') row.remove_prefix(1);
  if (!row.empty() && row.back() == '|') row.remove_suffix(1);
  std::vector<std::string_view> cells;
  size_t start = 0;
  for (size_t i = 0; i <= row.size(); ++i) {
    if (i == row.size() || (row[i] == '|' && (i == 0 || row[i - 1] != '\\'))) {
      cells.push_back(Trim(row.substr(start, i - start)));
      start = i + 1;
    }
  }
  return cells;
}

inline bool IsSeparatorRow(std::string_view row) {
  bool any = false;
  for (char c : row) {
    if (c == '-') any = true;
    else if (c != '|' && c != ':' && c != ' ') return false;
  }
  return any;
}

}  // namespace md_detail

inline std::vector<MdBlock> ParseMarkdown(std::string_view text) {
  using namespace md_detail;
  std::vector<MdBlock> blocks;
  std::vector<std::string> para;  // lines of the paragraph being collected
  bool in_comment = false;
  auto flush = [&] {
    if (para.empty()) return;
    std::string joined;
    for (const auto& l : para) joined += (joined.empty() ? "" : " ") + l;
    blocks.push_back({MdKind::kParagraph, 0, Inline(joined)});
    para.clear();
  };
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) nl = text.size();
    std::string_view raw = text.substr(pos, nl - pos);
    pos = nl + 1;
    std::string_view line = Trim(raw);
    if (in_comment) {
      if (line.find("-->") != std::string_view::npos) in_comment = false;
      continue;
    }
    if (line.starts_with("<!--")) {
      if (line.find("-->") == std::string_view::npos) in_comment = true;
      continue;
    }
    if (line.empty()) {
      flush();
      continue;
    }
    if (line.front() == '|') {
      flush();
      if (IsSeparatorRow(line)) continue;
      // The first row of a table is its header (the row after it is the separator): drop it.
      if (pos < text.size()) {
        const size_t e = text.find('\n', pos);
        if (IsSeparatorRow(Trim(text.substr(pos, (e == std::string_view::npos ? text.size() : e) - pos)))) continue;
      }
      const auto cells = Cells(line);
      MdBlock b{MdKind::kBullet, 0, {}};
      for (size_t i = 0; i < cells.size(); ++i) {
        if (i == 0) {
          for (auto s : Inline(cells[i], true)) Push(b.spans, s.text, true);
        } else {
          Push(b.spans, i == 1 ? " - " : " (", false);
          for (auto s : Inline(cells[i])) Push(b.spans, s.text, s.bold);
          if (i >= 2) Push(b.spans, ")", false);
        }
      }
      blocks.push_back(std::move(b));
      continue;
    }
    size_t hashes = 0;
    while (hashes < line.size() && line[hashes] == '#') ++hashes;
    if (hashes >= 1 && hashes <= 3 && hashes < line.size() && line[hashes] == ' ') {
      flush();
      blocks.push_back({hashes == 1 ? MdKind::kHeading1 : hashes == 2 ? MdKind::kHeading2 : MdKind::kHeading3, 0,
                        Inline(Trim(line.substr(hashes)))});
      continue;
    }
    if ((line.starts_with("- ") || line.starts_with("* "))) {
      flush();
      size_t indent = 0;
      while (indent < raw.size() && raw[indent] == ' ') ++indent;
      blocks.push_back({MdKind::kBullet, int(indent / 2), Inline(Trim(line.substr(2)))});
      continue;
    }
    para.emplace_back(line);
  }
  flush();
  return blocks;
}

// One word placed on a line: `x` is its offset from the left edge, `bold` picks the face.
struct MdPlaced {
  std::string text;
  bool bold = false;
  float x = 0.0f;
};
using MdLine = std::vector<MdPlaced>;

// Word-wraps spans into lines no wider than `width`. `measure(text, bold)` is the width of the text in the launcher's
// font. A word wider than a line gets a line of its own and is not cut.
inline std::vector<MdLine> WrapSpans(const std::vector<MdSpan>& spans, float width,
                                     const std::function<float(std::string_view, bool)>& measure) {
  std::vector<MdLine> lines(1);
  float x = 0.0f;
  bool space_before = false;
  for (const auto& span : spans) {
    std::string_view t = span.text;
    size_t i = 0;
    while (i < t.size()) {
      if (t[i] == ' ') {
        space_before = true;
        ++i;
        continue;
      }
      size_t j = i;
      while (j < t.size() && t[j] != ' ') ++j;
      const std::string_view word = t.substr(i, j - i);
      const float w = measure(word, span.bold);
      const float gap = (space_before && !lines.back().empty()) ? measure(" ", false) : 0.0f;
      if (!lines.back().empty() && x + gap + w > width) {
        lines.emplace_back();
        x = 0.0f;
        lines.back().push_back({std::string(word), span.bold, x});
      } else {
        x += gap;
        lines.back().push_back({std::string(word), span.bold, x});
      }
      x += w;
      space_before = false;
      i = j;
    }
  }
  if (lines.back().empty() && lines.size() > 1) lines.pop_back();
  return lines;
}

}  // namespace bots::setup
