/**
 * @file        graphics/d3d12/native_rhi_d3d12.cpp
 * @brief       Direct3D 12 implementation of rex::graphics::nrhi
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include "native_rhi_d3d12.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <d3dcompiler.h>

#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/logging.h>
#include <rex/ui/d3d12/d3d12_presenter.h>
#include <rex/ui/d3d12/d3d12_util.h>

namespace rex::graphics::d3d12 {

namespace {

using Microsoft::WRL::ComPtr;

DXGI_FORMAT ToDxgiFormat(nrhi::Format format) {
  switch (format) {
    case nrhi::Format::kR8G8B8A8_UNORM:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    case nrhi::Format::kR8G8B8A8_UINT:
      return DXGI_FORMAT_R8G8B8A8_UINT;
    case nrhi::Format::kR8_UNORM:
      return DXGI_FORMAT_R8_UNORM;
    case nrhi::Format::kR8G8_UNORM:
      return DXGI_FORMAT_R8G8_UNORM;
    case nrhi::Format::kB5G6R5_UNORM:
      return DXGI_FORMAT_B5G6R5_UNORM;
    case nrhi::Format::kR16G16_UNORM:
      return DXGI_FORMAT_R16G16_UNORM;
    case nrhi::Format::kR10G10B10A2_UNORM:
      return DXGI_FORMAT_R10G10B10A2_UNORM;
    case nrhi::Format::kR32_FLOAT:
      return DXGI_FORMAT_R32_FLOAT;
    case nrhi::Format::kR32G32_FLOAT:
      return DXGI_FORMAT_R32G32_FLOAT;
    case nrhi::Format::kR32G32B32_FLOAT:
      return DXGI_FORMAT_R32G32B32_FLOAT;
    case nrhi::Format::kR32G32B32A32_FLOAT:
      return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case nrhi::Format::kD32_FLOAT:
      return DXGI_FORMAT_D32_FLOAT;
    case nrhi::Format::kBC1_UNORM:
      return DXGI_FORMAT_BC1_UNORM;
    case nrhi::Format::kBC2_UNORM:
      return DXGI_FORMAT_BC2_UNORM;
    case nrhi::Format::kBC3_UNORM:
      return DXGI_FORMAT_BC3_UNORM;
    case nrhi::Format::kBC4_UNORM:
      return DXGI_FORMAT_BC4_UNORM;
    case nrhi::Format::kBC5_UNORM:
      return DXGI_FORMAT_BC5_UNORM;
    case nrhi::Format::kR16G16B16A16_FLOAT:
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case nrhi::Format::kR11G11B10_FLOAT:
      return DXGI_FORMAT_R11G11B10_FLOAT;
    default:
      return DXGI_FORMAT_UNKNOWN;
  }
}

DXGI_FORMAT ToResourceFormat(nrhi::Format format, uint32_t usage) {
  if (format == nrhi::Format::kD32_FLOAT && (usage & nrhi::kTextureUsageDepthStencil)) {
    return DXGI_FORMAT_R32_TYPELESS;
  }
  return ToDxgiFormat(format);
}

DXGI_FORMAT ToSrvFormat(nrhi::Format format) {
  if (format == nrhi::Format::kD32_FLOAT) {
    return DXGI_FORMAT_R32_FLOAT;
  }
  return ToDxgiFormat(format);
}

D3D12_RESOURCE_STATES ToD3D12State(nrhi::ResourceState state) {
  switch (state) {
    case nrhi::ResourceState::kCommon:
      return D3D12_RESOURCE_STATE_COMMON;
    case nrhi::ResourceState::kRenderTarget:
      return D3D12_RESOURCE_STATE_RENDER_TARGET;
    case nrhi::ResourceState::kDepthWrite:
      return D3D12_RESOURCE_STATE_DEPTH_WRITE;
    case nrhi::ResourceState::kPixelShaderResource:
      return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    case nrhi::ResourceState::kCopySource:
      return D3D12_RESOURCE_STATE_COPY_SOURCE;
    case nrhi::ResourceState::kCopyDest:
      return D3D12_RESOURCE_STATE_COPY_DEST;
    case nrhi::ResourceState::kGenericRead:
      return D3D12_RESOURCE_STATE_GENERIC_READ;
    case nrhi::ResourceState::kGuestOutput:
      return ui::d3d12::D3D12Presenter::kGuestOutputInternalState;
    default:
      return D3D12_RESOURCE_STATE_COMMON;
  }
}

D3D12_SHADER_COMPONENT_MAPPING ToSwizzleComponent(nrhi::Swizzle s) {
  switch (s) {
    case nrhi::Swizzle::kX:
      return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
    case nrhi::Swizzle::kY:
      return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
    case nrhi::Swizzle::kZ:
      return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
    case nrhi::Swizzle::kW:
      return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3;
    case nrhi::Swizzle::kZero:
      return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
    case nrhi::Swizzle::kOne:
      return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
    default:
      return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
  }
}

D3D12_SHADER_VISIBILITY ToVisibility(nrhi::Visibility vis) {
  switch (vis) {
    case nrhi::Visibility::kVertex:
      return D3D12_SHADER_VISIBILITY_VERTEX;
    case nrhi::Visibility::kPixel:
      return D3D12_SHADER_VISIBILITY_PIXEL;
    default:
      return D3D12_SHADER_VISIBILITY_ALL;
  }
}

D3D12_COMPARISON_FUNC ToCompareFunc(nrhi::CompareFunc fn) {
  switch (fn) {
    case nrhi::CompareFunc::kLess:
      return D3D12_COMPARISON_FUNC_LESS;
    case nrhi::CompareFunc::kLessEqual:
      return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case nrhi::CompareFunc::kEqual:
      return D3D12_COMPARISON_FUNC_EQUAL;
    case nrhi::CompareFunc::kGreater:
      return D3D12_COMPARISON_FUNC_GREATER;
    case nrhi::CompareFunc::kGreaterEqual:
      return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    default:
      return D3D12_COMPARISON_FUNC_ALWAYS;
  }
}

D3D12_CULL_MODE ToCullMode(nrhi::CullMode mode) {
  switch (mode) {
    case nrhi::CullMode::kFront:
      return D3D12_CULL_MODE_FRONT;
    case nrhi::CullMode::kBack:
      return D3D12_CULL_MODE_BACK;
    default:
      return D3D12_CULL_MODE_NONE;
  }
}

D3D12_BLEND ToBlendFactor(nrhi::BlendFactor factor) {
  switch (factor) {
    case nrhi::BlendFactor::kZero:
      return D3D12_BLEND_ZERO;
    case nrhi::BlendFactor::kOne:
      return D3D12_BLEND_ONE;
    case nrhi::BlendFactor::kSrcAlpha:
      return D3D12_BLEND_SRC_ALPHA;
    case nrhi::BlendFactor::kInvSrcAlpha:
      return D3D12_BLEND_INV_SRC_ALPHA;
    case nrhi::BlendFactor::kDstAlpha:
      return D3D12_BLEND_DEST_ALPHA;
    case nrhi::BlendFactor::kInvDstAlpha:
      return D3D12_BLEND_INV_DEST_ALPHA;
    case nrhi::BlendFactor::kSrcColor:
      return D3D12_BLEND_SRC_COLOR;
    case nrhi::BlendFactor::kInvSrcColor:
      return D3D12_BLEND_INV_SRC_COLOR;
    case nrhi::BlendFactor::kDstColor:
      return D3D12_BLEND_DEST_COLOR;
    case nrhi::BlendFactor::kInvDstColor:
      return D3D12_BLEND_INV_DEST_COLOR;
    default:
      return D3D12_BLEND_ONE;
  }
}

D3D12_BLEND_OP ToBlendOp(nrhi::BlendOp op) {
  switch (op) {
    case nrhi::BlendOp::kSubtract:
      return D3D12_BLEND_OP_SUBTRACT;
    case nrhi::BlendOp::kRevSubtract:
      return D3D12_BLEND_OP_REV_SUBTRACT;
    case nrhi::BlendOp::kMin:
      return D3D12_BLEND_OP_MIN;
    case nrhi::BlendOp::kMax:
      return D3D12_BLEND_OP_MAX;
    default:
      return D3D12_BLEND_OP_ADD;
  }
}

D3D12_TEXTURE_ADDRESS_MODE ToAddressMode(nrhi::AddressMode mode) {
  switch (mode) {
    case nrhi::AddressMode::kClamp:
      return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    case nrhi::AddressMode::kMirror:
      return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
    default:
      return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
  }
}

D3D12_FILTER ToFilter(nrhi::Filter filter, bool comparison) {
  if (comparison) {
    return filter == nrhi::Filter::kPoint ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
                                          : D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
  }
  switch (filter) {
    case nrhi::Filter::kPoint:
      return D3D12_FILTER_MIN_MAG_MIP_POINT;
    case nrhi::Filter::kAnisotropic:
      return D3D12_FILTER_ANISOTROPIC;
    default:
      return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  }
}

class DescriptorSlotAllocator {
 public:
  bool Init(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT capacity,
            bool shader_visible) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = type;
    desc.NumDescriptors = capacity;
    desc.Flags =
        shader_visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap_)))) {
      return false;
    }
    capacity_ = capacity;
    stride_ = device->GetDescriptorHandleIncrementSize(type);
    cpu_start_ = heap_->GetCPUDescriptorHandleForHeapStart();
    if (shader_visible) {
      gpu_start_ = heap_->GetGPUDescriptorHandleForHeapStart();
    }
    free_slots_.reserve(capacity);
    for (UINT i = capacity; i > 0; --i) {
      free_slots_.push_back(i - 1);
    }
    return true;
  }

  void Reset() {
    heap_.Reset();
    free_slots_.clear();
    capacity_ = 0;
  }

  UINT Allocate() {
    if (free_slots_.empty()) {
      return UINT32_MAX;
    }
    UINT slot = free_slots_.back();
    free_slots_.pop_back();
    return slot;
  }

  void Free(UINT slot) {
    if (slot < capacity_) {
      free_slots_.push_back(slot);
    }
  }

  D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(UINT slot) const {
    D3D12_CPU_DESCRIPTOR_HANDLE h = cpu_start_;
    h.ptr += SIZE_T(slot) * stride_;
    return h;
  }

  ID3D12DescriptorHeap* heap() const { return heap_.Get(); }

 private:
  ComPtr<ID3D12DescriptorHeap> heap_;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu_start_{};
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_start_{};
  UINT capacity_ = 0;
  UINT stride_ = 0;
  std::vector<UINT> free_slots_;
};

class D3D12BufferImpl final : public nrhi::Buffer {
 public:
  ComPtr<ID3D12Resource> resource;
  uint64_t byte_size = 0;
  nrhi::HeapKind heap = nrhi::HeapKind::kDefault;

  uint64_t size() const override { return byte_size; }
};

class D3D12TextureImpl final : public nrhi::Texture {
 public:
  ComPtr<ID3D12Resource> owned_resource;
  ID3D12Resource* raw_resource = nullptr;
  uint32_t tex_width = 0;
  uint32_t tex_height = 0;
  uint32_t depth_or_layers = 1;
  uint32_t mip_levels = 1;
  uint32_t sample_count = 1;
  nrhi::Format tex_format = nrhi::Format::kUnknown;
  UINT rtv_slot = UINT32_MAX;
  UINT dsv_slot = UINT32_MAX;

  uint32_t width() const override { return tex_width; }
  uint32_t height() const override { return tex_height; }
  nrhi::Format format() const override { return tex_format; }
};

class D3D12TextureViewImpl final : public nrhi::TextureView {
 public:
  UINT srv_slot = UINT32_MAX;
  D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle{};
};

class D3D12BindingLayoutImpl final : public nrhi::BindingLayout {
 public:
  ComPtr<ID3D12RootSignature> root_signature;
  std::vector<nrhi::BindingParam> params;
};

class D3D12ShaderImpl final : public nrhi::Shader {
 public:
  nrhi::ShaderStage stage = nrhi::ShaderStage::kVertex;
  std::vector<uint8_t> bytecode;
};

class D3D12PipelineImpl final : public nrhi::Pipeline {
 public:
  ComPtr<ID3D12PipelineState> pso;
};

struct DeferredRelease {
  uint64_t submission = 0;
  ComPtr<IUnknown> object;
  UINT rtv_slot = UINT32_MAX;
  UINT dsv_slot = UINT32_MAX;
  UINT srv_slot = UINT32_MAX;
};

}  // namespace

struct D3D12NativeRhi::Impl final : public nrhi::Device, public nrhi::Cmd {
  static constexpr uint32_t kTransientHeapRing = 4;
  static constexpr uint32_t kTransientHeapCapacity = 8192;

  explicit Impl(D3D12CommandProcessor& cp) : cp_(cp) {}

  bool Init() {
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    if (!dev) {
      return false;
    }
    if (!rtv_alloc_.Init(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256, false) ||
        !dsv_alloc_.Init(dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 64, false) ||
        !srv_alloc_.Init(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096, false)) {
      REXGPU_ERROR("D3D12NativeRhi: failed to create CPU descriptor heaps");
      return false;
    }
    srv_increment_ = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (uint32_t i = 0; i < kTransientHeapRing; ++i) {
      D3D12_DESCRIPTOR_HEAP_DESC desc{};
      desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
      desc.NumDescriptors = kTransientHeapCapacity;
      desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
      if (FAILED(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&transient_heaps_[i])))) {
        REXGPU_ERROR("D3D12NativeRhi: failed to create shader-visible descriptor heap");
        return false;
      }
      transient_cpu_start_[i] = transient_heaps_[i]->GetCPUDescriptorHandleForHeapStart();
      transient_gpu_start_[i] = transient_heaps_[i]->GetGPUDescriptorHandleForHeapStart();
    }
    initialized_ = true;
    return true;
  }

  void ShutdownAll() {
    if (!initialized_) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (guest_output_wrapper_.rtv_slot != UINT32_MAX) {
      rtv_alloc_.Free(guest_output_wrapper_.rtv_slot);
      guest_output_wrapper_.rtv_slot = UINT32_MAX;
    }
    guest_output_wrapper_.raw_resource = nullptr;
    for (auto& item : deferred_) {
      if (item.rtv_slot != UINT32_MAX) rtv_alloc_.Free(item.rtv_slot);
      if (item.dsv_slot != UINT32_MAX) dsv_alloc_.Free(item.dsv_slot);
      if (item.srv_slot != UINT32_MAX) srv_alloc_.Free(item.srv_slot);
      item.object.Reset();
    }
    deferred_.clear();
    for (auto& h : transient_heaps_) {
      h.Reset();
    }
    rtv_alloc_.Reset();
    dsv_alloc_.Reset();
    srv_alloc_.Reset();
    initialized_ = false;
  }

  void CollectGarbage() {
    const uint64_t completed = GetCompletedSubmission();
    std::lock_guard<std::mutex> lock(mutex_);
    while (!deferred_.empty() && deferred_.front().submission <= completed) {
      auto& item = deferred_.front();
      if (item.rtv_slot != UINT32_MAX) rtv_alloc_.Free(item.rtv_slot);
      if (item.dsv_slot != UINT32_MAX) dsv_alloc_.Free(item.dsv_slot);
      if (item.srv_slot != UINT32_MAX) srv_alloc_.Free(item.srv_slot);
      deferred_.pop_front();
    }
  }

  // ---- nrhi::Device ----
  nrhi::Backend backend() const override { return nrhi::Backend::kD3D12; }
  uint64_t GetCurrentSubmission() const override { return cp_.GetCurrentSubmission(); }
  uint64_t GetCompletedSubmission() const override { return cp_.GetCompletedSubmission(); }

  nrhi::Buffer* CreateBuffer(const nrhi::BufferDesc& desc) override {
    if (desc.size == 0) {
      return nullptr;
    }
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    const uint64_t aligned_size =
        desc.bind_class == nrhi::BufferBindClass::kFull
            ? (desc.size + (nrhi::kBufferOffsetAlignment - 1)) &
                  ~uint64_t(nrhi::kBufferOffsetAlignment - 1)
            : desc.size;

    D3D12_HEAP_PROPERTIES heap_props{};
    D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON;
    switch (desc.heap) {
      case nrhi::HeapKind::kUpload:
        heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;
        initial_state = D3D12_RESOURCE_STATE_GENERIC_READ;
        break;
      case nrhi::HeapKind::kReadback:
        heap_props.Type = D3D12_HEAP_TYPE_READBACK;
        initial_state = D3D12_RESOURCE_STATE_COPY_DEST;
        break;
      default:
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
        initial_state = D3D12_RESOURCE_STATE_COMMON;
        break;
    }

    D3D12_RESOURCE_DESC res_desc{};
    res_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    res_desc.Width = aligned_size;
    res_desc.Height = 1;
    res_desc.DepthOrArraySize = 1;
    res_desc.MipLevels = 1;
    res_desc.Format = DXGI_FORMAT_UNKNOWN;
    res_desc.SampleDesc.Count = 1;
    res_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    auto buf = std::make_unique<D3D12BufferImpl>();
    buf->byte_size = aligned_size;
    buf->heap = desc.heap;
    if (FAILED(dev->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &res_desc,
                                            initial_state, nullptr,
                                            IID_PPV_ARGS(&buf->resource)))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateBuffer failed (size={})", aligned_size);
      return nullptr;
    }
    return buf.release();
  }

  void DestroyBuffer(nrhi::Buffer* buffer) override {
    if (!buffer) return;
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      DeferredRelease rel;
      rel.submission = GetCurrentSubmission();
      rel.object = impl->resource;
      deferred_.push_back(std::move(rel));
    }
    delete impl;
  }

  void* Map(nrhi::Buffer* buffer) override {
    if (!buffer) return nullptr;
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    D3D12_RANGE read_range{0, 0};
    if (impl->heap == nrhi::HeapKind::kReadback) {
      read_range.End = static_cast<SIZE_T>(impl->byte_size);
    }
    void* ptr = nullptr;
    if (FAILED(impl->resource->Map(0, &read_range, &ptr))) {
      return nullptr;
    }
    return ptr;
  }

  void Unmap(nrhi::Buffer* buffer) override {
    if (!buffer) return;
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    D3D12_RANGE written_range{0, 0};
    if (impl->heap == nrhi::HeapKind::kUpload) {
      written_range.End = static_cast<SIZE_T>(impl->byte_size);
    }
    impl->resource->Unmap(0, &written_range);
  }

  void InvalidateForRead(nrhi::Buffer* /*buffer*/, uint64_t /*offset*/, uint64_t /*size*/) override {
    // D3D12 readback heaps are CPU-coherent once the submission fence completes.
  }

  nrhi::Texture* CreateTexture(const nrhi::TextureDesc& desc) override {
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    const DXGI_FORMAT res_fmt = ToResourceFormat(desc.format, desc.usage);
    if (res_fmt == DXGI_FORMAT_UNKNOWN) {
      return nullptr;
    }

    D3D12_RESOURCE_DESC rdesc{};
    rdesc.Dimension = desc.kind == nrhi::TextureKind::k3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                          : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rdesc.Width = std::max(1u, desc.width);
    rdesc.Height = std::max(1u, desc.height);
    rdesc.DepthOrArraySize = static_cast<UINT16>(std::max(1u, desc.depth_or_layers));
    rdesc.MipLevels = static_cast<UINT16>(std::max(1u, desc.mip_levels));
    rdesc.Format = res_fmt;
    rdesc.SampleDesc.Count = std::max(1u, desc.sample_count);
    rdesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (desc.usage & nrhi::kTextureUsageRenderTarget) {
      rdesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    }
    if (desc.usage & nrhi::kTextureUsageDepthStencil) {
      rdesc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    }

    D3D12_CLEAR_VALUE clear_val{};
    const D3D12_CLEAR_VALUE* clear_ptr = nullptr;
    if (desc.usage & nrhi::kTextureUsageRenderTarget) {
      clear_val.Format = ToDxgiFormat(desc.format);
      clear_ptr = &clear_val;
    } else if (desc.usage & nrhi::kTextureUsageDepthStencil) {
      clear_val.Format = ToDxgiFormat(desc.format);
      clear_val.DepthStencil.Depth = 0.0f;
      clear_val.DepthStencil.Stencil = 0;
      clear_ptr = &clear_val;
    }

    auto tex = std::make_unique<D3D12TextureImpl>();
    tex->tex_width = desc.width;
    tex->tex_height = desc.height;
    tex->depth_or_layers = desc.depth_or_layers;
    tex->mip_levels = desc.mip_levels;
    tex->sample_count = std::max(1u, desc.sample_count);
    tex->tex_format = desc.format;

    if (FAILED(dev->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesDefault,
                                            cp_.GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                            &rdesc, ToD3D12State(desc.initial_state), clear_ptr,
                                            IID_PPV_ARGS(&tex->owned_resource)))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateTexture failed ({}x{} fmt={})", desc.width, desc.height,
                   uint32_t(desc.format));
      return nullptr;
    }
    tex->raw_resource = tex->owned_resource.Get();

    if (desc.usage & nrhi::kTextureUsageRenderTarget) {
      std::lock_guard<std::mutex> lock(mutex_);
      tex->rtv_slot = rtv_alloc_.Allocate();
      if (tex->rtv_slot != UINT32_MAX) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = ToDxgiFormat(desc.format);
        rtv.ViewDimension = tex->sample_count > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS
                                                  : D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(tex->raw_resource, &rtv, rtv_alloc_.CpuHandle(tex->rtv_slot));
      }
    }
    if (desc.usage & nrhi::kTextureUsageDepthStencil) {
      std::lock_guard<std::mutex> lock(mutex_);
      tex->dsv_slot = dsv_alloc_.Allocate();
      if (tex->dsv_slot != UINT32_MAX) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
        dsv.Format = ToDxgiFormat(desc.format);
        dsv.ViewDimension = tex->sample_count > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                                                  : D3D12_DSV_DIMENSION_TEXTURE2D;
        dev->CreateDepthStencilView(tex->raw_resource, &dsv, dsv_alloc_.CpuHandle(tex->dsv_slot));
      }
    }
    return tex.release();
  }

  void DestroyTexture(nrhi::Texture* texture) override {
    if (!texture || texture == &guest_output_wrapper_) return;
    auto* impl = static_cast<D3D12TextureImpl*>(texture);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      DeferredRelease rel;
      rel.submission = GetCurrentSubmission();
      rel.object = impl->owned_resource;
      rel.rtv_slot = impl->rtv_slot;
      rel.dsv_slot = impl->dsv_slot;
      deferred_.push_back(std::move(rel));
    }
    delete impl;
  }

  nrhi::TextureView* CreateTextureView(const nrhi::TextureViewDesc& desc) override {
    if (!desc.texture) return nullptr;
    auto* tex = static_cast<D3D12TextureImpl*>(desc.texture);
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();

    UINT slot = UINT32_MAX;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      slot = srv_alloc_.Allocate();
    }
    if (slot == UINT32_MAX) {
      return nullptr;
    }

    const nrhi::Format fmt = desc.format == nrhi::Format::kUnknown ? tex->tex_format : desc.format;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = ToSrvFormat(fmt);
    srv.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        ToSwizzleComponent(desc.swizzle[0]), ToSwizzleComponent(desc.swizzle[1]),
        ToSwizzleComponent(desc.swizzle[2]), ToSwizzleComponent(desc.swizzle[3]));

    switch (desc.dimension) {
      case nrhi::ViewDimension::k2DMS:
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        break;
      case nrhi::ViewDimension::kCube:
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        srv.TextureCube.MostDetailedMip = desc.base_mip;
        srv.TextureCube.MipLevels = desc.mip_count;
        break;
      case nrhi::ViewDimension::k3D:
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        srv.Texture3D.MostDetailedMip = desc.base_mip;
        srv.Texture3D.MipLevels = desc.mip_count;
        break;
      default:
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MostDetailedMip = desc.base_mip;
        srv.Texture2D.MipLevels = desc.mip_count;
        break;
    }

    auto view = std::make_unique<D3D12TextureViewImpl>();
    view->srv_slot = slot;
    view->cpu_handle = srv_alloc_.CpuHandle(slot);
    dev->CreateShaderResourceView(tex->raw_resource, &srv, view->cpu_handle);
    return view.release();
  }

  void DestroyTextureView(nrhi::TextureView* view) override {
    if (!view) return;
    auto* impl = static_cast<D3D12TextureViewImpl*>(view);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      DeferredRelease rel;
      rel.submission = GetCurrentSubmission();
      rel.srv_slot = impl->srv_slot;
      deferred_.push_back(std::move(rel));
    }
    delete impl;
  }

  nrhi::BindingLayout* CreateBindingLayout(const nrhi::BindingLayoutDesc& desc) override {
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    std::vector<D3D12_ROOT_PARAMETER> root_params(desc.param_count);
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
    ranges.reserve(desc.param_count);

    for (uint32_t i = 0; i < desc.param_count; ++i) {
      const auto& p = desc.params[i];
      auto& rp = root_params[i];
      rp.ShaderVisibility = ToVisibility(p.visibility);
      switch (p.kind) {
        case nrhi::BindingParamKind::kRootConstants:
          rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
          rp.Constants.ShaderRegister = p.shader_register;
          rp.Constants.RegisterSpace = p.register_space;
          rp.Constants.Num32BitValues = p.count;
          break;
        case nrhi::BindingParamKind::kConstantBuffer:
          rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
          rp.Descriptor.ShaderRegister = p.shader_register;
          rp.Descriptor.RegisterSpace = p.register_space;
          break;
        case nrhi::BindingParamKind::kBufferSrv:
          rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
          rp.Descriptor.ShaderRegister = p.shader_register;
          rp.Descriptor.RegisterSpace = p.register_space;
          break;
        case nrhi::BindingParamKind::kTextureTable: {
          D3D12_DESCRIPTOR_RANGE range{};
          range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
          range.NumDescriptors = std::max(1u, p.count);
          range.BaseShaderRegister = p.shader_register;
          range.RegisterSpace = p.register_space;
          range.OffsetInDescriptorsFromTableStart = 0;
          ranges.push_back(range);
          rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
          rp.DescriptorTable.NumDescriptorRanges = 1;
          rp.DescriptorTable.pDescriptorRanges = &ranges.back();
        } break;
      }
    }

    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers(desc.sampler_count);
    for (uint32_t i = 0; i < desc.sampler_count; ++i) {
      const auto& s = desc.samplers[i];
      auto& ds = samplers[i];
      ds.Filter = ToFilter(s.filter, s.comparison);
      ds.AddressU = ToAddressMode(s.address_u);
      ds.AddressV = ToAddressMode(s.address_v);
      ds.AddressW = ToAddressMode(s.address_w);
      ds.MaxAnisotropy = std::max(1u, s.max_anisotropy);
      ds.ComparisonFunc = ToCompareFunc(s.compare_func);
      ds.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
      ds.MinLOD = 0.0f;
      ds.MaxLOD = D3D12_FLOAT32_MAX;
      ds.ShaderRegister = s.shader_register;
      ds.RegisterSpace = s.register_space;
      ds.ShaderVisibility = ToVisibility(s.visibility);
    }

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = UINT(root_params.size());
    rs_desc.pParameters = root_params.empty() ? nullptr : root_params.data();
    rs_desc.NumStaticSamplers = UINT(samplers.size());
    rs_desc.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    auto& provider = cp_.GetD3D12Provider();
    if (FAILED(provider.SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0,
                                               &serialized, &errors))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateBindingLayout serialize failed: {}",
                   errors ? std::string(static_cast<const char*>(errors->GetBufferPointer()),
                                        errors->GetBufferSize())
                          : "<no message>");
      return nullptr;
    }

    auto layout = std::make_unique<D3D12BindingLayoutImpl>();
    layout->params.assign(desc.params, desc.params + desc.param_count);
    if (FAILED(dev->CreateRootSignature(0, serialized->GetBufferPointer(),
                                        serialized->GetBufferSize(),
                                        IID_PPV_ARGS(&layout->root_signature)))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateBindingLayout CreateRootSignature failed");
      return nullptr;
    }
    return layout.release();
  }

  void DestroyBindingLayout(nrhi::BindingLayout* layout) override {
    if (!layout) return;
    auto* impl = static_cast<D3D12BindingLayoutImpl*>(layout);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      DeferredRelease rel;
      rel.submission = GetCurrentSubmission();
      rel.object = impl->root_signature;
      deferred_.push_back(std::move(rel));
    }
    delete impl;
  }

  nrhi::Shader* CreateShader(const nrhi::ShaderDesc& desc) override {
    auto shader = std::make_unique<D3D12ShaderImpl>();
    shader->stage = desc.stage;
    if (desc.dxbc_or_dxil && desc.dxbc_or_dxil_size > 0) {
      const auto* bytes = static_cast<const uint8_t*>(desc.dxbc_or_dxil);
      shader->bytecode.assign(bytes, bytes + desc.dxbc_or_dxil_size);
      return shader.release();
    }
    if (!desc.hlsl_source || desc.hlsl_source_size == 0) {
      REXGPU_ERROR("D3D12NativeRhi::CreateShader: no DXBC/DXIL or HLSL source provided");
      return nullptr;
    }
    static HMODULE compiler_mod = LoadLibraryW(L"d3dcompiler_47.dll");
    static auto pfn_compile =
        compiler_mod
            ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler_mod, "D3DCompile"))
            : nullptr;
    if (!pfn_compile) {
      REXGPU_ERROR("D3D12NativeRhi::CreateShader: d3dcompiler_47.dll unavailable");
      return nullptr;
    }
    const char* target = desc.stage == nrhi::ShaderStage::kVertex ? "vs_5_1" : "ps_5_1";
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(pfn_compile(desc.hlsl_source, desc.hlsl_source_size, nullptr, nullptr, nullptr,
                           desc.entry_point ? desc.entry_point : "main", target,
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateShader compile failed: {}",
                   err ? std::string(static_cast<const char*>(err->GetBufferPointer()),
                                     err->GetBufferSize())
                       : "<no message>");
      return nullptr;
    }
    const auto* bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
    shader->bytecode.assign(bytes, bytes + blob->GetBufferSize());
    return shader.release();
  }

  void DestroyShader(nrhi::Shader* shader) override {
    delete static_cast<D3D12ShaderImpl*>(shader);
  }

  nrhi::Pipeline* CreateGraphicsPipeline(const nrhi::GraphicsPipelineDesc& desc) override {
    if (!desc.layout || !desc.vertex_shader) {
      return nullptr;
    }
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    auto* layout = static_cast<D3D12BindingLayoutImpl*>(desc.layout);
    auto* vs = static_cast<D3D12ShaderImpl*>(desc.vertex_shader);
    auto* ps = static_cast<D3D12ShaderImpl*>(desc.pixel_shader);

    std::vector<D3D12_INPUT_ELEMENT_DESC> input_elems;
    input_elems.reserve(desc.vertex_attr_count);
    for (uint32_t i = 0; i < desc.vertex_attr_count; ++i) {
      const auto& a = desc.vertex_attrs[i];
      D3D12_INPUT_ELEMENT_DESC elem{};
      elem.SemanticName = a.semantic_name;
      elem.SemanticIndex = a.semantic_index;
      elem.Format = ToDxgiFormat(a.format);
      elem.InputSlot = a.slot;
      elem.AlignedByteOffset = a.offset;
      elem.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
      input_elems.push_back(elem);
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = layout->root_signature.Get();
    pso_desc.VS = {vs->bytecode.data(), vs->bytecode.size()};
    if (ps) {
      pso_desc.PS = {ps->bytecode.data(), ps->bytecode.size()};
    }
    pso_desc.InputLayout = {input_elems.empty() ? nullptr : input_elems.data(),
                            UINT(input_elems.size())};
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.SampleDesc.Count = std::max(1u, desc.sample_count);

    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = ToCullMode(desc.cull_mode);
    pso_desc.RasterizerState.FrontCounterClockwise = desc.front_ccw ? TRUE : FALSE;
    pso_desc.RasterizerState.DepthBias = desc.depth_stencil.depth_bias;
    pso_desc.RasterizerState.SlopeScaledDepthBias = desc.depth_stencil.slope_scaled_depth_bias;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.RasterizerState.MultisampleEnable = desc.sample_count > 1 ? TRUE : FALSE;

    pso_desc.DepthStencilState.DepthEnable = desc.depth_stencil.depth_test ? TRUE : FALSE;
    pso_desc.DepthStencilState.DepthWriteMask = desc.depth_stencil.depth_write
                                                    ? D3D12_DEPTH_WRITE_MASK_ALL
                                                    : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso_desc.DepthStencilState.DepthFunc = ToCompareFunc(desc.depth_stencil.depth_func);

    pso_desc.BlendState.IndependentBlendEnable = desc.color_format_count > 1 ? TRUE : FALSE;
    pso_desc.NumRenderTargets = std::min(desc.color_format_count, nrhi::kMaxRenderTargets);
    for (uint32_t i = 0; i < pso_desc.NumRenderTargets; ++i) {
      pso_desc.RTVFormats[i] = ToDxgiFormat(desc.color_formats[i]);
      const auto& b = desc.blend[i];
      auto& rt = pso_desc.BlendState.RenderTarget[i];
      rt.BlendEnable = b.enabled ? TRUE : FALSE;
      rt.SrcBlend = ToBlendFactor(b.src_color);
      rt.DestBlend = ToBlendFactor(b.dst_color);
      rt.BlendOp = ToBlendOp(b.color_op);
      rt.SrcBlendAlpha = ToBlendFactor(b.src_alpha);
      rt.DestBlendAlpha = ToBlendFactor(b.dst_alpha);
      rt.BlendOpAlpha = ToBlendOp(b.alpha_op);
      rt.RenderTargetWriteMask = b.write_mask;
    }
    if (desc.depth_format != nrhi::Format::kUnknown) {
      pso_desc.DSVFormat = ToDxgiFormat(desc.depth_format);
    }

    auto pipe = std::make_unique<D3D12PipelineImpl>();
    if (FAILED(dev->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pipe->pso)))) {
      REXGPU_ERROR("D3D12NativeRhi::CreateGraphicsPipeline failed");
      return nullptr;
    }
    return pipe.release();
  }

  void DestroyGraphicsPipeline(nrhi::Pipeline* pipeline) override {
    if (!pipeline) return;
    auto* impl = static_cast<D3D12PipelineImpl*>(pipeline);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      DeferredRelease rel;
      rel.submission = GetCurrentSubmission();
      rel.object = impl->pso;
      deferred_.push_back(std::move(rel));
    }
    delete impl;
  }

  // ---- Frame lifecycle ----
  nrhi::Cmd* BeginFrame(ID3D12Resource* guest_output, uint32_t width, uint32_t height,
                        nrhi::Texture*& guest_output_out) {
    CollectGarbage();

    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    if (guest_output_wrapper_.raw_resource != guest_output ||
        guest_output_wrapper_.tex_width != width || guest_output_wrapper_.tex_height != height) {
      guest_output_wrapper_.raw_resource = guest_output;
      guest_output_wrapper_.tex_width = width;
      guest_output_wrapper_.tex_height = height;
      guest_output_wrapper_.tex_format = nrhi::Format::kR10G10B10A2_UNORM;
      std::lock_guard<std::mutex> lock(mutex_);
      if (guest_output_wrapper_.rtv_slot == UINT32_MAX) {
        guest_output_wrapper_.rtv_slot = rtv_alloc_.Allocate();
      }
      if (guest_output_wrapper_.rtv_slot != UINT32_MAX) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = ui::d3d12::D3D12Presenter::kGuestOutputFormat;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        dev->CreateRenderTargetView(guest_output, &rtv,
                                    rtv_alloc_.CpuHandle(guest_output_wrapper_.rtv_slot));
      }
    }
    guest_output_out = &guest_output_wrapper_;

    transient_ring_index_ = (transient_ring_index_ + 1) % kTransientHeapRing;
    transient_cursor_ = 0;
    descriptor_heap_bound_ = false;
    active_layout_ = nullptr;
    return this;
  }

  void EndFrame() {
    cp_.SubmitBarriers();
    if (descriptor_heap_bound_) {
      cp_.RestoreDescriptorHeapsAfterExternalUse();
      descriptor_heap_bound_ = false;
    }
  }

  // ---- nrhi::Cmd ----
  void Transition(nrhi::Texture* texture, nrhi::ResourceState before,
                  nrhi::ResourceState after) override {
    if (!texture || before == after) return;
    auto* tex = static_cast<D3D12TextureImpl*>(texture);
    cp_.PushTransitionBarrier(tex->raw_resource, ToD3D12State(before), ToD3D12State(after));
    cp_.SubmitBarriers();
  }

  void SetRenderTargets(nrhi::Texture* const* color_targets, uint32_t color_count,
                        nrhi::Texture* depth_target) override {
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[nrhi::kMaxRenderTargets]{};
    const uint32_t count = std::min(color_count, nrhi::kMaxRenderTargets);
    for (uint32_t i = 0; i < count; ++i) {
      auto* tex = static_cast<D3D12TextureImpl*>(color_targets[i]);
      rtvs[i] = rtv_alloc_.CpuHandle(tex->rtv_slot);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv_ptr = nullptr;
    if (depth_target) {
      auto* dtex = static_cast<D3D12TextureImpl*>(depth_target);
      dsv = dsv_alloc_.CpuHandle(dtex->dsv_slot);
      dsv_ptr = &dsv;
    }
    cp_.GetDeferredCommandList().D3DOMSetRenderTargets(count, count ? rtvs : nullptr, FALSE,
                                                       dsv_ptr);
  }

  void ClearRenderTarget(nrhi::Texture* target, const float rgba[4]) override {
    if (!target) return;
    auto* tex = static_cast<D3D12TextureImpl*>(target);
    if (tex->rtv_slot == UINT32_MAX) return;
    cp_.GetDeferredCommandList().D3DClearRenderTargetView(rtv_alloc_.CpuHandle(tex->rtv_slot), rgba,
                                                          0, nullptr);
  }

  void ClearDepthStencil(nrhi::Texture* target, float depth) override {
    if (!target) return;
    auto* tex = static_cast<D3D12TextureImpl*>(target);
    if (tex->dsv_slot == UINT32_MAX) return;
    cp_.GetDeferredCommandList().D3DClearDepthStencilView(
        dsv_alloc_.CpuHandle(tex->dsv_slot), D3D12_CLEAR_FLAG_DEPTH, depth, 0, 0, nullptr);
  }

  void SetViewport(float x, float y, float width, float height, float min_depth,
                   float max_depth) override {
    D3D12_VIEWPORT vp{x, y, width, height, min_depth, max_depth};
    cp_.SetViewport(vp);
  }

  void SetScissor(int32_t left, int32_t top, int32_t right, int32_t bottom) override {
    D3D12_RECT rect{left, top, right, bottom};
    cp_.SetScissorRect(rect);
  }

  void SetBindingLayout(nrhi::BindingLayout* layout) override {
    auto* impl = static_cast<D3D12BindingLayoutImpl*>(layout);
    active_layout_ = impl;
    if (impl) {
      cp_.SetExternalGraphicsRootSignature(impl->root_signature.Get());
    }
  }

  void SetPipeline(nrhi::Pipeline* pipeline) override {
    auto* impl = static_cast<D3D12PipelineImpl*>(pipeline);
    if (impl) {
      cp_.SetExternalPipeline(impl->pso.Get());
    }
  }

  void SetRootConstants(uint32_t param_index, const void* data, uint32_t dword_count,
                        uint32_t offset_dwords) override {
    cp_.GetDeferredCommandList().D3DSetGraphicsRoot32BitConstants(param_index, dword_count, data,
                                                                  offset_dwords);
  }

  void SetConstantBuffer(uint32_t param_index, nrhi::Buffer* buffer, uint64_t offset,
                         uint64_t /*size*/) override {
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    cp_.GetDeferredCommandList().D3DSetGraphicsRootConstantBufferView(
        param_index, impl->resource->GetGPUVirtualAddress() + offset);
  }

  void SetBufferSrv(uint32_t param_index, nrhi::Buffer* buffer, uint64_t offset,
                    uint64_t /*size*/) override {
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    cp_.GetDeferredCommandList().D3DSetGraphicsRootShaderResourceView(
        param_index, impl->resource->GetGPUVirtualAddress() + offset);
  }

  void SetTextureTable(uint32_t param_index, nrhi::TextureView* const* views,
                       uint32_t count) override {
    if (!views || count == 0) return;
    if (transient_cursor_ + count > kTransientHeapCapacity) {
      REXGPU_ERROR("D3D12NativeRhi: transient descriptor heap exhausted");
      return;
    }
    if (!descriptor_heap_bound_) {
      cp_.GetDeferredCommandList().SetDescriptorHeaps(
          transient_heaps_[transient_ring_index_].Get(), nullptr);
      descriptor_heap_bound_ = true;
    }
    ID3D12Device* dev = cp_.GetD3D12Provider().GetDevice();
    const uint32_t base = transient_cursor_;
    transient_cursor_ += count;
    for (uint32_t i = 0; i < count; ++i) {
      auto* v = static_cast<D3D12TextureViewImpl*>(views[i]);
      D3D12_CPU_DESCRIPTOR_HANDLE dst = transient_cpu_start_[transient_ring_index_];
      dst.ptr += SIZE_T(base + i) * srv_increment_;
      dev->CopyDescriptorsSimple(1, dst, v->cpu_handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = transient_gpu_start_[transient_ring_index_];
    gpu.ptr += UINT64(base) * srv_increment_;
    cp_.GetDeferredCommandList().D3DSetGraphicsRootDescriptorTable(param_index, gpu);
  }

  void SetVertexBuffer(uint32_t slot, nrhi::Buffer* buffer, uint64_t offset, uint32_t stride,
                       uint64_t size) override {
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    D3D12_VERTEX_BUFFER_VIEW vbv{};
    vbv.BufferLocation = impl->resource->GetGPUVirtualAddress() + offset;
    vbv.StrideInBytes = stride;
    vbv.SizeInBytes = UINT(size);
    cp_.GetDeferredCommandList().D3DIASetVertexBuffers(slot, 1, &vbv);
  }

  void SetIndexBuffer(nrhi::Buffer* buffer, uint64_t offset, uint64_t size,
                      bool is_32bit) override {
    auto* impl = static_cast<D3D12BufferImpl*>(buffer);
    D3D12_INDEX_BUFFER_VIEW ibv{};
    ibv.BufferLocation = impl->resource->GetGPUVirtualAddress() + offset;
    ibv.SizeInBytes = UINT(size);
    ibv.Format = is_32bit ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    cp_.GetDeferredCommandList().D3DIASetIndexBuffer(&ibv);
  }

  void SetPrimitiveTopology(nrhi::PrimitiveTopology topology) override {
    cp_.SetPrimitiveTopology(topology == nrhi::PrimitiveTopology::kTriangleStrip
                                 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                                 : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  }

  void Draw(uint32_t vertex_count, uint32_t start_vertex) override {
    cp_.GetDeferredCommandList().D3DDrawInstanced(vertex_count, 1, start_vertex, 0);
  }

  void DrawIndexed(uint32_t index_count, uint32_t start_index, int32_t base_vertex) override {
    cp_.GetDeferredCommandList().D3DDrawIndexedInstanced(index_count, 1, start_index, base_vertex,
                                                         0);
  }

  void CopyBufferRegion(nrhi::Buffer* dst, uint64_t dst_offset, nrhi::Buffer* src,
                        uint64_t src_offset, uint64_t size) override {
    auto* d = static_cast<D3D12BufferImpl*>(dst);
    auto* s = static_cast<D3D12BufferImpl*>(src);
    cp_.GetDeferredCommandList().D3DCopyBufferRegion(d->resource.Get(), dst_offset,
                                                     s->resource.Get(), src_offset, size);
  }

  void CopyBufferToTexture(nrhi::Texture* dst, uint32_t mip, uint32_t layer, nrhi::Buffer* src,
                           uint64_t src_offset, uint32_t row_pitch, uint32_t width,
                           uint32_t height) override {
    auto* d = static_cast<D3D12TextureImpl*>(dst);
    auto* s = static_cast<D3D12BufferImpl*>(src);
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = d->raw_resource;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = mip + layer * d->mip_levels;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = s->resource.Get();
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint.Offset = src_offset;
    src_loc.PlacedFootprint.Footprint.Format = ToDxgiFormat(d->tex_format);
    src_loc.PlacedFootprint.Footprint.Width = std::max(1u, width);
    src_loc.PlacedFootprint.Footprint.Height = std::max(1u, height);
    src_loc.PlacedFootprint.Footprint.Depth = 1;
    src_loc.PlacedFootprint.Footprint.RowPitch = row_pitch;
    cp_.GetDeferredCommandList().CopyTexture(dst_loc, src_loc);
  }

  void ResolveTexture(nrhi::Texture* dst, nrhi::Texture* src) override {
    auto* d = static_cast<D3D12TextureImpl*>(dst);
    auto* s = static_cast<D3D12TextureImpl*>(src);
    // D3D12 ResolveSubresource requires RESOLVE_SOURCE / RESOLVE_DEST while the
    // portable nrhi contract places inputs in kCopySource / kCopyDest.
    cp_.PushTransitionBarrier(s->raw_resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
                              D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    cp_.PushTransitionBarrier(d->raw_resource, D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_RESOLVE_DEST);
    cp_.SubmitBarriers();
    cp_.GetDeferredCommandList().D3DResolveSubresource(d->raw_resource, 0, s->raw_resource, 0,
                                                       ToDxgiFormat(d->tex_format));
    cp_.PushTransitionBarrier(s->raw_resource, D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                              D3D12_RESOURCE_STATE_COPY_SOURCE);
    cp_.PushTransitionBarrier(d->raw_resource, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                              D3D12_RESOURCE_STATE_COPY_DEST);
    cp_.SubmitBarriers();
  }

  void SetSamplePositions(uint32_t sample_count, const int8_t* xy) override {
    if (cp_.GetD3D12Provider().GetProgrammableSamplePositionsTier() ==
            D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED ||
        sample_count > 16) {
      return;
    }
    D3D12_SAMPLE_POSITION positions[16] = {};
    for (uint32_t i = 0; i < sample_count; ++i) {
      positions[i] = {xy[2 * i], xy[2 * i + 1]};
    }
    const UINT pixel_count = sample_count ? 1 : 0;
    auto& list = cp_.GetDeferredCommandList();
    list.D3DSetSamplePositions(sample_count, pixel_count, positions);
  }

  void CopyTextureToBuffer(nrhi::Buffer* dst, uint64_t dst_offset, uint32_t dst_row_pitch,
                           nrhi::Texture* src, uint32_t width, uint32_t height) override {
    auto* d = static_cast<D3D12BufferImpl*>(dst);
    auto* s = static_cast<D3D12TextureImpl*>(src);
    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
    dst_loc.pResource = d->resource.Get();
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst_loc.PlacedFootprint.Offset = dst_offset;
    dst_loc.PlacedFootprint.Footprint.Format = ToDxgiFormat(s->tex_format);
    dst_loc.PlacedFootprint.Footprint.Width = width;
    dst_loc.PlacedFootprint.Footprint.Height = height;
    dst_loc.PlacedFootprint.Footprint.Depth = 1;
    dst_loc.PlacedFootprint.Footprint.RowPitch = dst_row_pitch;

    D3D12_TEXTURE_COPY_LOCATION src_loc{};
    src_loc.pResource = s->raw_resource;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src_loc.SubresourceIndex = 0;
    cp_.GetDeferredCommandList().CopyTexture(dst_loc, src_loc);
  }

  D3D12CommandProcessor& cp_;
  bool initialized_ = false;
  std::mutex mutex_;
  DescriptorSlotAllocator rtv_alloc_;
  DescriptorSlotAllocator dsv_alloc_;
  DescriptorSlotAllocator srv_alloc_;
  UINT srv_increment_ = 0;

  ComPtr<ID3D12DescriptorHeap> transient_heaps_[kTransientHeapRing];
  D3D12_CPU_DESCRIPTOR_HANDLE transient_cpu_start_[kTransientHeapRing]{};
  D3D12_GPU_DESCRIPTOR_HANDLE transient_gpu_start_[kTransientHeapRing]{};
  uint32_t transient_ring_index_ = 0;
  uint32_t transient_cursor_ = 0;
  bool descriptor_heap_bound_ = false;

  D3D12TextureImpl guest_output_wrapper_;
  D3D12BindingLayoutImpl* active_layout_ = nullptr;
  std::deque<DeferredRelease> deferred_;
};

D3D12NativeRhi::D3D12NativeRhi(D3D12CommandProcessor& command_processor)
    : impl_(std::make_unique<Impl>(command_processor)) {}

D3D12NativeRhi::~D3D12NativeRhi() {
  Shutdown();
}

bool D3D12NativeRhi::Initialize() {
  return impl_->Init();
}

void D3D12NativeRhi::Shutdown() {
  if (impl_) {
    impl_->ShutdownAll();
  }
}

nrhi::Device* D3D12NativeRhi::device() {
  return impl_.get();
}

nrhi::Cmd* D3D12NativeRhi::BeginFrame(ID3D12Resource* guest_output_resource, uint32_t width,
                                      uint32_t height, nrhi::Texture*& guest_output_out) {
  return impl_->BeginFrame(guest_output_resource, width, height, guest_output_out);
}

void D3D12NativeRhi::EndFrame() {
  impl_->EndFrame();
}

}  // namespace rex::graphics::d3d12
