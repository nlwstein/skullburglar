#pragma once

#include <cstdint>
#include <string_view>

namespace bots {

enum class MotionBlurMode : uint32_t { kOff, kClassic, kEnhanced };

constexpr MotionBlurMode ParseMotionBlur(std::string_view value) {
  if (value == "classic" || value == "true" || value == "1" || value == "on") return MotionBlurMode::kClassic;
  if (value == "enhanced") return MotionBlurMode::kEnhanced;
  return MotionBlurMode::kOff;
}

constexpr const char* MotionBlurName(MotionBlurMode mode) {
  switch (mode) {
    case MotionBlurMode::kOff: return "off";
    case MotionBlurMode::kEnhanced: return "enhanced";
    default: return "classic";
  }
}

}  // namespace bots
