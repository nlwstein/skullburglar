// Unit test for dr_shim_layout.h: the render-pass layouts the dynamic-rendering shim uses (GitHub #64).
#include <cassert>
#include <cstdio>

#include "gfx/vk/dr_shim_layout.h"

using namespace bots::gfx::vk::drshim;

int main() {
  // Separate depth/stencil layouts become the equivalent combined ones (no separateDepthStencilLayouts needed).
  static_assert(PassLayout(kDepthAttachmentOptimal) == kDepthStencilAttachmentOptimal);
  static_assert(PassLayout(kStencilAttachmentOptimal) == kDepthStencilAttachmentOptimal);
  static_assert(PassLayout(kDepthReadOnlyOptimal) == kDepthStencilReadOnlyOptimal);
  static_assert(PassLayout(kStencilReadOnlyOptimal) == kDepthStencilReadOnlyOptimal);
  // Everything else is left alone: GENERAL (1), the combined layouts, the mixed read-only/attachment ones.
  assert(PassLayout(1) == 1);
  assert(PassLayout(kDepthStencilAttachmentOptimal) == kDepthStencilAttachmentOptimal);
  assert(PassLayout(kDepthStencilReadOnlyOptimal) == kDepthStencilReadOnlyOptimal);
  assert(PassLayout(1000117000) == 1000117000);  // DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
  assert(PassLayout(1000117001) == 1000117001);  // DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL
  std::puts("dr_shim_layout_test: ok");
  return 0;
}
