// Plain-assert tests for src/setup/god_rays_choice.h. Run: c++ -std=c++20 -I src tests/god_rays_choice_test.cpp -o /tmp/t && /tmp/t
#include "setup/god_rays_choice.h"

#include <cassert>
#include <cstdio>

using namespace bots::setup;

int main() {
  // Vulkan device types: 0 other, 1 integrated, 2 discrete, 3 virtual, 4 cpu.
  assert(ClassifyGpu(2, 0x10DE) == GpuKind::kDiscrete);    // a GTX 1070
  assert(ClassifyGpu(1, 0x8086) == GpuKind::kIntegrated);  // an Intel UHD 620
  assert(ClassifyGpu(1, 0x1002) == GpuKind::kIntegrated);  // an AMD APU (Steam Deck)
  assert(ClassifyGpu(1, kVendorApple) == GpuKind::kApple);  // MoltenVK on an M-series Mac
  assert(ClassifyGpu(3, 0) == GpuKind::kOther && ClassifyGpu(4, 0) == GpuKind::kOther);
  assert(ClassifyGpu(0, 0) == GpuKind::kUnknown);

  // Automatic follows the GPU.
  assert(ResolveGodRays("auto", GpuKind::kDiscrete).on);
  assert(ResolveGodRays("auto", GpuKind::kApple).on);
  assert(!ResolveGodRays("auto", GpuKind::kIntegrated).on);
  assert(!ResolveGodRays("auto", GpuKind::kOther).on);
  assert(!ResolveGodRays("auto", GpuKind::kUnknown).on);
  assert(ResolveGodRays("auto", GpuKind::kIntegrated).automatic);
  // A mistyped or empty value is automatic too.
  assert(ResolveGodRays("", GpuKind::kDiscrete).on && ResolveGodRays("", GpuKind::kDiscrete).automatic);
  assert(!ResolveGodRays("sometimes", GpuKind::kIntegrated).on);
  // The player's choice wins on every GPU.
  for (GpuKind k : {GpuKind::kDiscrete, GpuKind::kIntegrated, GpuKind::kApple, GpuKind::kOther, GpuKind::kUnknown}) {
    assert(ResolveGodRays("on", k).on && !ResolveGodRays("on", k).automatic);
    assert(!ResolveGodRays("off", k).on && !ResolveGodRays("off", k).automatic);
    assert(ResolveGodRays("true", k).on && !ResolveGodRays("false", k).on);
  }
  // The hint file round trip, with a trailing newline.
  for (GpuKind k : {GpuKind::kDiscrete, GpuKind::kIntegrated, GpuKind::kApple, GpuKind::kOther})
    assert(ParseGpuKind(std::string(GpuKindName(k)) + "\n") == k);
  assert(ParseGpuKind("garbage") == GpuKind::kUnknown);
  // The launcher's label says what automatic does here.
  assert(AutoGodRaysLabel(GpuKind::kIntegrated).find("off") != std::string::npos);
  assert(AutoGodRaysLabel(GpuKind::kDiscrete).find("(on") != std::string::npos);
  assert(AutoGodRaysLabel(GpuKind::kUnknown).find("dedicated") != std::string::npos);
  // The log line.
  assert(GodRaysLogLine("auto", ResolveGodRays("auto", GpuKind::kIntegrated), GpuKind::kIntegrated) ==
         "god rays: auto -> off (gpu type integrated)");
  assert(GodRaysLogLine("auto", ResolveGodRays("auto", GpuKind::kDiscrete), GpuKind::kDiscrete) ==
         "god rays: auto -> on (gpu type discrete)");
  assert(GodRaysLogLine("off", ResolveGodRays("off", GpuKind::kDiscrete), GpuKind::kDiscrete) ==
         "god rays: off -> off (gpu type discrete)");
  std::printf("god_rays_choice_test: ok\n");
}
