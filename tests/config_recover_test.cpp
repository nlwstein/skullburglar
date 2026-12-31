// A bots.toml that doesn't parse is moved aside, never overwritten (B-409):
//   c++ -std=c++20 -I src tests/config_recover_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "setup/config_recover.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

namespace fs = std::filesystem;
using namespace bots::setup;

static void Write(const fs::path& p, const std::string& text) { std::ofstream(p, std::ios::binary) << text; }
static std::string Read(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}

int main() {
  const fs::path dir = fs::temp_directory_path() / "bots_config_recover_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path file = dir / "bots.toml";

  // Each bad file keeps its bytes under its own name; an earlier copy is never replaced.
  Write(file, "first");
  CHECK(MoveAside(file) == dir / "bots.toml.bad");
  CHECK(!fs::exists(file) && Read(dir / "bots.toml.bad") == "first");
  Write(file, "second");
  CHECK(MoveAside(file) == dir / "bots.toml.bad-2");
  CHECK(Read(dir / "bots.toml.bad") == "first" && Read(dir / "bots.toml.bad-2") == "second");
  // Nothing to move.
  CHECK(MoveAside(dir / "missing.toml").empty());

  const std::string moved = BadConfigMessage(3, "bots.toml.bad");
  CHECK(moved.find("line 3") != std::string::npos && moved.find("bots.toml.bad") != std::string::npos);
  CHECK(BadConfigMessage(0, "").find("line") == std::string::npos);
  CHECK(BadConfigMessage(0, "").find("left as it is") != std::string::npos);

  fs::remove_all(dir);
  if (failures) return 1;
  std::printf("config_recover_test: ok\n");
  return 0;
}
