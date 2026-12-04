// When the dynamic-rendering shim (dr_shim.h) creates graphics pipelines one at a time (GitHub #64).
//
// AMD's last Windows driver for GCN 1 cards (2.0.188, Vulkan 1.2.178, 2021) crashes inside its shader compiler
// (amdvlk64.dll, a null read) when several threads create pipelines that share one VkShaderModule at the same time.
// Every crash dump from that driver shows four pipeline workers in vkCreateGraphicsPipelines with the same vertex
// shader module, two pairs of them with the same fragment module too, and two of them crashing in the same
// millisecond. Sharing a module between concurrent pipeline creations is valid Vulkan (shader modules need no
// external synchronization), so this is a driver bug; the shim, which only runs on drivers without dynamic
// rendering, holds a lock around the call there instead.
//
// Header-only and free of Vulkan headers so tests/dr_shim_policy_test.cpp can check it on its own.
#pragma once

#include <cstdint>

namespace bots::gfx::vk::drshim {

// VkDriverId values (Vulkan 1.2 core): the proprietary AMD driver, and AMDVLK, its open-source twin (same compiler).
inline constexpr uint32_t kDriverIdAmdProprietary = 1;
inline constexpr uint32_t kDriverIdAmdOpenSource = 2;

// Default: serialize on AMD's drivers. `env` is BOTS_GFX_SERIAL_COMPILES: "1" forces it on, "0" off, unset or empty
// keeps the default.
constexpr bool SerialCompiles(uint32_t driver_id, const char* env) {
  if (env && env[0] == '1') return true;
  if (env && env[0] == '0') return false;
  return driver_id == kDriverIdAmdProprietary || driver_id == kDriverIdAmdOpenSource;
}

}  // namespace bots::gfx::vk::drshim
