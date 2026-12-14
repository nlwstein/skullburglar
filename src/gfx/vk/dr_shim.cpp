#include "dr_shim.h"
#include "dr_shim_layout.h"
#include "dr_shim_policy.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bots::gfx::vk {
namespace {

struct ViewInfo {
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkImage image = VK_NULL_HANDLE;
  VkImageSubresourceRange range{};
};

struct Shim {
  PFN_vkGetInstanceProcAddr gipa = nullptr;
  PFN_vkGetDeviceProcAddr gdpa = nullptr;
  VkDevice device = VK_NULL_HANDLE;

  PFN_vkCreateRenderPass2 create_render_pass2 = nullptr;
  PFN_vkDestroyRenderPass destroy_render_pass = nullptr;
  PFN_vkCreateFramebuffer create_framebuffer = nullptr;
  PFN_vkDestroyFramebuffer destroy_framebuffer = nullptr;
  PFN_vkCmdBeginRenderPass2 cmd_begin_render_pass2 = nullptr;
  PFN_vkCmdEndRenderPass2 cmd_end_render_pass2 = nullptr;
  PFN_vkCmdPipelineBarrier cmd_pipeline_barrier = nullptr;
  PFN_vkCreateGraphicsPipelines create_graphics_pipelines = nullptr;
  PFN_vkCreateImageView create_image_view = nullptr;
  PFN_vkDestroyImageView destroy_image_view = nullptr;
  PFN_vkCreateImage create_image = nullptr;
  PFN_vkDestroyImage destroy_image = nullptr;

  std::mutex mutex;
  // Held around vkCreateGraphicsPipelines when serial_compiles is on (dr_shim_policy.h).
  std::mutex compile_mutex;
  bool serial_compiles = false;
  // Depth-only pipelines keep one color export (dr_shim_policy.h, KeepColorExport).
  bool keep_color_export = false;
  unsigned long long kept_exports = 0;
  std::unordered_map<VkImageView, ViewInfo> views;
  std::unordered_map<VkCommandBuffer, VkImageMemoryBarrier> depth_stores;
  std::unordered_map<VkImage, VkSampleCountFlagBits> samples;
  std::map<std::string, VkRenderPass> passes;                       // key bytes -> render pass
  std::map<std::string, VkFramebuffer> framebuffers;                // key bytes -> framebuffer
  std::unordered_map<VkImageView, std::vector<std::string>> view_fbs;  // view -> framebuffer keys using it
  unsigned long long fb_hits = 0;
  bool warned_unknown_view = false, warned_unsupported = false;
};

Shim* g_shim = nullptr;

template <typename T>
void Put(std::string& key, const T& v) {
  key.append(reinterpret_cast<const char*>(&v), sizeof(T));
}

VkSampleCountFlagBits SamplesOfView(const Shim& s, VkImageView view) {
  const auto v = s.views.find(view);
  if (v == s.views.end()) return VK_SAMPLE_COUNT_1_BIT;
  const auto i = s.samples.find(v->second.image);
  return i == s.samples.end() ? VK_SAMPLE_COUNT_1_BIT : i->second;
}

bool HasDepth(VkFormat f) {
  switch (f) {
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return true;
    default:
      return false;
  }
}
bool HasStencil(VkFormat f) {
  switch (f) {
    case VK_FORMAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT:
    case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return true;
    default:
      return false;
  }
}

// One attachment of a render pass, whatever it is made from.
struct Att {
  VkFormat format = VK_FORMAT_UNDEFINED;  // UNDEFINED: unused reference
  VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
  VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_DONT_CARE, stencil_load = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_DONT_CARE, stencil_store = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
  // Resolve target for this attachment (color or depth), when it has one.
  VkFormat resolve_format = VK_FORMAT_UNDEFINED;
  VkImageLayout resolve_layout = VK_IMAGE_LAYOUT_GENERAL;
  VkResolveModeFlagBits resolve_mode = VK_RESOLVE_MODE_NONE;
};

static_assert(drshim::kDepthStencilAttachmentOptimal == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
static_assert(drshim::kDepthStencilReadOnlyOptimal == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
static_assert(drshim::kStoreOpNone == VK_ATTACHMENT_STORE_OP_NONE);
static_assert(drshim::kLoadOpNone == VK_ATTACHMENT_LOAD_OP_NONE_EXT);
static_assert(drshim::kDepthAttachmentOptimal == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
static_assert(drshim::kDepthReadOnlyOptimal == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL);
static_assert(drshim::kStencilAttachmentOptimal == VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL);
static_assert(drshim::kStencilReadOnlyOptimal == VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL);

VkImageLayout PassLayout(VkImageLayout layout) { return VkImageLayout(drshim::PassLayout(uint32_t(layout))); }

// Creates (or finds) the render pass for colors + depth/stencil, in the order [colors..., depth, resolves...].
// The depth attachment's layouts go through PassLayout (dr_shim_layout.h).
VkRenderPass GetPass(Shim& s, const std::vector<Att>& colors, const Att* depth_in) {
  Att depth_att;
  const Att* depth = nullptr;
  if (depth_in) {
    depth_att = *depth_in;
    depth_att.layout = PassLayout(depth_att.layout);
    depth_att.resolve_layout = PassLayout(depth_att.resolve_layout);
    depth = &depth_att;
  }
  std::string key;
  Put(key, uint32_t(colors.size()));
  auto add = [&](const Att& a) {
    Put(key, a.format); Put(key, a.samples); Put(key, a.load); Put(key, a.stencil_load); Put(key, a.store);
    Put(key, a.stencil_store); Put(key, a.layout); Put(key, a.resolve_format); Put(key, a.resolve_layout);
    Put(key, a.resolve_mode);
  };
  for (const Att& a : colors) add(a);
  Put(key, depth != nullptr);
  if (depth) add(*depth);
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (const auto it = s.passes.find(key); it != s.passes.end()) return it->second;
  }
  std::vector<VkAttachmentDescription2> descs;
  std::vector<VkAttachmentReference2> color_refs(colors.size()), resolve_refs(colors.size());
  VkAttachmentReference2 depth_ref{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
  VkAttachmentReference2 depth_resolve_ref{VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
  depth_ref.attachment = VK_ATTACHMENT_UNUSED;
  depth_resolve_ref.attachment = VK_ATTACHMENT_UNUSED;
  bool any_color_resolve = false;
  auto desc = [&](const Att& a, bool is_depth) {
    VkAttachmentDescription2 d{VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2};
    d.format = a.format;
    d.samples = a.samples;
    d.loadOp = VkAttachmentLoadOp(drshim::PassLoadOp(a.load));
    d.storeOp = VkAttachmentStoreOp(drshim::PassStoreOp(a.store));
    d.stencilLoadOp = VkAttachmentLoadOp(drshim::PassLoadOp(a.stencil_load));
    d.stencilStoreOp = VkAttachmentStoreOp(drshim::PassStoreOp(a.stencil_store));
    d.initialLayout = d.finalLayout = a.layout;
    (void)is_depth;
    descs.push_back(d);
    return uint32_t(descs.size() - 1);
  };
  for (size_t i = 0; i < colors.size(); ++i) {
    color_refs[i] = {VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
    resolve_refs[i] = {VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2};
    color_refs[i].attachment = resolve_refs[i].attachment = VK_ATTACHMENT_UNUSED;
    color_refs[i].aspectMask = resolve_refs[i].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    if (colors[i].format == VK_FORMAT_UNDEFINED) continue;
    color_refs[i].attachment = desc(colors[i], false);
    color_refs[i].layout = colors[i].layout;
  }
  if (depth && depth->format != VK_FORMAT_UNDEFINED) {
    depth_ref.attachment = desc(*depth, true);
    depth_ref.layout = depth->layout;
    depth_ref.aspectMask = (HasDepth(depth->format) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                           (HasStencil(depth->format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
  }
  for (size_t i = 0; i < colors.size(); ++i) {
    if (colors[i].format == VK_FORMAT_UNDEFINED || colors[i].resolve_format == VK_FORMAT_UNDEFINED) continue;
    Att r;
    r.format = colors[i].resolve_format;
    r.store = VK_ATTACHMENT_STORE_OP_STORE;
    r.layout = colors[i].resolve_layout;
    resolve_refs[i].attachment = desc(r, false);
    resolve_refs[i].layout = r.layout;
    any_color_resolve = true;
  }
  VkSubpassDescriptionDepthStencilResolve ds_resolve{VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE};
  if (depth && depth->format != VK_FORMAT_UNDEFINED && depth->resolve_format != VK_FORMAT_UNDEFINED) {
    Att r;
    r.format = depth->resolve_format;
    r.store = VK_ATTACHMENT_STORE_OP_STORE;
    r.stencil_store = HasStencil(r.format) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    r.layout = depth->resolve_layout;
    depth_resolve_ref.attachment = desc(r, true);
    depth_resolve_ref.layout = r.layout;
    depth_resolve_ref.aspectMask = depth_ref.aspectMask;
    ds_resolve.depthResolveMode = depth->resolve_mode;
    ds_resolve.stencilResolveMode = VK_RESOLVE_MODE_NONE;
    ds_resolve.pDepthStencilResolveAttachment = &depth_resolve_ref;
  }
  VkSubpassDescription2 sub{VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2};
  sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount = uint32_t(colors.size());
  sub.pColorAttachments = color_refs.data();
  sub.pResolveAttachments = any_color_resolve ? resolve_refs.data() : nullptr;
  sub.pDepthStencilAttachment = depth_ref.attachment == VK_ATTACHMENT_UNUSED ? nullptr : &depth_ref;
  if (ds_resolve.pDepthStencilResolveAttachment) sub.pNext = &ds_resolve;
  VkRenderPassCreateInfo2 info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2};
  info.attachmentCount = uint32_t(descs.size());
  info.pAttachments = descs.data();
  info.subpassCount = 1;
  info.pSubpasses = &sub;
  VkRenderPass pass = VK_NULL_HANDLE;
  if (s.create_render_pass2(s.device, &info, nullptr, &pass) != VK_SUCCESS) return VK_NULL_HANDLE;
  std::lock_guard<std::mutex> lock(s.mutex);
  const auto [it, inserted] = s.passes.emplace(key, pass);
  if (!inserted) {  // another thread made it meanwhile
    s.destroy_render_pass(s.device, pass, nullptr);
  }
  return it->second;
}

// ---- entry points -------------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL ShimCreateImage(VkDevice device, const VkImageCreateInfo* info,
                                               const VkAllocationCallbacks* alloc, VkImage* image) {
  Shim& s = *g_shim;
  const VkResult r = s.create_image(device, info, alloc, image);
  if (r == VK_SUCCESS && info->samples != VK_SAMPLE_COUNT_1_BIT) {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.samples[*image] = info->samples;
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL ShimDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* alloc) {
  Shim& s = *g_shim;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.samples.erase(image);
  }
  s.destroy_image(device, image, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL ShimCreateImageView(VkDevice device, const VkImageViewCreateInfo* info,
                                                   const VkAllocationCallbacks* alloc, VkImageView* view) {
  Shim& s = *g_shim;
  const VkResult r = s.create_image_view(device, info, alloc, view);
  if (r == VK_SUCCESS) {
    std::lock_guard<std::mutex> lock(s.mutex);
    s.views[*view] = {info->format, info->image, info->subresourceRange};
  }
  return r;
}

VKAPI_ATTR void VKAPI_CALL ShimDestroyImageView(VkDevice device, VkImageView view,
                                                const VkAllocationCallbacks* alloc) {
  Shim& s = *g_shim;
  {
    // Framebuffers naming the view go with it (a new view may reuse the handle).
    std::lock_guard<std::mutex> lock(s.mutex);
    if (const auto it = s.view_fbs.find(view); it != s.view_fbs.end()) {
      for (const std::string& key : it->second) {
        if (const auto fb = s.framebuffers.find(key); fb != s.framebuffers.end()) {
          s.destroy_framebuffer(device, fb->second, nullptr);
          s.framebuffers.erase(fb);
        }
      }
      s.view_fbs.erase(it);
    }
    s.views.erase(view);
  }
  s.destroy_image_view(device, view, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL ShimCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
                                                           const VkGraphicsPipelineCreateInfo* infos,
                                                           const VkAllocationCallbacks* alloc,
                                                           VkPipeline* pipelines) {
  Shim& s = *g_shim;
  std::vector<VkGraphicsPipelineCreateInfo> copies(infos, infos + count);
  struct Unlink {
    VkBaseOutStructure* prev;  // the struct whose pNext pointed at the rendering info (null: it was the CI's)
    VkBaseOutStructure* rendering;
  };
  std::vector<Unlink> unlinked(count, {nullptr, nullptr});
  // Storage for the rewritten blend states of depth-only pipelines (keep_color_export), alive for the call.
  std::vector<VkPipelineColorBlendStateCreateInfo> blend_states(count);
  std::vector<std::vector<VkPipelineColorBlendAttachmentState>> blend_atts(count);
  for (uint32_t i = 0; i < count; ++i) {
    VkGraphicsPipelineCreateInfo& ci = copies[i];
    if (ci.renderPass != VK_NULL_HANDLE) continue;
    VkBaseOutStructure* prev = nullptr;
    VkBaseOutStructure* node = const_cast<VkBaseOutStructure*>(reinterpret_cast<const VkBaseOutStructure*>(ci.pNext));
    while (node && node->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
      prev = node;
      node = node->pNext;
    }
    if (!node) continue;
    const auto* r = reinterpret_cast<const VkPipelineRenderingCreateInfo*>(node);
    if (s.keep_color_export && ci.pColorBlendState) {
      bool fragment = false;
      for (uint32_t st = 0; st < ci.stageCount; ++st) fragment |= ci.pStages[st].stage == VK_SHADER_STAGE_FRAGMENT_BIT;
      const VkPipelineColorBlendStateCreateInfo& cb = *ci.pColorBlendState;
      const uint32_t n = std::min(cb.attachmentCount, r->colorAttachmentCount);
      std::vector<uint32_t> masks(n), formats(n);
      for (uint32_t c = 0; c < n; ++c) {
        masks[c] = cb.pAttachments[c].colorWriteMask;
        formats[c] = uint32_t(r->pColorAttachmentFormats[c]);
      }
      const int keep = drshim::KeepExportAttachment(fragment, cb.logicOpEnable != VK_FALSE, masks.data(), formats.data(), n);
      if (keep >= 0) {
        blend_atts[i].assign(cb.pAttachments, cb.pAttachments + cb.attachmentCount);
        VkPipelineColorBlendAttachmentState& a = blend_atts[i][keep];
        // dst * 1 + src * 0: the attachment keeps its value, but the fragment shader keeps a color export.
        a.blendEnable = VK_TRUE;
        a.srcColorBlendFactor = a.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        a.dstColorBlendFactor = a.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        a.colorBlendOp = a.alphaBlendOp = VK_BLEND_OP_ADD;
        a.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                           VK_COLOR_COMPONENT_A_BIT;
        blend_states[i] = cb;
        blend_states[i].pAttachments = blend_atts[i].data();
        ci.pColorBlendState = &blend_states[i];
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.kept_exports++ == 0)
          std::fprintf(stderr, "dynamic-rendering shim: depth-only pipeline keeps a color export (BOTS_GFX_KEEP_COLOR_EXPORT)\n");
      }
    }
    const VkSampleCountFlagBits samples =
        ci.pMultisampleState ? ci.pMultisampleState->rasterizationSamples : VK_SAMPLE_COUNT_1_BIT;
    std::vector<Att> colors(r->colorAttachmentCount);
    for (uint32_t c = 0; c < r->colorAttachmentCount; ++c) {
      colors[c].format = r->pColorAttachmentFormats[c];
      colors[c].samples = samples;
      colors[c].layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    Att depth;
    depth.format = r->depthAttachmentFormat != VK_FORMAT_UNDEFINED ? r->depthAttachmentFormat : r->stencilAttachmentFormat;
    depth.samples = samples;
    depth.layout = VK_IMAGE_LAYOUT_GENERAL;
    // Load/store ops of a pipeline's pass don't matter for compatibility.
    ci.renderPass = GetPass(s, colors, depth.format != VK_FORMAT_UNDEFINED ? &depth : nullptr);
    ci.subpass = 0;
    // The rendering info is for pipelines without a render pass: take it out of the chain for the call.
    if (prev) prev->pNext = node->pNext; else ci.pNext = node->pNext;
    unlinked[i] = {prev, node};
  }
  std::unique_lock<std::mutex> compile_lock;
  if (s.serial_compiles) compile_lock = std::unique_lock<std::mutex>(s.compile_mutex);
  const VkResult result = s.create_graphics_pipelines(device, cache, count, copies.data(), alloc, pipelines);
  if (compile_lock.owns_lock()) compile_lock.unlock();
  for (uint32_t i = 0; i < count; ++i) {  // the caller's chain stays as it was
    if (unlinked[i].rendering && unlinked[i].prev) unlinked[i].prev->pNext = unlinked[i].rendering;
  }
  return result;
}

constexpr VkPipelineStageFlags kDepthStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                             VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags kDepthAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

VKAPI_ATTR void VKAPI_CALL ShimCmdBeginRendering(VkCommandBuffer cmd, const VkRenderingInfo* info) {
  Shim& s = *g_shim;
  if ((info->flags & (VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT)) || info->viewMask) {
    if (!s.warned_unsupported) {
      s.warned_unsupported = true;
      std::fprintf(stderr, "dynamic-rendering shim: suspend/resume and view masks are not supported\n");
    }
  }
  std::vector<Att> colors(info->colorAttachmentCount);
  std::vector<VkImageView> views;       // framebuffer attachments, in render pass order
  std::vector<VkClearValue> clears;
  std::vector<VkImageView> resolve_views;
  uint32_t area_w = info->renderArea.offset.x + info->renderArea.extent.width;
  uint32_t area_h = info->renderArea.offset.y + info->renderArea.extent.height;
  auto lookup = [&](VkImageView v, VkFormat& format, VkSampleCountFlagBits& samples, ViewInfo* view = nullptr) {
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto it = s.views.find(v);
    if (it == s.views.end()) {
      if (!s.warned_unknown_view) {
        s.warned_unknown_view = true;
        std::fprintf(stderr, "dynamic-rendering shim: rendering to an image view it never saw\n");
      }
      format = VK_FORMAT_R8G8B8A8_UNORM;
      samples = VK_SAMPLE_COUNT_1_BIT;
      return;
    }
    format = it->second.format;
    samples = SamplesOfView(s, v);
    if (view) *view = it->second;
  };
  for (uint32_t i = 0; i < info->colorAttachmentCount; ++i) {
    const VkRenderingAttachmentInfo& a = info->pColorAttachments[i];
    if (!a.imageView) continue;
    Att& att = colors[i];
    lookup(a.imageView, att.format, att.samples);
    att.load = a.loadOp;
    att.store = a.storeOp;
    att.layout = a.imageLayout;
    if (a.resolveMode != VK_RESOLVE_MODE_NONE && a.resolveImageView) {
      VkSampleCountFlagBits unused;
      lookup(a.resolveImageView, att.resolve_format, unused);
      att.resolve_layout = a.resolveImageLayout;
      att.resolve_mode = a.resolveMode;
    }
  }
  const VkRenderingAttachmentInfo* d = info->pDepthAttachment;
  const VkRenderingAttachmentInfo* st = info->pStencilAttachment;
  Att depth;
  VkImageView depth_view = VK_NULL_HANDLE;
  VkImageMemoryBarrier depth_store{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  if ((d && d->imageView) || (st && st->imageView)) {
    depth_view = d && d->imageView ? d->imageView : st->imageView;
    ViewInfo view_info;
    lookup(depth_view, depth.format, depth.samples, &view_info);
    depth.layout = d && d->imageView ? d->imageLayout : st->imageLayout;
    const bool has_d = HasDepth(depth.format), has_s = HasStencil(depth.format);
    // An aspect the pass doesn't name is kept as it is (loaded and stored), like dynamic rendering leaves it alone.
    if (has_d) {
      depth.load = d && d->imageView ? d->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
      depth.store = d && d->imageView ? d->storeOp : VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (has_s) {
      depth.stencil_load = st && st->imageView ? st->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD;
      depth.stencil_store = st && st->imageView ? st->storeOp : VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (view_info.image &&
        (depth.store == VK_ATTACHMENT_STORE_OP_NONE || depth.stencil_store == VK_ATTACHMENT_STORE_OP_NONE)) {
      depth_store.image = view_info.image;
      depth_store.oldLayout = depth_store.newLayout = PassLayout(depth.layout);
      depth_store.srcQueueFamilyIndex = depth_store.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      depth_store.subresourceRange = view_info.range;
      depth_store.subresourceRange.layerCount = std::max(1u, info->layerCount);
      // A store on a packed image can touch both aspects.
      depth_store.subresourceRange.aspectMask = (has_d ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                                (has_s ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    }
    if (d && d->imageView && d->resolveMode != VK_RESOLVE_MODE_NONE && d->resolveImageView) {
      VkSampleCountFlagBits unused;
      lookup(d->resolveImageView, depth.resolve_format, unused);
      depth.resolve_layout = d->resolveImageLayout;
      depth.resolve_mode = d->resolveMode;
    }
  }
  const VkRenderPass pass = GetPass(s, colors, depth_view ? &depth : nullptr);
  // Attachments in the pass's order: colors, depth, then the resolve targets (colors', then depth's).
  for (uint32_t i = 0; i < info->colorAttachmentCount; ++i) {
    const VkRenderingAttachmentInfo& a = info->pColorAttachments[i];
    if (!a.imageView) continue;
    views.push_back(a.imageView);
    VkClearValue c{};
    c.color = a.clearValue.color;
    clears.push_back(c);
  }
  if (depth_view) {
    views.push_back(depth_view);
    VkClearValue c{};
    c.depthStencil.depth = d ? d->clearValue.depthStencil.depth : 0.f;
    c.depthStencil.stencil = st ? st->clearValue.depthStencil.stencil : 0;
    clears.push_back(c);
  }
  for (uint32_t i = 0; i < info->colorAttachmentCount; ++i) {
    const VkRenderingAttachmentInfo& a = info->pColorAttachments[i];
    if (a.imageView && colors[i].resolve_format != VK_FORMAT_UNDEFINED) {
      views.push_back(a.resolveImageView);
      clears.push_back({});
    }
  }
  if (depth_view && depth.resolve_format != VK_FORMAT_UNDEFINED) {
    views.push_back(d->resolveImageView);
    clears.push_back({});
  }
  std::string fb_key;
  Put(fb_key, pass);
  Put(fb_key, area_w);
  Put(fb_key, area_h);
  Put(fb_key, info->layerCount);
  for (VkImageView v : views) Put(fb_key, v);
  VkFramebuffer fb = VK_NULL_HANDLE;
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (const auto it = s.framebuffers.find(fb_key); it != s.framebuffers.end()) {
      fb = it->second;
      ++s.fb_hits;
    }
  }
  if (!fb) {
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = pass;
    fi.attachmentCount = uint32_t(views.size());
    fi.pAttachments = views.data();
    fi.width = area_w;
    fi.height = area_h;
    fi.layers = info->layerCount ? info->layerCount : 1;
    if (s.create_framebuffer(s.device, &fi, nullptr, &fb) != VK_SUCCESS) {
      std::fprintf(stderr, "dynamic-rendering shim: vkCreateFramebuffer failed\n");
      return;
    }
    std::lock_guard<std::mutex> lock(s.mutex);
    const auto [it, inserted] = s.framebuffers.emplace(fb_key, fb);
    if (!inserted) {
      s.destroy_framebuffer(s.device, fb, nullptr);
      fb = it->second;
    } else {
      for (VkImageView v : views) s.view_fbs[v].push_back(fb_key);
    }
  }
  VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  bi.renderPass = pass;
  bi.framebuffer = fb;
  bi.renderArea = info->renderArea;
  bi.clearValueCount = uint32_t(clears.size());
  bi.pClearValues = clears.data();
  const VkSubpassBeginInfo sb{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO, nullptr, VK_SUBPASS_CONTENTS_INLINE};
  if (depth_store.image) {
    // Mapping NONE to STORE adds a late depth write. Order it after the caller's read-only layout
    // transition and earlier depth access, then make the store visible after ending the pass.
    depth_store.srcAccessMask = kDepthAccess | VK_ACCESS_SHADER_READ_BIT;
    depth_store.dstAccessMask = kDepthAccess;
    s.cmd_pipeline_barrier(cmd, kDepthStages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, kDepthStages,
                           0, 0, nullptr, 0, nullptr, 1, &depth_store);
    std::lock_guard<std::mutex> lock(s.mutex);
    s.depth_stores[cmd] = depth_store;
  }
  s.cmd_begin_render_pass2(cmd, &bi, &sb);
}

VKAPI_ATTR void VKAPI_CALL ShimCmdEndRendering(VkCommandBuffer cmd) {
  Shim& s = *g_shim;
  const VkSubpassEndInfo se{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
  s.cmd_end_render_pass2(cmd, &se);
  VkImageMemoryBarrier depth_store{};
  {
    std::lock_guard<std::mutex> lock(s.mutex);
    if (auto store = s.depth_stores.extract(cmd); store) depth_store = store.mapped();
  }
  if (depth_store.image) {
    depth_store.srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    depth_store.dstAccessMask = kDepthAccess | VK_ACCESS_SHADER_READ_BIT;
    s.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                           kDepthStages | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &depth_store);
  }
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ShimGetDeviceProcAddr(VkDevice device, const char* name) {
  const std::string n = name;
  if (n == "vkCmdBeginRendering" || n == "vkCmdBeginRenderingKHR") return reinterpret_cast<PFN_vkVoidFunction>(ShimCmdBeginRendering);
  if (n == "vkCmdEndRendering" || n == "vkCmdEndRenderingKHR") return reinterpret_cast<PFN_vkVoidFunction>(ShimCmdEndRendering);
  if (n == "vkCreateGraphicsPipelines") return reinterpret_cast<PFN_vkVoidFunction>(ShimCreateGraphicsPipelines);
  if (n == "vkCreateImageView") return reinterpret_cast<PFN_vkVoidFunction>(ShimCreateImageView);
  if (n == "vkDestroyImageView") return reinterpret_cast<PFN_vkVoidFunction>(ShimDestroyImageView);
  if (n == "vkCreateImage") return reinterpret_cast<PFN_vkVoidFunction>(ShimCreateImage);
  if (n == "vkDestroyImage") return reinterpret_cast<PFN_vkVoidFunction>(ShimDestroyImage);
  return g_shim->gdpa(device, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ShimGetInstanceProcAddr(VkInstance instance, const char* name) {
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(ShimGetDeviceProcAddr);
  return g_shim->gipa(instance, name);
}

}  // namespace

bool DrShim::Install(PFN_vkGetInstanceProcAddr gipa, VkInstance instance, VkDevice device) {
  if (g_shim) return true;
  auto s = new Shim;
  s->gipa = gipa;
  s->gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(instance, "vkGetDeviceProcAddr"));
  s->device = device;
  if (!s->gdpa) { delete s; return false; }
  auto load = [&](auto& fn, const char* name, const char* alt = nullptr) {
    auto p = s->gdpa(device, name);
    if (!p && alt) p = s->gdpa(device, alt);
    fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(p);
    return p != nullptr;
  };
  const bool ok = load(s->create_render_pass2, "vkCreateRenderPass2", "vkCreateRenderPass2KHR") &&
                  load(s->destroy_render_pass, "vkDestroyRenderPass") &&
                  load(s->create_framebuffer, "vkCreateFramebuffer") &&
                  load(s->destroy_framebuffer, "vkDestroyFramebuffer") &&
                  load(s->cmd_begin_render_pass2, "vkCmdBeginRenderPass2", "vkCmdBeginRenderPass2KHR") &&
                  load(s->cmd_end_render_pass2, "vkCmdEndRenderPass2", "vkCmdEndRenderPass2KHR") &&
                  load(s->cmd_pipeline_barrier, "vkCmdPipelineBarrier") &&
                  load(s->create_graphics_pipelines, "vkCreateGraphicsPipelines") &&
                  load(s->create_image_view, "vkCreateImageView") && load(s->destroy_image_view, "vkDestroyImageView") &&
                  load(s->create_image, "vkCreateImage") && load(s->destroy_image, "vkDestroyImage");
  if (!ok) { delete s; return false; }
  g_shim = s;
  return true;
}

void DrShim::NoteView(VkImageView view, VkFormat format) {
  if (!g_shim) return;
  std::lock_guard<std::mutex> lock(g_shim->mutex);
  g_shim->views[view] = {format, VK_NULL_HANDLE};
}
bool DrShim::Active() { return g_shim != nullptr; }
void DrShim::SetSerialCompiles(bool on) {
  if (g_shim) g_shim->serial_compiles = on;
}
void DrShim::SetKeepColorExport(bool on) {
  if (g_shim) g_shim->keep_color_export = on;
}
PFN_vkGetInstanceProcAddr DrShim::WrappedGetInstanceProcAddr() { return g_shim ? ShimGetInstanceProcAddr : nullptr; }
PFN_vkGetDeviceProcAddr DrShim::WrappedGetDeviceProcAddr() { return g_shim ? ShimGetDeviceProcAddr : nullptr; }
void DrShim::Stats(unsigned& passes, unsigned& framebuffers, unsigned long long& hits) {
  passes = framebuffers = 0;
  hits = 0;
  if (!g_shim) return;
  std::lock_guard<std::mutex> lock(g_shim->mutex);
  passes = unsigned(g_shim->passes.size());
  framebuffers = unsigned(g_shim->framebuffers.size());
  hits = g_shim->fb_hits;
}

}  // namespace bots::gfx::vk
