// The God rays setting (bots.toml key `god_rays`, also `--god_rays=off`): auto, on or off. Automatic turns the effect on
// for dedicated graphics cards and Apple GPUs and off for other integrated GPUs, where the mask pass is a visible
// share of the frame (PR #65, decided 2026-12-07). The renderer resolves it every frame (cheap); the launcher shows
// what automatic means on this machine from a one-word hint file the renderer leaves (gpu_class.txt). Plain C++ so
// tests/god_rays_choice_test.cpp can run it alone.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace bots::setup {

enum class GpuKind {
  kUnknown,     // not seen yet (no renderer has run on this machine), or a device type we don't recognize
  kDiscrete,    // VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
  kIntegrated,  // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU that isn't Apple's: Intel, AMD APUs, the Steam Deck
  kApple,       // an Apple GPU (they report integrated; unified memory, M-series)
  kOther,       // virtual or software (CPU) devices
};

constexpr uint32_t kVendorApple = 0x106B;

// From VkPhysicalDeviceProperties::deviceType (0 other, 1 integrated, 2 discrete, 3 virtual, 4 cpu) and vendorID.
inline GpuKind ClassifyGpu(uint32_t device_type, uint32_t vendor_id) {
  if (device_type == 2) return GpuKind::kDiscrete;
  if (device_type == 1) return vendor_id == kVendorApple ? GpuKind::kApple : GpuKind::kIntegrated;
  if (device_type == 3 || device_type == 4) return GpuKind::kOther;
  return GpuKind::kUnknown;
}

inline const char* GpuKindName(GpuKind k) {
  switch (k) {
    case GpuKind::kDiscrete: return "discrete";
    case GpuKind::kIntegrated: return "integrated";
    case GpuKind::kApple: return "apple";
    case GpuKind::kOther: return "other";
    default: return "unknown";
  }
}

inline GpuKind ParseGpuKind(std::string_view text) {
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.remove_suffix(1);
  for (GpuKind k : {GpuKind::kDiscrete, GpuKind::kIntegrated, GpuKind::kApple, GpuKind::kOther})
    if (text == GpuKindName(k)) return k;
  return GpuKind::kUnknown;
}

// What automatic means on this kind of GPU. An unknown GPU is off: the effect is the costly part of the frame on weak
// hardware, so the safe default is the cheap one (the renderer always knows its own GPU; only the launcher can be unsure).
inline bool AutoGodRays(GpuKind k) { return k == GpuKind::kDiscrete || k == GpuKind::kApple; }

struct GodRaysResolved {
  bool on = false;
  bool automatic = false;
};

// The setting's text: "on" / "off"; anything else is automatic ("auto", an empty or mistyped value). The bool
// spellings ("true", "false", "1", "0") count as the player's explicit choice.
inline GodRaysResolved ResolveGodRays(std::string_view setting, GpuKind gpu) {
  if (setting == "on" || setting == "true" || setting == "1") return {true, false};
  if (setting == "off" || setting == "false" || setting == "0") return {false, false};
  return {AutoGodRays(gpu), true};
}

// The launcher's label for the automatic choice.
inline std::string AutoGodRaysLabel(GpuKind k) {
  switch (k) {
    case GpuKind::kDiscrete: return "Automatic (on: dedicated graphics card)";
    case GpuKind::kApple: return "Automatic (on: Apple graphics)";
    case GpuKind::kIntegrated: return "Automatic (off: integrated graphics)";
    case GpuKind::kOther: return "Automatic (off: software or virtual graphics)";
    default: return "Automatic (on with a dedicated card, off with integrated graphics)";
  }
}

// The renderer's log line, once and again when the setting changes: "god rays: auto -> on (gpu type discrete)".
inline std::string GodRaysLogLine(std::string_view setting, const GodRaysResolved& r, GpuKind gpu) {
  std::string s = "god rays: ";
  s += r.automatic ? std::string("auto -> ") : std::string(setting) + " -> ";
  s += r.on ? "on" : "off";
  s += std::string(" (gpu type ") + GpuKindName(gpu) + ")";
  return s;
}

}  // namespace bots::setup
