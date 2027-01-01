/**
 * @file        graphics/vulkan/native_rhi_vulkan.cpp
 * @brief       Vulkan implementation of rex::graphics::nrhi
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include "native_rhi_vulkan.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/deferred_command_buffer.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::vulkan {

namespace {

constexpr uint32_t kTextureRegisterShift = 16;

VkFormat ToVkFormat(nrhi::Format format) {
  switch (format) {
    case nrhi::Format::kR8G8B8A8_UNORM:
      return VK_FORMAT_R8G8B8A8_UNORM;
    case nrhi::Format::kR8G8B8A8_UINT:
      return VK_FORMAT_R8G8B8A8_UINT;
    case nrhi::Format::kR8_UNORM:
      return VK_FORMAT_R8_UNORM;
    case nrhi::Format::kR8G8_UNORM:
      return VK_FORMAT_R8G8_UNORM;
    case nrhi::Format::kB5G6R5_UNORM:
      return VK_FORMAT_B5G6R5_UNORM_PACK16;
    case nrhi::Format::kR16G16_UNORM:
      return VK_FORMAT_R16G16_UNORM;
    case nrhi::Format::kR10G10B10A2_UNORM:
      return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case nrhi::Format::kR32_FLOAT:
      return VK_FORMAT_R32_SFLOAT;
    case nrhi::Format::kR32G32_FLOAT:
      return VK_FORMAT_R32G32_SFLOAT;
    case nrhi::Format::kR32G32B32_FLOAT:
      return VK_FORMAT_R32G32B32_SFLOAT;
    case nrhi::Format::kR32G32B32A32_FLOAT:
      return VK_FORMAT_R32G32B32A32_SFLOAT;
    case nrhi::Format::kD32_FLOAT:
      return VK_FORMAT_D32_SFLOAT;
    case nrhi::Format::kBC1_UNORM:
      return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case nrhi::Format::kBC2_UNORM:
      return VK_FORMAT_BC2_UNORM_BLOCK;
    case nrhi::Format::kBC3_UNORM:
      return VK_FORMAT_BC3_UNORM_BLOCK;
    case nrhi::Format::kBC4_UNORM:
      return VK_FORMAT_BC4_UNORM_BLOCK;
    case nrhi::Format::kBC5_UNORM:
      return VK_FORMAT_BC5_UNORM_BLOCK;
    case nrhi::Format::kR16G16B16A16_FLOAT:
      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case nrhi::Format::kR11G11B10_FLOAT:
      return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    default:
      return VK_FORMAT_UNDEFINED;
  }
}

struct VkStateInfo {
  VkImageLayout layout;
  VkPipelineStageFlags stage;
  VkAccessFlags access;
};

VkStateInfo ToVkState(nrhi::ResourceState state, bool is_depth) {
  switch (state) {
    case nrhi::ResourceState::kCommon:
      return {VK_IMAGE_LAYOUT_UNDEFINED, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0};
    case nrhi::ResourceState::kRenderTarget:
      return {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    case nrhi::ResourceState::kDepthWrite:
      return {VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
              VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case nrhi::ResourceState::kPixelShaderResource:
      return {is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT};
    case nrhi::ResourceState::kCopySource:
      return {VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_READ_BIT};
    case nrhi::ResourceState::kCopyDest:
      return {VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT};
    case nrhi::ResourceState::kGenericRead:
      return {VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT};
    case nrhi::ResourceState::kGuestOutput:
      return {ui::vulkan::VulkanPresenter::kGuestOutputInternalLayout,
              ui::vulkan::VulkanPresenter::kGuestOutputInternalStageMask,
              ui::vulkan::VulkanPresenter::kGuestOutputInternalAccessMask};
    default:
      return {VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
  }
}

VkComponentSwizzle ToVkSwizzle(nrhi::Swizzle s) {
  switch (s) {
    case nrhi::Swizzle::kX:
      return VK_COMPONENT_SWIZZLE_R;
    case nrhi::Swizzle::kY:
      return VK_COMPONENT_SWIZZLE_G;
    case nrhi::Swizzle::kZ:
      return VK_COMPONENT_SWIZZLE_B;
    case nrhi::Swizzle::kW:
      return VK_COMPONENT_SWIZZLE_A;
    case nrhi::Swizzle::kZero:
      return VK_COMPONENT_SWIZZLE_ZERO;
    case nrhi::Swizzle::kOne:
      return VK_COMPONENT_SWIZZLE_ONE;
    default:
      return VK_COMPONENT_SWIZZLE_IDENTITY;
  }
}

VkShaderStageFlags ToVkStages(nrhi::Visibility vis) {
  switch (vis) {
    case nrhi::Visibility::kVertex:
      return VK_SHADER_STAGE_VERTEX_BIT;
    case nrhi::Visibility::kPixel:
      return VK_SHADER_STAGE_FRAGMENT_BIT;
    default:
      return VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  }
}

VkCompareOp ToVkCompare(nrhi::CompareFunc fn) {
  switch (fn) {
    case nrhi::CompareFunc::kLess:
      return VK_COMPARE_OP_LESS;
    case nrhi::CompareFunc::kLessEqual:
      return VK_COMPARE_OP_LESS_OR_EQUAL;
    case nrhi::CompareFunc::kEqual:
      return VK_COMPARE_OP_EQUAL;
    case nrhi::CompareFunc::kGreater:
      return VK_COMPARE_OP_GREATER;
    case nrhi::CompareFunc::kGreaterEqual:
      return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default:
      return VK_COMPARE_OP_ALWAYS;
  }
}

VkCullModeFlags ToVkCull(nrhi::CullMode mode) {
  switch (mode) {
    case nrhi::CullMode::kFront:
      return VK_CULL_MODE_FRONT_BIT;
    case nrhi::CullMode::kBack:
      return VK_CULL_MODE_BACK_BIT;
    default:
      return VK_CULL_MODE_NONE;
  }
}

VkBlendFactor ToVkBlendFactor(nrhi::BlendFactor f) {
  switch (f) {
    case nrhi::BlendFactor::kZero:
      return VK_BLEND_FACTOR_ZERO;
    case nrhi::BlendFactor::kOne:
      return VK_BLEND_FACTOR_ONE;
    case nrhi::BlendFactor::kSrcAlpha:
      return VK_BLEND_FACTOR_SRC_ALPHA;
    case nrhi::BlendFactor::kInvSrcAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case nrhi::BlendFactor::kDstAlpha:
      return VK_BLEND_FACTOR_DST_ALPHA;
    case nrhi::BlendFactor::kInvDstAlpha:
      return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case nrhi::BlendFactor::kSrcColor:
      return VK_BLEND_FACTOR_SRC_COLOR;
    case nrhi::BlendFactor::kInvSrcColor:
      return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case nrhi::BlendFactor::kDstColor:
      return VK_BLEND_FACTOR_DST_COLOR;
    case nrhi::BlendFactor::kInvDstColor:
      return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    default:
      return VK_BLEND_FACTOR_ONE;
  }
}

VkBlendOp ToVkBlendOp(nrhi::BlendOp op) {
  switch (op) {
    case nrhi::BlendOp::kSubtract:
      return VK_BLEND_OP_SUBTRACT;
    case nrhi::BlendOp::kRevSubtract:
      return VK_BLEND_OP_REVERSE_SUBTRACT;
    case nrhi::BlendOp::kMin:
      return VK_BLEND_OP_MIN;
    case nrhi::BlendOp::kMax:
      return VK_BLEND_OP_MAX;
    default:
      return VK_BLEND_OP_ADD;
  }
}

VkSamplerAddressMode ToVkAddress(nrhi::AddressMode m) {
  switch (m) {
    case nrhi::AddressMode::kClamp:
      return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case nrhi::AddressMode::kMirror:
      return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default:
      return VK_SAMPLER_ADDRESS_MODE_REPEAT;
  }
}

VkSampleCountFlagBits ToVkSamples(uint32_t count) {
  switch (count) {
    case 2:
      return VK_SAMPLE_COUNT_2_BIT;
    case 4:
      return VK_SAMPLE_COUNT_4_BIT;
    case 8:
      return VK_SAMPLE_COUNT_8_BIT;
    default:
      return VK_SAMPLE_COUNT_1_BIT;
  }
}

struct RenderPassKey {
  uint32_t color_count = 0;
  std::array<uint32_t, nrhi::kMaxRenderTargets> color_formats{};
  uint32_t depth_format = 0;
  uint32_t sample_count = 1;

  bool operator==(const RenderPassKey& o) const {
    return color_count == o.color_count && color_formats == o.color_formats &&
           depth_format == o.depth_format && sample_count == o.sample_count;
  }
};

struct RenderPassKeyHash {
  size_t operator()(const RenderPassKey& k) const {
    size_t h = k.color_count * 1315423911u ^ (k.depth_format * 2654435761u) ^ (k.sample_count << 8);
    for (uint32_t f : k.color_formats) {
      h = (h * 16777619u) ^ f;
    }
    return h;
  }
};

struct FramebufferKey {
  VkRenderPass render_pass = VK_NULL_HANDLE;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t view_count = 0;
  uint64_t image_version = 0;
  std::array<VkImageView, nrhi::kMaxRenderTargets + 1> views{};

  bool operator==(const FramebufferKey& o) const {
    return render_pass == o.render_pass && width == o.width && height == o.height &&
           view_count == o.view_count && image_version == o.image_version && views == o.views;
  }
};

struct FramebufferKeyHash {
  size_t operator()(const FramebufferKey& k) const {
    size_t h = std::hash<uint64_t>{}(uint64_t(uintptr_t(k.render_pass))) ^
               (uint64_t(k.width) << 16) ^ k.height ^ (k.image_version * 2654435761ull);
    for (uint32_t i = 0; i < k.view_count; ++i) {
      h = (h * 16777619u) ^ std::hash<uint64_t>{}(uint64_t(uintptr_t(k.views[i])));
    }
    return h;
  }
};

class VkBufferImpl final : public nrhi::Buffer {
 public:
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  uint32_t memory_type = 0;
  VkDeviceSize memory_size = 0;
  uint64_t byte_size = 0;
  nrhi::HeapKind heap = nrhi::HeapKind::kDefault;

  uint64_t size() const override { return byte_size; }
};

class VkTextureImpl final : public nrhi::Texture {
 public:
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView attachment_view = VK_NULL_HANDLE;
  bool owned = true;
  uint32_t tex_width = 0;
  uint32_t tex_height = 0;
  uint32_t depth_or_layers = 1;
  uint32_t mip_levels = 1;
  uint32_t sample_count = 1;
  uint64_t image_version = 0;
  nrhi::Format tex_format = nrhi::Format::kUnknown;

  uint32_t width() const override { return tex_width; }
  uint32_t height() const override { return tex_height; }
  nrhi::Format format() const override { return tex_format; }
};

class VkTextureViewImpl final : public nrhi::TextureView {
 public:
  VkImageView view = VK_NULL_HANDLE;
  bool is_depth = false;
};

class VkBindingLayoutImpl final : public nrhi::BindingLayout {
 public:
  VkDescriptorSetLayout resource_set_layout = VK_NULL_HANDLE;
  VkDescriptorSetLayout sampler_set_layout = VK_NULL_HANDLE;
  VkDescriptorPool sampler_pool = VK_NULL_HANDLE;
  VkDescriptorSet sampler_set = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  std::vector<VkSampler> samplers;
  std::vector<nrhi::BindingParam> params;
  std::vector<uint32_t> push_constant_offsets;
  bool has_resource_set = false;
  bool has_sampler_set = false;
};

class VkShaderImpl final : public nrhi::Shader {
 public:
  nrhi::ShaderStage stage = nrhi::ShaderStage::kVertex;
  VkShaderModule module = VK_NULL_HANDLE;
  std::string entry_point;
};

class VkPipelineImpl final : public nrhi::Pipeline {
 public:
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkRenderPass compatible_render_pass = VK_NULL_HANDLE;
};

struct DeferredDestroy {
  uint64_t submission = 0;
  std::function<void()> destroy_fn;
};

}  // namespace

struct VulkanNativeRhi::Impl final : public nrhi::Device, public nrhi::Cmd {
  static constexpr uint32_t kPoolRingSize = 8;

  explicit Impl(VulkanCommandProcessor& cp) : cp_(cp) {}

  bool Init() {
    auto* vdev = cp_.GetVulkanDevice();
    // The scene and its edge information are written together, blended differently.
    if (!vdev || !vdev->properties().independentBlend) return false;
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    VkDescriptorPoolSize pool_sizes[3]{};
    pool_sizes[0] = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16384};
    pool_sizes[1] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192};
    pool_sizes[2] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 32768};

    VkDescriptorPoolCreateInfo pool_ci{};
    pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_ci.maxSets = 8192;
    pool_ci.poolSizeCount = 3;
    pool_ci.pPoolSizes = pool_sizes;

    for (uint32_t i = 0; i < kPoolRingSize; ++i) {
      if (dfn.vkCreateDescriptorPool(dev, &pool_ci, nullptr, &transient_pools_[i]) != VK_SUCCESS) {
        REXGPU_ERROR("VulkanNativeRhi: failed to create transient descriptor pool");
        return false;
      }
    }
    initialized_ = true;
    return true;
  }

  void ShutdownAll() {
    if (!initialized_) return;
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& item : deferred_) {
      if (item.destroy_fn) item.destroy_fn();
    }
    deferred_.clear();

    for (auto& [k, fb] : framebuffers_) {
      dfn.vkDestroyFramebuffer(dev, fb, nullptr);
    }
    framebuffers_.clear();
    for (auto& [k, rp] : render_passes_) {
      dfn.vkDestroyRenderPass(dev, rp, nullptr);
    }
    render_passes_.clear();
    for (auto& pool : transient_pools_) {
      if (pool != VK_NULL_HANDLE) {
        dfn.vkDestroyDescriptorPool(dev, pool, nullptr);
        pool = VK_NULL_HANDLE;
      }
    }
    initialized_ = false;
  }

  void CollectGarbage() {
    const uint64_t completed = GetCompletedSubmission();
    std::lock_guard<std::mutex> lock(mutex_);
    while (!deferred_.empty() && deferred_.front().submission <= completed) {
      if (deferred_.front().destroy_fn) {
        deferred_.front().destroy_fn();
      }
      deferred_.pop_front();
    }
  }

  void Defer(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    deferred_.push_back({GetCurrentSubmission(), std::move(fn)});
  }

  VkRenderPass GetOrCreateRenderPass(const RenderPassKey& key) {
    auto it = render_passes_.find(key);
    if (it != render_passes_.end()) {
      return it->second;
    }

    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    std::vector<VkAttachmentDescription> attachments;
    std::vector<VkAttachmentReference> color_refs;
    const VkSampleCountFlagBits samples = ToVkSamples(key.sample_count);

    for (uint32_t i = 0; i < key.color_count; ++i) {
      VkAttachmentDescription att{};
      att.format = ToVkFormat(static_cast<nrhi::Format>(key.color_formats[i]));
      att.samples = samples;
      att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      attachments.push_back(att);
      color_refs.push_back({i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    }

    VkAttachmentReference depth_ref{};
    const bool has_depth = key.depth_format != uint32_t(nrhi::Format::kUnknown);
    if (has_depth) {
      VkAttachmentDescription att{};
      att.format = ToVkFormat(static_cast<nrhi::Format>(key.depth_format));
      att.samples = samples;
      att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
      att.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      att.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      attachments.push_back(att);
      depth_ref = {uint32_t(attachments.size() - 1),
                   VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    }

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = uint32_t(color_refs.size());
    subpass.pColorAttachments = color_refs.empty() ? nullptr : color_refs.data();
    subpass.pDepthStencilAttachment = has_depth ? &depth_ref : nullptr;

    VkPipelineStageFlags att_stages = 0;
    VkAccessFlags att_read_write_access = 0;
    if (key.color_count > 0) {
      att_stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
      att_read_write_access |=
          VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (has_depth) {
      att_stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                    VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
      att_read_write_access |=
          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
          VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }

    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = att_stages ? att_stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    deps[0].dstStageMask = att_stages ? att_stages : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    deps[0].srcAccessMask = att_read_write_access;
    deps[0].dstAccessMask = att_read_write_access;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = att_stages ? att_stages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    deps[1].dstStageMask = att_stages ? att_stages : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    deps[1].srcAccessMask = att_read_write_access;
    deps[1].dstAccessMask = att_read_write_access;

    VkRenderPassCreateInfo rp_ci{};
    rp_ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_ci.attachmentCount = uint32_t(attachments.size());
    rp_ci.pAttachments = attachments.data();
    rp_ci.subpassCount = 1;
    rp_ci.pSubpasses = &subpass;
    rp_ci.dependencyCount = 2;
    rp_ci.pDependencies = deps;

    VkRenderPass rp = VK_NULL_HANDLE;
    if (dfn.vkCreateRenderPass(dev, &rp_ci, nullptr, &rp) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanNativeRhi: vkCreateRenderPass failed");
      return VK_NULL_HANDLE;
    }
    render_passes_[key] = rp;
    return rp;
  }

  VkFramebuffer GetOrCreateFramebuffer(const FramebufferKey& key) {
    auto it = framebuffers_.find(key);
    if (it != framebuffers_.end()) {
      return it->second;
    }
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    VkFramebufferCreateInfo fb_ci{};
    fb_ci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb_ci.renderPass = key.render_pass;
    fb_ci.attachmentCount = key.view_count;
    fb_ci.pAttachments = key.views.data();
    fb_ci.width = key.width;
    fb_ci.height = key.height;
    fb_ci.layers = 1;

    VkFramebuffer fb = VK_NULL_HANDLE;
    if (dfn.vkCreateFramebuffer(dev, &fb_ci, nullptr, &fb) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanNativeRhi: vkCreateFramebuffer failed");
      return VK_NULL_HANDLE;
    }
    framebuffers_[key] = fb;
    return fb;
  }

  void InvalidateFramebuffersUsingView(VkImageView view) {
    if (view == VK_NULL_HANDLE) return;
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
      bool match = false;
      for (uint32_t i = 0; i < it->first.view_count; ++i) {
        if (it->first.views[i] == view) {
          match = true;
          break;
        }
      }
      if (match) {
        VkFramebuffer fb = it->second;
        Defer([dfn, dev, fb]() { dfn.vkDestroyFramebuffer(dev, fb, nullptr); });
        it = framebuffers_.erase(it);
      } else {
        ++it;
      }
    }
  }

  void EnsureRenderPassOpen() {
    if (in_render_pass_) return;
    if (bound_color_count_ == 0 && !bound_depth_) return;

    RenderPassKey rp_key{};
    rp_key.color_count = bound_color_count_;
    uint32_t fb_w = 0;
    uint32_t fb_h = 0;
    uint32_t samples = 1;
    FramebufferKey fb_key{};
    for (uint32_t i = 0; i < bound_color_count_; ++i) {
      rp_key.color_formats[i] = uint32_t(bound_colors_[i]->tex_format);
      fb_key.views[fb_key.view_count++] = bound_colors_[i]->attachment_view;
      fb_w = bound_colors_[i]->tex_width;
      fb_h = bound_colors_[i]->tex_height;
      samples = bound_colors_[i]->sample_count;
      if (bound_colors_[i] == &guest_output_wrapper_) {
        fb_key.image_version = bound_colors_[i]->image_version;
      }
    }
    if (bound_depth_) {
      rp_key.depth_format = uint32_t(bound_depth_->tex_format);
      fb_key.views[fb_key.view_count++] = bound_depth_->attachment_view;
      if (fb_w == 0) {
        fb_w = bound_depth_->tex_width;
        fb_h = bound_depth_->tex_height;
        samples = bound_depth_->sample_count;
      }
    }
    rp_key.sample_count = samples;
    VkRenderPass rp = GetOrCreateRenderPass(rp_key);
    if (rp == VK_NULL_HANDLE) return;

    fb_key.render_pass = rp;
    fb_key.width = fb_w;
    fb_key.height = fb_h;
    VkFramebuffer fb = GetOrCreateFramebuffer(fb_key);
    if (fb == VK_NULL_HANDLE) return;

    VkRenderPassBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    begin.renderPass = rp;
    begin.framebuffer = fb;
    begin.renderArea = {{0, 0}, {fb_w, fb_h}};
    cp_.deferred_command_buffer().CmdVkBeginRenderPass(&begin, VK_SUBPASS_CONTENTS_INLINE);
    in_render_pass_ = true;
    active_fb_width_ = fb_w;
    active_fb_height_ = fb_h;
  }

  void CloseRenderPassIfOpen() {
    if (!in_render_pass_) return;
    cp_.deferred_command_buffer().CmdVkEndRenderPass();
    in_render_pass_ = false;
  }

  void FlushDescriptorBindings() {
    if (!active_layout_ || !active_layout_->has_resource_set || !bindings_dirty_) {
      return;
    }
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    VkDescriptorSetAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    alloc.descriptorPool = transient_pools_[pool_ring_index_];
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &active_layout_->resource_set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (dfn.vkAllocateDescriptorSets(dev, &alloc, &set) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanNativeRhi: transient descriptor pool exhausted");
      return;
    }

    std::vector<VkWriteDescriptorSet> writes;
    std::vector<VkDescriptorBufferInfo> buf_infos;
    std::vector<VkDescriptorImageInfo> img_infos;
    buf_infos.reserve(nrhi::kMaxBindingParams);
    img_infos.reserve(32);

    for (uint32_t i = 0; i < active_layout_->params.size(); ++i) {
      const auto& p = active_layout_->params[i];
      if (p.kind == nrhi::BindingParamKind::kConstantBuffer ||
          p.kind == nrhi::BindingParamKind::kBufferSrv) {
        const auto& b = pending_buffers_[i];
        if (!b.buffer) continue;
        buf_infos.push_back({b.buffer->buffer, b.offset, b.size ? b.size : VK_WHOLE_SIZE});
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set;
        w.dstBinding = p.kind == nrhi::BindingParamKind::kConstantBuffer
                           ? p.shader_register
                           : (kTextureRegisterShift + p.shader_register);
        w.descriptorCount = 1;
        w.descriptorType = p.kind == nrhi::BindingParamKind::kConstantBuffer
                               ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                               : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &buf_infos.back();
        writes.push_back(w);
      } else if (p.kind == nrhi::BindingParamKind::kTextureTable) {
        const auto& views = pending_textures_[i];
        if (views.empty()) continue;
        const size_t start = img_infos.size();
        for (auto* v : views) {
          img_infos.push_back(
              {VK_NULL_HANDLE, v->view,
               v->is_depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                           : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
        }
        VkWriteDescriptorSet w{};
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = set;
        w.dstBinding = kTextureRegisterShift + p.shader_register;
        w.descriptorCount = uint32_t(views.size());
        w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        w.pImageInfo = &img_infos[start];
        writes.push_back(w);
      }
    }

    if (!writes.empty()) {
      dfn.vkUpdateDescriptorSets(dev, uint32_t(writes.size()), writes.data(), 0, nullptr);
    }
    cp_.deferred_command_buffer().CmdVkBindDescriptorSets(
        VK_PIPELINE_BIND_POINT_GRAPHICS, active_layout_->pipeline_layout, 0, 1, &set, 0, nullptr);
    bindings_dirty_ = false;
  }

  // ---- nrhi::Device ----
  nrhi::Backend backend() const override { return nrhi::Backend::kVulkan; }
  uint64_t GetCurrentSubmission() const override { return cp_.GetCurrentSubmission(); }
  uint64_t GetCompletedSubmission() const override { return cp_.GetCompletedSubmission(); }

  nrhi::Buffer* CreateBuffer(const nrhi::BufferDesc& desc) override {
    if (desc.size == 0) return nullptr;
    auto* vdev = cp_.GetVulkanDevice();

    VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (desc.bind_class == nrhi::BufferBindClass::kFull) {
      usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    } else if (desc.bind_class == nrhi::BufferBindClass::kVertexIndex) {
      usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    }

    ui::vulkan::util::MemoryPurpose purpose = ui::vulkan::util::MemoryPurpose::kDeviceLocal;
    if (desc.heap == nrhi::HeapKind::kUpload) {
      purpose = ui::vulkan::util::MemoryPurpose::kUpload;
    } else if (desc.heap == nrhi::HeapKind::kReadback) {
      purpose = ui::vulkan::util::MemoryPurpose::kReadback;
    }

    auto buf = std::make_unique<VkBufferImpl>();
    buf->byte_size = desc.size;
    buf->heap = desc.heap;
    if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
            vdev, desc.size, usage, purpose, buf->buffer, buf->memory, &buf->memory_type,
            &buf->memory_size)) {
      REXGPU_ERROR("VulkanNativeRhi::CreateBuffer failed (size={})", desc.size);
      return nullptr;
    }
    return buf.release();
  }

  void DestroyBuffer(nrhi::Buffer* buffer) override {
    if (!buffer) return;
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    VkBuffer b = impl->buffer;
    VkDeviceMemory m = impl->memory;
    Defer([dfn, dev, b, m]() {
      if (b != VK_NULL_HANDLE) dfn.vkDestroyBuffer(dev, b, nullptr);
      if (m != VK_NULL_HANDLE) dfn.vkFreeMemory(dev, m, nullptr);
    });
    delete impl;
  }

  void* Map(nrhi::Buffer* buffer) override {
    if (!buffer) return nullptr;
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    auto* vdev = cp_.GetVulkanDevice();
    void* ptr = nullptr;
    if (vdev->functions().vkMapMemory(vdev->device(), impl->memory, 0, VK_WHOLE_SIZE, 0, &ptr) !=
        VK_SUCCESS) {
      return nullptr;
    }
    return ptr;
  }

  void Unmap(nrhi::Buffer* buffer) override {
    if (!buffer) return;
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    auto* vdev = cp_.GetVulkanDevice();
    if (impl->heap == nrhi::HeapKind::kUpload) {
      ui::vulkan::util::FlushMappedMemoryRange(vdev, impl->memory, impl->memory_type, 0,
                                               impl->memory_size, VK_WHOLE_SIZE);
    }
    vdev->functions().vkUnmapMemory(vdev->device(), impl->memory);
  }

  void FlushForWrite(nrhi::Buffer* buffer, uint64_t offset, uint64_t size) override {
    if (!buffer) return;
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    if (impl->heap != nrhi::HeapKind::kUpload) return;
    auto* vdev = cp_.GetVulkanDevice();
    ui::vulkan::util::FlushMappedMemoryRange(vdev, impl->memory, impl->memory_type, offset,
                                             impl->memory_size, size ? size : VK_WHOLE_SIZE);
  }

  void InvalidateForRead(nrhi::Buffer* buffer, uint64_t offset, uint64_t size) override {
    if (!buffer) return;
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    auto* vdev = cp_.GetVulkanDevice();
    if ((vdev->memory_types().host_coherent & (uint32_t(1) << impl->memory_type)) != 0) {
      return;
    }
    VkMappedMemoryRange range{};
    range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory = impl->memory;
    range.offset = offset;
    range.size = size ? size : VK_WHOLE_SIZE;
    vdev->functions().vkInvalidateMappedMemoryRanges(vdev->device(), 1, &range);
  }

  bool SupportsTextureFormat(nrhi::Format format) const override {
    const auto* vdev = cp_.GetVulkanDevice();
    VkFormatProperties properties{};
    vdev->vulkan_instance()->functions().vkGetPhysicalDeviceFormatProperties(
        vdev->physical_device(), ToVkFormat(format), &properties);
    constexpr VkFormatFeatureFlags kNeeded =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (properties.optimalTilingFeatures & kNeeded) == kNeeded;
  }

  nrhi::Texture* CreateTexture(const nrhi::TextureDesc& desc) override {
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    const VkFormat fmt = ToVkFormat(desc.format);
    if (fmt == VK_FORMAT_UNDEFINED) return nullptr;

    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = desc.kind == nrhi::TextureKind::k3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    if (desc.kind == nrhi::TextureKind::kCube) {
      ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    ci.format = fmt;
    ci.extent = {std::max(1u, desc.width), std::max(1u, desc.height),
                 desc.kind == nrhi::TextureKind::k3D ? std::max(1u, desc.depth_or_layers) : 1u};
    ci.mipLevels = std::max(1u, desc.mip_levels);
    ci.arrayLayers =
        desc.kind == nrhi::TextureKind::k3D ? 1u : std::max(1u, desc.depth_or_layers);
    ci.samples = ToVkSamples(desc.sample_count);
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (desc.usage & nrhi::kTextureUsageRenderTarget) {
      ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    if (desc.usage & nrhi::kTextureUsageDepthStencil) {
      ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    }
    if (desc.usage & nrhi::kTextureUsageCopySource) {
      ci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    auto tex = std::make_unique<VkTextureImpl>();
    tex->owned = true;
    tex->tex_width = desc.width;
    tex->tex_height = desc.height;
    tex->depth_or_layers = desc.depth_or_layers;
    tex->mip_levels = desc.mip_levels;
    tex->sample_count = std::max(1u, desc.sample_count);
    tex->tex_format = desc.format;

    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vdev, ci, ui::vulkan::util::MemoryPurpose::kDeviceLocal, tex->image, tex->memory)) {
      REXGPU_ERROR("VulkanNativeRhi::CreateTexture failed ({}x{} fmt={})", desc.width, desc.height,
                   uint32_t(desc.format));
      return nullptr;
    }

    if (desc.usage & (nrhi::kTextureUsageRenderTarget | nrhi::kTextureUsageDepthStencil)) {
      VkImageViewCreateInfo view_ci{};
      view_ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      view_ci.image = tex->image;
      view_ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view_ci.format = fmt;
      view_ci.subresourceRange.aspectMask = nrhi::IsDepthFormat(desc.format)
                                                ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                : VK_IMAGE_ASPECT_COLOR_BIT;
      view_ci.subresourceRange.levelCount = 1;
      view_ci.subresourceRange.layerCount = 1;
      if (dfn.vkCreateImageView(dev, &view_ci, nullptr, &tex->attachment_view) != VK_SUCCESS) {
        REXGPU_ERROR("VulkanNativeRhi::CreateTexture attachment view failed");
        dfn.vkDestroyImage(dev, tex->image, nullptr);
        dfn.vkFreeMemory(dev, tex->memory, nullptr);
        return nullptr;
      }
    }
    return tex.release();
  }

  void DestroyTexture(nrhi::Texture* texture) override {
    if (!texture || texture == &guest_output_wrapper_) return;
    auto* impl = static_cast<VkTextureImpl*>(texture);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    InvalidateFramebuffersUsingView(impl->attachment_view);
    VkImage img = impl->image;
    VkDeviceMemory mem = impl->memory;
    VkImageView view = impl->attachment_view;
    Defer([dfn, dev, img, mem, view]() {
      if (view != VK_NULL_HANDLE) dfn.vkDestroyImageView(dev, view, nullptr);
      if (img != VK_NULL_HANDLE) dfn.vkDestroyImage(dev, img, nullptr);
      if (mem != VK_NULL_HANDLE) dfn.vkFreeMemory(dev, mem, nullptr);
    });
    delete impl;
  }

  nrhi::TextureView* CreateTextureView(const nrhi::TextureViewDesc& desc) override {
    if (!desc.texture) return nullptr;
    auto* tex = static_cast<VkTextureImpl*>(desc.texture);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    const nrhi::Format fmt = desc.format == nrhi::Format::kUnknown ? tex->tex_format : desc.format;

    VkImageViewCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ci.image = tex->image;
    switch (desc.dimension) {
      case nrhi::ViewDimension::kCube:
        ci.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        break;
      case nrhi::ViewDimension::k3D:
        ci.viewType = VK_IMAGE_VIEW_TYPE_3D;
        break;
      default:
        ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        break;
    }
    ci.format = ToVkFormat(fmt);
    ci.components = {ToVkSwizzle(desc.swizzle[0]), ToVkSwizzle(desc.swizzle[1]),
                     ToVkSwizzle(desc.swizzle[2]), ToVkSwizzle(desc.swizzle[3])};
    ci.subresourceRange.aspectMask =
        nrhi::IsDepthFormat(fmt) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    ci.subresourceRange.baseMipLevel = desc.base_mip;
    ci.subresourceRange.levelCount = std::max(1u, desc.mip_count);
    ci.subresourceRange.baseArrayLayer = desc.base_layer;
    ci.subresourceRange.layerCount = std::max(1u, desc.layer_count);

    auto view = std::make_unique<VkTextureViewImpl>();
    view->is_depth = nrhi::IsDepthFormat(fmt);
    if (dfn.vkCreateImageView(dev, &ci, nullptr, &view->view) != VK_SUCCESS) {
      REXGPU_ERROR("VulkanNativeRhi::CreateTextureView failed");
      return nullptr;
    }
    return view.release();
  }

  void DestroyTextureView(nrhi::TextureView* view) override {
    if (!view) return;
    auto* impl = static_cast<VkTextureViewImpl*>(view);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    VkImageView v = impl->view;
    Defer([dfn, dev, v]() {
      if (v != VK_NULL_HANDLE) dfn.vkDestroyImageView(dev, v, nullptr);
    });
    delete impl;
  }

  nrhi::BindingLayout* CreateBindingLayout(const nrhi::BindingLayoutDesc& desc) override {
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();

    auto layout = std::make_unique<VkBindingLayoutImpl>();
    layout->params.assign(desc.params, desc.params + desc.param_count);
    layout->push_constant_offsets.resize(desc.param_count, 0);

    std::vector<VkDescriptorSetLayoutBinding> res_bindings;
    std::vector<VkPushConstantRange> push_ranges;
    uint32_t push_offset = 0;

    for (uint32_t i = 0; i < desc.param_count; ++i) {
      const auto& p = desc.params[i];
      if (p.kind == nrhi::BindingParamKind::kRootConstants) {
        layout->push_constant_offsets[i] = push_offset;
        VkPushConstantRange r{};
        r.stageFlags = ToVkStages(p.visibility);
        r.offset = push_offset;
        r.size = p.count * 4;
        push_ranges.push_back(r);
        push_offset += p.count * 4;
      } else {
        VkDescriptorSetLayoutBinding b{};
        b.stageFlags = ToVkStages(p.visibility);
        if (p.kind == nrhi::BindingParamKind::kConstantBuffer) {
          b.binding = p.shader_register;
          b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
          b.descriptorCount = 1;
        } else if (p.kind == nrhi::BindingParamKind::kBufferSrv) {
          b.binding = kTextureRegisterShift + p.shader_register;
          b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
          b.descriptorCount = 1;
        } else {
          b.binding = kTextureRegisterShift + p.shader_register;
          b.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
          b.descriptorCount = std::max(1u, p.count);
        }
        res_bindings.push_back(b);
      }
    }

    VkDescriptorSetLayoutCreateInfo set0_ci{};
    set0_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    set0_ci.bindingCount = uint32_t(res_bindings.size());
    set0_ci.pBindings = res_bindings.empty() ? nullptr : res_bindings.data();
    if (dfn.vkCreateDescriptorSetLayout(dev, &set0_ci, nullptr, &layout->resource_set_layout) !=
        VK_SUCCESS) {
      return nullptr;
    }
    layout->has_resource_set = !res_bindings.empty();

    std::vector<VkDescriptorSetLayout> set_layouts;
    set_layouts.push_back(layout->resource_set_layout);

    if (desc.sampler_count > 0) {
      std::vector<VkDescriptorSetLayoutBinding> samp_bindings;
      layout->samplers.resize(desc.sampler_count, VK_NULL_HANDLE);
      for (uint32_t i = 0; i < desc.sampler_count; ++i) {
        const auto& s = desc.samplers[i];
        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = s.filter == nrhi::Filter::kPoint ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        sci.minFilter = sci.magFilter;
        sci.mipmapMode = s.filter == nrhi::Filter::kPoint ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                                                          : VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci.addressModeU = ToVkAddress(s.address_u);
        sci.addressModeV = ToVkAddress(s.address_v);
        sci.addressModeW = ToVkAddress(s.address_w);
        sci.anisotropyEnable =
            (s.filter == nrhi::Filter::kAnisotropic && vdev->properties().samplerAnisotropy)
                ? VK_TRUE
                : VK_FALSE;
        sci.maxAnisotropy =
            sci.anisotropyEnable
                ? std::min(float(std::max(1u, s.max_anisotropy)),
                           vdev->properties().maxSamplerAnisotropy)
                : 1.0f;
        sci.compareEnable = s.comparison ? VK_TRUE : VK_FALSE;
        sci.compareOp = ToVkCompare(s.compare_func);
        sci.maxLod = VK_LOD_CLAMP_NONE;
        if (dfn.vkCreateSampler(dev, &sci, nullptr, &layout->samplers[i]) != VK_SUCCESS) {
          DestroyBindingLayout(layout.release());
          return nullptr;
        }
        VkDescriptorSetLayoutBinding sb{};
        sb.binding = s.shader_register;
        sb.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        sb.descriptorCount = 1;
        sb.stageFlags = ToVkStages(s.visibility);
        sb.pImmutableSamplers = &layout->samplers[i];
        samp_bindings.push_back(sb);
      }

      VkDescriptorSetLayoutCreateInfo set1_ci{};
      set1_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      set1_ci.bindingCount = uint32_t(samp_bindings.size());
      set1_ci.pBindings = samp_bindings.data();
      if (dfn.vkCreateDescriptorSetLayout(dev, &set1_ci, nullptr, &layout->sampler_set_layout) !=
          VK_SUCCESS) {
        DestroyBindingLayout(layout.release());
        return nullptr;
      }

      VkDescriptorPoolSize sp_size{VK_DESCRIPTOR_TYPE_SAMPLER, desc.sampler_count};
      VkDescriptorPoolCreateInfo sp_ci{};
      sp_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
      sp_ci.maxSets = 1;
      sp_ci.poolSizeCount = 1;
      sp_ci.pPoolSizes = &sp_size;
      if (dfn.vkCreateDescriptorPool(dev, &sp_ci, nullptr, &layout->sampler_pool) != VK_SUCCESS) {
        DestroyBindingLayout(layout.release());
        return nullptr;
      }

      VkDescriptorSetAllocateInfo s_alloc{};
      s_alloc.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      s_alloc.descriptorPool = layout->sampler_pool;
      s_alloc.descriptorSetCount = 1;
      s_alloc.pSetLayouts = &layout->sampler_set_layout;
      if (dfn.vkAllocateDescriptorSets(dev, &s_alloc, &layout->sampler_set) != VK_SUCCESS) {
        DestroyBindingLayout(layout.release());
        return nullptr;
      }
      layout->has_sampler_set = true;
      set_layouts.push_back(layout->sampler_set_layout);
    }

    VkPipelineLayoutCreateInfo pl_ci{};
    pl_ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl_ci.setLayoutCount = uint32_t(set_layouts.size());
    pl_ci.pSetLayouts = set_layouts.data();
    pl_ci.pushConstantRangeCount = uint32_t(push_ranges.size());
    pl_ci.pPushConstantRanges = push_ranges.empty() ? nullptr : push_ranges.data();
    if (dfn.vkCreatePipelineLayout(dev, &pl_ci, nullptr, &layout->pipeline_layout) != VK_SUCCESS) {
      DestroyBindingLayout(layout.release());
      return nullptr;
    }
    return layout.release();
  }

  void DestroyBindingLayout(nrhi::BindingLayout* layout) override {
    if (!layout) return;
    auto* impl = static_cast<VkBindingLayoutImpl*>(layout);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    auto pl = impl->pipeline_layout;
    auto sl0 = impl->resource_set_layout;
    auto sl1 = impl->sampler_set_layout;
    auto sp = impl->sampler_pool;
    auto samps = std::move(impl->samplers);
    Defer([dfn, dev, pl, sl0, sl1, sp, samps = std::move(samps)]() {
      if (pl != VK_NULL_HANDLE) dfn.vkDestroyPipelineLayout(dev, pl, nullptr);
      if (sp != VK_NULL_HANDLE) dfn.vkDestroyDescriptorPool(dev, sp, nullptr);
      if (sl1 != VK_NULL_HANDLE) dfn.vkDestroyDescriptorSetLayout(dev, sl1, nullptr);
      if (sl0 != VK_NULL_HANDLE) dfn.vkDestroyDescriptorSetLayout(dev, sl0, nullptr);
      for (VkSampler s : samps) {
        if (s != VK_NULL_HANDLE) dfn.vkDestroySampler(dev, s, nullptr);
      }
    });
    delete impl;
  }

  nrhi::Shader* CreateShader(const nrhi::ShaderDesc& desc) override {
    std::vector<uint32_t> compiled_spirv;
    const uint32_t* spirv_words = nullptr;
    size_t spirv_bytes = 0;
    if (desc.spirv && desc.spirv_size > 0 && (desc.spirv_size % 4) == 0) {
      spirv_words = static_cast<const uint32_t*>(desc.spirv);
      spirv_bytes = desc.spirv_size;
    } else if (desc.glsl_source && desc.glsl_source_size > 0) {
      const VkShaderStageFlagBits vk_stage = desc.stage == nrhi::ShaderStage::kVertex
                                                 ? VK_SHADER_STAGE_VERTEX_BIT
                                                 : VK_SHADER_STAGE_FRAGMENT_BIT;
      std::string err;
      if (!cp_.CompileGlslToSpirv(vk_stage,
                                  std::string_view(desc.glsl_source, desc.glsl_source_size),
                                  compiled_spirv, err)) {
        REXGPU_ERROR("VulkanNativeRhi::CreateShader GLSL compile failed: {}", err);
        return nullptr;
      }
      spirv_words = compiled_spirv.data();
      spirv_bytes = compiled_spirv.size() * sizeof(uint32_t);
    } else {
      REXGPU_ERROR("VulkanNativeRhi::CreateShader: valid SPIR-V or GLSL source required");
      return nullptr;
    }
    auto* vdev = cp_.GetVulkanDevice();
    VkShaderModule mod = ui::vulkan::util::CreateShaderModule(vdev, spirv_words, spirv_bytes);
    if (mod == VK_NULL_HANDLE) {
      REXGPU_ERROR("VulkanNativeRhi::CreateShader: vkCreateShaderModule failed");
      return nullptr;
    }
    auto s = std::make_unique<VkShaderImpl>();
    s->stage = desc.stage;
    s->module = mod;
    s->entry_point = (desc.spirv && desc.entry_point) ? desc.entry_point : "main";
    return s.release();
  }

  void DestroyShader(nrhi::Shader* shader) override {
    if (!shader) return;
    auto* impl = static_cast<VkShaderImpl*>(shader);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    VkShaderModule mod = impl->module;
    Defer([dfn, dev, mod]() {
      if (mod != VK_NULL_HANDLE) dfn.vkDestroyShaderModule(dev, mod, nullptr);
    });
    delete impl;
  }

  nrhi::Pipeline* CreateGraphicsPipeline(const nrhi::GraphicsPipelineDesc& desc) override {
    if (!desc.layout || !desc.vertex_shader) return nullptr;
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    auto* layout = static_cast<VkBindingLayoutImpl*>(desc.layout);
    auto* vs = static_cast<VkShaderImpl*>(desc.vertex_shader);
    auto* ps = static_cast<VkShaderImpl*>(desc.pixel_shader);

    RenderPassKey rp_key{};
    rp_key.color_count = std::min(desc.color_format_count, nrhi::kMaxRenderTargets);
    for (uint32_t i = 0; i < rp_key.color_count; ++i) {
      rp_key.color_formats[i] = uint32_t(desc.color_formats[i]);
    }
    rp_key.depth_format = uint32_t(desc.depth_format);
    rp_key.sample_count = std::max(1u, desc.sample_count);
    VkRenderPass rp = GetOrCreateRenderPass(rp_key);
    if (rp == VK_NULL_HANDLE) return nullptr;

    VkPipelineShaderStageCreateInfo stages[2]{};
    uint32_t stage_count = 0;
    stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[stage_count].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[stage_count].module = vs->module;
    stages[stage_count].pName = vs->entry_point.c_str();
    ++stage_count;
    if (ps) {
      stages[stage_count].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[stage_count].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[stage_count].module = ps->module;
      stages[stage_count].pName = ps->entry_point.c_str();
      ++stage_count;
    }

    std::vector<VkVertexInputBindingDescription> v_bindings;
    for (uint32_t i = 0; i < std::min(desc.vertex_stride_count, nrhi::kMaxVertexBuffers); ++i) {
      if (desc.vertex_strides[i] > 0) {
        v_bindings.push_back({i, desc.vertex_strides[i], VK_VERTEX_INPUT_RATE_VERTEX});
      }
    }
    std::vector<VkVertexInputAttributeDescription> v_attrs;
    v_attrs.reserve(desc.vertex_attr_count);
    for (uint32_t i = 0; i < desc.vertex_attr_count; ++i) {
      const auto& a = desc.vertex_attrs[i];
      v_attrs.push_back({a.location, a.slot, ToVkFormat(a.format), a.offset});
    }

    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = uint32_t(v_bindings.size());
    vi.pVertexBindingDescriptions = v_bindings.empty() ? nullptr : v_bindings.data();
    vi.vertexAttributeDescriptionCount = uint32_t(v_attrs.size());
    vi.pVertexAttributeDescriptions = v_attrs.empty() ? nullptr : v_attrs.data();

    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = desc.topology == nrhi::PrimitiveTopology::kTriangleStrip
                      ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
                      : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = ToVkCull(desc.cull_mode);
    // Negative-height viewport matches D3D12 clip-space orientation and winding directly.
    rs.frontFace =
        desc.front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable =
        (desc.depth_stencil.depth_bias != 0 || desc.depth_stencil.slope_scaled_depth_bias != 0.0f)
            ? VK_TRUE
            : VK_FALSE;
    rs.depthBiasConstantFactor = float(desc.depth_stencil.depth_bias);
    rs.depthBiasSlopeFactor = desc.depth_stencil.slope_scaled_depth_bias;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = ToVkSamples(desc.sample_count);

    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = desc.depth_stencil.depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = desc.depth_stencil.depth_write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = ToVkCompare(desc.depth_stencil.depth_func);

    std::vector<VkPipelineColorBlendAttachmentState> cb_atts(rp_key.color_count);
    for (uint32_t i = 0; i < rp_key.color_count; ++i) {
      const auto& b = desc.blend[i];
      auto& a = cb_atts[i];
      a.blendEnable = b.enabled ? VK_TRUE : VK_FALSE;
      a.srcColorBlendFactor = ToVkBlendFactor(b.src_color);
      a.dstColorBlendFactor = ToVkBlendFactor(b.dst_color);
      a.colorBlendOp = ToVkBlendOp(b.color_op);
      a.srcAlphaBlendFactor = ToVkBlendFactor(b.src_alpha);
      a.dstAlphaBlendFactor = ToVkBlendFactor(b.dst_alpha);
      a.alphaBlendOp = ToVkBlendOp(b.alpha_op);
      a.colorWriteMask = b.write_mask & 0x0F;
    }

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = uint32_t(cb_atts.size());
    cb.pAttachments = cb_atts.empty() ? nullptr : cb_atts.data();

    VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo gp_ci{};
    gp_ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp_ci.stageCount = stage_count;
    gp_ci.pStages = stages;
    gp_ci.pVertexInputState = &vi;
    gp_ci.pInputAssemblyState = &ia;
    gp_ci.pViewportState = &vp;
    gp_ci.pRasterizationState = &rs;
    gp_ci.pMultisampleState = &ms;
    gp_ci.pDepthStencilState = &ds;
    gp_ci.pColorBlendState = &cb;
    gp_ci.pDynamicState = &dyn;
    gp_ci.layout = layout->pipeline_layout;
    gp_ci.renderPass = rp;
    gp_ci.subpass = 0;

    auto pipe = std::make_unique<VkPipelineImpl>();
    pipe->compatible_render_pass = rp;
    if (dfn.vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp_ci, nullptr, &pipe->pipeline) !=
        VK_SUCCESS) {
      REXGPU_ERROR("VulkanNativeRhi::CreateGraphicsPipeline failed");
      return nullptr;
    }
    return pipe.release();
  }

  void DestroyGraphicsPipeline(nrhi::Pipeline* pipeline) override {
    if (!pipeline) return;
    auto* impl = static_cast<VkPipelineImpl*>(pipeline);
    auto* vdev = cp_.GetVulkanDevice();
    const auto& dfn = vdev->functions();
    const VkDevice dev = vdev->device();
    VkPipeline p = impl->pipeline;
    Defer([dfn, dev, p]() {
      if (p != VK_NULL_HANDLE) dfn.vkDestroyPipeline(dev, p, nullptr);
    });
    delete impl;
  }

  // ---- Frame lifecycle ----
  nrhi::Cmd* BeginFrame(VkImage guest_output_image, VkImageView guest_output_view,
                        uint64_t guest_output_version, uint32_t width, uint32_t height,
                        nrhi::Texture*& guest_output_out) {
    // Poll completed submission fences now so deferred frees and the transient
    // descriptor pool ring always observe up-to-date GPU completion state even
    // when IssueSwap runs inside an already-open frame submission.
    const uint64_t completed = cp_.PollCompletedSubmission();
    CollectGarbage();

    // Evict any cached guest-output framebuffer whose dimensions or version no longer match
    // (or cap guest-output framebuffers cleanly to avoid unbounded growth across resizes).
    if (guest_output_wrapper_.tex_width != width || guest_output_wrapper_.tex_height != height) {
      for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
        if (it->first.image_version != 0 &&
            (it->first.width != width || it->first.height != height)) {
          VkFramebuffer fb = it->second;
          auto* vdev = cp_.GetVulkanDevice();
          const auto& dfn = vdev->functions();
          const VkDevice dev = vdev->device();
          Defer([dfn, dev, fb]() { dfn.vkDestroyFramebuffer(dev, fb, nullptr); });
          it = framebuffers_.erase(it);
        } else {
          ++it;
        }
      }
    }
    guest_output_wrapper_.image = guest_output_image;
    guest_output_wrapper_.attachment_view = guest_output_view;
    guest_output_wrapper_.image_version = guest_output_version ? guest_output_version : 1;
    guest_output_wrapper_.owned = false;
    guest_output_wrapper_.tex_width = width;
    guest_output_wrapper_.tex_height = height;
    guest_output_wrapper_.tex_format = nrhi::Format::kR10G10B10A2_UNORM;
    guest_output_out = &guest_output_wrapper_;

    // Pick a transient descriptor pool whose last GPU submission has already completed.
    // If every slot is still in flight (e.g., burst multi-submission frames), wait for
    // the oldest pool's submission before resetting so we never corrupt an active pool
    // or exhaust descriptor sets.
    uint32_t chosen = UINT32_MAX;
    uint32_t oldest = (pool_ring_index_ + 1) % kPoolRingSize;
    for (uint32_t step = 1; step <= kPoolRingSize; ++step) {
      const uint32_t cand = (pool_ring_index_ + step) % kPoolRingSize;
      if (pool_ring_submissions_[cand] <= completed) {
        chosen = cand;
        break;
      }
      if (pool_ring_submissions_[cand] < pool_ring_submissions_[oldest]) {
        oldest = cand;
      }
    }
    if (chosen == UINT32_MAX) {
      chosen = oldest;
      cp_.AwaitSubmission(pool_ring_submissions_[chosen]);
    }
    pool_ring_index_ = chosen;
    auto* vdev = cp_.GetVulkanDevice();
    vdev->functions().vkResetDescriptorPool(vdev->device(), transient_pools_[pool_ring_index_], 0);
    pool_ring_submissions_[pool_ring_index_] = GetCurrentSubmission();

    // Ensure viewport, scissor, and external pipeline state are freshly emitted
    // for native passes and cannot inherit stale values from emulated draws.
    cp_.InvalidateExternalGraphicsState();

    in_render_pass_ = false;
    bound_color_count_ = 0;
    bound_depth_ = nullptr;
    active_layout_ = nullptr;
    bindings_dirty_ = false;
    for (auto& b : pending_buffers_) b = {};
    for (auto& t : pending_textures_) t.clear();
    return this;
  }

  void EndFrame() {
    CloseRenderPassIfOpen();
    // If the picture wasn't finished, the normal one is drawn next: nothing set here counts.
    cp_.InvalidateExternalGraphicsState();
    bound_color_count_ = 0;
    bound_depth_ = nullptr;
  }

  // ---- nrhi::Cmd ----
  void Transition(nrhi::Texture* texture, nrhi::ResourceState before,
                  nrhi::ResourceState after) override {
    if (!texture) return;
    if (before == after && before != nrhi::ResourceState::kDepthWrite &&
        before != nrhi::ResourceState::kRenderTarget) {
      return;
    }
    CloseRenderPassIfOpen();
    auto* tex = static_cast<VkTextureImpl*>(texture);
    const bool is_depth = nrhi::IsDepthFormat(tex->tex_format);
    const VkStateInfo src = ToVkState(before, is_depth);
    const VkStateInfo dst = ToVkState(after, is_depth);

    VkImageMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = src.access;
    barrier.dstAccessMask = dst.access;
    barrier.oldLayout = src.layout;
    barrier.newLayout = dst.layout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = tex->image;
    barrier.subresourceRange.aspectMask =
        is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = VK_REMAINING_ARRAY_LAYERS;

    cp_.deferred_command_buffer().CmdVkPipelineBarrier(src.stage, dst.stage, 0, 0, nullptr, 0,
                                                       nullptr, 1, &barrier);
  }

  void SetRenderTargets(nrhi::Texture* const* color_targets, uint32_t color_count,
                        nrhi::Texture* depth_target) override {
    CloseRenderPassIfOpen();
    bound_color_count_ = std::min(color_count, nrhi::kMaxRenderTargets);
    for (uint32_t i = 0; i < bound_color_count_; ++i) {
      bound_colors_[i] = static_cast<VkTextureImpl*>(color_targets[i]);
    }
    bound_depth_ = static_cast<VkTextureImpl*>(depth_target);
  }

  void ClearRenderTarget(nrhi::Texture* target, const float rgba[4]) override {
    if (!target) return;
    auto* tex = static_cast<VkTextureImpl*>(target);
    // If target is currently bound in the active render target set, clear via
    // vkCmdClearAttachments inside the render pass (keeps COLOR_ATTACHMENT_OPTIMAL).
    uint32_t color_index = UINT32_MAX;
    for (uint32_t i = 0; i < bound_color_count_; ++i) {
      if (bound_colors_[i] == tex) {
        color_index = i;
        break;
      }
    }
    if (color_index != UINT32_MAX) {
      EnsureRenderPassOpen();
      VkClearAttachment att{};
      att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      att.colorAttachment = color_index;
      std::memcpy(att.clearValue.color.float32, rgba, sizeof(float) * 4);
      VkClearRect rect{};
      rect.rect = {{0, 0}, {active_fb_width_, active_fb_height_}};
      rect.baseArrayLayer = 0;
      rect.layerCount = 1;
      cp_.deferred_command_buffer().CmdVkClearAttachments(1, &att, 1, &rect);
      return;
    }
    // Otherwise bind temporarily as a single render target and clear it cleanly.
    nrhi::Texture* prev_colors[nrhi::kMaxRenderTargets];
    const uint32_t prev_count = bound_color_count_;
    for (uint32_t i = 0; i < prev_count; ++i) prev_colors[i] = bound_colors_[i];
    nrhi::Texture* prev_depth = bound_depth_;
    SetRenderTargets(&target, 1, nullptr);
    ClearRenderTarget(target, rgba);
    SetRenderTargets(prev_colors, prev_count, prev_depth);
  }

  void ClearDepthStencil(nrhi::Texture* target, float depth) override {
    if (!target) return;
    auto* tex = static_cast<VkTextureImpl*>(target);
    if (bound_depth_ == tex) {
      EnsureRenderPassOpen();
      VkClearAttachment att{};
      att.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
      att.clearValue.depthStencil.depth = depth;
      att.clearValue.depthStencil.stencil = 0;
      VkClearRect rect{};
      rect.rect = {{0, 0}, {active_fb_width_, active_fb_height_}};
      rect.baseArrayLayer = 0;
      rect.layerCount = 1;
      cp_.deferred_command_buffer().CmdVkClearAttachments(1, &att, 1, &rect);
      return;
    }
    nrhi::Texture* prev_colors[nrhi::kMaxRenderTargets];
    const uint32_t prev_count = bound_color_count_;
    for (uint32_t i = 0; i < prev_count; ++i) prev_colors[i] = bound_colors_[i];
    nrhi::Texture* prev_depth = bound_depth_;
    SetRenderTargets(nullptr, 0, target);
    ClearDepthStencil(target, depth);
    SetRenderTargets(prev_colors, prev_count, prev_depth);
  }

  void SetViewport(float x, float y, float width, float height, float min_depth,
                   float max_depth) override {
    // Negative height (Vulkan 1.1 core) matches D3D12 clip-space Y orientation.
    VkViewport vp{x, y + height, width, -height, min_depth, max_depth};
    cp_.SetViewport(vp);
  }

  void SetScissor(int32_t left, int32_t top, int32_t right, int32_t bottom) override {
    VkRect2D sc{{std::max(0, left), std::max(0, top)},
                {uint32_t(std::max(0, right - left)), uint32_t(std::max(0, bottom - top))}};
    cp_.SetScissor(sc);
  }

  void SetBindingLayout(nrhi::BindingLayout* layout) override {
    auto* impl = static_cast<VkBindingLayoutImpl*>(layout);
    active_layout_ = impl;
    bindings_dirty_ = true;
    for (auto& b : pending_buffers_) b = {};
    for (auto& t : pending_textures_) t.clear();
    if (impl && impl->has_sampler_set) {
      cp_.deferred_command_buffer().CmdVkBindDescriptorSets(
          VK_PIPELINE_BIND_POINT_GRAPHICS, impl->pipeline_layout, 1, 1, &impl->sampler_set, 0,
          nullptr);
    }
  }

  void SetPipeline(nrhi::Pipeline* pipeline) override {
    auto* impl = static_cast<VkPipelineImpl*>(pipeline);
    if (impl) {
      cp_.BindExternalGraphicsPipeline(impl->pipeline);
    }
  }

  void SetRootConstants(uint32_t param_index, const void* data, uint32_t dword_count,
                        uint32_t offset_dwords) override {
    if (!active_layout_ || param_index >= active_layout_->params.size()) return;
    const auto& p = active_layout_->params[param_index];
    const uint32_t offset_bytes = active_layout_->push_constant_offsets[param_index] + offset_dwords * 4;
    cp_.deferred_command_buffer().CmdVkPushConstants(
        active_layout_->pipeline_layout, ToVkStages(p.visibility), offset_bytes, dword_count * 4,
        data);
  }

  void SetConstantBuffer(uint32_t param_index, nrhi::Buffer* buffer, uint64_t offset,
                         uint64_t size) override {
    if (param_index >= nrhi::kMaxBindingParams) return;
    pending_buffers_[param_index] = {static_cast<VkBufferImpl*>(buffer), offset, size};
    bindings_dirty_ = true;
  }

  void SetBufferSrv(uint32_t param_index, nrhi::Buffer* buffer, uint64_t offset,
                    uint64_t size) override {
    if (param_index >= nrhi::kMaxBindingParams) return;
    pending_buffers_[param_index] = {static_cast<VkBufferImpl*>(buffer), offset, size};
    bindings_dirty_ = true;
  }

  void SetTextureTable(uint32_t param_index, nrhi::TextureView* const* views,
                       uint32_t count) override {
    if (param_index >= nrhi::kMaxBindingParams) return;
    auto& dst = pending_textures_[param_index];
    dst.clear();
    dst.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      dst.push_back(static_cast<VkTextureViewImpl*>(views[i]));
    }
    bindings_dirty_ = true;
  }

  void SetVertexBuffer(uint32_t slot, nrhi::Buffer* buffer, uint64_t offset, uint32_t /*stride*/,
                       uint64_t /*size*/) override {
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    VkBuffer b = impl->buffer;
    VkDeviceSize off = offset;
    cp_.deferred_command_buffer().CmdVkBindVertexBuffers(slot, 1, &b, &off);
  }

  void SetIndexBuffer(nrhi::Buffer* buffer, uint64_t offset, uint64_t /*size*/,
                      bool is_32bit) override {
    auto* impl = static_cast<VkBufferImpl*>(buffer);
    cp_.deferred_command_buffer().CmdVkBindIndexBuffer(
        impl->buffer, offset, is_32bit ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
  }

  void SetPrimitiveTopology(nrhi::PrimitiveTopology /*topology*/) override {
    // Baked into VkPipelineInputAssemblyStateCreateInfo per pipeline.
  }

  void Draw(uint32_t vertex_count, uint32_t start_vertex) override {
    EnsureRenderPassOpen();
    FlushDescriptorBindings();
    cp_.deferred_command_buffer().CmdVkDraw(vertex_count, 1, start_vertex, 0);
  }

  void DrawIndexed(uint32_t index_count, uint32_t start_index, int32_t base_vertex) override {
    EnsureRenderPassOpen();
    FlushDescriptorBindings();
    cp_.deferred_command_buffer().CmdVkDrawIndexed(index_count, 1, start_index, base_vertex, 0);
  }

  void CopyBufferRegion(nrhi::Buffer* dst, uint64_t dst_offset, nrhi::Buffer* src,
                        uint64_t src_offset, uint64_t size) override {
    CloseRenderPassIfOpen();
    auto* d = static_cast<VkBufferImpl*>(dst);
    auto* s = static_cast<VkBufferImpl*>(src);
    VkBufferCopy region{src_offset, dst_offset, size};
    cp_.deferred_command_buffer().CmdVkCopyBuffer(s->buffer, d->buffer, 1, &region);
    // Synchronize the transfer write with subsequent vertex/index/shader reads in the same frame.
    VkBufferMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                            VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = d->buffer;
    barrier.offset = dst_offset;
    barrier.size = size;
    cp_.deferred_command_buffer().CmdVkPipelineBarrier(
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 1, &barrier, 0, nullptr);
  }

  void CopyBufferToTexture(nrhi::Texture* dst, uint32_t mip, uint32_t layer, nrhi::Buffer* src,
                           uint64_t src_offset, uint32_t row_pitch, uint32_t width,
                           uint32_t height) override {
    CloseRenderPassIfOpen();
    auto* d = static_cast<VkTextureImpl*>(dst);
    auto* s = static_cast<VkBufferImpl*>(src);
    const uint32_t bw = nrhi::FormatBlockWidth(d->tex_format);
    const uint32_t bb = nrhi::FormatBlockBytes(d->tex_format);
    const uint32_t row_texels = bb ? (row_pitch / bb) * bw : width;

    VkBufferImageCopy region{};
    region.bufferOffset = src_offset;
    region.bufferRowLength = row_texels;
    region.bufferImageHeight = 0;
    region.imageSubresource.aspectMask = nrhi::IsDepthFormat(d->tex_format)
                                             ? VK_IMAGE_ASPECT_DEPTH_BIT
                                             : VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = mip;
    region.imageSubresource.baseArrayLayer = layer;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {std::max(1u, width), std::max(1u, height), 1};
    cp_.deferred_command_buffer().CmdVkCopyBufferToImage(
        s->buffer, d->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  }

  void ResolveTexture(nrhi::Texture* dst, nrhi::Texture* src) override {
    CloseRenderPassIfOpen();
    auto* d = static_cast<VkTextureImpl*>(dst);
    auto* s = static_cast<VkTextureImpl*>(src);
    VkImageResolve region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {d->tex_width, d->tex_height, 1};
    cp_.deferred_command_buffer().CmdVkResolveImage(
        s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  }

  void CopyTextureToBuffer(nrhi::Buffer* dst, uint64_t dst_offset, uint32_t dst_row_pitch,
                           nrhi::Texture* src, uint32_t width, uint32_t height) override {
    CloseRenderPassIfOpen();
    auto* d = static_cast<VkBufferImpl*>(dst);
    auto* s = static_cast<VkTextureImpl*>(src);
    const uint32_t bw = nrhi::FormatBlockWidth(s->tex_format);
    const uint32_t bb = nrhi::FormatBlockBytes(s->tex_format);
    const uint32_t row_texels = bb ? (dst_row_pitch / bb) * bw : width;

    VkBufferImageCopy region{};
    region.bufferOffset = dst_offset;
    region.bufferRowLength = row_texels;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    cp_.deferred_command_buffer().CmdVkCopyImageToBuffer(
        s->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, d->buffer, 1, &region);
  }

  struct PendingBuffer {
    VkBufferImpl* buffer = nullptr;
    uint64_t offset = 0;
    uint64_t size = 0;
  };

  VulkanCommandProcessor& cp_;
  bool initialized_ = false;
  std::mutex mutex_;

  VkDescriptorPool transient_pools_[kPoolRingSize]{};
  uint64_t pool_ring_submissions_[kPoolRingSize]{};
  uint32_t pool_ring_index_ = 0;

  std::unordered_map<RenderPassKey, VkRenderPass, RenderPassKeyHash> render_passes_;
  std::unordered_map<FramebufferKey, VkFramebuffer, FramebufferKeyHash> framebuffers_;
  std::deque<DeferredDestroy> deferred_;

  VkTextureImpl guest_output_wrapper_;
  bool in_render_pass_ = false;
  uint32_t active_fb_width_ = 0;
  uint32_t active_fb_height_ = 0;
  VkTextureImpl* bound_colors_[nrhi::kMaxRenderTargets]{};
  uint32_t bound_color_count_ = 0;
  VkTextureImpl* bound_depth_ = nullptr;

  VkBindingLayoutImpl* active_layout_ = nullptr;
  bool bindings_dirty_ = false;
  PendingBuffer pending_buffers_[nrhi::kMaxBindingParams]{};
  std::vector<VkTextureViewImpl*> pending_textures_[nrhi::kMaxBindingParams];
};

VulkanNativeRhi::VulkanNativeRhi(VulkanCommandProcessor& command_processor)
    : impl_(std::make_unique<Impl>(command_processor)) {}

VulkanNativeRhi::~VulkanNativeRhi() {
  Shutdown();
}

bool VulkanNativeRhi::Initialize() {
  return impl_->Init();
}

void VulkanNativeRhi::Shutdown() {
  if (impl_) {
    impl_->ShutdownAll();
  }
}

nrhi::Device* VulkanNativeRhi::device() {
  return impl_.get();
}

nrhi::Cmd* VulkanNativeRhi::BeginFrame(VkImage guest_output_image, VkImageView guest_output_view,
                                       uint64_t guest_output_version, uint32_t width,
                                       uint32_t height, nrhi::Texture*& guest_output_out) {
  return impl_->BeginFrame(guest_output_image, guest_output_view, guest_output_version, width,
                           height, guest_output_out);
}

void VulkanNativeRhi::EndFrame() {
  impl_->EndFrame();
}

}  // namespace rex::graphics::vulkan
