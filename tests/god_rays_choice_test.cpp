// Plain-assert tests for src/setup/god_rays_choice.h. Run: c++ -std=c++20 -I src tests/god_rays_choice_test.cpp -o /tmp/t && /tmp/t
#include "setup/god_rays_choice.h"

#undef NDEBUG
#include <cassert>
#include <cstdio>

int main() {
  using bots::setup::GodRaysOn;
  for (const char* on : {"on", "ON", "true", "1", "yes", "auto", "", " ", "sometimes", "offf"}) assert(GodRaysOn(on));
  for (const char* off : {"off", "Off", " off ", "false", "FALSE", "0", "no"}) assert(!GodRaysOn(off));
  std::printf("god_rays_choice_test: ok\n");
}
