/**
 * @file        graphics/d3d12/native_rhi_d3d12.h
 * @brief       Direct3D 12 implementation of rex::graphics::nrhi
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <rex/graphics/native_rhi.h>
#include <rex/ui/d3d12/d3d12_provider.h>

#include <wrl/client.h>

namespace rex::graphics::d3d12 {

class D3D12CommandProcessor;

class D3D12NativeRhi final {
 public:
  explicit D3D12NativeRhi(D3D12CommandProcessor& command_processor);
  ~D3D12NativeRhi();

  bool Initialize();
  void Shutdown();

  nrhi::Device* device();

  // Prepares the frame-scoped command recorder and guest-output texture wrapper
  // for NativeGuestRenderer::RenderFrame.
  nrhi::Cmd* BeginFrame(ID3D12Resource* guest_output_resource, uint32_t width, uint32_t height,
                        nrhi::Texture*& guest_output_out);
  void EndFrame();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rex::graphics::d3d12
