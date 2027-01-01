/**
 * @file        graphics/vulkan/native_rhi_vulkan.h
 * @brief       Vulkan implementation of rex::graphics::nrhi
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#pragma once

#include <cstdint>
#include <memory>

#include <rex/graphics/native_rhi.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor;

class VulkanNativeRhi final {
 public:
  explicit VulkanNativeRhi(VulkanCommandProcessor& command_processor);
  ~VulkanNativeRhi();

  bool Initialize();
  void Shutdown();

  nrhi::Device* device();

  // Prepares the frame-scoped command recorder and guest-output texture wrapper
  // for NativeGuestRenderer::RenderFrame.
  nrhi::Cmd* BeginFrame(VkImage guest_output_image, VkImageView guest_output_view,
                        uint64_t guest_output_version, uint32_t width, uint32_t height,
                        nrhi::Texture*& guest_output_out);
  void EndFrame();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rex::graphics::vulkan
