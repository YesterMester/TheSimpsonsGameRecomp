/**
 * The swap's post-processing on Direct3D 11 (swap_post.h): the Vulkan FXAA,
 * SMAA, colour grading and photo mode filter passes as compute shaders
 * compiled from HLSL at first use, so the picture matches the Vulkan
 * renderer. They read the gamma-corrected frame with its luma in alpha
 * (fxaa_image_) and write the guest output. If one can't be made, the swap
 * keeps the precompiled FXAA, and SMAA falls back to it.
 */

#include <array>
#include <cfloat>
#include <cstring>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/graphics/d3d11/command_processor.h>
#include <rex/graphics/swap_post.h>
#include <rex/logging.h>
#include <rex/ui/d3d11/d3d11_api.h>

#include "thirdparty/smaa/AreaTex.h"
#include "thirdparty/smaa/SearchTex.h"

namespace rex::graphics::d3d11 {

namespace {

constexpr DXGI_FORMAT kSwapSmaaWorkFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

}  // namespace

bool D3D11CommandProcessor::EnsureSwapPostCommon() {
  if (swap_post_constants_ && swap_post_samplers_[0] && swap_post_samplers_[1]) {
    return true;
  }
  if (swap_post_common_failed_) {
    return false;
  }
  swap_post_common_failed_ = true;
  ID3D11Device* device = Device().device();
  D3D11_BUFFER_DESC constants_desc = {};
  constants_desc.ByteWidth = sizeof(swap_post::Constants);
  constants_desc.Usage = D3D11_USAGE_DYNAMIC;
  constants_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  constants_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(device->CreateBuffer(&constants_desc, nullptr,
                                  swap_post_constants_.ReleaseAndGetAddressOf()))) {
    REXGPU_ERROR("Swap post-processing: failed to create the constant buffer");
    return false;
  }
  // s0 linear, s1 point, both clamping, as the Vulkan swap samplers.
  for (uint32_t i = 0; i < 2; ++i) {
    D3D11_SAMPLER_DESC desc = {};
    desc.Filter = i ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.MaxAnisotropy = 1;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(device->CreateSamplerState(&desc,
                                          swap_post_samplers_[i].ReleaseAndGetAddressOf()))) {
      REXGPU_ERROR("Swap post-processing: failed to create the samplers");
      return false;
    }
  }
  swap_post_common_failed_ = false;
  return true;
}

ID3D11ComputeShader* D3D11CommandProcessor::GetSwapPostShader(swap_post::Shader shader) {
  const size_t index = size_t(shader);
  if (swap_post_shaders_[index]) {
    return swap_post_shaders_[index].Get();
  }
  if (swap_post_shader_failed_[index] || !EnsureSwapPostCommon()) {
    return nullptr;
  }
  swap_post_shader_failed_[index] = true;
  const std::string source = swap_post::HlslSource(shader);
  Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
  const HRESULT result =
      D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "main", "cs_5_0",
                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.GetAddressOf(), errors.GetAddressOf());
  if (FAILED(result) || !code) {
    REXGPU_ERROR("Swap post-processing: the {} shader failed to compile ({:08X}): {}",
                 swap_post::ShaderName(shader), uint32_t(result),
                 errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()),
                                           errors->GetBufferSize())
                        : std::string_view());
    return nullptr;
  }
  if (FAILED(Device().device()->CreateComputeShader(
          code->GetBufferPointer(), code->GetBufferSize(), nullptr,
          swap_post_shaders_[index].ReleaseAndGetAddressOf()))) {
    REXGPU_ERROR("Swap post-processing: failed to create the {} shader",
                 swap_post::ShaderName(shader));
    return nullptr;
  }
  swap_post_shader_failed_[index] = false;
  REXGPU_INFO("Swap post-processing: {} ready", swap_post::ShaderName(shader));
  return swap_post_shaders_[index].Get();
}

bool D3D11CommandProcessor::EnsureSwapSmaaTextures(uint32_t width, uint32_t height) {
  ID3D11Device* device = Device().device();
  if (!swap_smaa_area_ || !swap_smaa_search_) {
    if (swap_smaa_lookup_failed_) {
      return false;
    }
    swap_smaa_lookup_failed_ = true;
    struct Lookup {
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& view;
      DXGI_FORMAT format;
      uint32_t width, height, pitch;
      const unsigned char* bytes;
    };
    const std::array<Lookup, 2> lookups = {{
        {swap_smaa_area_, DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH,
         areaTexBytes},
        {swap_smaa_search_, DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
         SEARCHTEX_PITCH, searchTexBytes},
    }};
    for (const Lookup& lookup : lookups) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = lookup.width;
      desc.Height = lookup.height;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.Format = lookup.format;
      desc.Usage = D3D11_USAGE_IMMUTABLE;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA data = {lookup.bytes, lookup.pitch, 0};
      Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
      if (FAILED(device->CreateTexture2D(&desc, &data, texture.GetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(texture.Get(), nullptr,
                                                  lookup.view.ReleaseAndGetAddressOf()))) {
        REXGPU_ERROR("SMAA: failed to create a lookup texture");
        swap_smaa_area_.Reset();
        swap_smaa_search_.Reset();
        return false;
      }
    }
    swap_smaa_lookup_failed_ = false;
  }
  if (swap_smaa_edges_texture_) {
    D3D11_TEXTURE2D_DESC desc;
    swap_smaa_edges_texture_->GetDesc(&desc);
    if (desc.Width != width || desc.Height != height) {
      swap_smaa_edges_texture_.Reset();
      swap_smaa_weights_texture_.Reset();
    }
  }
  if (!swap_smaa_edges_texture_ || !swap_smaa_weights_texture_) {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = kSwapSmaaWorkFormat;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    struct Work {
      Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture;
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& read;
      Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>& write;
    };
    for (const Work& work :
         {Work{swap_smaa_edges_texture_, swap_smaa_edges_read_, swap_smaa_edges_write_},
          Work{swap_smaa_weights_texture_, swap_smaa_weights_read_, swap_smaa_weights_write_}}) {
      if (FAILED(device->CreateTexture2D(&desc, nullptr, work.texture.ReleaseAndGetAddressOf())) ||
          FAILED(device->CreateShaderResourceView(work.texture.Get(), nullptr,
                                                  work.read.ReleaseAndGetAddressOf())) ||
          FAILED(device->CreateUnorderedAccessView(work.texture.Get(), nullptr,
                                                   work.write.ReleaseAndGetAddressOf()))) {
        REXGPU_ERROR("SMAA: failed to create the {}x{} work textures", width, height);
        swap_smaa_edges_texture_.Reset();
        swap_smaa_weights_texture_.Reset();
        return false;
      }
    }
  }
  return true;
}

bool D3D11CommandProcessor::PrepareSwapPost(SwapPostEffect effect, uint32_t width,
                                            uint32_t height) {
  if (effect == SwapPostEffect::kSmaa) {
    return GetSwapPostShader(swap_post::Shader::kSmaaEdges) &&
           GetSwapPostShader(swap_post::Shader::kSmaaWeights) &&
           GetSwapPostShader(swap_post::Shader::kSmaaBlend) &&
           EnsureSwapSmaaTextures(width, height);
  }
  return GetSwapPostShader(effect == SwapPostEffect::kFxaa ? swap_post::Shader::kFxaa
                           : effect == SwapPostEffect::kFxaaExtreme
                               ? swap_post::Shader::kFxaaExtreme
                               : swap_post::Shader::kColorGrade) != nullptr;
}

bool D3D11CommandProcessor::RecordSwapPost(SwapPostEffect effect, ID3D11ShaderResourceView* frame,
                                           ID3D11UnorderedAccessView* output, uint32_t width,
                                           uint32_t height, uint32_t filter, std::string& error) {
  if (!frame || !output) {
    error = "Invalid swap post-processing images";
    return false;
  }
  ID3D11DeviceContext* context = Device().context();
  context->ClearState();
  swap_post::Constants constants = {};
  constants.size[0] = width;
  constants.size[1] = height;
  constants.size_inv[0] = 1.0f / float(width);
  constants.size_inv[1] = 1.0f / float(height);
  constants.filter = filter;
  D3D11_MAPPED_SUBRESOURCE mapping;
  if (FAILED(context->Map(swap_post_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapping))) {
    error = "Unable to update the swap post-processing constants";
    return false;
  }
  std::memcpy(mapping.pData, &constants, sizeof(constants));
  context->Unmap(swap_post_constants_.Get(), 0);
  ID3D11Buffer* constant_buffer = swap_post_constants_.Get();
  std::array<ID3D11SamplerState*, 2> samplers = {swap_post_samplers_[0].Get(),
                                                 swap_post_samplers_[1].Get()};
  // A pass: three sources (repeated when it reads fewer) into the destination,
  // unbound afterwards so the next pass can read it.
  const auto dispatch = [&](swap_post::Shader shader,
                            const std::array<ID3D11ShaderResourceView*, 3>& sources,
                            ID3D11UnorderedAccessView* destination) {
    context->CSSetShader(GetSwapPostShader(shader), nullptr, 0);
    context->CSSetConstantBuffers(0, 1, &constant_buffer);
    context->CSSetSamplers(0, UINT(samplers.size()), samplers.data());
    context->CSSetShaderResources(0, UINT(sources.size()), sources.data());
    context->CSSetUnorderedAccessViews(0, 1, &destination, nullptr);
    context->Dispatch((width + 15) / 16, (height + 7) / 8, 1);
    const std::array<ID3D11ShaderResourceView*, 3> no_sources = {};
    ID3D11UnorderedAccessView* no_destination = nullptr;
    context->CSSetShaderResources(0, UINT(no_sources.size()), no_sources.data());
    context->CSSetUnorderedAccessViews(0, 1, &no_destination, nullptr);
  };
  if (effect == SwapPostEffect::kSmaa) {
    dispatch(swap_post::Shader::kSmaaEdges, {frame, frame, frame}, swap_smaa_edges_write_.Get());
    dispatch(swap_post::Shader::kSmaaWeights,
             {swap_smaa_edges_read_.Get(), swap_smaa_area_.Get(), swap_smaa_search_.Get()},
             swap_smaa_weights_write_.Get());
    dispatch(swap_post::Shader::kSmaaBlend,
             {frame, swap_smaa_weights_read_.Get(), swap_smaa_weights_read_.Get()}, output);
  } else {
    dispatch(effect == SwapPostEffect::kFxaa          ? swap_post::Shader::kFxaa
             : effect == SwapPostEffect::kFxaaExtreme ? swap_post::Shader::kFxaaExtreme
                                                      : swap_post::Shader::kColorGrade,
             {frame, frame, frame}, output);
  }
  context->ClearState();
  const HRESULT removed = Device().device()->GetDeviceRemovedReason();
  if (FAILED(removed)) {
    error = fmt::format("Swap post-processing: device removed ({:08X})", uint32_t(removed));
    return false;
  }
  return true;
}

void D3D11CommandProcessor::ShutdownSwapPost() {
  swap_smaa_weights_write_.Reset();
  swap_smaa_weights_read_.Reset();
  swap_smaa_weights_texture_.Reset();
  swap_smaa_edges_write_.Reset();
  swap_smaa_edges_read_.Reset();
  swap_smaa_edges_texture_.Reset();
  swap_smaa_search_.Reset();
  swap_smaa_area_.Reset();
  swap_smaa_lookup_failed_ = false;
  for (auto& shader : swap_post_shaders_) {
    shader.Reset();
  }
  swap_post_shader_failed_ = {};
  for (auto& sampler : swap_post_samplers_) {
    sampler.Reset();
  }
  swap_post_constants_.Reset();
  swap_post_common_failed_ = false;
}

}  // namespace rex::graphics::d3d11
