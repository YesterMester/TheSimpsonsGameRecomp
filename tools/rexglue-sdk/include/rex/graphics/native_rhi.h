/**
 * @file        graphics/native_rhi.h
 * @brief       Thin backend-agnostic RHI for game-specific native renderers
 *
 * Provides a compact explicit-state graphics interface implemented directly
 * over D3D12CommandProcessor and VulkanCommandProcessor so a native scene
 * renderer (RenderWare 3.7 / Simpsons Game) can render straight into the
 * presenter's guest output texture without touching backend APIs directly.
 *
 * Threading contract:
 *  - Device::CreateBuffer / DestroyBuffer / Map / Unmap / InvalidateForRead
 *    and CreateTexture / DestroyTexture are thread-safe.
 *  - Device::CreateTextureView / CreateBindingLayout / CreateShader /
 *    CreateGraphicsPipeline and all Cmd methods are render-thread-only.
 *  - Cmd is valid only for the duration of NativeGuestRenderer::RenderFrame.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 * @license     BSD 3-Clause License
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#pragma once

#include <cstddef>
#include <cstdint>

namespace rex::graphics::nrhi {

inline constexpr uint32_t kRowPitchAlignment = 256;
inline constexpr uint32_t kBufferOffsetAlignment = 256;
inline constexpr uint32_t kMaxRenderTargets = 4;
inline constexpr uint32_t kMaxVertexBuffers = 4;
inline constexpr uint32_t kMaxVertexAttributes = 16;
inline constexpr uint32_t kMaxBindingParams = 16;
inline constexpr uint32_t kMaxStaticSamplers = 8;

enum class Backend : uint32_t {
  kD3D12 = 0,
  kVulkan,
};

enum class Format : uint32_t {
  kUnknown = 0,
  kR8G8B8A8_UNORM,
  kR8G8B8A8_UINT,
  kR8_UNORM,
  kR8G8_UNORM,
  kB5G6R5_UNORM,
  kR16G16_UNORM,
  kR10G10B10A2_UNORM,
  kR32_FLOAT,
  kR32G32_FLOAT,
  kR32G32B32_FLOAT,
  kR32G32B32A32_FLOAT,
  kD32_FLOAT,
  kBC1_UNORM,
  kBC2_UNORM,
  kBC3_UNORM,
  kBC4_UNORM,
  kBC5_UNORM,
  kR16G16B16A16_FLOAT,
  kR11G11B10_FLOAT,
};

inline constexpr uint32_t FormatBlockWidth(Format format) {
  switch (format) {
    case Format::kBC1_UNORM:
    case Format::kBC2_UNORM:
    case Format::kBC3_UNORM:
    case Format::kBC4_UNORM:
    case Format::kBC5_UNORM:
      return 4;
    default:
      return 1;
  }
}

inline constexpr uint32_t FormatBlockBytes(Format format) {
  switch (format) {
    case Format::kR8_UNORM:
      return 1;
    case Format::kR8G8_UNORM:
    case Format::kB5G6R5_UNORM:
      return 2;
    case Format::kR8G8B8A8_UNORM:
    case Format::kR8G8B8A8_UINT:
    case Format::kR16G16_UNORM:
    case Format::kR10G10B10A2_UNORM:
    case Format::kR32_FLOAT:
    case Format::kD32_FLOAT:
    case Format::kR11G11B10_FLOAT:
      return 4;
    case Format::kR32G32_FLOAT:
    case Format::kR16G16B16A16_FLOAT:
    case Format::kBC1_UNORM:
    case Format::kBC4_UNORM:
      return 8;
    case Format::kR32G32B32_FLOAT:
      return 12;
    case Format::kR32G32B32A32_FLOAT:
    case Format::kBC2_UNORM:
    case Format::kBC3_UNORM:
    case Format::kBC5_UNORM:
      return 16;
    default:
      return 0;
  }
}

inline constexpr bool IsDepthFormat(Format format) {
  return format == Format::kD32_FLOAT;
}

enum class ResourceState : uint32_t {
  kCommon = 0,
  kRenderTarget,
  kDepthWrite,
  kPixelShaderResource,
  kCopySource,
  kCopyDest,
  kGenericRead,
  kGuestOutput,
};

enum class HeapKind : uint32_t {
  kDefault = 0,
  kUpload,
  kReadback,
};

enum class BufferBindClass : uint32_t {
  kFull = 0,
  kVertexIndex,
  kCopySrc,
};

enum class TextureKind : uint32_t {
  k2D = 0,
  kCube,
  k3D,
};

enum TextureUsage : uint32_t {
  kTextureUsageNone = 0,
  kTextureUsageRenderTarget = 1u << 0,
  kTextureUsageDepthStencil = 1u << 1,
  kTextureUsageCopySource = 1u << 2,
};

enum class ViewDimension : uint32_t {
  k2D = 0,
  k2DMS,
  kCube,
  k3D,
};

enum class Swizzle : uint8_t {
  kX = 0,
  kY,
  kZ,
  kW,
  kZero,
  kOne,
};

enum class CompareFunc : uint32_t {
  kAlways = 0,
  kLess,
  kLessEqual,
  kEqual,
  kGreater,
  kGreaterEqual,
};

enum class CullMode : uint32_t {
  kNone = 0,
  kFront,
  kBack,
};

enum class BlendFactor : uint32_t {
  kZero = 0,
  kOne,
  kSrcAlpha,
  kInvSrcAlpha,
  kDstAlpha,
  kInvDstAlpha,
  kSrcColor,
  kInvSrcColor,
  kDstColor,
  kInvDstColor,
};

enum class BlendOp : uint32_t {
  kAdd = 0,
  kSubtract,
  kRevSubtract,
  kMin,
  kMax,
};

enum class PrimitiveTopology : uint32_t {
  kTriangleList = 0,
  kTriangleStrip,
};

enum class Filter : uint32_t {
  kPoint = 0,
  kLinear,
  kAnisotropic,
};

enum class AddressMode : uint32_t {
  kWrap = 0,
  kClamp,
  kMirror,
};

enum class ShaderStage : uint32_t {
  kVertex = 0,
  kPixel,
};

enum class Visibility : uint32_t {
  kAll = 0,
  kVertex,
  kPixel,
};

// ---------------------------------------------------------------------------
// Opaque GPU resource handles (deferred destruction via Device::Destroy*).
// ---------------------------------------------------------------------------

class Buffer {
 public:
  virtual uint64_t size() const = 0;

 protected:
  virtual ~Buffer() = default;
};

class Texture {
 public:
  virtual uint32_t width() const = 0;
  virtual uint32_t height() const = 0;
  virtual Format format() const = 0;

 protected:
  virtual ~Texture() = default;
};

class TextureView {
 protected:
  virtual ~TextureView() = default;
};

class BindingLayout {
 protected:
  virtual ~BindingLayout() = default;
};

class Shader {
 protected:
  virtual ~Shader() = default;
};

class Pipeline {
 protected:
  virtual ~Pipeline() = default;
};

// ---------------------------------------------------------------------------
// Resource & pipeline descriptors.
// ---------------------------------------------------------------------------

struct BufferDesc {
  uint64_t size = 0;
  HeapKind heap = HeapKind::kDefault;
  BufferBindClass bind_class = BufferBindClass::kFull;
};

struct TextureDesc {
  uint32_t width = 1;
  uint32_t height = 1;
  uint32_t depth_or_layers = 1;
  uint32_t mip_levels = 1;
  uint32_t sample_count = 1;
  Format format = Format::kR8G8B8A8_UNORM;
  TextureKind kind = TextureKind::k2D;
  uint32_t usage = kTextureUsageNone;
  ResourceState initial_state = ResourceState::kCopyDest;
};

struct TextureViewDesc {
  Texture* texture = nullptr;
  Format format = Format::kUnknown;  // kUnknown => inherit from texture
  ViewDimension dimension = ViewDimension::k2D;
  uint32_t base_mip = 0;
  uint32_t mip_count = 1;
  uint32_t base_layer = 0;
  uint32_t layer_count = 1;
  Swizzle swizzle[4] = {Swizzle::kX, Swizzle::kY, Swizzle::kZ, Swizzle::kW};
};

enum class BindingParamKind : uint32_t {
  kRootConstants = 0,
  kConstantBuffer,
  kBufferSrv,
  kTextureTable,
};

struct BindingParam {
  BindingParamKind kind = BindingParamKind::kRootConstants;
  uint32_t shader_register = 0;  // b#, t#
  uint32_t register_space = 0;
  uint32_t count = 1;            // dword count for root constants; descriptor count for table
  Visibility visibility = Visibility::kAll;
};

struct StaticSamplerDesc {
  uint32_t shader_register = 0;  // s#
  uint32_t register_space = 0;
  Filter filter = Filter::kLinear;
  AddressMode address_u = AddressMode::kWrap;
  AddressMode address_v = AddressMode::kWrap;
  AddressMode address_w = AddressMode::kWrap;
  uint32_t max_anisotropy = 1;
  bool comparison = false;
  CompareFunc compare_func = CompareFunc::kAlways;
  Visibility visibility = Visibility::kPixel;
};

struct BindingLayoutDesc {
  const BindingParam* params = nullptr;
  uint32_t param_count = 0;
  const StaticSamplerDesc* samplers = nullptr;
  uint32_t sampler_count = 0;
};

struct ShaderDesc {
  ShaderStage stage = ShaderStage::kVertex;
  // Precompiled bytecode for each backend:
  //  - D3D12 uses dxbc_or_dxil (or compiles hlsl_source via D3DCompile if empty)
  //  - Vulkan uses spirv (32-bit words, byte length in spirv_size)
  const void* dxbc_or_dxil = nullptr;
  size_t dxbc_or_dxil_size = 0;
  const void* spirv = nullptr;
  size_t spirv_size = 0;
  const char* hlsl_source = nullptr;
  size_t hlsl_source_size = 0;
  const char* glsl_source = nullptr;
  size_t glsl_source_size = 0;
  const char* entry_point = "main";
};

struct VertexAttr {
  const char* semantic_name = "POSITION";
  uint32_t semantic_index = 0;
  uint32_t location = 0;  // Vulkan SPIR-V input location
  Format format = Format::kR32G32B32_FLOAT;
  uint32_t slot = 0;
  uint32_t offset = 0;
};

struct BlendDesc {
  bool enabled = false;
  BlendFactor src_color = BlendFactor::kOne;
  BlendFactor dst_color = BlendFactor::kZero;
  BlendOp color_op = BlendOp::kAdd;
  BlendFactor src_alpha = BlendFactor::kOne;
  BlendFactor dst_alpha = BlendFactor::kZero;
  BlendOp alpha_op = BlendOp::kAdd;
  uint8_t write_mask = 0x0F;  // RGBA bitmask
};

struct DepthStencilDesc {
  bool depth_test = false;
  bool depth_write = false;
  CompareFunc depth_func = CompareFunc::kGreaterEqual;  // reversed-Z default
  int32_t depth_bias = 0;
  float slope_scaled_depth_bias = 0.0f;
};

struct GraphicsPipelineDesc {
  BindingLayout* layout = nullptr;
  Shader* vertex_shader = nullptr;
  Shader* pixel_shader = nullptr;
  const VertexAttr* vertex_attrs = nullptr;
  uint32_t vertex_attr_count = 0;
  uint32_t vertex_strides[kMaxVertexBuffers] = {};
  uint32_t vertex_stride_count = 0;
  PrimitiveTopology topology = PrimitiveTopology::kTriangleList;
  CullMode cull_mode = CullMode::kBack;
  bool front_ccw = false;
  BlendDesc blend[kMaxRenderTargets] = {};
  DepthStencilDesc depth_stencil = {};
  Format color_formats[kMaxRenderTargets] = {};
  uint32_t color_format_count = 0;
  Format depth_format = Format::kUnknown;
  uint32_t sample_count = 1;
};

// ---------------------------------------------------------------------------
// Device & per-frame command recorder interfaces.
// ---------------------------------------------------------------------------

class Device {
 public:
  virtual ~Device() = default;

  virtual Backend backend() const = 0;
  virtual uint64_t GetCurrentSubmission() const = 0;
  virtual uint64_t GetCompletedSubmission() const = 0;

  virtual Buffer* CreateBuffer(const BufferDesc& desc) = 0;
  virtual void DestroyBuffer(Buffer* buffer) = 0;
  virtual void* Map(Buffer* buffer) = 0;
  virtual void Unmap(Buffer* buffer) = 0;
  virtual void FlushForWrite(Buffer* /*buffer*/, uint64_t /*offset*/, uint64_t /*size*/) {}
  virtual void InvalidateForRead(Buffer* buffer, uint64_t offset, uint64_t size) = 0;

  // Whether shaders can read textures of this format.
  virtual bool SupportsTextureFormat(Format /*format*/) const { return true; }
  virtual Texture* CreateTexture(const TextureDesc& desc) = 0;
  virtual void DestroyTexture(Texture* texture) = 0;

  virtual TextureView* CreateTextureView(const TextureViewDesc& desc) = 0;
  virtual void DestroyTextureView(TextureView* view) = 0;

  virtual BindingLayout* CreateBindingLayout(const BindingLayoutDesc& desc) = 0;
  virtual void DestroyBindingLayout(BindingLayout* layout) = 0;

  virtual Shader* CreateShader(const ShaderDesc& desc) = 0;
  virtual void DestroyShader(Shader* shader) = 0;

  virtual Pipeline* CreateGraphicsPipeline(const GraphicsPipelineDesc& desc) = 0;
  virtual void DestroyGraphicsPipeline(Pipeline* pipeline) = 0;
};

class Cmd {
 public:
  virtual ~Cmd() = default;

  virtual void Transition(Texture* texture, ResourceState before, ResourceState after) = 0;

  // Binds render targets (starts a Vulkan render pass on the first draw/clear
  // or when render targets change; passing 0 color + nullptr depth closes any
  // active pass).
  virtual void SetRenderTargets(Texture* const* color_targets, uint32_t color_count,
                                Texture* depth_target) = 0;
  virtual void ClearRenderTarget(Texture* target, const float rgba[4]) = 0;
  virtual void ClearDepthStencil(Texture* target, float depth) = 0;

  virtual void SetViewport(float x, float y, float width, float height, float min_depth = 0.0f,
                           float max_depth = 1.0f) = 0;
  virtual void SetScissor(int32_t left, int32_t top, int32_t right, int32_t bottom) = 0;

  virtual void SetBindingLayout(BindingLayout* layout) = 0;
  virtual void SetPipeline(Pipeline* pipeline) = 0;
  virtual void SetRootConstants(uint32_t param_index, const void* data, uint32_t dword_count,
                                uint32_t offset_dwords = 0) = 0;
  virtual void SetConstantBuffer(uint32_t param_index, Buffer* buffer, uint64_t offset,
                                 uint64_t size) = 0;
  virtual void SetBufferSrv(uint32_t param_index, Buffer* buffer, uint64_t offset,
                            uint64_t size) = 0;
  virtual void SetTextureTable(uint32_t param_index, TextureView* const* views, uint32_t count) = 0;

  virtual void SetVertexBuffer(uint32_t slot, Buffer* buffer, uint64_t offset, uint32_t stride,
                               uint64_t size) = 0;
  virtual void SetIndexBuffer(Buffer* buffer, uint64_t offset, uint64_t size, bool is_32bit) = 0;
  virtual void SetPrimitiveTopology(PrimitiveTopology topology) = 0;

  virtual void Draw(uint32_t vertex_count, uint32_t start_vertex = 0) = 0;
  virtual void DrawIndexed(uint32_t index_count, uint32_t start_index = 0,
                           int32_t base_vertex = 0) = 0;

  virtual void CopyBufferRegion(Buffer* dst, uint64_t dst_offset, Buffer* src, uint64_t src_offset,
                                uint64_t size) = 0;
  virtual void CopyBufferToTexture(Texture* dst, uint32_t mip, uint32_t layer, Buffer* src,
                                   uint64_t src_offset, uint32_t row_pitch, uint32_t width,
                                   uint32_t height) = 0;
  virtual void ResolveTexture(Texture* dst, Texture* src) = 0;

  // MSAA sample positions for every pixel, x and y per sample in 1/16 px
  // (-8..7); sample_count 0 restores the standard pattern. No-op by default.
  virtual void SetSamplePositions(uint32_t /*sample_count*/, const int8_t* /*xy*/) {}
  virtual void CopyTextureToBuffer(Buffer* dst, uint64_t dst_offset, uint32_t dst_row_pitch,
                                   Texture* src, uint32_t width, uint32_t height) = 0;
};

}  // namespace rex::graphics::nrhi
