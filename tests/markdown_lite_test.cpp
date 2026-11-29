// The launcher's small Markdown reader (src/setup/markdown_lite.h).
// Run: c++ -std=c++20 -Wall -Werror -I src tests/markdown_lite_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include "setup/markdown_lite.h"

using namespace bots::setup;

#define CHECK(c)                                                              \
  do {                                                                        \
    if (!(c)) {                                                               \
      std::printf("FAIL line %d: %s\n", __LINE__, #c);                        \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

static std::string Plain(const MdBlock& b) {
  std::string s;
  for (const auto& sp : b.spans) s += sp.text;
  return s;
}

static float Mono(std::string_view t, bool) { return float(t.size()); }  // every character is 1 wide

int main() {
  {
    auto b = ParseMarkdown("# Title\n\n## Part\nfirst line\nsecond line\n\n### Small\n");
    CHECK(b.size() == 4);
    CHECK(b[0].kind == MdKind::kHeading1 && Plain(b[0]) == "Title");
    CHECK(b[1].kind == MdKind::kHeading2 && Plain(b[1]) == "Part");
    CHECK(b[2].kind == MdKind::kParagraph && Plain(b[2]) == "first line second line");
    CHECK(b[3].kind == MdKind::kHeading3 && Plain(b[3]) == "Small");
  }
  {  // bold, code, links, bullets and nesting
    auto b = ParseMarkdown("- **Bold lead:** then `code` and [a link](https://x.example/a)\n  - nested\n* star\n");
    CHECK(b.size() == 3);
    CHECK(b[0].kind == MdKind::kBullet && b[0].level == 0);
    CHECK(Plain(b[0]) == "Bold lead: then code and a link (https://x.example/a)");
    CHECK(b[0].spans[0].bold && b[0].spans[0].text == "Bold lead:" && !b[0].spans[1].bold);
    CHECK(b[1].level == 1 && Plain(b[1]) == "nested");
    CHECK(b[2].level == 0 && Plain(b[2]) == "star");
  }
  {  // a table: header and separator dropped, each row a bullet with a bold first cell
    auto b = ParseMarkdown("intro\n| Field | What |\n|---|---|\n| `v` | The version |\n| `p` | The system | `windows` |\n\nafter\n");
    CHECK(b.size() == 4);
    CHECK(Plain(b[1]) == "v - The version");
    CHECK(b[1].kind == MdKind::kBullet && b[1].spans[0].bold && b[1].spans[0].text == "v");
    CHECK(Plain(b[2]) == "p - The system (windows)");
    CHECK(Plain(b[3]) == "after");
  }
  {  // comments are skipped, also across lines; an unclosed ** or [ stays text
    auto b = ParseMarkdown("<!-- one -->\n<!--\nmulti\n-->\ntext **open and [not a link\n");
    CHECK(b.size() == 1 && Plain(b[0]) == "text open and [not a link");
  }
  CHECK(ParseMarkdown("").empty());
  CHECK(ParseMarkdown("\n\n  \n").empty());
  {  // wrapping
    std::vector<MdSpan> sp = {{"aaa bbb ", false}, {"ccc", true}, {" dd", false}};
    auto l = WrapSpans(sp, 100, Mono);
    CHECK(l.size() == 1 && l[0].size() == 4);
    CHECK(l[0][0].x == 0 && l[0][1].x == 4 && l[0][2].x == 8 && l[0][2].bold && l[0][3].x == 12);
    l = WrapSpans(sp, 8, Mono);  // "aaa bbb" = 7 fits; "ccc" starts line 2 with "dd" after it
    CHECK(l.size() == 2);
    CHECK(l[0].size() == 2 && l[1].size() == 2 && l[1][0].text == "ccc" && l[1][0].x == 0 && l[1][1].x == 4);
    l = WrapSpans({{"averyveryverylongword x", false}}, 5, Mono);  // never cut, never loops
    CHECK(l.size() == 2 && l[0][0].text == "averyveryverylongword" && l[1][0].text == "x");
    l = WrapSpans({{"**:", false}, {"x", true}}, 50, Mono);  // adjacent spans with no space stay together
    CHECK(l.size() == 1 && l[0][1].x == 3);
    CHECK(WrapSpans({}, 10, Mono).size() == 1 && WrapSpans({}, 10, Mono)[0].empty());
  }
  {  // the real file parses into something sensible
    std::ifstream f("ANALYTICS.md");
    std::string text((std::istreambuf_iterator<char>(f)), {});
    CHECK(!text.empty());
    auto b = ParseMarkdown(text);
    int h2 = 0, bullets = 0;
    for (const auto& x : b) h2 += x.kind == MdKind::kHeading2, bullets += x.kind == MdKind::kBullet;
    CHECK(b[0].kind == MdKind::kHeading1 && h2 >= 4 && bullets >= 10);
    for (const auto& x : b)
      for (const auto& sp : x.spans) CHECK(sp.text.find("**") == std::string::npos && sp.text.find('`') == std::string::npos);
  }
  std::printf("markdown_lite_test: all passed\n");
  return 0;
}
