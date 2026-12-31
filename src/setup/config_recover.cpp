// See config_recover.h.
//
// This file parses with toml++'s exceptions off, so a bad file is a return value here. (The catch blocks elsewhere
// can't be relied on in every Linux build.)
#define TOML_EXCEPTIONS 0
#include <toml++/toml.hpp>

#include <fstream>

#include <rex/logging.h>

#include "../path_utf8.h"
#include "config_recover.h"

namespace bots::setup {

void CheckConfig(std::filesystem::path& config_path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(config_path, ec)) return;
  unsigned line = 0;
  std::string why;
  {
    std::ifstream in(config_path, std::ios::binary);
    if (!in) return;
    const toml::parse_result result = toml::parse(in, bots::PathUtf8(config_path));
    if (result) return;
    line = result.error().source().begin.line;
    why = result.error().description();
  }
  const std::filesystem::path kept = MoveAside(config_path);
  g_bad_config_message = BadConfigMessage(line, kept.empty() ? std::string() : bots::PathUtf8(kept.filename()));
  REXLOG_WARN("setup: {} unreadable (line {}: {}); {}", bots::PathUtf8(config_path), line, why,
              kept.empty() ? "it could not be renamed and is left alone" : "kept as " + bots::PathUtf8(kept.filename()));
  if (kept.empty()) config_path += ".new";
}

}  // namespace bots::setup
