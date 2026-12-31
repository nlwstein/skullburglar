// c++ -std=c++20 -Wall -Werror -I src tests/game_check_test.cpp -o /tmp/t && /tmp/t
// The game files check (src/setup/game_check.h) with made-up files: no game data.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "setup/game_check.h"
#include "setup/game_location.h"
#include "setup/game_manifest.h"
#include "setup/game_swap.h"

using namespace bots::setup;
namespace fs = std::filesystem;

namespace {

int failures = 0;
#define CHECK(x)                                                   \
  do {                                                             \
    if (!(x)) std::printf("FAIL line %d: %s\n", __LINE__, #x), ++failures; \
  } while (0)

std::string Pattern(size_t n, int seed = 7) {
  std::string s(n, '\0');
  for (size_t i = 0; i < n; ++i) s[i] = char((i * 31 + seed) & 0xff);
  return s;
}

uint64_t Hash(const std::string& s, size_t chunk = 0) {
  FileHasher h;
  if (!chunk) chunk = s.size() ? s.size() : 1;
  for (size_t at = 0; at < s.size(); at += chunk) h.Update(s.data() + at, std::min(chunk, s.size() - at));
  return h.Final();
}

// A XEX2 header with an execution info block, followed by `body`.
std::string Xex(const XexIdentity& id, const std::string& body) {
  std::string s;
  auto be = [&s](uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) s += char(v >> shift);
  };
  be(0x58455832), be(0), be(0x100), be(0), be(0), be(1);  // magic, flags, header size, reserved, security, 1 header
  be(0x00040006), be(0x20);                               // execution info at 0x20
  be(id.media_id), be(id.version), be(id.base_version), be(id.title_id);
  return s + body;
}

void Write(const fs::path& p, const std::string& s) {
  fs::create_directories(p.parent_path());
  std::ofstream(p, std::ios::binary) << s;
}

const XexIdentity kDisc{0x11111111, 1, 1, 0x5451083B};
const XexIdentity kOther{0x22222222, 1, 1, 0x5451083B};

struct Made {
  std::vector<std::string> names{"default.xex", "C1Game/CookedXenon/A.xxx", "C1Game/CookedXenon/B.xxx",
                                 "C1Game/Movies/C.bik", "C1Game/empty.txt"};
  std::vector<std::string> data{Xex(kDisc, Pattern(5000)), Pattern(3 << 20, 1), Pattern(100000, 2), Pattern(33, 3), ""};
  std::vector<GameFile> files;
  GameManifest manifest;
  Made() {
    for (size_t i = 0; i < names.size(); ++i) files.push_back({names[i].c_str(), data[i].size(), Hash(data[i])});
    manifest = {files.data(), files.size(), kDisc};
  }
  fs::path Install(const fs::path& dir) const {
    fs::remove_all(dir);
    for (size_t i = 0; i < names.size(); ++i) Write(dir / names[i], data[i]);
    return dir;
  }
};

CheckReport Scan(const fs::path& dir, const Made& made) {
  CheckProgress progress;
  return ScanGameFiles(dir, made.manifest, progress);
}

using Names = std::vector<std::string>;

}  // namespace

int main() {
  // XXH64 against the reference implementation's values (python xxhash), whole and in odd-sized pieces.
  const std::pair<size_t, uint64_t> vectors[] = {
      {0, 0xef46db3751d8e999ull},   {1, 0xa96c7f0ce858bbb7ull},    {3, 0x56e6957632a487f9ull},
      {4, 0xc60d15b1e3ff8f04ull},   {7, 0xafbefc3d6c6f9a8eull},    {8, 0x3da5c7aa269683e0ull},
      {31, 0x4a74f3a1a39ad4a1ull},  {32, 0x8d57d6a4671cc43dull},   {33, 0x62c9fd21ed857664ull},
      {63, 0x5c320a0d2707057full},  {64, 0x7bbabbc45729d17eull},   {100, 0xefa0ad2d3e70c151ull},
      {1000, 0x99594f4828043d35ull}, {100003, 0xc333c0bff6f9efdbull}};
  for (const auto& [n, want] : vectors)
    for (size_t chunk : {size_t(0), size_t(1), size_t(13), size_t(32), size_t(4096)}) CHECK(Hash(Pattern(n), chunk) == want);

  const fs::path root = fs::temp_directory_path() / "game_check_test";
  fs::remove_all(root);
  const Made made;

  {  // the XEX header's execution info
    const std::string x = Xex(kDisc, "");
    CHECK(ReadXexIdentity(reinterpret_cast<const uint8_t*>(x.data()), x.size()) == kDisc);
    CHECK(ReadXexIdentity(reinterpret_cast<const uint8_t*>(x.data()), 30) == XexIdentity{});
    CHECK(ReadXexIdentity(reinterpret_cast<const uint8_t*>("junk"), 4) == XexIdentity{});
  }
  {  // good, with extra files
    const fs::path dir = made.Install(root / "good");
    Write(dir / "my disc.iso", "not the game's");
    Write(dir / "$SystemUpdate/su.bin", "x");
    const CheckReport r = Scan(dir, made);
    CHECK(r.verdict == CheckVerdict::kGood);
    CHECK(r.Bad() == 0 && r.files == 5);
    CHECK(CheckHeadline(r) == "All 5 game files are good.");
    CHECK(CheckAdvice(r, false).empty());
  }
  {  // names are matched without case
    const fs::path dir = made.Install(root / "case");
    fs::rename(dir / "C1Game/Movies/C.bik", dir / "C1Game/Movies/c.BIK");
    CHECK(Scan(dir, made).verdict == CheckVerdict::kGood);
  }
  {  // wrong size (truncated), wrong contents, missing
    const fs::path dir = made.Install(root / "bad");
    Write(dir / made.names[1], made.data[1].substr(0, 1000));
    std::string flipped = made.data[2];
    flipped[5000] ^= 1;
    Write(dir / made.names[2], flipped);
    fs::remove(dir / made.names[3]);
    const CheckReport r = Scan(dir, made);
    CHECK(r.verdict == CheckVerdict::kBad);
    CHECK(r.damaged == Names({made.names[1], made.names[2]}));
    CHECK(r.missing == Names({made.names[3]}));
    CHECK(CheckHeadline(r) == "3 game files are damaged or missing.");
    CHECK(CheckNames(r, 8) == Names({"Damaged: " + made.names[1], "Damaged: " + made.names[2], "Missing: " + made.names[3]}));
    CHECK(CheckNames(r, 2) == Names({"Damaged: " + made.names[1], "... and 2 more (the log lists them all)."}));
    CHECK(CheckAdvice(r, false) == "Use Reinstall from a disc image to fix this.");
    CHECK(CheckAdvice(r, true).find("disc image may be damaged") != std::string::npos);
  }
  {  // one missing file only
    const fs::path dir = made.Install(root / "missing");
    fs::remove(dir / made.names[3]);
    CHECK(CheckHeadline(Scan(dir, made)) == "1 game file is missing.");
  }
  {  // unreadable: a link to nothing (works as root too, unlike a permission bit)
    const fs::path dir = made.Install(root / "unreadable");
    fs::remove(dir / made.names[2]);
    std::error_code ec;
    fs::create_symlink(dir / "nowhere", dir / made.names[2], ec);
    if (!ec) {
      const CheckReport r = Scan(dir, made);
      CHECK(r.verdict == CheckVerdict::kBad);
      CHECK(r.damaged == Names({made.names[2]}));
    }
  }
  {  // another version of the disc: its own default.xex, some files the same, some not: never "damaged"
    const fs::path dir = made.Install(root / "other");
    Write(dir / "default.xex", Xex(kOther, Pattern(5000, 9)));
    Write(dir / made.names[1], Pattern(2 << 20, 11));
    const CheckReport r = Scan(dir, made);
    CHECK(r.verdict == CheckVerdict::kUnknownVersion);
    CHECK(r.Bad() == 0);
    CHECK(CheckHeadline(r).starts_with("Can't check this version"));
    CHECK(CheckAdvice(r, true).empty() && CheckNames(r, 8).empty());
    fs::remove(dir / made.names[3]);
    CHECK(Scan(dir, made).verdict == CheckVerdict::kUnknownVersion);
    // a xex that isn't readable as one is no better: unknown, not damaged
    Write(dir / "default.xex", "garbage");
    CHECK(Scan(dir, made).verdict == CheckVerdict::kUnknownVersion);
  }
  {  // the supported disc with a damaged default.xex: it still names the disc
    const fs::path dir = made.Install(root / "xex");
    std::string x = made.data[0];
    x.back() ^= 1;
    Write(dir / "default.xex", x);
    CheckReport r = Scan(dir, made);
    CHECK(r.verdict == CheckVerdict::kBad);
    CHECK(r.damaged == Names({"default.xex"}));
    Write(dir / "default.xex", made.data[0].substr(0, 100));  // truncated: the header survives
    CHECK(Scan(dir, made).verdict == CheckVerdict::kBad);
    Write(dir / "default.xex", "");  // nothing left to name the disc, but every other file matches
    r = Scan(dir, made);
    CHECK(r.verdict == CheckVerdict::kBad);
    CHECK(r.damaged == Names({"default.xex"}));
  }
  {  // cancel
    const fs::path dir = made.Install(root / "cancel");
    CheckProgress progress;
    progress.cancel = true;
    const CheckReport r = ScanGameFiles(dir, made.manifest, progress);
    CHECK(r.verdict == CheckVerdict::kCancelled);
    CHECK(r.Bad() == 0 && CheckHeadline(r) == "Check cancelled.");
  }
  {  // progress ends at the list's total, whatever is on disk
    const fs::path dir = made.Install(root / "progress");
    fs::remove(dir / made.names[1]);
    CheckProgress progress;
    ScanGameFiles(dir, made.manifest, progress);
    CHECK(progress.bytes_done == progress.bytes_total);
  }
  {  // hashed while copying: the same verdict as reading the copy
    const fs::path src = made.Install(root / "src");
    std::string flipped = made.data[2];
    flipped[0] ^= 1;
    Write(src / made.names[2], flipped);
    ExtractProgress progress;
    const ExtractResult result = CopyGameFiles(
        src, root / "copied" / "game", progress, [](const fs::path&) { return true; }, {});
    CHECK(result.ok);
    const CheckReport r = Evaluate(made.manifest, progress.facts, progress.xex);
    CHECK(progress.xex == kDisc);
    CHECK(r.verdict == CheckVerdict::kBad);
    CHECK(r.damaged == Names({made.names[2]}) && r.missing.empty());
    CHECK(r.damaged == Scan(root / "copied" / "game", made).damaged);
  }
  {  // a damaged source is held back: what was installed stays until the player says otherwise
    const fs::path src = made.Install(root / "held-src");
    Write(src / made.names[2], made.data[2] + "x");
    const fs::path dest = root / "held" / "game";
    Write(dest / made.names[2], "the old install");
    const JudgeFn judge = [&made](const FileFacts& f, const XexIdentity& x) {
      return Evaluate(made.manifest, f, x).verdict != CheckVerdict::kBad;
    };
    const auto is_game = [](const fs::path&) { return true; };
    auto Read = [](const fs::path& p) {
      std::ifstream in(p, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(in), {});
    };
    ExtractProgress progress;
    ExtractResult r = CopyGameFiles(src, dest, progress, is_game, {}, {}, judge);
    CHECK(r.held && !r.ok && r.error.empty());
    CHECK(Read(dest / made.names[2]) == "the old install");
    CHECK(fs::is_directory(PartialDir(dest)));
    DiscardHeldFiles(dest);  // declined
    CHECK(!fs::exists(PartialDir(dest)) && Read(dest / made.names[2]) == "the old install");
    std::string error;
    CHECK(!InstallHeldFiles(dest, error) && !error.empty());

    ExtractProgress again;
    CHECK(CopyGameFiles(src, dest, again, is_game, {}, {}, judge).held);
    error.clear();
    CHECK(InstallHeldFiles(dest, error));  // "Install anyway"
    CHECK(Read(dest / made.names[2]) == made.data[2] + "x");
    CHECK(!fs::exists(PartialDir(dest)));

    // another version of the disc installs as before
    Write(src / "default.xex", Xex(kOther, Pattern(5000, 9)));
    ExtractProgress other;
    CHECK(CopyGameFiles(src, root / "other-held" / "game", other, is_game, {}, {}, judge).ok);
  }
  {  // the read-back: what the drive kept against what was written
    const fs::path src = made.Install(root / "back-src");
    ExtractProgress progress;
    progress.read_back = true;
    CHECK(CopyGameFiles(src, root / "back" / "game", progress, [](const fs::path&) { return true; }, {}).ok);
    std::atomic<uint64_t> done{0};
    std::atomic<bool> cancel{false};
    CHECK(ReadBack(root / "back" / "game", progress.facts, done, cancel).empty());
    uint64_t total = 0;
    for (const auto& d : made.data) total += d.size();
    CHECK(done == total);
    std::string flipped = made.data[1];
    flipped[123456] ^= 1;
    Write(root / "back" / "game" / made.names[1], flipped);
    fs::remove(root / "back" / "game" / made.names[3]);
    const auto bad = ReadBack(root / "back" / "game", progress.facts, done, cancel);
    CHECK(bad == Names({CheckKey(made.names[1]), CheckKey(made.names[3])}));
    progress.cancel = false;
    CHECK(ReadBackError(root / "back" / "game", progress).find("2 files read back differently") == 0);
  }
  {  // the committed list: the supported disc's, every name once, default.xex in it
    CHECK(kGameManifest.count > 700);
    CHECK(kGameManifest.xex.title_id == 0x5451083B);
    std::set<std::string> names;
    bool xex = false;
    for (size_t i = 0; i < kGameManifest.count; ++i) {
      const std::string key = CheckKey(kGameManifest.files[i].path);
      CHECK(names.insert(key).second);
      xex = xex || key == "default.xex";
    }
    CHECK(xex);
  }

  fs::remove_all(root);
  if (failures) return std::printf("%d failures\n", failures), 1;
  std::puts("game_check_test: ok");
}
