// Unit test for dr_shim_policy.h: the AMD GCN 1 workarounds of the dynamic-rendering shim (GitHub #64).
#include <cassert>
#include <cstdio>

#include "gfx/vk/dr_shim_policy.h"

using namespace bots::gfx::vk::drshim;

constexpr uint32_t kRgba16f = 97, kUndefined = 0;

int main() {
  // Keep-color-export: on by default for AMD's proprietary driver and AMDVLK only; the env wins either way.
  static_assert(KeepColorExport(kDriverIdAmdProprietary, nullptr));
  static_assert(KeepColorExport(kDriverIdAmdOpenSource, ""));
  static_assert(!KeepColorExport(3, nullptr));   // Mesa RADV
  static_assert(!KeepColorExport(4, nullptr));   // NVIDIA proprietary
  static_assert(!KeepColorExport(5, nullptr));   // Intel proprietary Windows
  static_assert(!KeepColorExport(kDriverIdAmdProprietary, "0"));
  static_assert(KeepColorExport(4, "1"));
  // Serial compiles: opt-in only.
  static_assert(!SerialCompiles(kDriverIdAmdProprietary, nullptr));
  static_assert(SerialCompiles(4, "1"));

  // The crashing shape from the dumps: one RGBA16F target, three unused slots, all masks 0, a fragment shader.
  {
    constexpr uint32_t masks[4] = {0, 0, 0, 0}, formats[4] = {kRgba16f, kUndefined, kUndefined, kUndefined};
    static_assert(KeepExportAttachment(true, false, masks, formats, 4) == 0);
    static_assert(KeepExportAttachment(false, false, masks, formats, 4) == -1);  // no fragment shader
    static_assert(KeepExportAttachment(true, true, masks, formats, 4) == -1);    // logic op
  }
  // A pipeline that writes color anywhere is left alone.
  {
    constexpr uint32_t masks[4] = {0, 0xF, 0, 0}, formats[4] = {kRgba16f, kRgba16f, kUndefined, kUndefined};
    static_assert(KeepExportAttachment(true, false, masks, formats, 4) == -1);
  }
  // The first attachment with a format is chosen; none with a format (or none at all) means nothing to do.
  {
    constexpr uint32_t masks[3] = {0, 0, 0}, formats[3] = {kUndefined, kRgba16f, kRgba16f};
    static_assert(KeepExportAttachment(true, false, masks, formats, 3) == 1);
    constexpr uint32_t none[2] = {kUndefined, kUndefined};
    static_assert(KeepExportAttachment(true, false, masks, none, 2) == -1);
    static_assert(KeepExportAttachment(true, false, masks, formats, 0) == -1);
  }
  // A non-blendable target (R32_SFLOAT, 100) is skipped for the next blendable one; none blendable: nothing to do.
  {
    constexpr uint32_t masks[2] = {0, 0}, formats[2] = {100, 37}, only32[1] = {100};
    static_assert(KeepExportAttachment(true, false, masks, formats, 2) == 1);
    static_assert(KeepExportAttachment(true, false, masks, only32, 1) == -1);
  }
  // Demote: off only on AMD without dynamic rendering; never on when unsupported; the env wins otherwise.
  static_assert(!UseDemote(kDriverIdAmdProprietary, false, true, nullptr));
  static_assert(!UseDemote(kDriverIdAmdOpenSource, false, true, ""));
  static_assert(UseDemote(kDriverIdAmdProprietary, true, true, nullptr));  // newer AMD drivers keep it
  static_assert(UseDemote(4, false, true, nullptr));                       // NVIDIA on the shim keeps it
  static_assert(!UseDemote(4, true, false, "1"));                          // unsupported: never
  static_assert(UseDemote(kDriverIdAmdProprietary, false, true, "1"));
  static_assert(!UseDemote(4, true, true, "0"));

  // UseSingleKill: on for AMD without dynamic rendering, env overrides.
  static_assert(UseSingleKill(kDriverIdAmdProprietary, false, nullptr));
  static_assert(UseSingleKill(kDriverIdAmdOpenSource, false, ""));
  static_assert(!UseSingleKill(kDriverIdAmdProprietary, true, nullptr));  // newer AMD drivers: off
  static_assert(!UseSingleKill(4, false, nullptr));                       // NVIDIA on the shim: off
  static_assert(!UseSingleKill(4, true, nullptr));
  static_assert(UseSingleKill(4, true, "1"));
  static_assert(UseSingleKill(kDriverIdAmdProprietary, true, "1"));
  static_assert(!UseSingleKill(kDriverIdAmdProprietary, false, "0"));
  static_assert(!UseSingleKill(kDriverIdAmdOpenSource, false, "0"));
  // Sample-rate shading: same gating as demote.
  static_assert(!UseSampleRateShading(kDriverIdAmdProprietary, false, true, nullptr));
  static_assert(UseSampleRateShading(kDriverIdAmdProprietary, true, true, nullptr));
  static_assert(UseSampleRateShading(4, false, true, nullptr));
  static_assert(!UseSampleRateShading(4, true, false, "1"));
  static_assert(UseSampleRateShading(kDriverIdAmdProprietary, false, true, "1"));
  std::puts("dr_shim_policy_test: ok");
  return 0;
}
