/**
 * Story video upscaling (video_upscaling, video_upscale.h) on Vulkan.
 *
 * The game plays its story videos (VP6, 1280x720, YUV 4:2:0) by drawing a quad
 * with one pixel shader that samples the luma plane (fetch constant 0) and the
 * two chroma planes (1 and 2) at the same coordinates and converts to RGB.
 * When that draw covers more host pixels than the luma plane has (a resolution
 * scale above 1), the luma plane is upscaled to the draw's size first, with
 * AMD FidelityFX Super Resolution 1 (MIT licence, thirdparty/fsr1) compiled as
 * GLSL compute shaders, in one-channel forms of its functions:
 *
 *   1. EASU, edge-adaptive spatial upsampling, from the plane into an RGBA16F
 *      image (luma in red);
 *   2. RCAS, robust contrast-adaptive sharpening with its noise detection,
 *      into an RGBA8 image.
 *
 * UpdateBindings binds the second image in place of the luma plane for that
 * draw, so the game's shader reads about one of its texels per pixel; the
 * colour conversion and the chroma planes are the game's own.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/graphics/fsr1_a_source.h>
#include <rex/graphics/fsr1_source.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/video_upscale.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

// The settings and constants are shared with the Direct3D renderers
// (graphics/video_upscale.cpp).
REXCVAR_DECLARE(bool, video_upscaling);
REXCVAR_DECLARE(double, video_upscaling_sharpness);
REXCVAR_DECLARE(int32_t, video_upscaling_debug);

namespace rex::graphics::vulkan {

namespace {

// The game's video shaders (the vertex shader draws the full-viewport quad).
using video_upscale::kLumaFetchConstant;
using video_upscale::kVideoPixelShaderHash;
using video_upscale::kVideoVertexShaderHash;
constexpr uint32_t kChromaFetchConstants[] = {1, 2};

constexpr uint32_t kGroupWidth = 16;
constexpr uint32_t kGroupHeight = 8;
constexpr VkFormat kWorkFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat kOutputFormat = VK_FORMAT_R8G8B8A8_UNORM;

using VideoUpscaleConstants = video_upscale::Constants;

std::string EmbeddedText(const unsigned char* data, size_t size) {
  return std::string(reinterpret_cast<const char*>(data), size);
}

std::string ShaderPrefix(const char* output_format, bool fsr) {
  std::string source =
      "#version 450\n"
      "layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;\n"
      "layout(push_constant) uniform XeVideoUpscaleConstants {\n"
      "  uvec4 xe_easu_con0;\n"
      "  uvec4 xe_easu_con1;\n"
      "  uvec4 xe_easu_con2;\n"
      "  uvec4 xe_easu_con3;\n"
      "  uvec4 xe_video_params;\n"
      "};\n";
  source += "layout(set = 1, binding = 0, ";
  source += output_format;
  source += ") writeonly uniform image2D xe_dest;\n";
  if (fsr) {
    source += "#define A_GPU 1\n#define A_GLSL 1\n";
    source += EmbeddedText(kFsr1ASource, sizeof(kFsr1ASource));
    source += "\n";
  }
  return source;
}

// EASU and RCAS on the one luma channel: FsrEasuF and FsrRcasF (ffx_fsr1.h)
// with a grey colour reduce to these, a third of the texture gathers and of
// the arithmetic. The analysis keeps FSR's luma estimate of a grey colour
// (twice the value), so its thresholds work as tuned.
constexpr const char* kEasuCallbacks = R"(
layout(set = 0, binding = 0) uniform sampler2DArray xe_plane;
// Only for the header's colour entry point, which is not used.
AF4 FsrEasuRF(AF2 p) { return textureGather(xe_plane, vec3(p, 0.0), 0); }
AF4 FsrEasuGF(AF2 p) { return FsrEasuRF(p); }
AF4 FsrEasuBF(AF2 p) { return FsrEasuRF(p); }
#define FSR_EASU_F 1
)";

// After video_upscale::EasuLumaFunctions().
constexpr const char* kEasuMain = R"(
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, xe_video_params.xy))) {
    return;
  }
  AF1 luma = XeEasuLuma(pixel, xe_easu_con0, xe_easu_con1, xe_easu_con2, xe_easu_con3);
  imageStore(xe_dest, ivec2(pixel), vec4(luma, 0.0, 0.0, 1.0));
}
)";

// FsrRcasF with FSR_RCAS_DENOISE.
constexpr const char* kRcasMain = R"(
layout(set = 0, binding = 0) uniform sampler2D xe_upscaled;
AF1 XeRcasLoad(ASU2 p) {
  return texelFetch(xe_upscaled, clamp(p, ASU2(0), ASU2(xe_video_params.xy) - ASU2(1)), 0).r;
}
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, xe_video_params.xy))) {
    return;
  }
  ASU2 sp = ASU2(pixel);
  AF1 b = XeRcasLoad(sp + ASU2(0, -1));
  AF1 d = XeRcasLoad(sp + ASU2(-1, 0));
  AF1 e = XeRcasLoad(sp);
  AF1 f = XeRcasLoad(sp + ASU2(1, 0));
  AF1 h = XeRcasLoad(sp + ASU2(0, 1));
  // Noise detection, on the luma estimate (twice the value).
  AF1 bL = b * AF1_(2.0);
  AF1 dL = d * AF1_(2.0);
  AF1 eL = e * AF1_(2.0);
  AF1 fL = f * AF1_(2.0);
  AF1 hL = h * AF1_(2.0);
  AF1 nz = AF1_(0.25) * bL + AF1_(0.25) * dL + AF1_(0.25) * fL + AF1_(0.25) * hL - eL;
  nz = ASatF1(abs(nz) * APrxMedRcpF1(AMax3F1(AMax3F1(bL, dL, eL), fL, hL) -
                                     AMin3F1(AMin3F1(bL, dL, eL), fL, hL)));
  nz = AF1_(-0.5) * nz + AF1_(1.0);
  AF1 mn4 = min(AMin3F1(b, d, f), h);
  AF1 mx4 = max(AMax3F1(b, d, f), h);
  AF2 peakC = AF2(1.0, -1.0 * 4.0);
  AF1 hitMin = min(mn4, e) * ARcpF1(AF1_(4.0) * mx4);
  AF1 hitMax = (peakC.x - max(mx4, e)) * ARcpF1(AF1_(4.0) * mn4 + peakC.y);
  AF1 lobe = max(-hitMin, hitMax);
  lobe = max(AF1_(-FSR_RCAS_LIMIT), min(lobe, AF1_(0.0))) * uintBitsToFloat(xe_video_params.z);
  lobe *= nz;
  AF1 rcpL = APrxMedRcpF1(AF1_(4.0) * lobe + AF1_(1.0));
  AF1 luma = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
  imageStore(xe_dest, ivec2(pixel), vec4(luma, 0.0, 0.0, 1.0));
}
)";

// Development: the plane sampled as the game samples it (bilinear, at each
// output pixel's centre), or a one-pixel grid to check that the draw reads one
// texel per pixel.
constexpr const char* kCopyBody = R"(
layout(set = 0, binding = 0) uniform sampler2DArray xe_plane;
void main() {
  uvec2 pixel = gl_GlobalInvocationID.xy;
  if (any(greaterThanEqual(pixel, xe_video_params.xy))) {
    return;
  }
  float luma;
  if (xe_video_params.w == 2u) {
    luma = float((pixel.x ^ pixel.y) & 1u);
  } else {
    luma = textureLod(xe_plane, vec3((vec2(pixel) + 0.5) / vec2(xe_video_params.xy), 0.0),
                      0.0).r;
  }
  imageStore(xe_dest, ivec2(pixel), vec4(luma, 0.0, 0.0, 1.0));
}
)";

}  // namespace

void VulkanCommandProcessor::InitializeVideoUpscale() {
  // At 1x a video is never drawn larger than its plane: nothing to prepare.
  if (REXCVAR_GET(video_upscaling) && texture_cache_ &&
      (texture_cache_->draw_resolution_scale_x() > 1 ||
       texture_cache_->draw_resolution_scale_y() > 1)) {
    EnsureVideoUpscale();
  }
}

bool VulkanCommandProcessor::EnsureVideoUpscale() {
  if (video_upscale_ready_) {
    return true;
  }
  if (video_upscale_failed_) {
    return false;
  }
  // Whatever fails below leaves the videos as the game draws them.
  video_upscale_failed_ = true;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // Set 0: the sampled input; set 1: the storage destination.
  VkDescriptorSetLayoutBinding input_binding{};
  input_binding.binding = 0;
  input_binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  input_binding.descriptorCount = 1;
  input_binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  VkDescriptorSetLayoutCreateInfo layout_create_info{};
  layout_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  layout_create_info.bindingCount = 1;
  layout_create_info.pBindings = &input_binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_create_info, nullptr,
                                      &video_upscale_input_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("Video upscaling: failed to create the descriptor set layout");
    return false;
  }
  const std::array<VkDescriptorSetLayout, 2> set_layouts = {
      video_upscale_input_layout_, swap_descriptor_set_layout_storage_image_};
  VkPushConstantRange push_constant_range;
  push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  push_constant_range.offset = 0;
  push_constant_range.size = sizeof(VideoUpscaleConstants);
  VkPipelineLayoutCreateInfo pipeline_layout_create_info{};
  pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  pipeline_layout_create_info.setLayoutCount = uint32_t(set_layouts.size());
  pipeline_layout_create_info.pSetLayouts = set_layouts.data();
  pipeline_layout_create_info.pushConstantRangeCount = 1;
  pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
  if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                 &video_upscale_pipeline_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("Video upscaling: failed to create the pipeline layout");
    return false;
  }

  const std::string fsr1 = EmbeddedText(kFsr1Source, sizeof(kFsr1Source));
  const auto create_pipeline = [&](const char* name, const std::string& source,
                                   VkPipeline& pipeline) -> bool {
    std::vector<uint32_t> spirv;
    std::string error;
    if (!CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
      REXGPU_ERROR("Video upscaling: failed to compile the {} shader: {}", name, error);
      return false;
    }
    pipeline = ui::vulkan::util::CreateComputePipeline(vulkan_device,
                                                       video_upscale_pipeline_layout_,
                                                       spirv.data(),
                                                       sizeof(uint32_t) * spirv.size());
    if (pipeline == VK_NULL_HANDLE) {
      REXGPU_ERROR("Video upscaling: failed to create the {} pipeline", name);
      return false;
    }
    return true;
  };
  if (!create_pipeline("EASU",
                       ShaderPrefix("rgba16f", true) + kEasuCallbacks + fsr1 +
                           video_upscale::EasuLumaFunctions() + kEasuMain,
                       video_upscale_easu_pipeline_) ||
      !create_pipeline("RCAS", ShaderPrefix("rgba8", true) + fsr1 + kRcasMain,
                       video_upscale_rcas_pipeline_) ||
      !create_pipeline("copy", ShaderPrefix("rgba8", false) + kCopyBody,
                       video_upscale_copy_pipeline_)) {
    return false;
  }

  constexpr uint32_t kSetsPerFrame = kVideoUpscalesPerFrame * kVideoUpscaleDescriptorsPerUpscale;
  std::array<VkDescriptorPoolSize, 2> pool_sizes;
  pool_sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  pool_sizes[0].descriptorCount = kSetsPerFrame / 2 * kMaxFramesInFlight;
  pool_sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  pool_sizes[1].descriptorCount = kSetsPerFrame / 2 * kMaxFramesInFlight;
  VkDescriptorPoolCreateInfo pool_create_info{};
  pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_create_info.maxSets = kSetsPerFrame * kMaxFramesInFlight;
  pool_create_info.poolSizeCount = uint32_t(pool_sizes.size());
  pool_create_info.pPoolSizes = pool_sizes.data();
  if (dfn.vkCreateDescriptorPool(device, &pool_create_info, nullptr,
                                 &video_upscale_descriptor_pool_) != VK_SUCCESS) {
    REXGPU_ERROR("Video upscaling: failed to create the descriptor pool");
    return false;
  }
  for (auto& frame_sets : video_upscale_descriptors_) {
    std::array<VkDescriptorSetLayout, kSetsPerFrame> layouts;
    for (uint32_t i = 0; i < kSetsPerFrame; ++i) {
      // Per upscale: two input sets, then two output sets.
      layouts[i] = (i % kVideoUpscaleDescriptorsPerUpscale) < 2
                       ? video_upscale_input_layout_
                       : swap_descriptor_set_layout_storage_image_;
    }
    VkDescriptorSetAllocateInfo allocate_info{};
    allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    allocate_info.descriptorPool = video_upscale_descriptor_pool_;
    allocate_info.descriptorSetCount = kSetsPerFrame;
    allocate_info.pSetLayouts = layouts.data();
    if (dfn.vkAllocateDescriptorSets(device, &allocate_info, frame_sets.data()) != VK_SUCCESS) {
      REXGPU_ERROR("Video upscaling: failed to allocate the descriptor sets");
      return false;
    }
  }

  video_upscale_failed_ = false;
  video_upscale_ready_ = true;
  REXGPU_INFO("Video upscaling: ready (FSR 1 EASU and RCAS, compute)");
  return true;
}

bool VulkanCommandProcessor::EnsureVideoUpscaleImages(uint32_t width, uint32_t height) {
  if (video_upscale_output_.image != VK_NULL_HANDLE && video_upscale_width_ == width &&
      video_upscale_height_ == height) {
    return true;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // The old images may still be read by submissions in flight.
  for (VideoUpscaleImage* image : {&video_upscale_work_, &video_upscale_output_}) {
    if (submission_completed_ >= video_upscale_images_submission_) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->array_view);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
    } else {
      const uint64_t destroy_submission = GetCurrentSubmission();
      for (VkImageView* view : {&image->array_view, &image->view}) {
        if (*view != VK_NULL_HANDLE) {
          destroy_image_views_.emplace_back(destroy_submission, *view);
          *view = VK_NULL_HANDLE;
        }
      }
      if (image->image != VK_NULL_HANDLE) {
        destroy_images_.emplace_back(destroy_submission, image->image);
        image->image = VK_NULL_HANDLE;
      }
      if (image->memory != VK_NULL_HANDLE) {
        destroy_memory_.emplace_back(destroy_submission, image->memory);
        image->memory = VK_NULL_HANDLE;
      }
    }
  }
  video_upscale_width_ = 0;
  video_upscale_height_ = 0;

  const auto create_image = [&](VkFormat format, bool array_view, VideoUpscaleImage& image) {
    VkImageCreateInfo image_create_info{};
    image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    image_create_info.imageType = VK_IMAGE_TYPE_2D;
    image_create_info.format = format;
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
            image.image, image.memory)) {
      REXGPU_ERROR("Video upscaling: failed to create a {}x{} image", width, height);
      return false;
    }
    VkImageViewCreateInfo view_create_info{};
    view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    view_create_info.image = image.image;
    view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_create_info.format = format;
    view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &image.view) != VK_SUCCESS) {
      REXGPU_ERROR("Video upscaling: failed to create an image view");
      return false;
    }
    if (array_view) {
      view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &image.array_view) !=
          VK_SUCCESS) {
        REXGPU_ERROR("Video upscaling: failed to create an image view");
        return false;
      }
    }
    return true;
  };
  if (!create_image(kWorkFormat, false, video_upscale_work_) ||
      !create_image(kOutputFormat, true, video_upscale_output_)) {
    for (VideoUpscaleImage* image : {&video_upscale_work_, &video_upscale_output_}) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->array_view);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
    }
    return false;
  }
  video_upscale_width_ = width;
  video_upscale_height_ = height;
  return true;
}

void VulkanCommandProcessor::PrepareVideoUpscale(const VulkanShader& vertex_shader,
                                                 const VulkanShader& pixel_shader,
                                                 reg::RB_DEPTHCONTROL normalized_depth_control) {
  if (pixel_shader.ucode_data_hash() != kVideoPixelShaderHash ||
      vertex_shader.ucode_data_hash() != kVideoVertexShaderHash) {
    return;
  }
  const int32_t debug_mode = REXCVAR_GET(video_upscaling_debug);
  if (!REXCVAR_GET(video_upscaling) && debug_mode != 3) {
    return;
  }

  VulkanTextureCache::ActiveTexture2D luma;
  if (!texture_cache_->GetActiveTexture2D(kLumaFetchConstant, luma) || luma.scaled_resolve ||
      luma.format != xenos::TextureFormat::k_8) {
    return;
  }

  // The draw's size in host pixels (the quad covers the viewport).
  const RegisterFile& regs = *register_file_;
  const ui::vulkan::VulkanDevice::Properties& device_properties = GetVulkanDevice()->properties();
  draw_util::ViewportInfo viewport_info;
  draw_util::GetHostViewportInfo(
      regs, texture_cache_->draw_resolution_scale_x(), texture_cache_->draw_resolution_scale_y(),
      false, device_properties.maxViewportDimensions[0],
      device_properties.maxViewportDimensions[1], true, normalized_depth_control, false, false,
      false, viewport_info);
  const uint32_t width = viewport_info.xy_extent[0];
  const uint32_t height = viewport_info.xy_extent[1];

  if (debug_mode == 3) {
    // What the video draws look like, once per change.
    VulkanTextureCache::ActiveTexture2D chroma[2] = {};
    bool chroma_valid[2];
    for (uint32_t i = 0; i < 2; ++i) {
      chroma_valid[i] = texture_cache_->GetActiveTexture2D(kChromaFetchConstants[i], chroma[i]);
    }
    uint32_t sampler_values[3] = {};
    for (size_t i = 0; i < std::min(current_samplers_pixel_.size(), size_t(3)); ++i) {
      sampler_values[i] = current_samplers_pixel_[i].first.value;
    }
    static std::string last_description;
    std::string description = fmt::format(
        "luma {}x{} swizzle {:o}, chroma {}x{} swizzle {:o} / {}x{} swizzle {:o}, draw {}x{} at "
        "({}, {}), samplers {:08X} {:08X} {:08X}",
        luma.width, luma.height, luma.host_swizzle, chroma_valid[0] ? chroma[0].width : 0,
        chroma_valid[0] ? chroma[0].height : 0, chroma[0].host_swizzle,
        chroma_valid[1] ? chroma[1].width : 0, chroma_valid[1] ? chroma[1].height : 0,
        chroma[1].host_swizzle, width, height, viewport_info.xy_offset[0],
        viewport_info.xy_offset[1], sampler_values[0], sampler_values[1], sampler_values[2]);
    if (description != last_description) {
      REXGPU_INFO("Video upscaling: video draw: {}", description);
      last_description = std::move(description);
    }
    static uint64_t counted_frame = UINT64_MAX;
    static uint32_t frame_draws = 0;
    if (counted_frame != frame_current_) {
      if (frame_draws > 1) {
        REXGPU_INFO("Video upscaling: {} video draws in frame {}", frame_draws, counted_frame);
      }
      counted_frame = frame_current_;
      frame_draws = 0;
    }
    ++frame_draws;
    if (!REXCVAR_GET(video_upscaling)) {
      return;
    }
  }

  // Only upscaling: a draw no larger than the plane samples it as the game does.
  if (width < luma.width || height < luma.height ||
      (width == luma.width && height == luma.height) ||
      width > device_properties.maxImageDimension2D ||
      height > device_properties.maxImageDimension2D) {
    return;
  }
  if (video_upscale_frame_ != frame_current_) {
    video_upscale_frame_ = frame_current_;
    video_upscale_frame_count_ = 0;
  }
  if (video_upscale_frame_count_ >= kVideoUpscalesPerFrame) {
    return;
  }
  if (!EnsureVideoUpscale() || !EnsureVideoUpscaleImages(width, height)) {
    return;
  }
  const uint32_t upscale_index = video_upscale_frame_count_++;

  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const VkDescriptorSet* sets =
      video_upscale_descriptors_[frame_current_ % kMaxFramesInFlight].data() +
      upscale_index * kVideoUpscaleDescriptorsPerUpscale;

  // Pass 0 reads the plane into the work image (FSR) or the output (debug
  // copy); pass 1 (FSR only) sharpens the work image into the output.
  const bool fsr = debug_mode != 1 && debug_mode != 2;
  const VkImageView inputs[2] = {luma.view, video_upscale_work_.view};
  const VkImageView outputs[2] = {fsr ? video_upscale_work_.view : video_upscale_output_.view,
                                  video_upscale_output_.view};
  const uint32_t pass_count = fsr ? 2 : 1;
  std::array<VkDescriptorImageInfo, 4> image_infos{};
  std::array<VkWriteDescriptorSet, 4> writes{};
  uint32_t write_count = 0;
  for (uint32_t pass = 0; pass < pass_count; ++pass) {
    VkDescriptorImageInfo& input_info = image_infos[write_count];
    input_info.sampler = swap_sampler_linear_clamp_;
    input_info.imageView = inputs[pass];
    input_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet& input_write = writes[write_count++];
    input_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    input_write.dstSet = sets[pass];
    input_write.dstBinding = 0;
    input_write.descriptorCount = 1;
    input_write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    input_write.pImageInfo = &input_info;
    VkDescriptorImageInfo& output_info = image_infos[write_count];
    output_info.imageView = outputs[pass];
    output_info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSet& output_write = writes[write_count++];
    output_write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    output_write.dstSet = sets[2 + pass];
    output_write.dstBinding = 0;
    output_write.descriptorCount = 1;
    output_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    output_write.pImageInfo = &output_info;
  }
  dfn.vkUpdateDescriptorSets(device, write_count, writes.data(), 0, nullptr);

  const VkImageSubresourceRange whole = ui::vulkan::util::InitializeSubresourceRange();
  // The plane was made visible to the guest shader stages by RequestTextures
  // (possibly just loaded); chain that to the compute reads.
  PushImageMemoryBarrier(
      luma.image, whole,
      guest_shader_pipeline_stages_ | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
          VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  // Both images are rewritten whole: the previous video draw's reads (the
  // work image by the sharpening pass, the output by the game's shader) end
  // first, and the old contents are discarded.
  if (fsr) {
    PushImageMemoryBarrier(video_upscale_work_.image, whole, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT,
                           VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  }
  PushImageMemoryBarrier(video_upscale_output_.image, whole, guest_shader_pipeline_stages_,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
  SubmitBarriers(true);

  VideoUpscaleConstants constants{};
  video_upscale::FillConstants(luma.width, luma.height, width, height, constants);
  const uint32_t groups_x = (width + kGroupWidth - 1) / kGroupWidth;
  const uint32_t groups_y = (height + kGroupHeight - 1) / kGroupHeight;
  const VkPipeline pipelines[2] = {fsr ? video_upscale_easu_pipeline_ : video_upscale_copy_pipeline_,
                                   video_upscale_rcas_pipeline_};
  gpu_profiler_.Mark(deferred_command_buffer_, VulkanGpuProfiler::Category::kEnhancement);
  for (uint32_t pass = 0; pass < pass_count; ++pass) {
    if (pass) {
      PushImageMemoryBarrier(video_upscale_work_.image, whole,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      SubmitBarriers(true);
    }
    const VkDescriptorSet pass_sets[2] = {sets[pass], sets[2 + pass]};
    deferred_command_buffer_.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE,
                                                     video_upscale_pipeline_layout_, 0, 2,
                                                     pass_sets, 0, nullptr);
    deferred_command_buffer_.CmdVkPushConstants(video_upscale_pipeline_layout_,
                                                VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                                sizeof(constants), &constants);
    BindExternalComputePipeline(pipelines[pass]);
    deferred_command_buffer_.CmdVkDispatch(groups_x, groups_y, 1);
  }
  gpu_profiler_.Mark(deferred_command_buffer_, VulkanGpuProfiler::Category::kDraw);
  // For the draw's fragment shader (submitted with the render pass's barriers).
  PushImageMemoryBarrier(video_upscale_output_.image, whole, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         guest_shader_pipeline_stages_, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  video_upscale_images_submission_ = GetCurrentSubmission();
  video_upscale_fetch_constant_ = kLumaFetchConstant;

  static uint32_t logged_width = 0, logged_height = 0;
  if (logged_width != width || logged_height != height) {
    logged_width = width;
    logged_height = height;
    REXGPU_INFO("Video upscaling: {}x{} luma plane drawn at {}x{}{}", luma.width, luma.height,
                width, height,
                debug_mode == 1 ? " (bilinear copy)" : debug_mode == 2 ? " (pixel grid)" : "");
  }
}

void VulkanCommandProcessor::DestroyVideoUpscale() {
  const ui::vulkan::VulkanDevice* const vulkan_device = GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  for (VideoUpscaleImage* image : {&video_upscale_work_, &video_upscale_output_}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->array_view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device,
                                         video_upscale_descriptor_pool_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                         video_upscale_easu_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                         video_upscale_rcas_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device,
                                         video_upscale_copy_pipeline_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device,
                                         video_upscale_pipeline_layout_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                         video_upscale_input_layout_);
  video_upscale_descriptors_ = {};
  video_upscale_width_ = 0;
  video_upscale_height_ = 0;
  video_upscale_ready_ = false;
}

}  // namespace rex::graphics::vulkan
