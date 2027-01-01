#pragma once

#include <array>
#include <string>

#include <rex/graphics/command_processor.h>
#include <rex/graphics/d3d11/guest_draw.h>
#include <rex/graphics/d3d11/gpu_profiler.h>
#include <rex/graphics/swap_post.h>
#include <rex/ui/d3d11/d3d11_image_renderer.h>
#include <rex/ui/d3d11/d3d11_provider.h>

namespace rex::graphics::d3d11 {
class D3D11GraphicsSystem;
class D3D11CommandProcessor final : public CommandProcessor {
 public:
  D3D11CommandProcessor(D3D11GraphicsSystem* graphics, system::KernelState* kernel);
  void ClearCaches() override;
  void InvalidateGpuMemory() override;
  void IssueSwap(uint32_t pointer, uint32_t width, uint32_t height) override;
  void TracePlaybackWroteMemory(uint32_t address, uint32_t length) override;
  void RestoreEdramSnapshot(const void* snapshot) override;

 protected:
  bool SetupContext() override;
  void ShutdownContext() override;
  void WriteRegister(uint32_t index, uint32_t value) override;
  void WriteRegistersFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers) override;
  Shader* LoadShader(xenos::ShaderType type, uint32_t address, const uint32_t* words,
                     uint32_t count) override;
  bool IssueDraw(xenos::PrimitiveType type, uint32_t count, IndexBufferInfo* indices,
                 bool explicit_mode) override;
  bool IssueCopy() override;
  void OnPrimaryBufferEnd() override;

 private:
  bool Fail(std::string error);
  ui::d3d11::D3D11Device& Device() const;
  bool PrepareFxaaImage(uint32_t width, uint32_t height, std::string& error);
  // The swap's post-processing (d3d11/swap_post.cpp): the Vulkan FXAA, SMAA,
  // colour grading and photo mode filter passes (swap_post.h), compiled at
  // first use. PrepareSwapPost makes what the effect needs; false keeps the
  // precompiled FXAA. RecordSwapPost reads the gamma-corrected frame with its
  // luma in alpha and writes the guest output.
  bool PrepareSwapPost(SwapPostEffect effect, uint32_t width, uint32_t height);
  bool RecordSwapPost(SwapPostEffect effect, ID3D11ShaderResourceView* frame,
                      ID3D11UnorderedAccessView* output, uint32_t width, uint32_t height,
                      uint32_t filter, std::string& error);
  ID3D11ComputeShader* GetSwapPostShader(swap_post::Shader shader);
  bool EnsureSwapPostCommon();
  bool EnsureSwapSmaaTextures(uint32_t width, uint32_t height);
  void ShutdownSwapPost();
  std::unique_ptr<DrawContext> draws_;
  std::unique_ptr<D3D11SharedMemory> shared_memory_;
  std::unique_ptr<D3D11TextureCache> textures_;
  std::unique_ptr<D3D11RenderTargetCache> targets_;
  std::unique_ptr<D3D11PrimitiveProcessor> primitives_;
  std::unique_ptr<PipelineCache> pipelines_;
  std::unique_ptr<GuestDraw> guest_draw_;
  std::unique_ptr<ui::d3d11::D3D11ImageRenderer> output_;
  std::unique_ptr<BufferCache> gamma_buffers_;
  std::unique_ptr<GpuProfiler> gpu_profiler_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> fxaa_image_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> fxaa_read_;
  Microsoft::WRL::ComPtr<ID3D11RenderTargetView> fxaa_write_;
  std::array<Microsoft::WRL::ComPtr<ID3D11ComputeShader>, size_t(swap_post::Shader::kCount)>
      swap_post_shaders_;
  std::array<bool, size_t(swap_post::Shader::kCount)> swap_post_shader_failed_{};
  Microsoft::WRL::ComPtr<ID3D11Buffer> swap_post_constants_;
  std::array<Microsoft::WRL::ComPtr<ID3D11SamplerState>, 2> swap_post_samplers_;
  bool swap_post_common_failed_ = false;
  // SMAA's area and search lookup textures, and its edges and blending weights.
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> swap_smaa_area_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> swap_smaa_search_;
  bool swap_smaa_lookup_failed_ = false;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> swap_smaa_edges_texture_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> swap_smaa_edges_read_;
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> swap_smaa_edges_write_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> swap_smaa_weights_texture_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> swap_smaa_weights_read_;
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> swap_smaa_weights_write_;
  std::string failure_;
};
}  // namespace rex::graphics::d3d11
