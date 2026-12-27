#pragma once

#include <array>
#include <cstdint>

#include <rex/ui/d3d11/d3d11_device.h>

namespace rex::graphics::d3d11 {

// Story video upscaling on Direct3D 11 (video_upscale.h): the luma plane
// upscaled with FSR 1 in two compute passes before the video draw, which then
// reads the result in place of the plane.
class VideoUpscaler {
 public:
  explicit VideoUpscaler(ui::d3d11::D3D11Device& device) : device_(device) {}
  // luma: the view the game's shader samples the plane with. Returns the view
  // to bind instead (a one-layer 2D array, luma in red), or nullptr to draw
  // the plane as the game does. Leaves the compute stage unbound.
  ID3D11ShaderResourceView* Upscale(ID3D11ShaderResourceView* luma, uint32_t luma_width,
                                    uint32_t luma_height, uint32_t width, uint32_t height);

 private:
  bool EnsureShaders();
  bool EnsureTextures(uint32_t width, uint32_t height);

  ui::d3d11::D3D11Device& device_;
  bool ready_ = false;
  bool failed_ = false;
  std::array<Microsoft::WRL::ComPtr<ID3D11ComputeShader>, 3> shaders_;
  Microsoft::WRL::ComPtr<ID3D11Buffer> constants_;
  Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> work_, output_;
  Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> work_read_, output_read_;
  Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> work_write_, output_write_;
  uint32_t width_ = 0, height_ = 0;
};

}  // namespace rex::graphics::d3d11
