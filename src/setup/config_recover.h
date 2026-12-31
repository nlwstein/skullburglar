// A bots.toml that doesn't parse (B-409): the file is moved aside, never overwritten, and the game starts with the
// default settings. CheckConfig (config_recover.cpp) does the parsing; MoveAside and the message are here so they can
// be tested without toml++.
#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace bots::setup {

// Renames `file` to the first free name of <file>.bad, <file>.bad-2, ... so an earlier bad copy is kept too. Returns
// the new path, or an empty one when it couldn't be moved (read-only folder).
inline std::filesystem::path MoveAside(const std::filesystem::path& file) {
  for (int n = 1; n <= 1000; ++n) {
    std::filesystem::path kept = file;
    kept += n == 1 ? std::string(".bad") : ".bad-" + std::to_string(n);
    std::error_code ec;
    if (std::filesystem::exists(kept, ec) || ec) continue;
    std::filesystem::rename(file, kept, ec);
    return ec ? std::filesystem::path() : kept;
  }
  return {};
}

// What the player is told. `kept` is the file name the bad file now has, empty when it couldn't be moved.
inline std::string BadConfigMessage(unsigned line, const std::string& kept) {
  std::string text = "Your settings file (bots.toml) has a mistake";
  if (line) text += " on line " + std::to_string(line);
  text += ", so the game started with the default settings. ";
  if (kept.empty()) return text + "The file was left as it is; fix or remove it to get your settings back.";
  return text + "Your file was not deleted: it is now " + kept + " in the same folder.";
}

// The message for this run, empty when bots.toml was fine. Set by CheckConfig, read by the launcher and the game.
inline std::string g_bad_config_message;

// Moves a bots.toml that didn't parse aside and sets g_bad_config_message. False when it couldn't be moved.
bool KeepBadConfig(const std::filesystem::path& config_path, unsigned line, const std::string& why);

// Call before anything reads bots.toml. A file that doesn't parse goes through KeepBadConfig; if it can't be moved,
// `config_path` is changed to <file>.new so nothing reads or overwrites the player's file.
void CheckConfig(std::filesystem::path& config_path);

}  // namespace bots::setup
