// Workarounds the dynamic-rendering shim (dr_shim.h) applies for AMD's last driver for GCN 1 cards (GitHub #64).
//
// That driver (2.0.188, Vulkan 1.2.178, 2021) crashes in its shader compiler (amdvlk64.dll, a null read at +0x40)
// on depth-only pipelines: a fragment shader, a color attachment, and every color write mask 0, with depth writes on.
// All seven crashed threads in the reporter's three complete dumps were creating exactly that kind of pipeline,
// and a run that created pipelines one at a time (no worker threads) still crashed on the first such pipeline of a
// level. So the shim gives those pipelines one color attachment with a blend that leaves its value unchanged
// (dst * 1 + src * 0), which keeps the fragment shader's color export.
//
// Creating pipelines one at a time (a lock around the driver call) was the first theory; it stays as an opt-in
// switch for tests only.
//
// Header-only and free of Vulkan headers so tests/dr_shim_policy_test.cpp can check it on its own.
#pragma once

#include <cstdint>

namespace bots::gfx::vk::drshim {

// VkDriverId values (Vulkan 1.2 core): the proprietary AMD driver, and AMDVLK, its open-source twin (same compiler).
inline constexpr uint32_t kDriverIdAmdProprietary = 1;
inline constexpr uint32_t kDriverIdAmdOpenSource = 2;

constexpr bool IsAmd(uint32_t driver_id) {
  return driver_id == kDriverIdAmdProprietary || driver_id == kDriverIdAmdOpenSource;
}

// `env` "1" forces a switch on, "0" off; unset or empty keeps the default.
constexpr bool EnvSwitch(const char* env, bool fallback) {
  if (env && env[0] == '1') return true;
  if (env && env[0] == '0') return false;
  return fallback;
}

// BOTS_GFX_KEEP_COLOR_EXPORT: on by default on AMD's drivers.
constexpr bool KeepColorExport(uint32_t driver_id, const char* env) { return EnvSwitch(env, IsAmd(driver_id)); }

// BOTS_GFX_SERIAL_COMPILES: off by default (tests only).
constexpr bool SerialCompiles(uint32_t /*driver_id*/, const char* env) { return EnvSwitch(env, false); }

// Pixel-kill in translated fragment shaders: OpDemoteToHelperInvocation (VK_EXT_shader_demote_to_helper_invocation)
// or the translator's fallback (a kill flag and OpKill at the end). AMD's GCN 1 driver crashes compiling demote: the
// first warm-up pipelines whose fragment shader uses it are the ones it dies on (entries 21-24 of 2,280, the
// reporter's crash at 22), and every crash dump shows such a pipeline. So on AMD's drivers without dynamic rendering
// (the 2021 driver line) demote is off. BOTS_GFX_DEMOTE=0/1 overrides; the device must still support it for 1.
constexpr bool UseDemote(uint32_t driver_id, bool dynamic_rendering, bool supported, const char* env) {
  if (!supported) return false;
  return EnvSwitch(env, !(IsAmd(driver_id) && !dynamic_rendering));
}

// One OpKill per translated fragment shader (BOTS_GFX_SINGLE_KILL), used with the kill-flag fallback above (no effect
// with demote). AMD's GCN 1 driver also crashes (GitHub #64; reproduced offline with AMD's shader compiler, 458 of 575
// shaders) on a fragment shader with two reachable conditional OpKill sites: the kill flag's OpKill and the Xenos alpha
// test's. With this on, the alpha test only sets the flag too, and the one flag-guarded OpKill ends main. The
// translator skips shaders that write gl_FragDepth (they fail the other way) and those with early depth tests, so
// every other shader keeps its SPIR-V. On by default for the same drivers as the demote switch; 0/1 overrides.
constexpr bool UseSingleKill(uint32_t driver_id, bool dynamic_rendering, const char* env) {
  return EnvSwitch(env, IsAmd(driver_id) && !dynamic_rendering);
}

// Sample-rate shading in translated fragment shaders. With it, the translator gives every fragment shader that
// writes render target 0 without early depth tests (in this game: the alpha-tested ones) a gl_SampleMask output for
// alpha-to-coverage. AMD's GCN 1 driver crashes compiling such a shader when it doesn't also write gl_FragDepth:
// with every pipeline created on one thread (GitHub #64, test4) it still died on the first one, and with
// depth-only pipelines skipped (test5) it died on the same fragment shaders in color pipelines. The title screen's
// shaders either have early depth tests (no SampleMask) or write FragDepth, and build fine. So on AMD's drivers
// without dynamic rendering it is off; the game renders with 1 sample. BOTS_GFX_SAMPLE_SHADING=0/1 overrides;
// never on when the device lacks it.
constexpr bool UseSampleRateShading(uint32_t driver_id, bool dynamic_rendering, bool supported, const char* env) {
  if (!supported) return false;
  return EnvSwitch(env, !(IsAmd(driver_id) && !dynamic_rendering));
}

// Color formats whose blending every Vulkan driver must support (the spec's required format table): R8_UNORM,
// R8G8_UNORM, R8G8B8A8_UNORM, B8G8R8A8_UNORM, A2B10G10R10_UNORM_PACK32, R16_SFLOAT, R16G16_SFLOAT,
// R16G16B16A16_SFLOAT. Only these get the unchanged-value blend; other formats are left alone.
constexpr bool Blendable(uint32_t format) {
  switch (format) {
    case 9: case 16: case 37: case 44: case 64: case 76: case 83: case 97: return true;
    default: return false;
  }
}

// For a pipeline with `count` color attachments (write masks, VkFormat values; 0 = VK_FORMAT_UNDEFINED): the
// attachment to give the unchanged-value blend, or -1 to leave the pipeline alone. Only depth-only pipelines qualify:
// a fragment shader, no logic op (it replaces blending), every write mask 0, and an attachment with a blendable
// format (the first one is chosen).
constexpr int KeepExportAttachment(bool fragment, bool logic_op, const uint32_t* masks, const uint32_t* formats,
                                   uint32_t count) {
  if (!fragment || logic_op) return -1;
  int first = -1;
  for (uint32_t i = 0; i < count; ++i) {
    if (masks[i] != 0) return -1;
    if (first < 0 && Blendable(formats[i])) first = int(i);
  }
  return first;
}

}  // namespace bots::gfx::vk::drshim
