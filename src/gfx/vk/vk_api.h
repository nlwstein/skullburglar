// Vulkan device functions the native renderer uses, loaded from the SDK's device (its own table only has
// what the emulator needs).
#pragma once

#include <string>
#include <type_traits>

#include <rex/ui/vulkan/api.h>
#include <rex/ui/vulkan/device.h>

namespace bots::gfx::vk {

#define BOTS_VK_DEVICE_FUNCTIONS(X)  \
  X(vkAllocateCommandBuffers)        \
  X(vkAllocateDescriptorSets)        \
  X(vkAllocateMemory)                \
  X(vkBindBufferMemory)              \
  X(vkBeginCommandBuffer)            \
  X(vkCmdBeginQuery)                 \
  X(vkCmdBeginRendering)             \
  X(vkCmdBindDescriptorSets)         \
  X(vkCmdBindIndexBuffer)            \
  X(vkCmdBindPipeline)               \
  X(vkCmdBlitImage)                  \
  X(vkCmdClearAttachments)           \
  X(vkCmdClearColorImage)            \
  X(vkCmdCopyBuffer)                 \
  X(vkCmdCopyBufferToImage)          \
  X(vkCmdCopyImage)                  \
  X(vkCmdCopyImageToBuffer)          \
  X(vkCmdDraw)                       \
  X(vkCmdDrawIndexed)                \
  X(vkCmdEndQuery)                   \
  X(vkCmdEndRendering)               \
  X(vkCmdPipelineBarrier)            \
  X(vkCmdPushConstants)              \
  X(vkCmdResetQueryPool)             \
  X(vkCmdSetBlendConstants)          \
  X(vkCmdSetDepthBias)               \
  X(vkCmdSetScissor)                 \
  X(vkCmdSetStencilCompareMask)      \
  X(vkCmdSetStencilReference)        \
  X(vkCmdSetStencilWriteMask)        \
  X(vkCmdSetViewport)                \
  X(vkCmdWriteTimestamp)             \
  X(vkCreateBuffer)                  \
  X(vkCreateCommandPool)             \
  X(vkCreateDescriptorPool)          \
  X(vkCreateDescriptorSetLayout)     \
  X(vkCreateFence)                   \
  X(vkCreateGraphicsPipelines)       \
  X(vkCreateImageView)               \
  X(vkCreatePipelineCache)           \
  X(vkCreatePipelineLayout)          \
  X(vkCreateQueryPool)               \
  X(vkCreateSampler)                 \
  X(vkCreateShaderModule)            \
  X(vkDestroyBuffer)                 \
  X(vkDestroyCommandPool)            \
  X(vkDestroyDescriptorPool)         \
  X(vkDestroyDescriptorSetLayout)    \
  X(vkDestroyFence)                  \
  X(vkDestroyImageView)              \
  X(vkDestroyPipeline)               \
  X(vkDestroyPipelineCache)          \
  X(vkDestroyPipelineLayout)         \
  X(vkDestroyQueryPool)              \
  X(vkDestroySampler)                \
  X(vkDestroyShaderModule)           \
  X(vkDeviceWaitIdle)                \
  X(vkFreeMemory)                    \
  X(vkGetBufferMemoryRequirements)   \
  X(vkResetDescriptorPool)           \
  X(vkUpdateDescriptorSets)          \
  X(vkEndCommandBuffer)              \
  X(vkGetPipelineCacheData)          \
  X(vkGetQueryPoolResults)           \
  X(vkMergePipelineCaches)           \
  X(vkQueueSubmit)                   \
  X(vkResetCommandPool)              \
  X(vkResetFences)                   \
  X(vkWaitForFences)

struct Api {
#define BOTS_VK_DECLARE(name) PFN_##name name = nullptr;
  BOTS_VK_DEVICE_FUNCTIONS(BOTS_VK_DECLARE)
#undef BOTS_VK_DECLARE
  PFN_vkGetPhysicalDeviceFormatProperties vkGetPhysicalDeviceFormatProperties = nullptr;
  // VK_EXT_external_memory_host, when the device has it enabled (else null).
  PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT = nullptr;

  // False if any function is missing.
  // `gdpa` replaces the device's own loader when set (the dynamic-rendering shim's, dr_shim.h).
  bool Load(const rex::ui::vulkan::VulkanDevice& device, PFN_vkGetDeviceProcAddr gdpa = nullptr) {
    const auto& ifn = device.vulkan_instance()->functions();
    if (!gdpa) gdpa = ifn.vkGetDeviceProcAddr;
    bool ok = true;
    auto load = [&](auto& fn, const char* name) {
      auto p = gdpa(device.device(), name);
      // Dynamic rendering is core in 1.3; 1.2 drivers only have the KHR names.
      if (!p) p = gdpa(device.device(), (std::string(name) + "KHR").c_str());
      fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p);
      ok = ok && p;
    };
#define BOTS_VK_LOAD(name) load(name, #name);
    BOTS_VK_DEVICE_FUNCTIONS(BOTS_VK_LOAD)
#undef BOTS_VK_LOAD
    vkGetPhysicalDeviceFormatProperties = ifn.vkGetPhysicalDeviceFormatProperties;
    if (device.extensions().ext_EXT_external_memory_host) {
      vkGetMemoryHostPointerPropertiesEXT = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
          ifn.vkGetDeviceProcAddr(device.device(), "vkGetMemoryHostPointerPropertiesEXT"));
    }
    return ok && vkGetPhysicalDeviceFormatProperties;
  }
};

}  // namespace bots::gfx::vk
