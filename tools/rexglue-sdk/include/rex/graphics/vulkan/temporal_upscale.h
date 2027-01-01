/**
 * Temporal upscaling with FSR 2 on Vulkan (temporal_upscale.h has the design).
 * Owned by the VulkanCommandProcessor, which calls CaptureScene before the
 * game's HUD (TemporalCaptureScene) and Record at the swap.
 */

#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <utility>

#include <rex/graphics/temporal_upscale.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor;

class VulkanTemporalUpscaler {
 public:
  enum Pass : uint32_t {
    kPassCapture,
    kPassMotion,
    kPassLuminance,
    kPassReconstruct,
    kPassDepthClip,
    kPassLock,
    kPassAccumulate,
    kPassAccumulateSharpen,
    kPassRcas,
    kPassComposite,
    kPassCount,
  };

  enum Resource : uint32_t {
    // Render size.
    kSceneColor,
    kSceneDepth,
    kMotionVectors,
    kHudMask,
    kPreparedInputColor,
    kReconstructedPreviousDepth,
    kDilatedMotionVectors0,
    kDilatedMotionVectors1,
    kDilatedDepth,
    kLockInputLuma,
    kDilatedReactiveMasks,
    // Half the render size, all mips.
    kSceneLuminance,
    // Output size.
    kLockStatus0,
    kLockStatus1,
    kNewLocks,
    kInternalUpscaled0,
    kInternalUpscaled1,
    kLumaHistory0,
    kLumaHistory1,
    kUpscaledOutput,
    kComposite,
    // Fixed size.
    kSpdAtomic,
    kLanczosLut,
    kMaximumBiasLut,
    kDefaultExposure,
    kAutoExposure,
    kDefaultReactivity,
    kResourceCount,
  };

  explicit VulkanTemporalUpscaler(VulkanCommandProcessor& command_processor)
      : command_processor_(command_processor) {}
  ~VulkanTemporalUpscaler() { Shutdown(); }
  VulkanTemporalUpscaler(const VulkanTemporalUpscaler&) = delete;
  VulkanTemporalUpscaler& operator=(const VulkanTemporalUpscaler&) = delete;

  void Shutdown();

  // Copies the scene (render size, from the top left corner of the render
  // targets) into its images: the color as it is, the depth times depth_scale
  // (the guest device depth). The render target views must be readable as
  // sampled images in the shader read only layout.
  bool CaptureScene(VkImageView color_view, VkImageView depth_view, uint32_t width,
                    uint32_t height, float depth_scale);

  struct Frame {
    // The frontbuffer, render size, in the shader read only layout.
    VkImageView final_view = VK_NULL_HANDLE;
    uint32_t render_width = 0;
    uint32_t render_height = 0;
    uint32_t output_width = 0;
    uint32_t output_height = 0;
    // Whether CaptureScene ran for this frame.
    bool scene_captured = false;
    float jitter[2] = {};
    // Drop the history (a cut, a new size, the first frame).
    bool reset = false;
    // temporal_upscale::BuildReprojection, in guest pixels.
    bool has_reprojection = false;
    float reprojection[16] = {};
    // Render pixels per guest pixel.
    float resolution_scale[2] = {1.0f, 1.0f};
    temporal_upscale::Lens lens;
    int32_t jitter_phase_count = 8;
    float sharpness = 0.5f;
    int32_t debug_view = 0;
    float frame_time_ms = 16.6f;
  };
  // Records the motion vectors, FSR 2 and the composite of the upscaled scene
  // with the frame's HUD. Returns the composite (output size, the frontbuffer's
  // channels before the gamma ramp) in the shader read only layout, or
  // VK_NULL_HANDLE if it couldn't.
  VkImageView Record(const Frame& frame);

 private:
  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    // kSceneLuminance: single-mip views of the shading change mip and mip 5.
    VkImageView mip_views[2] = {};
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mips = 1;
  };

  bool EnsurePipelines(bool inverted_depth);
  bool EnsureImages(uint32_t render_width, uint32_t render_height, uint32_t output_width,
                    uint32_t output_height);
  bool CreateImage(Resource resource, VkFormat format, uint32_t width, uint32_t height,
                   uint32_t mips = 1);
  void DestroyImages();
  void DestroyPipelines();
  // Waits for the GPU to be done with retired objects.
  void ReleaseRetired(bool all);
  // A barrier between compute passes (all the upscaler's images stay in the
  // general layout).
  void ComputeBarrier();
  void Dispatch(Pass pass, uint32_t frame_slot, uint32_t groups_x, uint32_t groups_y,
                const void* push_constants = nullptr, uint32_t push_constants_size = 0);

  VulkanCommandProcessor& command_processor_;

  bool failed_ = false;
  // The depth convention the FSR 2 pipelines were compiled for.
  bool pipelines_inverted_depth_ = false;
  bool pipelines_ready_ = false;
  // Set 0: the two samplers; set 1: the pass's resources.
  VkSampler point_sampler_ = VK_NULL_HANDLE;
  VkSampler linear_sampler_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout sampler_set_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet sampler_set_ = VK_NULL_HANDLE;
  std::array<VkDescriptorSetLayout, kPassCount> set_layouts_{};
  std::array<VkPipelineLayout, kPassCount> pipeline_layouts_{};
  std::array<VkPipeline, kPassCount> pipelines_{};
  static constexpr uint32_t kFrameSlots = 3;
  std::array<std::array<VkDescriptorSet, kPassCount>, kFrameSlots> sets_{};

  // FSR 2's constant buffers, a slot per frame.
  VkBuffer constants_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory constants_memory_ = VK_NULL_HANDLE;
  uint32_t constants_memory_type_ = 0;
  VkDeviceSize constants_memory_size_ = 0;
  void* constants_mapping_ = nullptr;
  VkDeviceSize constants_slot_size_ = 0;
  // Offsets in a slot.
  VkDeviceSize constants_spd_offset_ = 0;
  VkDeviceSize constants_rcas_offset_ = 0;

  // Uploads of the lookup tables, freed once done.
  VkBuffer upload_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory upload_memory_ = VK_NULL_HANDLE;
  uint64_t upload_submission_ = 0;

  std::array<Image, kResourceCount> images_{};
  uint32_t render_width_ = 0;
  uint32_t render_height_ = 0;
  uint32_t output_width_ = 0;
  uint32_t output_height_ = 0;
  // The last submission using the images.
  uint64_t images_submission_ = 0;
  // Objects of replaced images until the GPU is done with them.
  std::deque<std::pair<uint64_t, Image>> retired_images_;
  // Whether the images were written since they were (re)created.
  bool history_valid_ = false;
  bool composite_readable_ = false;
  // The capture of the current frame.
  uint64_t capture_frame_ = UINT64_MAX;
  uint32_t capture_width_ = 0;
  uint32_t capture_height_ = 0;
  // FSR 2's frame counters.
  uint32_t resource_frame_index_ = 0;
  int32_t fsr2_frame_index_ = 0;
};

}  // namespace rex::graphics::vulkan
