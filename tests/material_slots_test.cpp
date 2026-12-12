// Plain-assert tests for src/material_slots.h. Run: c++ -std=c++20 -I src tests/material_slots_test.cpp -o /tmp/t && /tmp/t
#include <cstdio>

#include "material_slots.h"

using namespace bots::matslots;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

int main() {
  static const char kName[] = "AST_VehiclesDriving.TechTruck01_MAT01_MIC?&s:DamageZone_MidLeft=1";
  // A named slot that interned: drawn.
  CHECK(!Capped(false, kName));
  // A named run-time variant past the cap: refused.
  CHECK(Capped(false, nullptr));
  // B-441: an empty slot (a destroyed truck sets its paint instance to None) is not refused; the mesh's own material
  // draws, as in the game.
  CHECK(!Capped(true, nullptr));
  CHECK(!Capped(true, kName));
  // A component is left out only when one of its slots was refused.
  CHECK(!AnyCapped({}));
  CHECK(!AnyCapped({0, 0, 0}));
  CHECK(AnyCapped({0, 1, 0}));
  CHECK(AnyCapped({1}));
  if (failures) return 1;
  std::printf("material_slots_test: ok\n");
  return 0;
}
