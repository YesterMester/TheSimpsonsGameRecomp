/**
 * Screen filters (screen_filter.h), Vulkan: a compute pass over the guest
 * output image after the swap's gamma, anti-aliasing and colour grading, in
 * place (each pixel reads only itself), so the filter is in what is presented
 * and in captures of the guest output. Runs only while a filter is set.
 */

#include <array>
#include <string>
#include <vector>

#include <rex/graphics/screen_filter.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::vulkan {

namespace {

struct ScreenFilterConstants {
  uint32_t width;
  uint32_t height;
  uint32_t filter;
  uint32_t reserved;
};

// The guest output holds gamma-encoded colours; the filters work on them.
constexpr const char* kScreenFilterShader = R"(#version 450
layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;
layout(push_constant) uniform XeScreenFilterConstants {
  uvec2 xe_size;
  uint xe_filter;
  uint xe_reserved;
};
layout(set = 0, binding = 0, rgb10_a2) uniform image2D xe_image;

float XeLuma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Film grain: a hash of the pixel, in cells about one 720p pixel wide.
float XeGrain(uvec2 p) {
  uvec2 q = uvec2(vec2(p) * (720.0 / float(xe_size.y)));
  uint h = q.x * 0x8DA6B343u ^ q.y * 0xD8163841u ^ 0x2E1B2138u;
  h = (h ^ (h >> 15u)) * 0x2C1B3C6Du;
  h = (h ^ (h >> 12u)) * 0x297A2D39u;
  h ^= h >> 15u;
  return float(h >> 8u) * (1.0 / 16777216.0) - 0.5;
}

// Darkening towards the corners: 1 in the middle, 1 - strength at a corner.
float XeVignette(vec2 p, float strength) {
  vec2 d = (p - 0.5 * vec2(xe_size)) / (0.5 * length(vec2(xe_size)));
  return 1.0 - strength * smoothstep(0.45, 1.0, length(d));
}

vec3 XeSaturate(vec3 c, float amount) { return mix(vec3(XeLuma(c)), c, amount); }

void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, xe_size))) {
    return;
  }
  vec4 texel = imageLoad(xe_image, ivec2(pixel));
  vec3 c = texel.rgb;
  vec2 p = vec2(pixel) + 0.5;
  float y = XeLuma(c);
  if (xe_filter == 1u) {
    // Black and white, with a little more contrast in the middle.
    c = vec3(mix(y, smoothstep(0.0, 1.0, y), 0.3));
  } else if (xe_filter == 2u) {
    // Sepia: the brightness between dark brown and cream.
    c = mix(vec3(0.16, 0.09, 0.04), vec3(1.0, 0.93, 0.76), y);
  } else if (xe_filter == 3u) {
    // Vintage: faded and warm, darker corners, grain.
    c = XeSaturate(c, 0.6) * vec3(1.07, 1.0, 0.85);
    c = 0.07 + 0.86 * c;
    c *= XeVignette(p, 0.35);
    c += 0.035 * XeGrain(pixel);
  } else if (xe_filter == 4u) {
    // Noir: hard black and white, dark corners, grain.
    c = vec3(smoothstep(0.08, 0.85, y)) * XeVignette(p, 0.55);
    c += 0.05 * XeGrain(pixel);
  } else if (xe_filter == 5u) {
    // Vivid: more saturation and contrast.
    c = (XeSaturate(c, 1.4) - 0.5) * 1.1 + 0.5;
  } else if (xe_filter == 6u) {
    // Comic: printed colours in a few levels, with halftone dots in the
    // darker tones on a grid turned 45 degrees (cells 6 pixels at 720p).
    c = floor(XeSaturate(c, 1.3) * 5.0 + 0.5) / 5.0;
    float cell = 6.0 * float(xe_size.y) / 720.0;
    vec2 rotated = mat2(0.7071, 0.7071, -0.7071, 0.7071) * p / cell;
    float distance_to_dot = length(fract(rotated) - 0.5);
    float radius = 0.5 * sqrt(clamp(1.0 - y * 1.15, 0.0, 1.0));
    float edge = 0.5 / cell;
    float in_dot = (1.0 - smoothstep(radius - edge, radius + edge, distance_to_dot)) *
                   smoothstep(0.0, edge, radius);
    c *= 1.0 - 0.3 * in_dot;
  }
  imageStore(xe_image, ivec2(pixel), vec4(clamp(c, 0.0, 1.0), texel.a));
}
)";

}  // namespace

bool VulkanCommandProcessor::EnsureScreenFilter() {
  if (screen_filter_pipeline_ != VK_NULL_HANDLE) {
    return true;
  }
  if (screen_filter_failed_) {
    return false;
  }
  screen_filter_failed_ = true;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  VkPushConstantRange push_constant_range;
  push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_constant_range.offset = 0;
  push_constant_range.size = sizeof(ScreenFilterConstants);
  VkPipelineLayoutCreateInfo pipeline_layout_create_info{};
  pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_create_info.setLayoutCount = 1;
  pipeline_layout_create_info.pSetLayouts = &swap_descriptor_set_layout_storage_image_;
  pipeline_layout_create_info.pushConstantRangeCount = 1;
  pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                 &screen_filter_pipeline_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("Screen filter: failed to create the pipeline layout");
    return false;
  }
  std::vector<uint32_t> spirv;
  std::string error;
  if (!CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, kScreenFilterShader, spirv, error)) {
    REXGPU_ERROR("Screen filter: failed to compile the shader: {}", error);
    return false;
  }
  screen_filter_pipeline_ = ui::vulkan::util::CreateComputePipeline(
      vulkan_device, screen_filter_pipeline_layout_, spirv.data(),
      sizeof(uint32_t) * spirv.size());
  if (screen_filter_pipeline_ == VK_NULL_HANDLE) {
    REXGPU_ERROR("Screen filter: failed to create the pipeline");
    return false;
  }
  VkDescriptorPoolSize pool_size;
  pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  pool_size.descriptorCount = kMaxFramesInFlight;
  VkDescriptorPoolCreateInfo pool_create_info{};
  pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_create_info.maxSets = kMaxFramesInFlight;
  pool_create_info.poolSizeCount = 1;
  pool_create_info.pPoolSizes = &pool_size;
  if (dfn.vkCreateDescriptorPool(device, &pool_create_info, nullptr,
                                 &screen_filter_descriptor_pool_) != VK_SUCCESS) {
    REXGPU_ERROR("Screen filter: failed to create the descriptor pool");
    return false;
  }
  std::array<VkDescriptorSetLayout, kMaxFramesInFlight> layouts;
  layouts.fill(swap_descriptor_set_layout_storage_image_);
  VkDescriptorSetAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = screen_filter_descriptor_pool_;
  allocate_info.descriptorSetCount = kMaxFramesInFlight;
  allocate_info.pSetLayouts = layouts.data();
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, screen_filter_descriptors_.data()) !=
      VK_SUCCESS) {
    REXGPU_ERROR("Screen filter: failed to allocate the descriptor sets");
    return false;
  }
  screen_filter_failed_ = false;
  REXGPU_INFO("Screen filter: ready");
  return true;
}

void VulkanCommandProcessor::RecordScreenFilter(VkImage image, VkImageView image_view,
                                                uint32_t width, uint32_t height,
                                                uint32_t frame_index, uint32_t filter) {
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  VkDescriptorSet set = screen_filter_descriptors_[frame_index % kMaxFramesInFlight];
  VkDescriptorImageInfo image_info{};
  image_info.imageView = image_view;
  image_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkWriteDescriptorSet write{};
  write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  write.dstSet = set;
  write.dstBinding = 0;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  write.pImageInfo = &image_info;
  dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);

  // The swap's last pass wrote the image; this pass reads and writes it.
  PushImageMemoryBarrier(image, ui::vulkan::util::InitializeSubresourceRange(),
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
                         VK_QUEUE_FAMILY_IGNORED, false);
  SubmitBarriers(true);
  deferred_command_buffer_.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                                   screen_filter_pipeline_layout_, 0, 1, &set, 0,
                                                   nullptr);
  const ScreenFilterConstants constants = {width, height, filter, 0};
  deferred_command_buffer_.CmdVkPushConstants(screen_filter_pipeline_layout_,
                                              VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants),
                                              &constants);
  BindExternalComputePipeline(screen_filter_pipeline_);
  deferred_command_buffer_.CmdVkDispatch((width + 15) / 16, (height + 7) / 8, 1);
}

void VulkanCommandProcessor::DestroyScreenFilter() {
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                         screen_filter_descriptor_pool_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, screen_filter_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         screen_filter_pipeline_layout_);
  screen_filter_descriptors_ = {};
}

}  // namespace rex::graphics::vulkan
