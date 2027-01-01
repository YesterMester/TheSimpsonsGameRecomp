/**
 * Story video upscaling on Direct3D 12 (video_upscale.h), as on Vulkan: when
 * the game's video draw covers more pixels than its 1280x720 luma plane, the
 * plane is upscaled to the draw's size with FSR 1 (EASU, then RCAS) in two
 * compute passes compiled from HLSL at first use, and UpdateBindings gives the
 * draw that image in place of the plane. The chroma planes and the colour
 * conversion stay the game's own.
 */

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <string_view>

#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/video_upscale.h>
#include <rex/logging.h>
#include <rex/ui/d3d12/d3d12_util.h>

namespace rex::graphics::d3d12 {

namespace {

constexpr DXGI_FORMAT kVideoUpscaleWorkFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kVideoUpscaleOutputFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr D3D12_RESOURCE_STATES kVideoUpscaleRead =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

}  // namespace

bool D3D12CommandProcessor::EnsureVideoUpscale() {
  if (video_upscale_ready_) {
    return true;
  }
  if (video_upscale_failed_) {
    return false;
  }
  // Whatever fails below leaves the videos as the game draws them.
  video_upscale_failed_ = true;
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();

  D3D12_ROOT_PARAMETER parameters[size_t(VideoUpscaleRootParameter::kCount)];
  D3D12_ROOT_PARAMETER& constants = parameters[size_t(VideoUpscaleRootParameter::kConstants)];
  constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  constants.Constants.ShaderRegister = 0;
  constants.Constants.RegisterSpace = 0;
  constants.Constants.Num32BitValues = sizeof(video_upscale::Constants) / sizeof(uint32_t);
  constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_DESCRIPTOR_RANGE ranges[2];
  for (uint32_t i = 0; i < 2; ++i) {
    ranges[i].RangeType = i ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[i].NumDescriptors = 1;
    ranges[i].BaseShaderRegister = 0;
    ranges[i].RegisterSpace = 0;
    ranges[i].OffsetInDescriptorsFromTableStart = 0;
    D3D12_ROOT_PARAMETER& table = parameters[size_t(VideoUpscaleRootParameter::kSource) + i];
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable.NumDescriptorRanges = 1;
    table.DescriptorTable.pDescriptorRanges = &ranges[i];
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_STATIC_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxAnisotropy = 1;
  sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC desc;
  desc.NumParameters = UINT(VideoUpscaleRootParameter::kCount);
  desc.pParameters = parameters;
  desc.NumStaticSamplers = 1;
  desc.pStaticSamplers = &sampler;
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  video_upscale_root_signature_.Attach(ui::d3d12::util::CreateRootSignature(provider, desc));
  if (!video_upscale_root_signature_) {
    REXGPU_ERROR("Video upscaling: failed to create the root signature");
    return false;
  }
  for (uint32_t i = 0; i < uint32_t(video_upscale::Pass::kCount); ++i) {
    const auto pass = video_upscale::Pass(i);
    const std::string source = video_upscale::HlslSource(pass);
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const HRESULT result =
        provider.Compile(source.data(), source.size(), "main", "cs_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, code.GetAddressOf(), errors.GetAddressOf());
    if (FAILED(result) || !code) {
      REXGPU_ERROR("Video upscaling: the {} shader failed to compile ({:08X}): {}",
                   video_upscale::PassName(pass), uint32_t(result),
                   errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()),
                                             errors->GetBufferSize())
                          : std::string_view());
      return false;
    }
    video_upscale_pipelines_[i].Attach(ui::d3d12::util::CreateComputePipeline(
        provider.GetDevice(), code->GetBufferPointer(), code->GetBufferSize(),
        video_upscale_root_signature_.Get()));
    if (!video_upscale_pipelines_[i]) {
      REXGPU_ERROR("Video upscaling: failed to create the {} pipeline",
                   video_upscale::PassName(pass));
      return false;
    }
  }
  video_upscale_failed_ = false;
  video_upscale_ready_ = true;
  REXGPU_INFO("Video upscaling: ready (FSR 1 EASU and RCAS, compute)");
  return true;
}

void D3D12CommandProcessor::WriteVideoUpscaleOutputSRV(D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  // As the texture cache's 2D views: a one-layer array.
  D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
  srv_desc.Format = kVideoUpscaleOutputFormat;
  srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv_desc.Texture2DArray.MipLevels = 1;
  srv_desc.Texture2DArray.ArraySize = 1;
  GetD3D12Provider().GetDevice()->CreateShaderResourceView(video_upscale_output_.Get(), &srv_desc,
                                                          handle);
}

bool D3D12CommandProcessor::EnsureVideoUpscaleTextures(uint32_t width, uint32_t height) {
  if (video_upscale_output_) {
    D3D12_RESOURCE_DESC desc = video_upscale_output_->GetDesc();
    if (desc.Width == width && desc.Height == height) {
      return true;
    }
  }
  // The old textures may still be read by submissions in flight.
  for (Microsoft::WRL::ComPtr<ID3D12Resource>* texture :
       {std::addressof(video_upscale_work_), std::addressof(video_upscale_output_)}) {
    if (*texture && submission_completed_ < video_upscale_textures_submission_) {
      (*texture)->AddRef();
      resources_for_deletion_.emplace_back(video_upscale_textures_submission_, texture->Get());
    }
    texture->Reset();
  }
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  desc.Format = kVideoUpscaleWorkFormat;
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(), &desc,
          kVideoUpscaleRead, nullptr, IID_PPV_ARGS(video_upscale_work_.ReleaseAndGetAddressOf())))) {
    REXGPU_ERROR("Video upscaling: failed to create a {}x{} texture", width, height);
    return false;
  }
  desc.Format = kVideoUpscaleOutputFormat;
  if (FAILED(device->CreateCommittedResource(
          &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(), &desc,
          kVideoUpscaleRead, nullptr,
          IID_PPV_ARGS(video_upscale_output_.ReleaseAndGetAddressOf())))) {
    REXGPU_ERROR("Video upscaling: failed to create a {}x{} texture", width, height);
    video_upscale_work_.Reset();
    return false;
  }
  video_upscale_work_state_ = kVideoUpscaleRead;
  video_upscale_output_state_ = kVideoUpscaleRead;
  if (bindless_resources_used_) {
    // The draws index the output by this descriptor (UpdateBindings). Draws
    // in flight may still index the previous one: it is released when this
    // submission is done, and the new output gets a descriptor of its own.
    if (video_upscale_output_bindless_index_ != UINT32_MAX) {
      view_bindless_one_use_descriptors_.emplace_back(video_upscale_output_bindless_index_,
                                                      submission_current_);
    }
    video_upscale_output_bindless_index_ = RequestPersistentViewBindlessDescriptor();
    if (video_upscale_output_bindless_index_ == UINT32_MAX) {
      REXGPU_ERROR("Video upscaling: no bindless descriptor for the output");
      video_upscale_work_.Reset();
      video_upscale_output_.Reset();
      return false;
    }
    WriteVideoUpscaleOutputSRV(provider.OffsetViewDescriptor(GetViewBindlessHeapCPUStart(),
                                                             video_upscale_output_bindless_index_));
  }
  return true;
}

void D3D12CommandProcessor::PrepareVideoUpscale(const D3D12Shader& vertex_shader,
                                                const D3D12Shader& pixel_shader,
                                                reg::RB_DEPTHCONTROL normalized_depth_control) {
  video_upscale_fetch_constant_ = UINT32_MAX;
  if (pixel_shader.ucode_data_hash() != video_upscale::kVideoPixelShaderHash ||
      vertex_shader.ucode_data_hash() != video_upscale::kVideoVertexShaderHash ||
      !video_upscale::Enabled()) {
    return;
  }
  uint32_t luma_width, luma_height;
  xenos::TextureFormat luma_format;
  bool luma_scaled;
  if (!texture_cache_->GetActiveTexture2DInfo(video_upscale::kLumaFetchConstant, luma_width,
                                              luma_height, luma_format, luma_scaled) ||
      luma_scaled || luma_format != xenos::TextureFormat::k_8) {
    return;
  }
  // The game shader's binding of the plane: its view is the upscaling's input.
  const D3D12Shader::TextureBinding* luma_binding = nullptr;
  for (const D3D12Shader::TextureBinding& binding : pixel_shader.GetTextureBindingsAfterTranslation()) {
    if (binding.fetch_constant == video_upscale::kLumaFetchConstant && !binding.is_signed &&
        binding.dimension == xenos::FetchOpDimension::k2D) {
      luma_binding = &binding;
      break;
    }
  }
  if (!luma_binding) {
    return;
  }

  // The draw's size in host pixels (the quad covers the viewport).
  draw_util::ViewportInfo viewport_info;
  draw_util::GetHostViewportInfo(*register_file_, texture_cache_->draw_resolution_scale_x(),
                                 texture_cache_->draw_resolution_scale_y(), true,
                                 D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false,
                                 normalized_depth_control, false, false, false, viewport_info);
  const uint32_t width = viewport_info.xy_extent[0];
  const uint32_t height = viewport_info.xy_extent[1];
  // Only upscaling: a draw no larger than the plane samples it as the game does.
  if (width < luma_width || height < luma_height ||
      (width == luma_width && height == luma_height) ||
      width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
      height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
    return;
  }
  if (video_upscale_frame_ != frame_current_) {
    video_upscale_frame_ = frame_current_;
    video_upscale_frame_count_ = 0;
  }
  if (video_upscale_frame_count_ >= kVideoUpscalesPerFrame || !EnsureVideoUpscale() ||
      !EnsureVideoUpscaleTextures(width, height)) {
    return;
  }
  // Input and output views of the two passes.
  ui::d3d12::util::DescriptorCpuGpuHandlePair descriptors[4];
  if (!RequestOneUseSingleViewDescriptors(4, descriptors)) {
    return;
  }
  ++video_upscale_frame_count_;
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  const int32_t debug_mode = video_upscale::DebugMode();
  const bool fsr = debug_mode != 1 && debug_mode != 2;
  // The plane's input view, the one the game's shader samples: with bindless
  // resources the table points at the texture cache's descriptor itself.
  D3D12_GPU_DESCRIPTOR_HANDLE luma_view = descriptors[0].second;
  if (bindless_resources_used_) {
    luma_view = GetD3D12Provider().OffsetViewDescriptor(
        GetViewBindlessHeapGPUStart(), texture_cache_->GetActiveTextureBindlessSRVIndex(*luma_binding));
  } else {
    texture_cache_->WriteActiveTextureBindfulSRV(*luma_binding, descriptors[0].first);
  }
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
  uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
  uav_desc.Format = fsr ? kVideoUpscaleWorkFormat : kVideoUpscaleOutputFormat;
  device->CreateUnorderedAccessView(fsr ? video_upscale_work_.Get() : video_upscale_output_.Get(),
                                    nullptr, &uav_desc, descriptors[1].first);
  if (fsr) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
    srv_desc.Format = kVideoUpscaleWorkFormat;
    srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_desc.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(video_upscale_work_.Get(), &srv_desc, descriptors[2].first);
    uav_desc.Format = kVideoUpscaleOutputFormat;
    device->CreateUnorderedAccessView(video_upscale_output_.Get(), nullptr, &uav_desc,
                                      descriptors[3].first);
  }

  video_upscale::Constants constants = {};
  video_upscale::FillConstants(luma_width, luma_height, width, height, constants);
  const uint32_t groups_x = (width + 15) / 16;
  const uint32_t groups_y = (height + 7) / 8;
  const auto dispatch = [&](video_upscale::Pass pass, uint32_t first_descriptor) {
    deferred_command_list_.D3DSetComputeRootSignature(video_upscale_root_signature_.Get());
    deferred_command_list_.D3DSetComputeRoot32BitConstants(
        UINT(VideoUpscaleRootParameter::kConstants), sizeof(constants) / sizeof(uint32_t),
        &constants, 0);
    deferred_command_list_.D3DSetComputeRootDescriptorTable(
        UINT(VideoUpscaleRootParameter::kSource),
        first_descriptor ? descriptors[first_descriptor].second : luma_view);
    deferred_command_list_.D3DSetComputeRootDescriptorTable(
        UINT(VideoUpscaleRootParameter::kDestination), descriptors[first_descriptor + 1].second);
    SetExternalPipeline(video_upscale_pipelines_[size_t(pass)].Get());
    SubmitBarriers();
    deferred_command_list_.D3DDispatch(groups_x, groups_y, 1);
  };
  const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES& state,
                              D3D12_RESOURCE_STATES new_state) {
    PushTransitionBarrier(resource, state, new_state);
    state = new_state;
  };
  // Both textures are rewritten whole; the previous video draw's reads end
  // first (the transitions).
  transition(video_upscale_output_.Get(), video_upscale_output_state_,
             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  if (fsr) {
    transition(video_upscale_work_.Get(), video_upscale_work_state_,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    dispatch(video_upscale::Pass::kEasu, 0);
    transition(video_upscale_work_.Get(), video_upscale_work_state_, kVideoUpscaleRead);
    dispatch(video_upscale::Pass::kRcas, 2);
  } else {
    dispatch(video_upscale::Pass::kCopy, 0);
  }
  // For the draw's pixel shader.
  transition(video_upscale_output_.Get(), video_upscale_output_state_, kVideoUpscaleRead);
  video_upscale_textures_submission_ = submission_current_;
  video_upscale_fetch_constant_ = video_upscale::kLumaFetchConstant;

  static uint32_t logged_width = 0, logged_height = 0;
  if (logged_width != width || logged_height != height) {
    logged_width = width;
    logged_height = height;
    REXGPU_INFO("Video upscaling: {}x{} luma plane drawn at {}x{}{}", luma_width, luma_height,
                width, height,
                debug_mode == 1 ? " (bilinear copy)" : debug_mode == 2 ? " (pixel grid)" : "");
  }
}

void D3D12CommandProcessor::ShutdownVideoUpscale() {
  if (video_upscale_output_bindless_index_ != UINT32_MAX) {
    ReleaseViewBindlessDescriptorImmediately(video_upscale_output_bindless_index_);
    video_upscale_output_bindless_index_ = UINT32_MAX;
  }
  video_upscale_output_.Reset();
  video_upscale_work_.Reset();
  for (auto& pipeline : video_upscale_pipelines_) {
    pipeline.Reset();
  }
  video_upscale_root_signature_.Reset();
  video_upscale_ready_ = false;
  video_upscale_failed_ = false;
  video_upscale_fetch_constant_ = UINT32_MAX;
  video_upscale_bound_ = false;
}

}  // namespace rex::graphics::d3d12
