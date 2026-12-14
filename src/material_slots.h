// B-441 (#72): which of a component's material slots the variant cap refused.
//
// The scene feed interns each slot's material path for n1 (scene_feed.cpp InternMaterial). It answers nullptr in two
// cases: the slot is empty (no material object, or none the renderer can name), so the mesh's own material draws; or
// the slot names a run-time variant past the cap, and the primitive is skipped rather than drawn wrong. Only the
// second may hide the primitive. A destroyed tech truck clears its paint instance to None: treating that empty slot as
// capped hid the whole wreck. Pure functions, tested in tests/material_slots_test.cpp.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace bots::matslots {

// A slot is refused by the cap when it named a material (a non-empty path) and interning gave nothing back.
constexpr bool Capped(bool path_empty, const void* interned) { return !path_empty && interned == nullptr; }

// The primitive is left out when any of its slots was refused.
inline bool AnyCapped(const std::vector<uint8_t>& capped) {
  return std::find(capped.begin(), capped.end(), uint8_t(1)) != capped.end();
}

}  // namespace bots::matslots
