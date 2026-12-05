// Layouts the dynamic-rendering shim (dr_shim.cpp) writes into a render pass. Plain integers, so the unit test
// (tests/dr_shim_layout_test.cpp) builds without the Vulkan headers; dr_shim.cpp checks the values against them.
//
// The separate depth/stencil layouts (DEPTH_ATTACHMENT_OPTIMAL and friends) are only valid in a render pass with
// the separateDepthStencilLayouts feature enabled, which a device without dynamic rendering often lacks (GitHub #64,
// AMD's Vulkan 1.2 driver). The spec defines each combined layout as equivalent to the pair of separate ones, so the
// pass names the combined layout: the same image layout as the caller's barriers, no feature needed.
#pragma once

#include <cstdint>

namespace bots::gfx::vk::drshim {

inline constexpr uint32_t kDepthStencilAttachmentOptimal = 3;  // VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
inline constexpr uint32_t kDepthStencilReadOnlyOptimal = 4;    // VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
inline constexpr uint32_t kDepthAttachmentOptimal = 1000241000;
inline constexpr uint32_t kDepthReadOnlyOptimal = 1000241001;
inline constexpr uint32_t kStencilAttachmentOptimal = 1000241002;
inline constexpr uint32_t kStencilReadOnlyOptimal = 1000241003;

constexpr uint32_t PassLayout(uint32_t layout) {
  switch (layout) {
    case kDepthAttachmentOptimal:
    case kStencilAttachmentOptimal:
      return kDepthStencilAttachmentOptimal;
    case kDepthReadOnlyOptimal:
    case kStencilReadOnlyOptimal:
      return kDepthStencilReadOnlyOptimal;
    default:
      return layout;
  }
}

// VK_ATTACHMENT_STORE_OP_NONE / LOAD_OP_NONE are only valid in a render pass with VK_KHR_dynamic_rendering or the
// load/store-op-none extensions, which the devices this shim serves lack (the validation layer flags the New renderer's
// read-only depth pass: VUID-VkAttachmentDescription2-storeOp-parameter). STORE / LOAD keep the same contents.
inline constexpr uint32_t kStoreOpNone = 1000301000;
inline constexpr uint32_t kLoadOpNone = 1000400000;
constexpr uint32_t PassStoreOp(uint32_t op) { return op == kStoreOpNone ? 0u : op; }  // 0 = STORE
constexpr uint32_t PassLoadOp(uint32_t op) { return op == kLoadOpNone ? 0u : op; }    // 0 = LOAD

}  // namespace bots::gfx::vk::drshim
