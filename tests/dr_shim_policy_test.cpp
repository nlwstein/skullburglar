// Unit test for dr_shim_policy.h: when the dynamic-rendering shim creates pipelines one at a time (GitHub #64).
#include <cassert>
#include <cstdio>

#include "gfx/vk/dr_shim_policy.h"

using namespace bots::gfx::vk::drshim;

int main() {
  // Default: AMD's proprietary driver and AMDVLK serialize; everyone else keeps parallel pipeline creation.
  static_assert(SerialCompiles(kDriverIdAmdProprietary, nullptr));
  static_assert(SerialCompiles(kDriverIdAmdOpenSource, nullptr));
  static_assert(!SerialCompiles(3, nullptr));   // Mesa RADV
  static_assert(!SerialCompiles(4, nullptr));   // NVIDIA proprietary
  static_assert(!SerialCompiles(5, nullptr));   // Intel proprietary Windows
  static_assert(!SerialCompiles(14, nullptr));  // MoltenVK
  // An empty value keeps the default.
  static_assert(SerialCompiles(kDriverIdAmdProprietary, ""));
  static_assert(!SerialCompiles(4, ""));
  // BOTS_GFX_SERIAL_COMPILES=0/1 wins either way.
  static_assert(!SerialCompiles(kDriverIdAmdProprietary, "0"));
  static_assert(SerialCompiles(4, "1"));
  std::puts("dr_shim_policy_test: ok");
  return 0;
}
