/**
 * Temporal upscaling with FSR 2 on Vulkan (temporal_upscale.h has the design).
 *
 * The passes, in order, all compute:
 *  - capture (before the HUD): the scene's color and depth from the render
 *    targets owning them, the depth as the guest device depth;
 *  - motion (at the swap): motion vectors from that depth and the camera's
 *    reprojection, and where the frame's HUD differs from the scene;
 *  - FSR 2.2.1 (thirdparty/fsr2): the luminance pyramid, reconstruct and dilate,
 *    depth clip, lock, accumulate (with sharpening), RCAS, as in
 *    ffx_fsr2.cpp's dispatch;
 *  - composite: the upscaled scene, with the frame (its HUD) where they differ.
 * The GLSL passes of FSR 2 are compiled at first use, the files they include
 * resolved against the embedded copies. Three declarations of its callbacks
 * header are given exact formats: the output (app-controlled, the device may
 * not write storage images without a format) and the prepared color and
 * dilated depth, whose declared formats (rgba16, r16f) differ from the images
 * FSR 2 itself creates for them (rgba16f, r32f).
 */

#include <rex/graphics/vulkan/temporal_upscale.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/deferred_command_buffer.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

namespace rex::graphics::vulkan {

namespace {

using Upscaler = VulkanTemporalUpscaler;

constexpr VkFormat kColorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr uint32_t kPushConstantsSize = 128;

enum class Kind : uint8_t { kSampled, kStorage, kUniform };

// Resources resolved for each frame, numbered after Upscaler::Resource.
enum Logical : uint32_t {
  kDilatedMotionVectorsCurrent = 1000,
  kDilatedMotionVectorsPrevious,
  kLockStatusRead,
  kLockStatusWrite,
  kUpscaledRead,
  kUpscaledWrite,
  kLumaHistoryRead,
  kLumaHistoryWrite,
  kLuminanceShadingChangeMip,
  kLuminanceMip5,
  kFinal,
  kRenderTargetColor,
  kRenderTargetDepth,
  kUniformFsr2,
  kUniformSpd,
  kUniformRcas,
};

struct Binding {
  uint32_t binding;
  Kind kind;
  uint32_t resource;
};

// The bindings of set 1 of each pass (the FSR 2 ones from their *_pass.glsl).
const std::vector<Binding>& PassBindings(Upscaler::Pass pass) {
  static const std::vector<Binding> kCapture = {{0, Kind::kSampled, kRenderTargetColor},
                                                {1, Kind::kSampled, kRenderTargetDepth},
                                                {2, Kind::kStorage, Upscaler::kSceneColor},
                                                {3, Kind::kStorage, Upscaler::kSceneDepth}};
  static const std::vector<Binding> kMotion = {{0, Kind::kSampled, Upscaler::kSceneDepth},
                                               {1, Kind::kSampled, Upscaler::kSceneColor},
                                               {2, Kind::kSampled, kFinal},
                                               {3, Kind::kStorage, Upscaler::kMotionVectors},
                                               {4, Kind::kStorage, Upscaler::kHudMask}};
  static const std::vector<Binding> kLuminance = {{0, Kind::kSampled, Upscaler::kSceneColor},
                                                  {1, Kind::kStorage, Upscaler::kSpdAtomic},
                                                  {2, Kind::kStorage, kLuminanceShadingChangeMip},
                                                  {3, Kind::kStorage, kLuminanceMip5},
                                                  {4, Kind::kStorage, Upscaler::kAutoExposure},
                                                  {5, Kind::kUniform, kUniformFsr2},
                                                  {6, Kind::kUniform, kUniformSpd}};
  static const std::vector<Binding> kReconstruct = {
      {0, Kind::kSampled, Upscaler::kMotionVectors},
      {1, Kind::kSampled, Upscaler::kSceneDepth},
      {2, Kind::kSampled, Upscaler::kSceneColor},
      {3, Kind::kSampled, Upscaler::kDefaultExposure},
      {4, Kind::kSampled, kLumaHistoryRead},
      {5, Kind::kStorage, Upscaler::kReconstructedPreviousDepth},
      {6, Kind::kStorage, kDilatedMotionVectorsCurrent},
      {7, Kind::kStorage, Upscaler::kDilatedDepth},
      {8, Kind::kStorage, Upscaler::kPreparedInputColor},
      {9, Kind::kStorage, kLumaHistoryWrite},
      {11, Kind::kStorage, Upscaler::kLockInputLuma},
      {12, Kind::kUniform, kUniformFsr2}};
  static const std::vector<Binding> kDepthClip = {
      {0, Kind::kSampled, Upscaler::kReconstructedPreviousDepth},
      {1, Kind::kSampled, kDilatedMotionVectorsCurrent},
      {2, Kind::kSampled, Upscaler::kDilatedDepth},
      {3, Kind::kSampled, Upscaler::kDefaultReactivity},
      {4, Kind::kSampled, Upscaler::kDefaultReactivity},
      {5, Kind::kSampled, Upscaler::kPreparedInputColor},
      {6, Kind::kSampled, kDilatedMotionVectorsPrevious},
      {7, Kind::kSampled, Upscaler::kMotionVectors},
      {8, Kind::kSampled, Upscaler::kSceneColor},
      {9, Kind::kSampled, Upscaler::kSceneDepth},
      {10, Kind::kSampled, Upscaler::kDefaultExposure},
      {12, Kind::kStorage, Upscaler::kDilatedReactiveMasks},
      {13, Kind::kStorage, Upscaler::kPreparedInputColor},
      {14, Kind::kUniform, kUniformFsr2}};
  static const std::vector<Binding> kLock = {
      {0, Kind::kSampled, Upscaler::kLockInputLuma},
      {1, Kind::kStorage, Upscaler::kNewLocks},
      {2, Kind::kStorage, Upscaler::kReconstructedPreviousDepth},
      {3, Kind::kUniform, kUniformFsr2}};
  static const std::vector<Binding> kAccumulate = {
      {0, Kind::kSampled, Upscaler::kDefaultExposure},
      {1, Kind::kSampled, Upscaler::kDilatedReactiveMasks},
      {2, Kind::kSampled, kDilatedMotionVectorsCurrent},
      {3, Kind::kSampled, kUpscaledRead},
      {4, Kind::kSampled, kLockStatusRead},
      {6, Kind::kSampled, Upscaler::kPreparedInputColor},
      {8, Kind::kSampled, Upscaler::kLanczosLut},
      {9, Kind::kSampled, Upscaler::kMaximumBiasLut},
      {10, Kind::kSampled, Upscaler::kSceneLuminance},
      {11, Kind::kSampled, Upscaler::kAutoExposure},
      {12, Kind::kSampled, kLumaHistoryRead},
      {13, Kind::kStorage, kUpscaledWrite},
      {14, Kind::kStorage, kLockStatusWrite},
      {15, Kind::kStorage, Upscaler::kUpscaledOutput},
      {16, Kind::kStorage, Upscaler::kNewLocks},
      {17, Kind::kStorage, kLumaHistoryWrite},
      {18, Kind::kUniform, kUniformFsr2}};
  static const std::vector<Binding> kRcas = {{0, Kind::kSampled, Upscaler::kDefaultExposure},
                                             {1, Kind::kSampled, kUpscaledWrite},
                                             {2, Kind::kStorage, Upscaler::kUpscaledOutput},
                                             {3, Kind::kUniform, kUniformFsr2},
                                             {4, Kind::kUniform, kUniformRcas}};
  static const std::vector<Binding> kComposite = {{0, Kind::kSampled, Upscaler::kUpscaledOutput},
                                                  {1, Kind::kSampled, kFinal},
                                                  {2, Kind::kSampled, Upscaler::kHudMask},
                                                  {3, Kind::kSampled, Upscaler::kMotionVectors},
                                                  {4, Kind::kSampled, Upscaler::kSceneDepth},
                                                  {5, Kind::kStorage, Upscaler::kComposite}};
  switch (pass) {
    case Upscaler::kPassCapture:
      return kCapture;
    case Upscaler::kPassMotion:
      return kMotion;
    case Upscaler::kPassLuminance:
      return kLuminance;
    case Upscaler::kPassReconstruct:
      return kReconstruct;
    case Upscaler::kPassDepthClip:
      return kDepthClip;
    case Upscaler::kPassLock:
      return kLock;
    case Upscaler::kPassAccumulate:
    case Upscaler::kPassAccumulateSharpen:
      return kAccumulate;
    case Upscaler::kPassRcas:
      return kRcas;
    default:
      return kComposite;
  }
}

const char* PassName(Upscaler::Pass pass) {
  switch (pass) {
    case Upscaler::kPassCapture:
      return "capture";
    case Upscaler::kPassMotion:
      return "motion vectors";
    case Upscaler::kPassLuminance:
      return "luminance pyramid";
    case Upscaler::kPassReconstruct:
      return "reconstruct and dilate";
    case Upscaler::kPassDepthClip:
      return "depth clip";
    case Upscaler::kPassLock:
      return "lock";
    case Upscaler::kPassAccumulate:
      return "accumulate";
    case Upscaler::kPassAccumulateSharpen:
      return "accumulate and sharpen";
    case Upscaler::kPassRcas:
      return "RCAS";
    default:
      return "composite";
  }
}

// The scene's color and depth from the render targets (temporal_upscale.h).
constexpr const char* kCaptureShader = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform texture2D xe_color;
layout(set = 1, binding = 1) uniform texture2D xe_depth;
layout(set = 1, binding = 2, rgba16f) writeonly uniform image2D xe_scene_color;
layout(set = 1, binding = 3, r32f) writeonly uniform image2D xe_scene_depth;
layout(push_constant) uniform XeConstants {
  uvec2 xe_size;
  float xe_depth_scale;
};
void main() {
  ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(uvec2(pixel), xe_size))) {
    return;
  }
  imageStore(xe_scene_color, pixel, texelFetch(xe_color, pixel, 0));
  imageStore(xe_scene_depth, pixel, vec4(texelFetch(xe_depth, pixel, 0).r * xe_depth_scale));
}
)";

// Motion vectors (FSR 2's convention: the UV offset from the pixel to where the
// same surface was in the previous frame, without the jitter) from the depth
// and the reprojection, which maps (guest x, guest y, guest depth, 1) of this
// frame to the homogeneous guest position of the previous one. The HUD mask is
// where the frame differs from the scene copy (its HUD), or everywhere without
// a scene.
constexpr const char* kMotionShader = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 1, binding = 0) uniform texture2D xe_scene_depth;
layout(set = 1, binding = 1) uniform texture2D xe_scene_color;
layout(set = 1, binding = 2) uniform texture2D xe_final;
layout(set = 1, binding = 3, rg16f) writeonly uniform image2D xe_motion;
layout(set = 1, binding = 4, r8) writeonly uniform image2D xe_hud;
layout(push_constant) uniform XeConstants {
  layout(row_major) mat4 xe_reprojection;
  vec2 xe_jitter;
  vec2 xe_guest_per_render;
  vec2 xe_guest_size_inv;
  uvec2 xe_size;
  uint xe_flags;
};
void main() {
  ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(uvec2(pixel), xe_size))) {
    return;
  }
  vec2 motion = vec2(0.0);
  if ((xe_flags & 1u) != 0u) {
    // The surface seen at this pixel is where the unjittered projection puts
    // its center minus the jitter.
    vec2 guest = (vec2(pixel) + 0.5 - xe_jitter) * xe_guest_per_render;
    float depth = texelFetch(xe_scene_depth, pixel, 0).r;
    vec4 previous = xe_reprojection * vec4(guest, depth, 1.0);
    if (previous.w > 1.0e-7) {
      motion = (previous.xy / previous.w - guest) * xe_guest_size_inv;
    }
  }
  imageStore(xe_motion, pixel, vec4(motion, 0.0, 0.0));
  float hud = 1.0;
  if ((xe_flags & 2u) != 0u) {
    vec3 difference = abs(texelFetch(xe_final, pixel, 0).rgb -
                          texelFetch(xe_scene_color, pixel, 0).rgb);
    // Both are the same 10-bit values where nothing was drawn over the scene.
    hud = clamp((max(difference.r, max(difference.g, difference.b)) - 0.004) * 32.0,
                0.0, 1.0);
  }
  imageStore(xe_hud, pixel, vec4(hud));
}
)";

// The upscaled scene with the frame where its HUD is, or a debug view.
constexpr const char* kCompositeShader = R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 1) uniform sampler xe_linear;
layout(set = 1, binding = 0) uniform texture2D xe_upscaled;
layout(set = 1, binding = 1) uniform texture2D xe_final;
layout(set = 1, binding = 2) uniform texture2D xe_hud;
layout(set = 1, binding = 3) uniform texture2D xe_motion;
layout(set = 1, binding = 4) uniform texture2D xe_scene_depth;
layout(set = 1, binding = 5, rgba16f) writeonly uniform image2D xe_composite;
layout(push_constant) uniform XeConstants {
  uvec2 xe_size;
  vec2 xe_size_inv;
  // 0: the composite, 1: the frame alone (no scene this frame).
  uint xe_mode;
  // temporal_upscale::DebugView.
  uint xe_debug;
};
void main() {
  ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(uvec2(pixel), xe_size))) {
    return;
  }
  vec2 uv = (vec2(pixel) + 0.5) * xe_size_inv;
  vec3 final_color = textureLod(sampler2D(xe_final, xe_linear), uv, 0.0).rgb;
  vec3 color;
  if (xe_debug == 1u) {
    // Motion vectors: red right, green down, 1/40 of the screen = full.
    vec2 motion = textureLod(sampler2D(xe_motion, xe_linear), uv, 0.0).xy;
    color = vec3(clamp(vec2(0.5) + motion * 20.0, 0.0, 1.0), 0.5);
  } else if (xe_debug == 2u) {
    color = mix(final_color * 0.5, vec3(1.0, 0.0, 1.0),
                textureLod(sampler2D(xe_hud, xe_linear), uv, 0.0).r);
  } else if (xe_debug == 3u) {
    color = vec3(sqrt(sqrt(textureLod(sampler2D(xe_scene_depth, xe_linear), uv, 0.0).r)));
  } else if (xe_mode == 1u) {
    color = final_color;
  } else {
    float hud = textureLod(sampler2D(xe_hud, xe_linear), uv, 0.0).r;
    color = mix(texelFetch(xe_upscaled, pixel, 0).rgb, final_color, hud);
  }
  imageStore(xe_composite, pixel, vec4(color, 1.0));
}
)";

// FSR 2's callbacks header with exact formats (see the top of the file).
const std::string& Fsr2GlslCallbacks() {
  static const std::string text = [] {
    std::string callbacks(temporal_upscale::GetFsr2SourceFile("ffx_fsr2_callbacks_glsl.h"));
    const std::pair<std::string_view, std::string_view> replacements[] = {
        {"binding = FSR2_BIND_UAV_UPSCALED_OUTPUT /* app controlled format */)",
         "binding = FSR2_BIND_UAV_UPSCALED_OUTPUT, rgba16f)"},
        {"binding = FSR2_BIND_UAV_DILATED_DEPTH, r16f)", "binding = FSR2_BIND_UAV_DILATED_DEPTH, r32f)"},
        {"binding = FSR2_BIND_UAV_PREPARED_INPUT_COLOR, rgba16)",
         "binding = FSR2_BIND_UAV_PREPARED_INPUT_COLOR, rgba16f)"},
    };
    for (const auto& [from, to] : replacements) {
      const size_t at = callbacks.find(from);
      if (at == std::string::npos) {
        REXGPU_ERROR("FSR 2: the callbacks header has no \"{}\"", from);
        continue;
      }
      callbacks.replace(at, from.size(), to);
    }
    return callbacks;
  }();
  return text;
}

std::string Fsr2Source(Upscaler::Pass pass, bool inverted_depth) {
  const char* file = nullptr;
  switch (pass) {
    case Upscaler::kPassLuminance:
      file = "ffx_fsr2_compute_luminance_pyramid_pass.glsl";
      break;
    case Upscaler::kPassReconstruct:
      file = "ffx_fsr2_reconstruct_previous_depth_pass.glsl";
      break;
    case Upscaler::kPassDepthClip:
      file = "ffx_fsr2_depth_clip_pass.glsl";
      break;
    case Upscaler::kPassLock:
      file = "ffx_fsr2_lock_pass.glsl";
      break;
    case Upscaler::kPassAccumulate:
    case Upscaler::kPassAccumulateSharpen:
      file = "ffx_fsr2_accumulate_pass.glsl";
      break;
    case Upscaler::kPassRcas:
      file = "ffx_fsr2_rcas_pass.glsl";
      break;
    default:
      return {};
  }
  std::string body(temporal_upscale::GetFsr2SourceFile(file));
  constexpr std::string_view kVersion = "#version 450";
  const size_t version_at = body.find(kVersion);
  if (version_at != std::string::npos) {
    body.erase(version_at, kVersion.size());
  }
  // The options FSR 2's own Vulkan build compiles with (CMakeLists.txt of
  // ffx-fsr2-api): full precision, the lanczos look-up table for reprojection
  // as on AMD, motion vectors at the render size without jitter, LDR color.
  // SPD without wave operations for drivers without quad shuffles.
  std::string source = "#version 450\n";
  source += fmt::format(
      "#define FFX_GPU 1\n"
      "#define FFX_GLSL 1\n"
      "#define FFX_HALF 0\n"
      "#define FFX_FSR2_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF 0\n"
      "#define FFX_FSR2_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF 0\n"
      "#define FFX_FSR2_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF 1\n"
      "#define FFX_FSR2_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF 0\n"
      "#define FFX_FSR2_OPTION_UPSAMPLE_USE_LANCZOS_TYPE 2\n"
      "#define FFX_FSR2_OPTION_REPROJECT_USE_LANCZOS_TYPE 1\n"
      "#define FFX_FSR2_OPTION_HDR_COLOR_INPUT 0\n"
      "#define FFX_FSR2_OPTION_LOW_RESOLUTION_MOTION_VECTORS 1\n"
      "#define FFX_FSR2_OPTION_JITTERED_MOTION_VECTORS 0\n"
      "#define FFX_FSR2_OPTION_INVERTED_DEPTH {}\n"
      "#define FFX_FSR2_OPTION_APPLY_SHARPENING {}\n"
      "#define SPD_NO_WAVE_OPERATIONS 1\n",
      inverted_depth ? 1 : 0, pass == Upscaler::kPassAccumulateSharpen ? 1 : 0);
  source += body;
  return source;
}

bool IsFixedResource(uint32_t resource) {
  return resource >= Upscaler::kSpdAtomic && resource < Upscaler::kResourceCount;
}

bool IsSampledOnlyResource(uint32_t resource) {
  return resource == Upscaler::kLanczosLut || resource == Upscaler::kMaximumBiasLut ||
         resource == Upscaler::kDefaultExposure || resource == Upscaler::kDefaultReactivity;
}

}  // namespace

bool VulkanTemporalUpscaler::EnsurePipelines(bool inverted_depth) {
  if (pipelines_ready_) {
    if (pipelines_inverted_depth_ != inverted_depth) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        REXGPU_WARN("FSR 2: the depth convention of the camera changed; keeping the first one");
      }
    }
    return true;
  }
  if (failed_) {
    return false;
  }
  // Whatever fails below leaves temporal upscaling off for the session.
  failed_ = true;

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  if (!vulkan_device->properties().shaderStorageImageExtendedFormats) {
    REXGPU_WARN(
        "FSR 2: unavailable, the device doesn't support storage images of the extended "
        "formats (shaderStorageImageExtendedFormats)");
    return false;
  }

  // Set 0: FSR 2's point and linear clamp samplers.
  VkSamplerCreateInfo sampler_create_info{};
  sampler_create_info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
  sampler_create_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sampler_create_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_create_info.maxAnisotropy = 1.0f;
  sampler_create_info.compareOp = VK_COMPARE_OP_NEVER;
  sampler_create_info.maxLod = VK_LOD_CLAMP_NONE;
  sampler_create_info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  sampler_create_info.magFilter = VK_FILTER_NEAREST;
  sampler_create_info.minFilter = VK_FILTER_NEAREST;
  if (dfn.vkCreateSampler(device, &sampler_create_info, nullptr, &point_sampler_) != VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to create the point sampler");
    return false;
  }
  sampler_create_info.magFilter = VK_FILTER_LINEAR;
  sampler_create_info.minFilter = VK_FILTER_LINEAR;
  sampler_create_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  if (dfn.vkCreateSampler(device, &sampler_create_info, nullptr, &linear_sampler_) != VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to create the linear sampler");
    return false;
  }
  const VkSampler samplers[2] = {point_sampler_, linear_sampler_};
  VkDescriptorSetLayoutBinding sampler_bindings[2] = {};
  for (uint32_t i = 0; i < 2; ++i) {
    sampler_bindings[i].binding = i;
    sampler_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    sampler_bindings[i].descriptorCount = 1;
    sampler_bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    sampler_bindings[i].pImmutableSamplers = &samplers[i];
  }
  VkDescriptorSetLayoutCreateInfo layout_create_info{};
  layout_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  layout_create_info.bindingCount = 2;
  layout_create_info.pBindings = sampler_bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &layout_create_info, nullptr,
                                      &sampler_set_layout_) != VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to create the sampler descriptor set layout");
    return false;
  }

  // Set 1 and the pipeline layout of each pass, counting the descriptors.
  uint32_t sampled_count = 0, storage_count = 0, uniform_count = 0;
  for (uint32_t pass = 0; pass < kPassCount; ++pass) {
    const std::vector<Binding>& bindings = PassBindings(Pass(pass));
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings(bindings.size());
    for (size_t i = 0; i < bindings.size(); ++i) {
      VkDescriptorSetLayoutBinding& layout_binding = layout_bindings[i];
      layout_binding.binding = bindings[i].binding;
      switch (bindings[i].kind) {
        case Kind::kSampled:
          layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
          ++sampled_count;
          break;
        case Kind::kStorage:
          layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
          ++storage_count;
          break;
        case Kind::kUniform:
          layout_binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
          ++uniform_count;
          break;
      }
      layout_binding.descriptorCount = 1;
      layout_binding.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      layout_binding.pImmutableSamplers = nullptr;
    }
    layout_create_info.bindingCount = uint32_t(layout_bindings.size());
    layout_create_info.pBindings = layout_bindings.data();
    if (dfn.vkCreateDescriptorSetLayout(device, &layout_create_info, nullptr,
                                        &set_layouts_[pass]) != VK_SUCCESS) {
      REXGPU_ERROR("FSR 2: failed to create the {} descriptor set layout", PassName(Pass(pass)));
      return false;
    }
    const VkDescriptorSetLayout set_layouts[2] = {sampler_set_layout_, set_layouts_[pass]};
    VkPushConstantRange push_constant_range;
    push_constant_range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    push_constant_range.offset = 0;
    push_constant_range.size = kPushConstantsSize;
    VkPipelineLayoutCreateInfo pipeline_layout_create_info{};
    pipeline_layout_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipeline_layout_create_info.setLayoutCount = 2;
    pipeline_layout_create_info.pSetLayouts = set_layouts;
    pipeline_layout_create_info.pushConstantRangeCount = 1;
    pipeline_layout_create_info.pPushConstantRanges = &push_constant_range;
    if (dfn.vkCreatePipelineLayout(device, &pipeline_layout_create_info, nullptr,
                                   &pipeline_layouts_[pass]) != VK_SUCCESS) {
      REXGPU_ERROR("FSR 2: failed to create the {} pipeline layout", PassName(Pass(pass)));
      return false;
    }
  }

  // The descriptor sets, one per pass and frame slot, and the sampler set.
  const VkDescriptorPoolSize pool_sizes[] = {
      {VK_DESCRIPTOR_TYPE_SAMPLER, 2},
      {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, sampled_count * kFrameSlots},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, storage_count * kFrameSlots},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, uniform_count * kFrameSlots},
  };
  VkDescriptorPoolCreateInfo pool_create_info{};
  pool_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_create_info.maxSets = 1 + kPassCount * kFrameSlots;
  pool_create_info.poolSizeCount = uint32_t(std::size(pool_sizes));
  pool_create_info.pPoolSizes = pool_sizes;
  if (dfn.vkCreateDescriptorPool(device, &pool_create_info, nullptr, &descriptor_pool_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to create the descriptor pool");
    return false;
  }
  VkDescriptorSetAllocateInfo allocate_info{};
  allocate_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  allocate_info.descriptorPool = descriptor_pool_;
  allocate_info.descriptorSetCount = 1;
  allocate_info.pSetLayouts = &sampler_set_layout_;
  if (dfn.vkAllocateDescriptorSets(device, &allocate_info, &sampler_set_) != VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to allocate the sampler descriptor set");
    return false;
  }
  for (auto& slot_sets : sets_) {
    allocate_info.descriptorSetCount = kPassCount;
    allocate_info.pSetLayouts = set_layouts_.data();
    if (dfn.vkAllocateDescriptorSets(device, &allocate_info, slot_sets.data()) != VK_SUCCESS) {
      REXGPU_ERROR("FSR 2: failed to allocate the descriptor sets");
      return false;
    }
  }

  // FSR 2's constant buffers, a slot per frame: the main constants, SPD's and
  // RCAS's.
  const VkDeviceSize alignment =
      std::max(VkDeviceSize(16), vulkan_device->properties().minUniformBufferOffsetAlignment);
  const auto align = [alignment](VkDeviceSize size) {
    return (size + alignment - 1) / alignment * alignment;
  };
  constants_spd_offset_ = align(sizeof(temporal_upscale::Fsr2Constants));
  constants_rcas_offset_ = constants_spd_offset_ + align(sizeof(temporal_upscale::Fsr2SpdConstants));
  constants_slot_size_ = constants_rcas_offset_ + align(sizeof(temporal_upscale::Fsr2RcasConstants));
  if (!ui::vulkan::util::CreateDedicatedAllocationBuffer(
          vulkan_device, constants_slot_size_ * kFrameSlots, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
          ui::vulkan::util::MemoryPurpose::kUpload, constants_buffer_, constants_memory_,
          &constants_memory_type_, &constants_memory_size_)) {
    REXGPU_ERROR("FSR 2: failed to create the constant buffer");
    return false;
  }
  if (dfn.vkMapMemory(device, constants_memory_, 0, VK_WHOLE_SIZE, 0, &constants_mapping_) !=
      VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to map the constant buffer");
    return false;
  }

  // The pipelines.
  const VulkanCommandProcessor::GlslIncludeSource includes =
      [](std::string_view name) -> std::string_view {
    if (name == "ffx_fsr2_callbacks_glsl.h") {
      return Fsr2GlslCallbacks();
    }
    return temporal_upscale::GetFsr2SourceFile(name);
  };
  for (uint32_t pass = 0; pass < kPassCount; ++pass) {
    std::string source;
    switch (Pass(pass)) {
      case kPassCapture:
        source = kCaptureShader;
        break;
      case kPassMotion:
        source = kMotionShader;
        break;
      case kPassComposite:
        source = kCompositeShader;
        break;
      default:
        source = Fsr2Source(Pass(pass), inverted_depth);
        break;
    }
    std::vector<uint32_t> spirv;
    std::string error;
    if (!command_processor_.CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error,
                                               false, &includes)) {
      REXGPU_ERROR("FSR 2: failed to compile the {} shader: {}", PassName(Pass(pass)), error);
      return false;
    }
    pipelines_[pass] = ui::vulkan::util::CreateComputePipeline(
        vulkan_device, pipeline_layouts_[pass], spirv.data(), sizeof(uint32_t) * spirv.size());
    if (pipelines_[pass] == VK_NULL_HANDLE) {
      REXGPU_ERROR("FSR 2: failed to create the {} pipeline", PassName(Pass(pass)));
      return false;
    }
  }

  pipelines_inverted_depth_ = inverted_depth;
  pipelines_ready_ = true;
  failed_ = false;
  REXGPU_INFO("FSR 2: ready (FidelityFX Super Resolution 2.2.1, compute, {} depth)",
              inverted_depth ? "inverted" : "standard");
  return true;
}

bool VulkanTemporalUpscaler::CreateImage(Resource resource, VkFormat format, uint32_t width,
                                         uint32_t height, uint32_t mips) {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  Image& image = images_[resource];
  VkImageCreateInfo image_create_info{};
  image_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_create_info.imageType = VK_IMAGE_TYPE_2D;
  image_create_info.format = format;
  image_create_info.extent = {std::max(width, 1u), std::max(height, 1u), 1};
  image_create_info.mipLevels = mips;
  image_create_info.arrayLayers = 1;
  image_create_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_create_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_create_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (!IsSampledOnlyResource(resource)) {
    image_create_info.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
  }
  image_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_create_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!ui::vulkan::util::CreateDedicatedAllocationImage(
          vulkan_device, image_create_info, ui::vulkan::util::MemoryPurpose::kDeviceLocal,
          image.image, image.memory)) {
    REXGPU_ERROR("FSR 2: failed to create a {}x{} image", width, height);
    return false;
  }
  image.format = format;
  image.width = image_create_info.extent.width;
  image.height = image_create_info.extent.height;
  image.mips = mips;
  VkImageViewCreateInfo view_create_info{};
  view_create_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_create_info.image = image.image;
  view_create_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_create_info.format = format;
  view_create_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
  if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &image.view) != VK_SUCCESS) {
    REXGPU_ERROR("FSR 2: failed to create an image view");
    return false;
  }
  if (resource == kSceneLuminance) {
    // The mips the luminance pyramid writes.
    const uint32_t levels[2] = {std::min(temporal_upscale::kFsr2ShadingChangeMipLevel, mips - 1),
                                std::min(5u, mips - 1)};
    for (uint32_t i = 0; i < 2; ++i) {
      view_create_info.subresourceRange =
          ui::vulkan::util::InitializeSubresourceRange(VK_IMAGE_ASPECT_COLOR_BIT, levels[i], 1);
      if (dfn.vkCreateImageView(device, &view_create_info, nullptr, &image.mip_views[i]) !=
          VK_SUCCESS) {
        REXGPU_ERROR("FSR 2: failed to create a luminance mip view");
        return false;
      }
    }
  }
  return true;
}

bool VulkanTemporalUpscaler::EnsureImages(uint32_t render_width, uint32_t render_height,
                                          uint32_t output_width, uint32_t output_height) {
  if (images_[kSceneColor].image != VK_NULL_HANDLE && render_width == render_width_ &&
      render_height == render_height_ && output_width == output_width_ &&
      output_height == output_height_) {
    return true;
  }
  if (!render_width || !render_height || !output_width || !output_height) {
    return false;
  }
  // Retire the images of the old sizes (the fixed ones stay).
  for (uint32_t resource = 0; resource < kResourceCount; ++resource) {
    if (IsFixedResource(resource) || images_[resource].image == VK_NULL_HANDLE) {
      continue;
    }
    retired_images_.emplace_back(images_submission_, images_[resource]);
    images_[resource] = Image();
  }
  render_width_ = render_height_ = output_width_ = output_height_ = 0;
  history_valid_ = false;
  composite_readable_ = false;
  capture_frame_ = UINT64_MAX;

  const uint32_t luminance_width = std::max(render_width / 2, 1u);
  const uint32_t luminance_height = std::max(render_height / 2, 1u);
  uint32_t luminance_mips = 1;
  while ((std::max(luminance_width, luminance_height) >> luminance_mips) != 0) {
    ++luminance_mips;
  }
  const uint32_t rw = render_width, rh = render_height, ow = output_width, oh = output_height;
  const bool fixed_new = images_[kSpdAtomic].image == VK_NULL_HANDLE;
  bool created =
      CreateImage(kSceneColor, kColorFormat, rw, rh) &&
      CreateImage(kSceneDepth, VK_FORMAT_R32_SFLOAT, rw, rh) &&
      CreateImage(kMotionVectors, VK_FORMAT_R16G16_SFLOAT, rw, rh) &&
      CreateImage(kHudMask, VK_FORMAT_R8_UNORM, rw, rh) &&
      CreateImage(kPreparedInputColor, VK_FORMAT_R16G16B16A16_SFLOAT, rw, rh) &&
      CreateImage(kReconstructedPreviousDepth, VK_FORMAT_R32_UINT, rw, rh) &&
      CreateImage(kDilatedMotionVectors0, VK_FORMAT_R16G16_SFLOAT, rw, rh) &&
      CreateImage(kDilatedMotionVectors1, VK_FORMAT_R16G16_SFLOAT, rw, rh) &&
      CreateImage(kDilatedDepth, VK_FORMAT_R32_SFLOAT, rw, rh) &&
      CreateImage(kLockInputLuma, VK_FORMAT_R16_SFLOAT, rw, rh) &&
      CreateImage(kDilatedReactiveMasks, VK_FORMAT_R8G8_UNORM, rw, rh) &&
      CreateImage(kSceneLuminance, VK_FORMAT_R16_SFLOAT, luminance_width, luminance_height,
                  luminance_mips) &&
      CreateImage(kLockStatus0, VK_FORMAT_R16G16_SFLOAT, ow, oh) &&
      CreateImage(kLockStatus1, VK_FORMAT_R16G16_SFLOAT, ow, oh) &&
      CreateImage(kNewLocks, VK_FORMAT_R8_UNORM, ow, oh) &&
      CreateImage(kInternalUpscaled0, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh) &&
      CreateImage(kInternalUpscaled1, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh) &&
      CreateImage(kLumaHistory0, VK_FORMAT_R8G8B8A8_UNORM, ow, oh) &&
      CreateImage(kLumaHistory1, VK_FORMAT_R8G8B8A8_UNORM, ow, oh) &&
      CreateImage(kUpscaledOutput, kColorFormat, ow, oh) &&
      CreateImage(kComposite, kColorFormat, ow, oh);
  if (created && fixed_new) {
    created = CreateImage(kSpdAtomic, VK_FORMAT_R32_UINT, 1, 1) &&
              CreateImage(kLanczosLut, VK_FORMAT_R16_SNORM,
                          temporal_upscale::kFsr2LanczosLutWidth, 1) &&
              CreateImage(kMaximumBiasLut, VK_FORMAT_R16_SNORM,
                          temporal_upscale::kFsr2MaximumBiasLutSize,
                          temporal_upscale::kFsr2MaximumBiasLutSize) &&
              CreateImage(kDefaultExposure, VK_FORMAT_R32G32_SFLOAT, 1, 1) &&
              CreateImage(kAutoExposure, VK_FORMAT_R32G32_SFLOAT, 1, 1) &&
              CreateImage(kDefaultReactivity, VK_FORMAT_R8_UNORM, 1, 1);
  }
  if (created && fixed_new) {
    // The look-up tables, through a buffer freed once copied.
    const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    const VkDevice device = vulkan_device->device();
    constexpr VkDeviceSize kBiasOffset = 256;
    uint32_t upload_memory_type = 0;
    VkDeviceSize upload_memory_size = 0;
    void* mapping = nullptr;
    created = ui::vulkan::util::CreateDedicatedAllocationBuffer(
                  vulkan_device, 1024, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                  ui::vulkan::util::MemoryPurpose::kUpload, upload_buffer_, upload_memory_,
                  &upload_memory_type, &upload_memory_size) &&
              dfn.vkMapMemory(device, upload_memory_, 0, VK_WHOLE_SIZE, 0, &mapping) == VK_SUCCESS;
    if (created) {
      int16_t lanczos[temporal_upscale::kFsr2LanczosLutWidth];
      int16_t bias[temporal_upscale::kFsr2MaximumBiasLutSize *
                   temporal_upscale::kFsr2MaximumBiasLutSize];
      temporal_upscale::GetFsr2LanczosLut(lanczos);
      temporal_upscale::GetFsr2MaximumBiasLut(bias);
      std::memcpy(mapping, lanczos, sizeof(lanczos));
      std::memcpy(static_cast<uint8_t*>(mapping) + kBiasOffset, bias, sizeof(bias));
      ui::vulkan::util::FlushMappedMemoryRange(vulkan_device, upload_memory_, upload_memory_type,
                                               0, upload_memory_size);
      dfn.vkUnmapMemory(device, upload_memory_);
    } else {
      REXGPU_ERROR("FSR 2: failed to create the look-up table upload buffer");
    }
  }
  if (!created) {
    // Leave everything for retirement and FSR 2 off.
    for (uint32_t resource = 0; resource < kResourceCount; ++resource) {
      if (images_[resource].image != VK_NULL_HANDLE || images_[resource].memory != VK_NULL_HANDLE) {
        retired_images_.emplace_back(images_submission_, images_[resource]);
        images_[resource] = Image();
      }
    }
    failed_ = true;
    return false;
  }

  // Every new image: to the general layout, where they all stay, and cleared.
  command_processor_.SubmitBarriers(true);
  for (uint32_t resource = 0; resource < kResourceCount; ++resource) {
    if (IsFixedResource(resource) && !fixed_new) {
      continue;
    }
    command_processor_.PushImageMemoryBarrier(
        images_[resource].image, ui::vulkan::util::InitializeSubresourceRange(),
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  }
  command_processor_.SubmitBarriers(true);
  DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();
  const VkImageSubresourceRange whole = ui::vulkan::util::InitializeSubresourceRange();
  const VkClearColorValue zero = {};
  for (uint32_t resource = 0; resource < kResourceCount; ++resource) {
    if ((IsFixedResource(resource) && !fixed_new) || resource == kLanczosLut ||
        resource == kMaximumBiasLut) {
      continue;
    }
    command_buffer.CmdVkClearColorImage(images_[resource].image, VK_IMAGE_LAYOUT_GENERAL, &zero, 1,
                                        &whole);
  }
  if (fixed_new) {
    VkBufferImageCopy copy{};
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1;
    copy.imageExtent = {temporal_upscale::kFsr2LanczosLutWidth, 1, 1};
    command_buffer.CmdVkCopyBufferToImage(upload_buffer_, images_[kLanczosLut].image,
                                          VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    copy.bufferOffset = 256;
    copy.imageExtent = {temporal_upscale::kFsr2MaximumBiasLutSize,
                        temporal_upscale::kFsr2MaximumBiasLutSize, 1};
    command_buffer.CmdVkCopyBufferToImage(upload_buffer_, images_[kMaximumBiasLut].image,
                                          VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    upload_submission_ = command_processor_.GetCurrentSubmission();
  }
  ComputeBarrier();
  images_submission_ = command_processor_.GetCurrentSubmission();

  render_width_ = render_width;
  render_height_ = render_height;
  output_width_ = output_width;
  output_height_ = output_height;
  REXGPU_INFO("FSR 2: {}x{} to {}x{}", render_width, render_height, output_width, output_height);
  return true;
}

void VulkanTemporalUpscaler::ComputeBarrier() {
  command_processor_.SubmitBarriers(true);
  VkMemoryBarrier barrier;
  barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
  barrier.pNext = nullptr;
  barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                          VK_ACCESS_TRANSFER_WRITE_BIT;
  command_processor_.deferred_command_buffer().CmdVkPipelineBarrier(
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0,
      nullptr, 0, nullptr);
}

void VulkanTemporalUpscaler::Dispatch(Pass pass, uint32_t frame_slot, uint32_t groups_x,
                                      uint32_t groups_y, const void* push_constants,
                                      uint32_t push_constants_size) {
  DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();
  const VkDescriptorSet sets[2] = {sampler_set_, sets_[frame_slot][pass]};
  command_buffer.CmdVkBindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layouts_[pass],
                                         0, 2, sets, 0, nullptr);
  if (push_constants_size) {
    command_buffer.CmdVkPushConstants(pipeline_layouts_[pass], VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                      push_constants_size, push_constants);
  }
  command_processor_.BindExternalComputePipeline(pipelines_[pass]);
  command_buffer.CmdVkDispatch(std::max(groups_x, 1u), std::max(groups_y, 1u), 1);
}

bool VulkanTemporalUpscaler::CaptureScene(VkImageView color_view, VkImageView depth_view,
                                          uint32_t width, uint32_t height, float depth_scale) {
  if (failed_ || !color_view || !depth_view || !width || !height) {
    return false;
  }
  // The output size isn't known before the swap: until then, keep the last.
  const uint32_t output_width =
      render_width_ == width && output_width_ ? output_width_
                                              : uint32_t(std::lround(
                                                    width * temporal_upscale::GetOutputRatio()));
  const uint32_t output_height =
      render_height_ == height && output_height_
          ? output_height_
          : uint32_t(std::lround(height * temporal_upscale::GetOutputRatio()));
  if (!EnsurePipelines(pipelines_ready_ ? pipelines_inverted_depth_ : true) ||
      !EnsureImages(width, height, output_width, output_height)) {
    return false;
  }
  ReleaseRetired(false);
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const uint32_t slot = uint32_t(command_processor_.GetCurrentFrame() % kFrameSlots);
  VkDescriptorImageInfo image_infos[4] = {};
  image_infos[0] = {VK_NULL_HANDLE, color_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  image_infos[1] = {VK_NULL_HANDLE, depth_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  image_infos[2] = {VK_NULL_HANDLE, images_[kSceneColor].view, VK_IMAGE_LAYOUT_GENERAL};
  image_infos[3] = {VK_NULL_HANDLE, images_[kSceneDepth].view, VK_IMAGE_LAYOUT_GENERAL};
  VkWriteDescriptorSet writes[4] = {};
  for (uint32_t i = 0; i < 4; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = sets_[slot][kPassCapture];
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType =
        i < 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[i].pImageInfo = &image_infos[i];
  }
  vulkan_device->functions().vkUpdateDescriptorSets(vulkan_device->device(), 4, writes, 0,
                                                     nullptr);
  // The previous frame's passes may still read the scene images.
  ComputeBarrier();
  struct {
    uint32_t size[2];
    float depth_scale;
  } constants = {{width, height}, depth_scale};
  Dispatch(kPassCapture, slot, (width + 7) / 8, (height + 7) / 8, &constants, sizeof(constants));
  capture_frame_ = command_processor_.GetCurrentFrame();
  capture_width_ = width;
  capture_height_ = height;
  images_submission_ = command_processor_.GetCurrentSubmission();
  return true;
}

VkImageView VulkanTemporalUpscaler::Record(const Frame& frame) {
  if (failed_ || !frame.final_view || !frame.render_width || !frame.render_height ||
      !frame.output_width || !frame.output_height) {
    return VK_NULL_HANDLE;
  }
  if (!EnsurePipelines(frame.lens.inverted_depth) ||
      !EnsureImages(frame.render_width, frame.render_height, frame.output_width,
                    frame.output_height)) {
    return VK_NULL_HANDLE;
  }
  ReleaseRetired(false);
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const uint64_t frame_number = command_processor_.GetCurrentFrame();
  const uint32_t slot = uint32_t(frame_number % kFrameSlots);
  const bool scene = frame.scene_captured && capture_frame_ == frame_number &&
                     capture_width_ == render_width_ && capture_height_ == render_height_;
  const bool reset = frame.reset || !history_valid_ ||
                     frame.debug_view == temporal_upscale::kDebugNoHistory;
  const bool sharpen = frame.sharpness > 0.0f;

  // FSR 2's resources alternate between frames (ffx_fsr2.cpp).
  const bool odd = (resource_frame_index_ & 1) != 0;
  const auto resolve = [&](uint32_t resource) -> uint32_t {
    switch (resource) {
      case kDilatedMotionVectorsCurrent:
        return odd ? kDilatedMotionVectors1 : kDilatedMotionVectors0;
      case kDilatedMotionVectorsPrevious:
        return odd ? kDilatedMotionVectors0 : kDilatedMotionVectors1;
      case kLockStatusRead:
        return odd ? kLockStatus1 : kLockStatus0;
      case kLockStatusWrite:
        return odd ? kLockStatus0 : kLockStatus1;
      case kUpscaledRead:
        return odd ? kInternalUpscaled1 : kInternalUpscaled0;
      case kUpscaledWrite:
        return odd ? kInternalUpscaled0 : kInternalUpscaled1;
      case kLumaHistoryRead:
        return odd ? kLumaHistory1 : kLumaHistory0;
      case kLumaHistoryWrite:
        return odd ? kLumaHistory0 : kLumaHistory1;
      default:
        return resource;
    }
  };

  // The composite was left readable by the swap.
  command_processor_.SubmitBarriers(true);
  if (composite_readable_) {
    command_processor_.PushImageMemoryBarrier(
        images_[kComposite].image, ui::vulkan::util::InitializeSubresourceRange(),
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
    composite_readable_ = false;
  }

  // The constants of this frame's slot.
  if (reset) {
    fsr2_frame_index_ = 0;
  } else {
    ++fsr2_frame_index_;
  }
  temporal_upscale::Fsr2Constants constants = {};
  constants.render_size[0] = int32_t(render_width_);
  constants.render_size[1] = int32_t(render_height_);
  constants.max_render_size[0] = int32_t(render_width_);
  constants.max_render_size[1] = int32_t(render_height_);
  constants.display_size[0] = int32_t(output_width_);
  constants.display_size[1] = int32_t(output_height_);
  constants.input_color_resource_dimensions[0] = int32_t(render_width_);
  constants.input_color_resource_dimensions[1] = int32_t(render_height_);
  constants.luma_mip_level_to_use = int32_t(temporal_upscale::kFsr2ShadingChangeMipLevel);
  const float mip_divisor = float(2 << temporal_upscale::kFsr2ShadingChangeMipLevel);
  constants.luma_mip_dimensions[0] = int32_t(float(render_width_) / mip_divisor);
  constants.luma_mip_dimensions[1] = int32_t(float(render_height_) / mip_divisor);
  constants.frame_index = fsr2_frame_index_;
  std::memcpy(constants.device_to_view_depth, frame.lens.device_to_view_depth,
              sizeof(constants.device_to_view_depth));
  constants.jitter_offset[0] = frame.jitter[0];
  constants.jitter_offset[1] = frame.jitter[1];
  // The motion vectors are in UV units already.
  constants.motion_vector_scale[0] = 1.0f;
  constants.motion_vector_scale[1] = 1.0f;
  constants.downscale_factor[0] = float(render_width_) / float(output_width_);
  constants.downscale_factor[1] = float(render_height_) / float(output_height_);
  constants.pre_exposure = 1.0f;
  constants.previous_frame_pre_exposure = 1.0f;
  constants.tan_half_fov = frame.lens.tan_half_fov_horizontal;
  constants.jitter_phase_count = float(std::max(frame.jitter_phase_count, 1));
  constants.delta_time = std::clamp(frame.frame_time_ms / 1000.0f, 0.0f, 1.0f);
  constants.dynamic_res_change_factor = 0.0f;
  constants.view_space_to_meters_factor = 1.0f;
  temporal_upscale::Fsr2SpdConstants spd_constants = {};
  uint32_t spd_groups_x = 1, spd_groups_y = 1;
  temporal_upscale::SetupFsr2Spd(render_width_, render_height_, spd_constants, spd_groups_x,
                                 spd_groups_y);
  temporal_upscale::Fsr2RcasConstants rcas_constants = {};
  temporal_upscale::SetupFsr2Rcas(frame.sharpness, rcas_constants);
  const VkDeviceSize slot_offset = constants_slot_size_ * slot;
  uint8_t* const slot_mapping = static_cast<uint8_t*>(constants_mapping_) + slot_offset;
  std::memcpy(slot_mapping, &constants, sizeof(constants));
  std::memcpy(slot_mapping + constants_spd_offset_, &spd_constants, sizeof(spd_constants));
  std::memcpy(slot_mapping + constants_rcas_offset_, &rcas_constants, sizeof(rcas_constants));
  ui::vulkan::util::FlushMappedMemoryRange(vulkan_device, constants_memory_,
                                           constants_memory_type_, slot_offset,
                                           constants_memory_size_, constants_slot_size_);

  // The descriptors of this frame's slot.
  std::vector<VkDescriptorImageInfo> image_infos;
  std::vector<VkDescriptorBufferInfo> buffer_infos;
  std::vector<VkWriteDescriptorSet> writes;
  image_infos.reserve(128);
  buffer_infos.reserve(32);
  writes.reserve(160);
  for (uint32_t pass = kPassMotion; pass < kPassCount; ++pass) {
    for (const Binding& binding : PassBindings(Pass(pass))) {
      VkWriteDescriptorSet& write = writes.emplace_back();
      write = {};
      write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.dstSet = sets_[slot][pass];
      write.dstBinding = binding.binding;
      write.descriptorCount = 1;
      if (binding.kind == Kind::kUniform) {
        VkDescriptorBufferInfo& info = buffer_infos.emplace_back();
        info.buffer = constants_buffer_;
        if (binding.resource == kUniformSpd) {
          info.offset = slot_offset + constants_spd_offset_;
          info.range = 32;
        } else if (binding.resource == kUniformRcas) {
          info.offset = slot_offset + constants_rcas_offset_;
          info.range = 16;
        } else {
          info.offset = slot_offset;
          info.range = 128;
        }
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &info;
        continue;
      }
      VkDescriptorImageInfo& info = image_infos.emplace_back();
      info.sampler = VK_NULL_HANDLE;
      info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      if (binding.resource == kFinal) {
        info.imageView = frame.final_view;
        info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      } else if (binding.resource == kLuminanceShadingChangeMip) {
        info.imageView = images_[kSceneLuminance].mip_views[0];
      } else if (binding.resource == kLuminanceMip5) {
        info.imageView = images_[kSceneLuminance].mip_views[1];
      } else {
        info.imageView = images_[resolve(binding.resource)].view;
      }
      write.descriptorType = binding.kind == Kind::kSampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                            : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      write.pImageInfo = &info;
    }
  }
  dfn.vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);

  // The capture and the previous frame's passes before anything reads them.
  ComputeBarrier();

  // Motion vectors and the HUD mask.
  struct {
    float reprojection[16];
    float jitter[2];
    float guest_per_render[2];
    float guest_size_inv[2];
    uint32_t size[2];
    uint32_t flags;
  } motion_constants = {};
  std::memcpy(motion_constants.reprojection, frame.reprojection, sizeof(frame.reprojection));
  motion_constants.jitter[0] = frame.jitter[0];
  motion_constants.jitter[1] = frame.jitter[1];
  motion_constants.guest_per_render[0] = 1.0f / frame.resolution_scale[0];
  motion_constants.guest_per_render[1] = 1.0f / frame.resolution_scale[1];
  motion_constants.guest_size_inv[0] = frame.resolution_scale[0] / float(render_width_);
  motion_constants.guest_size_inv[1] = frame.resolution_scale[1] / float(render_height_);
  motion_constants.size[0] = render_width_;
  motion_constants.size[1] = render_height_;
  motion_constants.flags =
      (scene && frame.has_reprojection && !reset ? 1u : 0u) | (scene ? 2u : 0u);
  static_assert(sizeof(motion_constants) <= kPushConstantsSize);
  Dispatch(kPassMotion, slot, (render_width_ + 7) / 8, (render_height_ + 7) / 8,
           &motion_constants, sizeof(motion_constants));
  ComputeBarrier();

  if (scene) {
    if (reset) {
      // ffx_fsr2.cpp's resetAccumulation clears.
      DeferredCommandBuffer& command_buffer = command_processor_.deferred_command_buffer();
      const VkImageSubresourceRange whole = ui::vulkan::util::InitializeSubresourceRange();
      const VkClearColorValue zero = {};
      command_buffer.CmdVkClearColorImage(images_[resolve(kLockStatusRead)].image,
                                          VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &whole);
      command_buffer.CmdVkClearColorImage(images_[resolve(kUpscaledRead)].image,
                                          VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &whole);
      command_buffer.CmdVkClearColorImage(images_[kSceneLuminance].image, VK_IMAGE_LAYOUT_GENERAL,
                                          &zero, 1, &whole);
      VkClearColorValue exposure = {};
      exposure.float32[0] = -1.0f;
      exposure.float32[1] = 1e8f;
      command_buffer.CmdVkClearColorImage(images_[kAutoExposure].image, VK_IMAGE_LAYOUT_GENERAL,
                                          &exposure, 1, &whole);
      // The lock pass leaves it cleared for the next frame, but not on the
      // first one.
      VkClearColorValue far_depth = {};
      far_depth.uint32[0] = pipelines_inverted_depth_ ? 0u : 0x3F800000u;
      command_buffer.CmdVkClearColorImage(images_[kReconstructedPreviousDepth].image,
                                          VK_IMAGE_LAYOUT_GENERAL, &far_depth, 1, &whole);
      ComputeBarrier();
    }
    Dispatch(kPassLuminance, slot, spd_groups_x, spd_groups_y);
    ComputeBarrier();
    const uint32_t render_groups_x = (render_width_ + 7) / 8;
    const uint32_t render_groups_y = (render_height_ + 7) / 8;
    Dispatch(kPassReconstruct, slot, render_groups_x, render_groups_y);
    ComputeBarrier();
    Dispatch(kPassDepthClip, slot, render_groups_x, render_groups_y);
    ComputeBarrier();
    Dispatch(kPassLock, slot, render_groups_x, render_groups_y);
    ComputeBarrier();
    Dispatch(sharpen ? kPassAccumulateSharpen : kPassAccumulate, slot, (output_width_ + 7) / 8,
             (output_height_ + 7) / 8);
    ComputeBarrier();
    if (sharpen) {
      Dispatch(kPassRcas, slot, (output_width_ + 15) / 16, (output_height_ + 15) / 16);
      ComputeBarrier();
    }
    resource_frame_index_ = (resource_frame_index_ + 1) % 16;
    history_valid_ = true;
  } else {
    // The next scene starts over.
    history_valid_ = false;
  }

  struct {
    uint32_t size[2];
    float size_inv[2];
    uint32_t mode;
    uint32_t debug;
  } composite_constants = {{output_width_, output_height_},
                           {1.0f / float(output_width_), 1.0f / float(output_height_)},
                           scene ? 0u : 1u,
                           uint32_t(std::clamp(frame.debug_view, 0, 3))};
  Dispatch(kPassComposite, slot, (output_width_ + 7) / 8, (output_height_ + 7) / 8,
           &composite_constants, sizeof(composite_constants));
  command_processor_.PushImageMemoryBarrier(
      images_[kComposite].image, ui::vulkan::util::InitializeSubresourceRange(),
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
      VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
      VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_GENERAL,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  composite_readable_ = true;
  images_submission_ = command_processor_.GetCurrentSubmission();
  return images_[kComposite].view;
}

void VulkanTemporalUpscaler::ReleaseRetired(bool all) {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  const uint64_t completed = command_processor_.GetCompletedSubmission();
  while (!retired_images_.empty() && (all || retired_images_.front().first <= completed)) {
    Image& image = retired_images_.front().second;
    for (VkImageView& view : image.mip_views) {
      ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, view);
    }
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image.view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image.image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image.memory);
    retired_images_.pop_front();
  }
  if (upload_buffer_ != VK_NULL_HANDLE && (all || upload_submission_ <= completed)) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, upload_buffer_);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, upload_memory_);
  }
}

void VulkanTemporalUpscaler::DestroyImages() {
  for (Image& image : images_) {
    if (image.image != VK_NULL_HANDLE || image.memory != VK_NULL_HANDLE) {
      retired_images_.emplace_back(images_submission_, image);
      image = Image();
    }
  }
  render_width_ = render_height_ = output_width_ = output_height_ = 0;
  history_valid_ = false;
  composite_readable_ = false;
}

void VulkanTemporalUpscaler::DestroyPipelines() {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  for (VkPipeline& pipeline : pipelines_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pipeline);
  }
  for (VkPipelineLayout& layout : pipeline_layouts_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, layout);
  }
  for (VkDescriptorSetLayout& layout : set_layouts_) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, layout);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, descriptor_pool_);
  sets_ = {};
  sampler_set_ = VK_NULL_HANDLE;
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                         sampler_set_layout_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, point_sampler_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, linear_sampler_);
  if (constants_mapping_) {
    dfn.vkUnmapMemory(device, constants_memory_);
    constants_mapping_ = nullptr;
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, constants_buffer_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, constants_memory_);
  pipelines_ready_ = false;
}

void VulkanTemporalUpscaler::Shutdown() {
  if (!pipelines_ready_ && retired_images_.empty() && images_[kSceneColor].image == VK_NULL_HANDLE &&
      images_[kSpdAtomic].image == VK_NULL_HANDLE && point_sampler_ == VK_NULL_HANDLE) {
    return;
  }
  DestroyImages();
  ReleaseRetired(true);
  DestroyPipelines();
}

}  // namespace rex::graphics::vulkan
