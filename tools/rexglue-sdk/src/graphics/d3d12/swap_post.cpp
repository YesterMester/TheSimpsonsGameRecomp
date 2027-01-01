/**
 * The swap's post-processing on Direct3D 12 (swap_post.h): the Vulkan FXAA,
 * SMAA, colour grading and photo mode filter passes, compiled from HLSL with
 * D3DCompiler_47.dll at first use, so the picture matches the Vulkan
 * renderer. They read the gamma-corrected frame with its luma in alpha
 * (fxaa_source_texture_) and write the guest output. Without the compiler the
 * swap keeps the precompiled FXAA, and SMAA falls back to it.
 */

#include <array>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/swap_post.h>
#include <rex/logging.h>
#include <rex/ui/d3d12/d3d12_presenter.h>
#include <rex/ui/d3d12/d3d12_util.h>

#include "thirdparty/smaa/AreaTex.h"
#include "thirdparty/smaa/SearchTex.h"

namespace rex::graphics::d3d12 {

namespace {

constexpr DXGI_FORMAT kSwapSmaaWorkFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr uint32_t kSwapPostGroupWidth = 16;
constexpr uint32_t kSwapPostGroupHeight = 8;

}  // namespace

bool D3D12CommandProcessor::EnsureSwapPostRootSignature() {
  if (swap_post_root_signature_) {
    return true;
  }
  if (swap_post_root_signature_failed_) {
    return false;
  }
  swap_post_root_signature_failed_ = true;

  // One descriptor per table: bindless one-use descriptors are not contiguous.
  D3D12_ROOT_PARAMETER parameters[size_t(SwapPostRootParameter::kCount)];
  D3D12_ROOT_PARAMETER& constants = parameters[size_t(SwapPostRootParameter::kConstants)];
  constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  constants.Constants.ShaderRegister = 0;
  constants.Constants.RegisterSpace = 0;
  constants.Constants.Num32BitValues = sizeof(swap_post::Constants) / sizeof(uint32_t);
  constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_DESCRIPTOR_RANGE ranges[4];
  for (uint32_t i = 0; i < 4; ++i) {
    D3D12_DESCRIPTOR_RANGE& range = ranges[i];
    range.RangeType = i < 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    range.NumDescriptors = 1;
    range.BaseShaderRegister = i < 3 ? i : 0;
    range.RegisterSpace = 0;
    range.OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER& table = parameters[size_t(SwapPostRootParameter::kSource0) + i];
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable.NumDescriptorRanges = 1;
    table.DescriptorTable.pDescriptorRanges = &range;
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  // s0 linear, s1 point, both clamping, as the Vulkan swap samplers.
  D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
  for (uint32_t i = 0; i < 2; ++i) {
    D3D12_STATIC_SAMPLER_DESC& sampler = samplers[i];
    sampler.Filter = i ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.ShaderRegister = i;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC desc;
  desc.NumParameters = UINT(SwapPostRootParameter::kCount);
  desc.pParameters = parameters;
  desc.NumStaticSamplers = UINT(std::size(samplers));
  desc.pStaticSamplers = samplers;
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  swap_post_root_signature_.Attach(
      ui::d3d12::util::CreateRootSignature(GetD3D12Provider(), desc));
  if (!swap_post_root_signature_) {
    REXGPU_ERROR("Swap post-processing: failed to create the root signature");
    return false;
  }
  swap_post_root_signature_failed_ = false;
  return true;
}

ID3D12PipelineState* D3D12CommandProcessor::GetSwapPostPipeline(swap_post::Shader shader) {
  const size_t index = size_t(shader);
  if (swap_post_pipelines_[index]) {
    return swap_post_pipelines_[index].Get();
  }
  if (swap_post_pipeline_failed_[index] || !EnsureSwapPostRootSignature()) {
    return nullptr;
  }
  swap_post_pipeline_failed_[index] = true;
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  const std::string source = swap_post::HlslSource(shader);
  Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
  const HRESULT result =
      provider.Compile(source.data(), source.size(), "main", "cs_5_0",
                       D3DCOMPILE_OPTIMIZATION_LEVEL3, code.GetAddressOf(), errors.GetAddressOf());
  if (result == E_NOINTERFACE) {
    if (!swap_post_compiler_missing_logged_) {
      swap_post_compiler_missing_logged_ = true;
      REXGPU_WARN(
          "Swap post-processing: D3DCompiler_47.dll is missing, using the precompiled FXAA "
          "without colour grading, SMAA or photo filters");
    }
    return nullptr;
  }
  if (FAILED(result) || !code) {
    REXGPU_ERROR("Swap post-processing: the {} shader failed to compile ({:08X}): {}",
                 swap_post::ShaderName(shader), uint32_t(result),
                 errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()),
                                           errors->GetBufferSize())
                        : std::string_view());
    return nullptr;
  }
  swap_post_pipelines_[index].Attach(ui::d3d12::util::CreateComputePipeline(
      provider.GetDevice(), code->GetBufferPointer(), code->GetBufferSize(),
      swap_post_root_signature_.Get()));
  if (!swap_post_pipelines_[index]) {
    REXGPU_ERROR("Swap post-processing: failed to create the {} pipeline",
                 swap_post::ShaderName(shader));
    return nullptr;
  }
  swap_post_pipeline_failed_[index] = false;
  REXGPU_INFO("Swap post-processing: {} ready", swap_post::ShaderName(shader));
  return swap_post_pipelines_[index].Get();
}

bool D3D12CommandProcessor::EnsureSwapSmaaTextures(uint32_t width, uint32_t height) {
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();

  // The area and search lookup textures, uploaded once in this submission.
  if (!swap_smaa_area_texture_ || !swap_smaa_search_texture_) {
    if (swap_smaa_lookup_failed_) {
      return false;
    }
    swap_smaa_lookup_failed_ = true;
    struct Lookup {
      Microsoft::WRL::ComPtr<ID3D12Resource>& texture;
      DXGI_FORMAT format;
      uint32_t width, height, pitch;
      const unsigned char* bytes;
    };
    const std::array<Lookup, 2> lookups = {{
        {swap_smaa_area_texture_, DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT,
         AREATEX_PITCH, areaTexBytes},
        {swap_smaa_search_texture_, DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
         SEARCHTEX_PITCH, searchTexBytes},
    }};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[2];
    UINT64 upload_size = 0;
    for (size_t i = 0; i < lookups.size(); ++i) {
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      desc.Width = lookups[i].width;
      desc.Height = lookups[i].height;
      desc.DepthOrArraySize = 1;
      desc.MipLevels = 1;
      desc.Format = lookups[i].format;
      desc.SampleDesc.Count = 1;
      desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
      if (FAILED(device->CreateCommittedResource(
              &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
              &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
              IID_PPV_ARGS(lookups[i].texture.ReleaseAndGetAddressOf())))) {
        REXGPU_ERROR("SMAA: failed to create a lookup texture");
        swap_smaa_area_texture_.Reset();
        swap_smaa_search_texture_.Reset();
        return false;
      }
      UINT64 size;
      device->GetCopyableFootprints(&desc, 0, 1, upload_size, &footprints[i], nullptr, nullptr,
                                    &size);
      upload_size = (footprints[i].Offset + size + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                    ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    }
    D3D12_RESOURCE_DESC upload_desc;
    ui::d3d12::util::FillBufferResourceDesc(upload_desc, upload_size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* upload = nullptr;
    void* mapping = nullptr;
    if (FAILED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesUpload, provider.GetHeapFlagCreateNotZeroed(),
            &upload_desc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload))) ||
        FAILED(upload->Map(0, nullptr, &mapping))) {
      REXGPU_ERROR("SMAA: failed to create the lookup texture upload buffer");
      if (upload) {
        upload->Release();
      }
      swap_smaa_area_texture_.Reset();
      swap_smaa_search_texture_.Reset();
      return false;
    }
    for (size_t i = 0; i < lookups.size(); ++i) {
      for (uint32_t y = 0; y < lookups[i].height; ++y) {
        std::memcpy(static_cast<uint8_t*>(mapping) + footprints[i].Offset +
                        size_t(footprints[i].Footprint.RowPitch) * y,
                    lookups[i].bytes + size_t(lookups[i].pitch) * y, lookups[i].pitch);
      }
    }
    upload->Unmap(0, nullptr);
    SubmitBarriers();
    for (size_t i = 0; i < lookups.size(); ++i) {
      D3D12_TEXTURE_COPY_LOCATION destination;
      destination.pResource = lookups[i].texture.Get();
      destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      destination.SubresourceIndex = 0;
      D3D12_TEXTURE_COPY_LOCATION source;
      source.pResource = upload;
      source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      source.PlacedFootprint = footprints[i];
      deferred_command_list_.CopyTexture(destination, source);
      PushTransitionBarrier(lookups[i].texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }
    // Released when this submission is done.
    resources_for_deletion_.emplace_back(submission_current_, upload);
    swap_smaa_lookup_failed_ = false;
  }

  // The edges and blending weights, at the output's size.
  if (swap_smaa_edges_texture_) {
    D3D12_RESOURCE_DESC desc = swap_smaa_edges_texture_->GetDesc();
    if (desc.Width != width || desc.Height != height) {
      for (Microsoft::WRL::ComPtr<ID3D12Resource>* texture :
         {std::addressof(swap_smaa_edges_texture_), std::addressof(swap_smaa_weights_texture_)}) {
        if (*texture && submission_completed_ < swap_smaa_textures_submission_) {
          (*texture)->AddRef();
          resources_for_deletion_.emplace_back(swap_smaa_textures_submission_, texture->Get());
        }
        texture->Reset();
      }
    }
  }
  if (!swap_smaa_edges_texture_ || !swap_smaa_weights_texture_) {
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = kSwapSmaaWorkFormat;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    for (Microsoft::WRL::ComPtr<ID3D12Resource>* texture :
         {std::addressof(swap_smaa_edges_texture_), std::addressof(swap_smaa_weights_texture_)}) {
      if (FAILED(device->CreateCommittedResource(
              &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
              &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
              IID_PPV_ARGS(texture->ReleaseAndGetAddressOf())))) {
        REXGPU_ERROR("SMAA: failed to create the {}x{} work textures", width, height);
        swap_smaa_edges_texture_.Reset();
        swap_smaa_weights_texture_.Reset();
        return false;
      }
    }
  }
  return true;
}

bool D3D12CommandProcessor::PrepareSwapPost(SwapPostEffect effect, uint32_t width,
                                            uint32_t height) {
  if (effect == SwapPostEffect::kSmaa) {
    return GetSwapPostPipeline(swap_post::Shader::kSmaaEdges) &&
           GetSwapPostPipeline(swap_post::Shader::kSmaaWeights) &&
           GetSwapPostPipeline(swap_post::Shader::kSmaaBlend) &&
           EnsureSwapSmaaTextures(width, height);
  }
  return GetSwapPostPipeline(effect == SwapPostEffect::kFxaa ? swap_post::Shader::kFxaa
                             : effect == SwapPostEffect::kFxaaExtreme
                                 ? swap_post::Shader::kFxaaExtreme
                                 : swap_post::Shader::kColorGrade) != nullptr;
}

bool D3D12CommandProcessor::RecordSwapPost(SwapPostEffect effect, ID3D12Resource* guest_output,
                                           uint32_t width, uint32_t height, uint32_t filter) {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  swap_post::Constants constants = {};
  constants.size[0] = width;
  constants.size[1] = height;
  constants.size_inv[0] = 1.0f / float(width);
  constants.size_inv[1] = 1.0f / float(height);
  constants.filter = filter;
  struct View {
    ID3D12Resource* resource;
    DXGI_FORMAT format;
  };
  const View frame = {fxaa_source_texture_.Get(), kFxaaSourceTextureFormat};
  const View output = {guest_output, ui::d3d12::D3D12Presenter::kGuestOutputFormat};
  // A pass: three sources (repeated when it reads fewer) and the destination,
  // which must be in UNORDERED_ACCESS.
  const auto dispatch = [&](swap_post::Shader shader, const std::array<View, 3>& sources,
                            const View& destination) -> bool {
    ID3D12PipelineState* pipeline = GetSwapPostPipeline(shader);
    ui::d3d12::util::DescriptorCpuGpuHandlePair descriptors[4];
    if (!pipeline || !RequestOneUseSingleViewDescriptors(4, descriptors)) {
      return false;
    }
    for (uint32_t i = 0; i < 3; ++i) {
      D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
      srv_desc.Format = sources[i].format;
      srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv_desc.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(sources[i].resource, &srv_desc, descriptors[i].first);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
    uav_desc.Format = destination.format;
    uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(destination.resource, nullptr, &uav_desc,
                                      descriptors[3].first);
    deferred_command_list_.D3DSetComputeRootSignature(swap_post_root_signature_.Get());
    deferred_command_list_.D3DSetComputeRoot32BitConstants(
        UINT(SwapPostRootParameter::kConstants), sizeof(constants) / sizeof(uint32_t), &constants,
        0);
    for (uint32_t i = 0; i < 3; ++i) {
      deferred_command_list_.D3DSetComputeRootDescriptorTable(
          UINT(SwapPostRootParameter::kSource0) + i, descriptors[i].second);
    }
    deferred_command_list_.D3DSetComputeRootDescriptorTable(
        UINT(SwapPostRootParameter::kDestination), descriptors[3].second);
    SetExternalPipeline(pipeline);
    SubmitBarriers();
    deferred_command_list_.D3DDispatch((width + kSwapPostGroupWidth - 1) / kSwapPostGroupWidth,
                                       (height + kSwapPostGroupHeight - 1) / kSwapPostGroupHeight,
                                       1);
    return true;
  };
  const auto to_uav = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES state) {
    PushTransitionBarrier(resource, state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  };
  const auto from_uav = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES state) {
    PushTransitionBarrier(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, state);
  };
  constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
  constexpr D3D12_RESOURCE_STATES kOutput = ui::d3d12::D3D12Presenter::kGuestOutputInternalState;

  bool written = true;
  if (effect == SwapPostEffect::kSmaa) {
    swap_smaa_textures_submission_ = submission_current_;
    const View edges = {swap_smaa_edges_texture_.Get(), kSwapSmaaWorkFormat};
    const View weights = {swap_smaa_weights_texture_.Get(), kSwapSmaaWorkFormat};
    const View area = {swap_smaa_area_texture_.Get(), DXGI_FORMAT_R8G8_UNORM};
    const View search = {swap_smaa_search_texture_.Get(), DXGI_FORMAT_R8_UNORM};
    to_uav(edges.resource, kRead);
    written &= dispatch(swap_post::Shader::kSmaaEdges, {frame, frame, frame}, edges);
    from_uav(edges.resource, kRead);
    to_uav(weights.resource, kRead);
    written &= dispatch(swap_post::Shader::kSmaaWeights, {edges, area, search}, weights);
    from_uav(weights.resource, kRead);
    to_uav(output.resource, kOutput);
    written &= dispatch(swap_post::Shader::kSmaaBlend, {frame, weights, weights}, output);
    from_uav(output.resource, kOutput);
  } else {
    to_uav(output.resource, kOutput);
    written = dispatch(effect == SwapPostEffect::kFxaa          ? swap_post::Shader::kFxaa
                       : effect == SwapPostEffect::kFxaaExtreme ? swap_post::Shader::kFxaaExtreme
                                                                : swap_post::Shader::kColorGrade,
                       {frame, frame, frame}, output);
    from_uav(output.resource, kOutput);
  }
  return written;
}

void D3D12CommandProcessor::ShutdownSwapPost() {
  swap_smaa_weights_texture_.Reset();
  swap_smaa_edges_texture_.Reset();
  swap_smaa_search_texture_.Reset();
  swap_smaa_area_texture_.Reset();
  swap_smaa_lookup_failed_ = false;
  for (auto& pipeline : swap_post_pipelines_) {
    pipeline.Reset();
  }
  swap_post_pipeline_failed_ = {};
  swap_post_root_signature_.Reset();
  swap_post_root_signature_failed_ = false;
}

}  // namespace rex::graphics::d3d12
