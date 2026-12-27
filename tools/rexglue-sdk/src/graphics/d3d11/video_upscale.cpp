/**
 * Story video upscaling on Direct3D 11 (video_upscale.h), as on Vulkan and
 * Direct3D 12: FSR 1 EASU then RCAS from the luma plane into an RGBA8 texture
 * the size of the video draw, which GuestDraw binds in place of the plane. The
 * plane's swizzle is applied by the game shader's variant, so the result keeps
 * the luma in red like the plane.
 */

#include <rex/graphics/d3d11/video_upscale.h>

#include <cstring>
#include <string>
#include <string_view>

#include <rex/graphics/video_upscale.h>
#include <rex/logging.h>
#include <rex/ui/d3d11/d3d11_api.h>

namespace rex::graphics::d3d11 {

bool VideoUpscaler::EnsureShaders() {
  if (ready_) {
    return true;
  }
  if (failed_) {
    return false;
  }
  // Whatever fails below leaves the videos as the game draws them.
  failed_ = true;
  ID3D11Device* device = device_.device();
  for (uint32_t i = 0; i < uint32_t(video_upscale::Pass::kCount); ++i) {
    const auto pass = video_upscale::Pass(i);
    const std::string source = video_upscale::HlslSource(pass);
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const HRESULT result =
        D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", "cs_5_0",
                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(result) || !code) {
      REXGPU_ERROR("Video upscaling: the {} shader failed to compile ({:08X}): {}",
                   video_upscale::PassName(pass), uint32_t(result),
                   errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()),
                                             errors->GetBufferSize())
                          : std::string_view());
      return false;
    }
    if (FAILED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                           nullptr, shaders_[i].ReleaseAndGetAddressOf()))) {
      REXGPU_ERROR("Video upscaling: failed to create the {} shader",
                   video_upscale::PassName(pass));
      return false;
    }
  }
  D3D11_BUFFER_DESC constants_desc = {};
  constants_desc.ByteWidth = sizeof(video_upscale::Constants);
  constants_desc.Usage = D3D11_USAGE_DYNAMIC;
  constants_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  constants_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  D3D11_SAMPLER_DESC sampler_desc = {};
  sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler_desc.MaxAnisotropy = 1;
  sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
  if (FAILED(device->CreateBuffer(&constants_desc, nullptr, constants_.ReleaseAndGetAddressOf())) ||
      FAILED(device->CreateSamplerState(&sampler_desc, sampler_.ReleaseAndGetAddressOf()))) {
    REXGPU_ERROR("Video upscaling: failed to create the constant buffer or the sampler");
    return false;
  }
  failed_ = false;
  ready_ = true;
  REXGPU_INFO("Video upscaling: ready (FSR 1 EASU and RCAS, compute)");
  return true;
}

bool VideoUpscaler::EnsureTextures(uint32_t width, uint32_t height) {
  if (output_ && width_ == width && height_ == height) {
    return true;
  }
  width_ = height_ = 0;
  ID3D11Device* device = device_.device();
  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  // The output as the texture cache's 2D views: a one-layer array.
  D3D11_SHADER_RESOURCE_VIEW_DESC output_srv = {};
  output_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  output_srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
  output_srv.Texture2DArray.MipLevels = 1;
  output_srv.Texture2DArray.ArraySize = 1;
  bool created =
      SUCCEEDED(device->CreateTexture2D(&desc, nullptr, work_.ReleaseAndGetAddressOf())) &&
      SUCCEEDED(device->CreateShaderResourceView(work_.Get(), nullptr,
                                                 work_read_.ReleaseAndGetAddressOf())) &&
      SUCCEEDED(device->CreateUnorderedAccessView(work_.Get(), nullptr,
                                                  work_write_.ReleaseAndGetAddressOf()));
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  created = created &&
            SUCCEEDED(device->CreateTexture2D(&desc, nullptr, output_.ReleaseAndGetAddressOf())) &&
            SUCCEEDED(device->CreateShaderResourceView(output_.Get(), &output_srv,
                                                       output_read_.ReleaseAndGetAddressOf())) &&
            SUCCEEDED(device->CreateUnorderedAccessView(output_.Get(), nullptr,
                                                        output_write_.ReleaseAndGetAddressOf()));
  if (!created) {
    REXGPU_ERROR("Video upscaling: failed to create {}x{} textures", width, height);
    output_.Reset();
    return false;
  }
  width_ = width;
  height_ = height;
  return true;
}

ID3D11ShaderResourceView* VideoUpscaler::Upscale(ID3D11ShaderResourceView* luma,
                                                 uint32_t luma_width, uint32_t luma_height,
                                                 uint32_t width, uint32_t height) {
  // Only upscaling: a draw no larger than the plane samples it as the game does.
  if (!luma || width < luma_width || height < luma_height ||
      (width == luma_width && height == luma_height) ||
      width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
      height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || !EnsureShaders() ||
      !EnsureTextures(width, height)) {
    return nullptr;
  }
  ID3D11DeviceContext* context = device_.context();
  video_upscale::Constants constants = {};
  video_upscale::FillConstants(luma_width, luma_height, width, height, constants);
  D3D11_MAPPED_SUBRESOURCE mapping;
  if (FAILED(context->Map(constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapping))) {
    return nullptr;
  }
  std::memcpy(mapping.pData, &constants, sizeof(constants));
  context->Unmap(constants_.Get(), 0);
  // A previous video draw may still have the output bound for reading: the
  // runtime unbinds it when it becomes a destination (the caller resets its
  // cached draw state).
  ID3D11Buffer* constant_buffer = constants_.Get();
  ID3D11SamplerState* sampler = sampler_.Get();
  const auto dispatch = [&](video_upscale::Pass pass, ID3D11ShaderResourceView* source,
                            ID3D11UnorderedAccessView* destination) {
    context->CSSetShader(shaders_[size_t(pass)].Get(), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &constant_buffer);
    context->CSSetSamplers(0, 1, &sampler);
    context->CSSetShaderResources(0, 1, &source);
    context->CSSetUnorderedAccessViews(0, 1, &destination, nullptr);
    context->Dispatch((width + 15) / 16, (height + 7) / 8, 1);
    ID3D11ShaderResourceView* no_source = nullptr;
    ID3D11UnorderedAccessView* no_destination = nullptr;
    context->CSSetShaderResources(0, 1, &no_source);
    context->CSSetUnorderedAccessViews(0, 1, &no_destination, nullptr);
  };
  const int32_t debug_mode = video_upscale::DebugMode();
  if (debug_mode == 1 || debug_mode == 2) {
    dispatch(video_upscale::Pass::kCopy, luma, output_write_.Get());
  } else {
    dispatch(video_upscale::Pass::kEasu, luma, work_write_.Get());
    dispatch(video_upscale::Pass::kRcas, work_read_.Get(), output_write_.Get());
  }
  context->CSSetShader(nullptr, nullptr, 0);
  static uint32_t logged_width = 0, logged_height = 0;
  if (logged_width != width || logged_height != height) {
    logged_width = width;
    logged_height = height;
    REXGPU_INFO("Video upscaling: {}x{} luma plane drawn at {}x{}", luma_width, luma_height,
                width, height);
  }
  return output_read_.Get();
}

}  // namespace rex::graphics::d3d11
