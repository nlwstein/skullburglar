// Dynamic rendering on drivers that only have render passes (Vulkan 1.2 without VK_KHR_dynamic_rendering, e.g. AMD's
// last driver for GCN 1 cards, GitHub #64).
//
// A thin function-pointer layer, not a Vulkan layer: the device function loader of the renderer (and, through
// WrappedGetInstanceProcAddr, of the new renderer's Rust code) is pointed at these entry points. They turn
//   vkCmdBeginRendering / vkCmdEndRendering  into  cached VkRenderPass + VkFramebuffer + vkCmdBeginRenderPass2 / End,
//   a graphics pipeline's VkPipelineRenderingCreateInfo into a compatible VkRenderPass (same formats and samples),
// and track image views and images (format, samples) so a rendering info can be turned into a render pass.
// Attachment layouts stay as the caller declared them (initial = final = the rendering info's layout), so the caller's
// own barriers keep working exactly as with dynamic rendering. Separate depth/stencil layouts are written as the
// equivalent combined ones (dr_shim_layout.h), which need no separateDepthStencilLayouts feature.
//
// Not supported (logged once, then the call is passed through as is): view masks, suspend/resume, stencil resolve.
#pragma once

#include <vulkan/vulkan.h>

namespace bots::gfx::vk {

class DrShim {
 public:
  // Creates the process-wide shim for this device. False if the driver lacks vkCreateRenderPass2 (Vulkan 1.2 / KHR).
  static bool Install(PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkDevice device);
  static bool Active();
  // Create graphics pipelines one at a time (a lock around the driver call), for drivers whose compiler crashes on
  // concurrent pipelines that share a shader module (dr_shim_policy.h). Set once, before any pipeline is created.
  static void SetSerialCompiles(bool on);
  // Depth-only pipelines (a fragment shader, every color write mask 0) get one attachment with an unchanged-value
  // blend (dst * 1 + src * 0, all channels), so the fragment shader keeps a color export: AMD's GCN 1 driver crashes
  // compiling them otherwise (dr_shim_policy.h). Set once, before any pipeline is created.
  static void SetKeepColorExport(bool on);
  // A view the shim didn't see created (the presenter's): tell it the format before rendering to it.
  static void NoteView(VkImageView view, VkFormat format);
  // For code that loads its own device functions (n1ffi): the same loader with the shim's entry points swapped in.
  static PFN_vkGetInstanceProcAddr WrappedGetInstanceProcAddr();
  static PFN_vkGetDeviceProcAddr WrappedGetDeviceProcAddr();
  // Statistics for the log: render passes and framebuffers created so far, framebuffer cache hits.
  static void Stats(unsigned& passes, unsigned& framebuffers, unsigned long long& hits);
};

}  // namespace bots::gfx::vk
