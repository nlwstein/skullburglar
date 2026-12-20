// Unit test for src/coop_text.h: c++ -std=c++20 -Wall -Werror -I src tests/coop_text_test.cpp
// With COOP_TEXT_GAME_DIR=<game folder> also rewrites the three real Coalesced files and checks every rule applied.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "coop_text.h"

using namespace bots::coop_text;

static int g_fail = 0;
#define CHECK(c)                                       \
  do {                                                 \
    if (!(c)) {                                        \
      std::printf("FAIL line %d: %s\n", __LINE__, #c); \
      ++g_fail;                                        \
    }                                                  \
  } while (0)

static void Be(std::vector<uint8_t>& v, uint32_t x) {
  v.push_back(uint8_t(x >> 24)), v.push_back(uint8_t(x >> 16)), v.push_back(uint8_t(x >> 8)), v.push_back(uint8_t(x));
}

static void AddFile(std::vector<uint8_t>& v, const std::string& name, const std::string& text8, bool wide) {
  const std::string n = name + '\0';
  Be(v, uint32_t(n.size()));
  v.insert(v.end(), n.begin(), n.end());
  if (wide) {
    Be(v, uint32_t(-int32_t(text8.size())));
    for (const char c : text8) v.push_back(uint8_t(c)), v.push_back(0);
  } else {
    Be(v, uint32_t(text8.size()));
    v.insert(v.end(), text8.begin(), text8.end());
  }
}

static bool Contains(const std::vector<uint8_t>& d, const std::string& s) {
  const std::vector<uint8_t> n(s.begin(), s.end());
  return std::search(d.begin(), d.end(), n.begin(), n.end()) != d.end();
}


static std::string Hex(const Sha1Digest& d) {
  std::string out;
  char b[3];
  for (uint8_t x : d) std::snprintf(b, sizeof b, "%02x", x), out += b;
  return out;
}

static std::string Sha1Of(const std::string& s) { return Hex(Sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size())); }

static void TestSha1() {
  CHECK(Sha1Of("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  CHECK(Sha1Of("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
  CHECK(Sha1Of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
  CHECK(Sha1Of(std::string(1000000, 'a')) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
  // The padding boundaries (55 and 56 bytes need one and two final blocks).
  CHECK(Sha1Of(std::string(55, 'a')) == "c1c8bbdc22796e28c0e15163d20899b65621d65a");
  CHECK(Sha1Of(std::string(56, 'a')) == "c2db330f6083854c99d4b5bfb6e8f29f201be699");
  CHECK(Sha1Of(std::string(64, 'a')) == "0098ba824b5c16427bd7a1122a5a442a25ec644d");
}

static void TestServed() {
  const std::vector<uint8_t> blob = {1, 2, 3, 4, 5, 6, 7, 8};
  CHECK(!ServedHash(blob.data(), blob.size()));
  RegisterServed(blob);
  RegisterServed(blob);
  const auto h = ServedHash(blob.data(), blob.size());
  CHECK(h && *h == Sha1(blob.data(), blob.size()));
  std::vector<uint8_t> other = blob;
  other[3] ^= 1;  // same length, different bytes: not ours
  CHECK(!ServedHash(other.data(), other.size()));
  CHECK(!ServedHash(blob.data(), blob.size() - 1));
}

int main() {
  TestSha1();
  TestServed();
  // One 8-bit C1Game file, one UTF-16 Engine file, one file no rule names; CRLF and LF lines.
  std::vector<uint8_t> in;
  Be(in, 6);
  const std::string c1 =
      "[FE]\r\nAny=Any\r\nNetwork_Lan=System Link\r\nNetwork_Live=LIVE\r\n[Toggle]\r\nNetwork_Lan=System Link\r\n"
      "Network_Type=Xbox LIVE\r\n[StoryMode]\r\nOption4=Join COOP\r\nOption5=Leaderboard\r\n[Other]\r\nNetwork_Lan=System Link\r\n";
  AddFile(in, "..\\C1Game\\Localization\\INT\\C1Game.INT", c1, false);
  AddFile(in, "..\\Engine\\Localization\\INT\\Engine.int", "[Errors]\nConnectionFailed=Connection failed\nNetAlready=Already networking\n", true);
  AddFile(in, "..\\C1Game\\Localization\\INT\\Core.int", "[FE]\nNetwork_Lan=System Link\n", false);

  const auto out = Apply("INT", in);
  CHECK(out.has_value());
  if (!out) return 1;
  // matched: FE x2, Toggle x2, StoryMode.Option4, Engine ConnectionFailed = 6; the other INT rules found nothing
  CHECK(out->applied == 6);
  CHECK(out->missing > 0);
  CHECK(Contains(out->data, "Network_Lan=LAN\r\nNetwork_Live=Online\r\n"));
  CHECK(Contains(out->data, "Option4=Join Co-op (LAN)\r\nOption5=Leaderboard"));
  CHECK(Contains(out->data, "[Other]\r\nNetwork_Lan=System Link"));  // other sections keep their text
  CHECK(Contains(out->data, "[FE]\nNetwork_Lan=System Link"));        // a file no rule names is untouched
  // the UTF-16 file: the length is characters, negative, and the new text is there
  const std::string want = "ConnectionFailed=Host not found\n";
  std::string wide;
  for (const char c : want) wide += c, wide += '\0';
  CHECK(Contains(out->data, wide));
  // the container still parses end to end, and applying again changes nothing
  const auto again = Apply("INT", out->data);
  CHECK(again.has_value() && again->applied == 0);
  CHECK(again && again->data == out->data);
  // other languages' rules do not touch it
  const auto de = Apply("DEU", in);
  CHECK(de.has_value() && de->applied == 0);
  CHECK(de && de->data == in);

  // not the container: nothing back (truncated, trailing bytes, empty, bad length)
  std::vector<uint8_t> cut(in.begin(), in.end() - 5);
  CHECK(!Apply("INT", cut).has_value());
  std::vector<uint8_t> extra = in;
  extra.push_back(0);  // a stray byte after the last file reads as the start of another: too short
  CHECK(!Apply("INT", extra).has_value());
  CHECK(!Apply("INT", {}).has_value());
  CHECK(!Apply("INT", std::vector<uint8_t>{0, 0, 0, 1, 0xFF, 0xFF, 0xFF, 0xFF}).has_value());

  // a changed shipped value is left alone (a rule needs the exact text)
  std::vector<uint8_t> changed;
  Be(changed, 2);
  AddFile(changed, "C1Game.INT", "[FE]\nNetwork_Lan=System Link!\n", false);
  const auto ch = Apply("INT", changed);
  CHECK(ch.has_value() && ch->applied == 0 && ch->data == changed);

  // Latin-1 text in a rule (German) lands as one byte per character in an 8-bit file
  std::vector<uint8_t> de_in;
  Be(de_in, 2);
  AddFile(de_in, "..\\C1Game\\Localization\\DEU\\C1Game.DEU", "[Leaderboard]\nRefreshing=Aktualisieren ...\n", false);
  const auto de2 = Apply("DEU", de_in);
  CHECK(de2.has_value() && de2->applied == 1);
  CHECK(de2 && Contains(de2->data, "Refreshing=Suche l\xE4uft ..."));

  CHECK(std::string(AddressRowLabel("INT")) == "Join by address...");
  CHECK(std::string(AddressRowLabel("FRA")) != AddressRowLabel("INT"));

  // Real game files (not run in CI): every rule of the language must apply.
  if (const char* dir = std::getenv("COOP_TEXT_GAME_DIR")) {
    for (const char* lang : {"INT", "DEU", "FRA"}) {
      std::ifstream f(std::string(dir) + "/C1Game/Localization/Coalesced." + lang, std::ios::binary);
      const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      const auto r = Apply(lang, data);
      CHECK(r.has_value());
      if (!r) continue;
      std::printf("%s: %zu -> %zu bytes, %d applied, %d missing\n", lang, data.size(), r->data.size(), r->applied,
                  r->missing);
      CHECK(r->missing == 0);
      const auto r2 = Apply(lang, r->data);
      CHECK(r2 && r2->applied == 0);
    }
  }
  if (g_fail) return 1;
  std::printf("coop_text_test: ok\n");
  return 0;
}
