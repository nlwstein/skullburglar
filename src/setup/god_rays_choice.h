// The God rays setting (bots.toml key `god_rays`, also `--god_rays=off`): on or off, on by default on every GPU (PR #65).
// It is a string, not a bool, because the SDK reads any bool text but "true", "1" and "yes" as false: here only a clear
// "off" turns the effect off, and anything else ("auto" from test builds, an empty or mistyped value) is on. Plain C++ so
// tests/god_rays_choice_test.cpp can run it alone.
#pragma once

#include <cctype>
#include <string_view>

namespace bots::setup {

inline bool GodRaysOn(std::string_view setting) {
  while (!setting.empty() && std::isspace(static_cast<unsigned char>(setting.front()))) setting.remove_prefix(1);
  while (!setting.empty() && std::isspace(static_cast<unsigned char>(setting.back()))) setting.remove_suffix(1);
  const auto is = [&](std::string_view word) {
    if (setting.size() != word.size()) return false;
    for (size_t i = 0; i < word.size(); ++i)
      if (std::tolower(static_cast<unsigned char>(setting[i])) != word[i]) return false;
    return true;
  };
  return !(is("off") || is("false") || is("0") || is("no"));
}

}  // namespace bots::setup
