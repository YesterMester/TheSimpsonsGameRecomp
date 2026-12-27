/**
 * SMAA 1x as the swap post effect (swap_post_effect = smaa) on Vulkan. The
 * Direct3D renderers run the same passes in HLSL (swap_post.cpp).
 *
 * Enhanced Subpixel Morphological Antialiasing (Jimenez et al., MIT licence,
 * thirdparty/smaa) in its three passes, as compute shaders compiled from the
 * reference SMAA.hlsl (SMAA_GLSL_4, the High preset) at first use:
 *
 *   1. luma edge detection of the gamma-corrected frame (the FXAA source
 *      image, RGBA16F) into an RGBA8 edges image;
 *   2. blending weights from the edges and SMAA's area and search lookup
 *      textures into an RGBA8 weights image;
 *   3. neighbourhood blending of the frame with those weights into the guest
 *      output image, followed by the colour grading every swap pass applies.
 *
 * Compute shaders can't discard: where the reference edge detection discards
 * a pixel without edges (leaving the cleared target's zero), this one stores
 * zero edges, which is the same.
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

#include <rex/assert.h>
#include <rex/graphics/swap_post.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

#include "thirdparty/smaa/AreaTex.h"
#include "thirdparty/smaa/SearchTex.h"

namespace rex::graphics::vulkan {

// command_processor.cpp: inserts XeGrade (the colour grading settings, or
// nothing) after a swap compute shader's #version line.
std::string SwapColorGradeSource(std::string source);

namespace {

constexpr uint32_t kGroupWidth = 16;
constexpr uint32_t kGroupHeight = 8;
constexpr VkFormat kSmaaWorkFormat = VK_FORMAT_R8G8B8A8_UNORM;

std::string SmaaLibrary() { return swap_post::SmaaLibrarySource(); }

std::string SmaaShader(const std::string& library, const char* body) {
  std::string source =
      "#version 450\n"
      "layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;\n"
      // 1 / width, 1 / height, width, height.
      "layout(push_constant) uniform XeSmaaConstants { vec4 xe_smaa_metrics; };\n"
      "#define SMAA_RT_METRICS xe_smaa_metrics\n"
      "#define SMAA_GLSL_4\n"
      "#define SMAA_PRESET_HIGH\n";
  source += library;
  source += "\n";
  source += body;
  return source;
}

constexpr const char* kEdgesBody = R"(
layout(set = 0, binding = 0) uniform sampler2D xe_smaa_color;
layout(set = 1, binding = 0, rgba8) writeonly uniform image2D xe_smaa_dest;
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, uvec2(xe_smaa_metrics.zw)))) {
    return;
  }
  vec2 texcoord = (vec2(pixel) + vec2(0.5)) * xe_smaa_metrics.xy;
  vec4 offset[3];
  SMAAEdgeDetectionVS(texcoord, offset);
  vec2 edges = SMAALumaEdgeDetectionPS(texcoord, offset, xe_smaa_color);
  imageStore(xe_smaa_dest, ivec2(pixel), vec4(edges, 0.0, 0.0));
}
)";

constexpr const char* kWeightsBody = R"(
layout(set = 0, binding = 0) uniform sampler2D xe_smaa_edges;
layout(set = 0, binding = 1) uniform sampler2D xe_smaa_area;
layout(set = 0, binding = 2) uniform sampler2D xe_smaa_search;
layout(set = 1, binding = 0, rgba8) writeonly uniform image2D xe_smaa_dest;
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, uvec2(xe_smaa_metrics.zw)))) {
    return;
  }
  vec2 texcoord = (vec2(pixel) + vec2(0.5)) * xe_smaa_metrics.xy;
  vec2 pixcoord;
  vec4 offset[3];
  SMAABlendingWeightCalculationVS(texcoord, pixcoord, offset);
  vec4 weights = SMAABlendingWeightCalculationPS(texcoord, pixcoord, offset, xe_smaa_edges,
                                                 xe_smaa_area, xe_smaa_search, vec4(0.0));
  imageStore(xe_smaa_dest, ivec2(pixel), weights);
}
)";

constexpr const char* kBlendBody = R"(
layout(set = 0, binding = 0) uniform sampler2D xe_smaa_color;
layout(set = 0, binding = 1) uniform sampler2D xe_smaa_blend;
layout(set = 1, binding = 0, rgb10_a2) writeonly uniform image2D xe_smaa_dest;
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, uvec2(xe_smaa_metrics.zw)))) {
    return;
  }
  vec2 texcoord = (vec2(pixel) + vec2(0.5)) * xe_smaa_metrics.xy;
  vec4 offset;
  SMAANeighborhoodBlendingVS(texcoord, offset);
  vec4 color = SMAANeighborhoodBlendingPS(texcoord, offset, xe_smaa_color, xe_smaa_blend);
  imageStore(xe_smaa_dest, ivec2(pixel), vec4(XeGrade(color.rgb), 1.0));
}
)";

}  // namespace

bool VulkanCommandProcessor::EnsureSwapSmaa() {
  if (swap_smaa_ready_) {
    return true;
  }
  if (swap_smaa_failed_) {
    return false;
  }
  assert_true(submission_open_);
  // Whatever fails below leaves SMAA off for the session (FXAA is used).
  swap_smaa_failed_ = true;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Set 0: up to three sampled inputs; set 1: the storage destination.
  std::array<VkDescriptorSetLayoutBinding, 3> sampler_bindings{};
  for (uint32_t i = 0; i < sampler_bindings.size(); ++i) {
    sampler_bindings[i].binding = i;
    sampler_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    sampler_bindings[i].descriptorCount = 1;
    sampler_bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    sampler_bindings[i].pImmutableSamplers = nullptr;
  }
  VkDescriptorSetLayoutCreateInfo layout_create_info{};
  layout_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  layout_create_info.bindingCount = uint32_t(sampler_bindings.size());
  layout_create_info.pBindings = sampler_bindings.data();
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_create_info, nullptr,
                                      &swap_smaa_samplers_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("SMAA: failed to create the descriptor set layout");
    return false;
  }
  const std::array<VkDescriptorSetLayout, 2> set_layouts = {
      swap_smaa_samplers_layout_, swap_descriptor_set_layout_storage_image_};
  VkPushConstantRange push_constant_range;
  push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_constant_range.offset = 0;
  push_constant_range.size = sizeof(float) * 4;
  VkPipelineLayoutCreateInfo pipeline_layout_create_info{};
  pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_create_info.setLayoutCount = uint32_t(set_layouts.size());
  pipeline_layout_create_info.pSetLayouts = set_layouts.data();
  pipeline_layout_create_info.pushConstantRangeCount = 1;
  pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                 &swap_smaa_pipeline_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("SMAA: failed to create the pipeline layout");
    return false;
  }

  const std::string library = SmaaLibrary();
  const auto create_pipeline = [&](const char* name, std::string source,
                                   VkPipeline& pipeline) -> bool {
    std::vector<uint32_t> spirv;
    std::string error;
    if (!CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      REXGPU_ERROR("SMAA: failed to compile the {} shader: {}", name, error);
      return false;
    }
    pipeline = ui::vulkan::util::CreateComputePipeline(
        vulkan_device, swap_smaa_pipeline_layout_, spirv.data(), sizeof(uint32_t) * spirv.size());
    if (pipeline == VK_NULL_HANDLE) {
      REXGPU_ERROR("SMAA: failed to create the {} pipeline", name);
      return false;
    }
    return true;
  };
  if (!create_pipeline("edge detection", SmaaShader(library, kEdgesBody),
                       swap_smaa_edges_pipeline_) ||
      !create_pipeline("blending weight", SmaaShader(library, kWeightsBody),
                       swap_smaa_weights_pipeline_) ||
      !create_pipeline("neighbourhood blending",
                       SwapColorGradeSource(SmaaShader(library, kBlendBody)),
                       swap_smaa_blend_pipeline_)) {
    return false;
  }

  // The search texture is read with point sampling, everything else bilinear.
  VkSamplerCreateInfo sampler_create_info{};
  sampler_create_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  sampler_create_info.magFilter = VK_FILTER_NEAREST;
  sampler_create_info.minFilter = VK_FILTER_NEAREST;
  sampler_create_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sampler_create_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.maxAnisotropy = 1.0f;
  sampler_create_info.compareOp = VK_COMPARE_OP_NEVER;
  sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
  if (dfn.vkCreateSampler(device, &sampler_create_info, nullptr, &swap_smaa_point_sampler_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("SMAA: failed to create the point sampler");
    return false;
  }

  std::array<VkDescriptorPoolSize, 2> pool_sizes;
  pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_sizes[0].descriptorCount = 3 * 3 * kMaxFramesInFlight;
  pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  pool_sizes[1].descriptorCount = 3 * kMaxFramesInFlight;
  VkDescriptorPoolCreateInfo pool_create_info{};
  pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_create_info.maxSets = kSwapSmaaDescriptorsPerFrame * kMaxFramesInFlight;
  pool_create_info.poolSizeCount = uint32_t(pool_sizes.size());
  pool_create_info.pPoolSizes = pool_sizes.data();
  if (dfn.vkCreateDescriptorPool(device, &pool_create_info, nullptr,
                                 &swap_smaa_descriptor_pool_) != VK_SUCCESS) {
    REXGPU_ERROR("SMAA: failed to create the descriptor pool");
    return false;
  }
  for (auto& frame_sets : swap_smaa_descriptors_) {
    std::array<VkDescriptorSetLayout, kSwapSmaaDescriptorsPerFrame> layouts = {
        swap_smaa_samplers_layout_,
        swap_smaa_samplers_layout_,
        swap_smaa_samplers_layout_,
        swap_descriptor_set_layout_storage_image_,
        swap_descriptor_set_layout_storage_image_,
        swap_descriptor_set_layout_storage_image_};
    VkDescriptorSetAllocateInfo allocate_info{};
    allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocate_info.descriptorPool = swap_smaa_descriptor_pool_;
    allocate_info.descriptorSetCount = uint32_t(layouts.size());
    allocate_info.pSetLayouts = layouts.data();
    if (dfn.vkAllocateDescriptorSets(device, &allocate_info, frame_sets.data()) != VK_SUCCESS) {
      REXGPU_ERROR("SMAA: failed to allocate the descriptor sets");
      return false;
    }
  }

  // The lookup textures, uploaded once through a buffer freed after use.
  const auto create_texture = [&](const char* name, VkFormat format, uint32_t width,
                                  uint32_t height, SwapSmaaImage& texture) -> bool {
    VkImageCreateInfo image_create_info{};
    image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_create_info.imageType = VK_IMAGE_TYPE_2D;
    image_create_info.format = format;
    image_create_info.extent = {width, height, 1};
    image_create_info.mipLevels = 1;
    image_create_info.arrayLayers = 1;
    image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_create_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device, image_create_info, ui::vulkan::util::MemoryPurpose::kDeviceLocal,
            texture.image, texture.memory)) {
      REXGPU_ERROR("SMAA: failed to create the {} texture", name);
      return false;
    }
    VkImageViewCreateInfo view_create_info{};
    view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_create_info.image = texture.image;
    view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_create_info.format = format;
    view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &texture.view) != VK_SUCCESS) {
      REXGPU_ERROR("SMAA: failed to create the {} texture view", name);
      return false;
    }
    return true;
  };
  if (!create_texture("area", VK_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT,
                      swap_smaa_area_) ||
      !create_texture("search", VK_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                      swap_smaa_search_)) {
    return false;
  }
  constexpr VkDeviceSize kSearchOffset = (sizeof(areaTexBytes) + 255) & ~VkDeviceSize(255);
  const VkDeviceSize upload_size = kSearchOffset + sizeof(searchTexBytes);
  uint32_t upload_memory_type = 0;
  VkDeviceSize upload_memory_size = 0;
  if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device, upload_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
          ui::vulkan::util::MemoryPurpose::kUpload, swap_smaa_upload_buffer_,
          swap_smaa_upload_memory_, &upload_memory_type, &upload_memory_size)) {
    REXGPU_ERROR("SMAA: failed to create the upload buffer");
    return false;
  }
  void* mapping = nullptr;
  if (dfn.vkMapMemory(device, swap_smaa_upload_memory_, 0, VK_WHOLE_SIZE, 0, &mapping) !=
      VK_SUCCESS) {
    REXGPU_ERROR("SMAA: failed to map the upload buffer");
    return false;
  }
  std::memcpy(mapping, areaTexBytes, sizeof(areaTexBytes));
  std::memcpy(static_cast<uint8_t*>(mapping) + kSearchOffset, searchTexBytes,
              sizeof(searchTexBytes));
  ui::vulkan::util::FlushMappedMemoryRange(vulkan_device, swap_smaa_upload_memory_,
                                           upload_memory_type, 0, upload_memory_size);
  dfn.vkUnmapMemory(device, swap_smaa_upload_memory_);

  const VkImageSubresourceRange whole = ui::vulkan::util::InitializeSubresourceRange();
  for (SwapSmaaImage* texture : {&swap_smaa_area_, &swap_smaa_search_}) {
    PushImageMemoryBarrier(texture->image, whole, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  }
  SubmitBarriers(true);
  VkBufferImageCopy copy{};
  copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  copy.imageSubresource.layerCount = 1;
  copy.imageExtent = {AREATEX_WIDTH, AREATEX_HEIGHT, 1};
  deferred_command_buffer_.CmdVkCopyBufferToImage(swap_smaa_upload_buffer_, swap_smaa_area_.image,
                                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
  copy.bufferOffset = kSearchOffset;
  copy.imageExtent = {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1};
  deferred_command_buffer_.CmdVkCopyBufferToImage(swap_smaa_upload_buffer_,
                                                  swap_smaa_search_.image,
                                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
  for (SwapSmaaImage* texture : {&swap_smaa_area_, &swap_smaa_search_}) {
    PushImageMemoryBarrier(texture->image, whole, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  }
  SubmitBarriers(true);
  swap_smaa_upload_submission_ = GetCurrentSubmission();

  swap_smaa_failed_ = false;
  swap_smaa_ready_ = true;
  REXGPU_INFO("SMAA: ready (High preset, compute)");
  return true;
}

bool VulkanCommandProcessor::EnsureSwapSmaaImages(uint32_t width, uint32_t height) {
  if (!width || !height) {
    return false;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // The upload buffer is only needed until its copies have run.
  if (swap_smaa_upload_buffer_ != VK_NULL_HANDLE &&
      submission_completed_ >= swap_smaa_upload_submission_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, swap_smaa_upload_buffer_);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, swap_smaa_upload_memory_);
  }

  if (swap_smaa_edges_.image != VK_NULL_HANDLE && swap_smaa_width_ == width &&
      swap_smaa_height_ == height) {
    return true;
  }
  for (SwapSmaaImage* work : {&swap_smaa_edges_, &swap_smaa_weights_}) {
    if (submission_completed_ >= swap_smaa_images_submission_) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, work->view);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, work->image);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, work->memory);
    } else {
      const uint64_t destroy_submission = GetCurrentSubmission();
      if (work->view != VK_NULL_HANDLE) {
        destroy_image_views_.emplace_back(destroy_submission, work->view);
        work->view = VK_NULL_HANDLE;
      }
      if (work->image != VK_NULL_HANDLE) {
        destroy_images_.emplace_back(destroy_submission, work->image);
        work->image = VK_NULL_HANDLE;
      }
      if (work->memory != VK_NULL_HANDLE) {
        destroy_memory_.emplace_back(destroy_submission, work->memory);
        work->memory = VK_NULL_HANDLE;
      }
    }
  }
  swap_smaa_width_ = 0;
  swap_smaa_height_ = 0;

  for (SwapSmaaImage* work : {&swap_smaa_edges_, &swap_smaa_weights_}) {
    VkImageCreateInfo image_create_info{};
    image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_create_info.imageType = VK_IMAGE_TYPE_2D;
    image_create_info.format = kSmaaWorkFormat;
    image_create_info.extent = {width, height, 1};
    image_create_info.mipLevels = 1;
    image_create_info.arrayLayers = 1;
    image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_create_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device, image_create_info, ui::vulkan::util::MemoryPurpose::kDeviceLocal,
            work->image, work->memory)) {
      REXGPU_ERROR("SMAA: failed to create a {}x{} work image", width, height);
      return false;
    }
    VkImageViewCreateInfo view_create_info{};
    view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_create_info.image = work->image;
    view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_create_info.format = kSmaaWorkFormat;
    view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &work->view) != VK_SUCCESS) {
      REXGPU_ERROR("SMAA: failed to create a work image view");
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, work->image);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, work->memory);
      return false;
    }
  }
  swap_smaa_width_ = width;
  swap_smaa_height_ = height;
  return true;
}

void VulkanCommandProcessor::RecordSwapSmaa(VkImageView color_view, VkImageView destination_view,
                                            uint32_t width, uint32_t height,
                                            uint32_t frame_index) {
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const auto& sets = swap_smaa_descriptors_[frame_index % kMaxFramesInFlight];

  // Descriptors: pass i reads sets[i] and writes sets[3 + i].
  const VkImageView inputs[3][3] = {
      {color_view, swap_smaa_area_.view, swap_smaa_search_.view},
      {swap_smaa_edges_.view, swap_smaa_area_.view, swap_smaa_search_.view},
      {color_view, swap_smaa_weights_.view, swap_smaa_search_.view}};
  const VkImageView outputs[3] = {swap_smaa_edges_.view, swap_smaa_weights_.view,
                                  destination_view};
  std::array<VkDescriptorImageInfo, 12> image_infos{};
  std::array<VkWriteDescriptorSet, 12> writes{};
  uint32_t write_count = 0;
  for (uint32_t pass = 0; pass < 3; ++pass) {
    for (uint32_t binding = 0; binding < 3; ++binding) {
      VkDescriptorImageInfo& info = image_infos[write_count];
      info.sampler = pass == 1 && binding == 2 ? swap_smaa_point_sampler_
                                               : swap_sampler_linear_clamp_;
      info.imageView = inputs[pass][binding];
      info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet& write = writes[write_count++];
      write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.dstSet = sets[pass];
      write.dstBinding = binding;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      write.pImageInfo = &info;
    }
    VkDescriptorImageInfo& info = image_infos[write_count];
    info.sampler = VK_NULL_HANDLE;
    info.imageView = outputs[pass];
    info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet& write = writes[write_count++];
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = sets[3 + pass];
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.pImageInfo = &info;
  }
  dfn.vkUpdateDescriptorSets(device, write_count, writes.data(), 0, nullptr);

  const VkImageSubresourceRange whole = ui::vulkan::util::InitializeSubresourceRange();
  // Both work images are rewritten whole every frame: their old contents
  // (read by the previous frame's passes) are discarded.
  for (const SwapSmaaImage* work : {&swap_smaa_edges_, &swap_smaa_weights_}) {
    PushImageMemoryBarrier(work->image, whole, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  }
  SubmitBarriers(true);

  const float metrics[4] = {1.0f / float(width), 1.0f / float(height), float(width),
                            float(height)};
  const uint32_t groups_x = (width + kGroupWidth - 1) / kGroupWidth;
  const uint32_t groups_y = (height + kGroupHeight - 1) / kGroupHeight;
  const VkPipeline pipelines[3] = {swap_smaa_edges_pipeline_, swap_smaa_weights_pipeline_,
                                   swap_smaa_blend_pipeline_};
  const SwapSmaaImage* const written[2] = {&swap_smaa_edges_, &swap_smaa_weights_};
  for (uint32_t pass = 0; pass < 3; ++pass) {
    if (pass) {
      // The previous pass's output becomes this pass's input.
      PushImageMemoryBarrier(written[pass - 1]->image, whole, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      SubmitBarriers(true);
    }
    const VkDescriptorSet pass_sets[2] = {sets[pass], sets[3 + pass]};
    deferred_command_buffer_.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                                     swap_smaa_pipeline_layout_, 0, 2, pass_sets,
                                                     0, nullptr);
    deferred_command_buffer_.CmdVkPushConstants(swap_smaa_pipeline_layout_,
                                                VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(metrics),
                                                metrics);
    BindExternalComputePipeline(pipelines[pass]);
    deferred_command_buffer_.CmdVkDispatch(groups_x, groups_y, 1);
  }
  swap_smaa_images_submission_ = GetCurrentSubmission();
}

void VulkanCommandProcessor::DestroySwapSmaa() {
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  for (SwapSmaaImage* image :
       {&swap_smaa_area_, &swap_smaa_search_, &swap_smaa_edges_, &swap_smaa_weights_}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, swap_smaa_upload_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, swap_smaa_upload_memory_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                         swap_smaa_descriptor_pool_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, swap_smaa_point_sampler_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, swap_smaa_edges_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                         swap_smaa_weights_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, swap_smaa_blend_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         swap_smaa_pipeline_layout_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                         swap_smaa_samplers_layout_);
  swap_smaa_descriptors_ = {};
  swap_smaa_width_ = 0;
  swap_smaa_height_ = 0;
  swap_smaa_ready_ = false;
}

}  // namespace rex::graphics::vulkan
