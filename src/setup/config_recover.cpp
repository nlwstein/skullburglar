// See config_recover.h.
#include <toml++/toml.hpp>

#include <fstream>

#include <rex/logging.h>

#include "../path_utf8.h"
#include "config_recover.h"

namespace bots::setup {

void CheckConfig(std::filesystem::path& config_path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(config_path, ec)) return;
  try {
    std::ifstream in(config_path, std::ios::binary);
    if (!in) return;
    toml::parse(in, bots::PathUtf8(config_path));
  } catch (const toml::parse_error& err) {
    // The stream is closed here (Windows can't rename an open file).
    if (!KeepBadConfig(config_path, err.source().begin.line, std::string(err.description()))) config_path += ".new";
  }
}

bool KeepBadConfig(const std::filesystem::path& config_path, unsigned line, const std::string& why) {
  const std::filesystem::path kept = MoveAside(config_path);
  g_bad_config_message = BadConfigMessage(line, kept.empty() ? std::string() : bots::PathUtf8(kept.filename()));
  REXLOG_WARN("setup: {} unreadable (line {}: {}); {}", bots::PathUtf8(config_path), line, why,
              kept.empty() ? "it could not be renamed and is left alone" : "kept as " + bots::PathUtf8(kept.filename()));
  return !kept.empty();
}

}  // namespace bots::setup
