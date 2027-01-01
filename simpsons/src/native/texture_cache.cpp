/**
 * @file        native/texture_cache.cpp
 * @brief       Xbox 360 EA 0xEA2F texture untiler & nrhi::Texture GPU cache
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include "texture_cache.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include <rex/logging.h>

#include "../guest_memory.h"
#include "scene_capture.h"
#include "texture_decode.h"

namespace simpsons::native {

namespace {

namespace nrhi = rex::graphics::nrhi;

constexpr uint32_t kMaxCachedTextures = 1024;

inline uint32_t AlignUp(uint32_t v, uint32_t align) {
  return (v + align - 1u) & ~(align - 1u);
}

inline uint32_t CeilLog2(uint32_t v) {
  return v <= 1u ? 0u : uint32_t(std::bit_width(v - 1u));
}

// Xenos 32x32-block 2D tiling permutation (matches modkit/src/textures.cpp & texture_util).
uint32_t XenosTiledOffset2D(uint32_t x, uint32_t y, uint32_t pitch_blocks,
                            uint32_t log2_block_bytes) {
  const uint32_t macro = ((x >> 5) + (y >> 5) * (pitch_blocks >> 5)) << (log2_block_bytes + 7);
  const uint32_t micro = ((x & 7) + ((y & 14) << 2)) << log2_block_bytes;
  const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15u) + ((y & 1) << 4);
  return ((offset & ~511u) << 3) + ((y & 16) << 7) + ((offset & 448u) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3u) << 6) + (offset & 63u);
}

std::pair<uint32_t, uint32_t> XenosPackedMipOffset(uint32_t width, uint32_t height,
                                                   uint32_t level) {
  const uint32_t w = CeilLog2(width);
  const uint32_t h = CeilLog2(height);
  const uint32_t base = std::min(w, h) > 4u ? std::min(w, h) - 4u : 0u;
  if (level < base) {
    return {0u, 0u};
  }
  const uint32_t relative = level - base;
  if (relative < 3u) {
    return w > h ? std::pair{0u, 16u >> relative} : std::pair{16u >> relative, 0u};
  }
  const uint32_t offset = (1u << (std::max(w, h) - base)) >> (relative - 2u);
  return w > h ? std::pair{offset, 0u} : std::pair{0u, offset};
}

bool MapXenosTextureFormat(uint32_t xenos_fmt, nrhi::Format& nrhi_fmt, uint32_t& block_w,
                           uint32_t& block_bytes) {
  switch (xenos_fmt) {
    case 2:  // k_8
      nrhi_fmt = nrhi::Format::kR8_UNORM;
      block_w = 1;
      block_bytes = 1;
      return true;
    case 4:  // k_5_6_5
      nrhi_fmt = nrhi::Format::kB5G6R5_UNORM;
      block_w = 1;
      block_bytes = 2;
      return true;
    case 6:   // k_8_8_8_8
    case 14:  // k_8_8_8_8_A
    case 50:  // k_8_8_8_8_AS_16_16_16_16
    case 62:  // k_8_8_8_8_GAMMA_EDRAM
      nrhi_fmt = nrhi::Format::kR8G8B8A8_UNORM;
      block_w = 1;
      block_bytes = 4;
      return true;
    case 18:  // k_DXT1
    case 51:  // k_DXT1_AS_16_16_16_16
      nrhi_fmt = nrhi::Format::kBC1_UNORM;
      block_w = 4;
      block_bytes = 8;
      return true;
    case 19:  // k_DXT2_3
    case 52:  // k_DXT2_3_AS_16_16_16_16
      nrhi_fmt = nrhi::Format::kBC2_UNORM;
      block_w = 4;
      block_bytes = 16;
      return true;
    case 20:  // k_DXT4_5
    case 53:  // k_DXT4_5_AS_16_16_16_16
      nrhi_fmt = nrhi::Format::kBC3_UNORM;
      block_w = 4;
      block_bytes = 16;
      return true;
    case 54:  // k_DXT5A (BC4)
      nrhi_fmt = nrhi::Format::kBC4_UNORM;
      block_w = 4;
      block_bytes = 8;
      return true;
    case 55:  // k_DXN (BC5)
      nrhi_fmt = nrhi::Format::kBC5_UNORM;
      block_w = 4;
      block_bytes = 16;
      return true;
    default:
      return false;
  }
}

nrhi::Swizzle DecodeXenosSwizzle(uint32_t bits) {
  switch (bits & 7u) {
    case 0:
      return nrhi::Swizzle::kX;
    case 1:
      return nrhi::Swizzle::kY;
    case 2:
      return nrhi::Swizzle::kZ;
    case 3:
      return nrhi::Swizzle::kW;
    case 4:
      return nrhi::Swizzle::kZero;
    case 5:
      return nrhi::Swizzle::kOne;
    default:
      return nrhi::Swizzle::kX;
  }
}

}  // namespace

bool UntileXbox360TextureLevel(const uint8_t* src_bytes, uint32_t src_size,
                               const CapturedTextureInfo& info, uint32_t level,
                               nrhi::Format& format_out, uint32_t& mip_w_out, uint32_t& mip_h_out,
                               uint32_t& row_pitch_out, std::vector<uint8_t>& linear_out) {
  if (!src_bytes || !src_size || info.width == 0 || info.height == 0 || info.width > 4096 ||
      info.height > 4096) {
    return false;
  }

  const uint32_t xenos_fmt = info.fetch[1] & 63u;
  const uint32_t endian = (info.fetch[1] >> 6) & 3u;
  const bool tiled = (info.fetch[0] >> 31) != 0;
  uint32_t block_w = 1;
  uint32_t block_bytes = 4;
  if (!MapXenosTextureFormat(xenos_fmt, format_out, block_w, block_bytes)) {
    return false;
  }

  const uint32_t max_level = (info.fetch[4] >> 6) & 15u;
  if (level > max_level || level > 13u) {
    return false;
  }

  const bool packed_mips = (info.fetch[5] & 2048u) != 0;
  const uint32_t packed_first =
      packed_mips ? (std::max(CeilLog2(std::min(info.width, info.height)), 4u) - 4u) : UINT32_MAX;

  uint32_t mip_offset = 0;
  uint32_t storage_prev = 0;
  uint32_t prev_pitch = 0;
  uint32_t level_pitch = 0;
  uint32_t level_x_blocks = 0;
  uint32_t level_y_blocks = 0;
  uint64_t level_base_offset = 0;

  // Base address offset inside the allocation: live D3D headers store the
  // physical base in fetch[1] & ~4095 and mip base in fetch[5] & ~4095.
  const uint32_t base_phys = info.fetch[1] & ~4095u;
  const uint32_t mip_phys = info.fetch[5] & ~4095u;
  const uint32_t mip_chain_delta = mip_phys >= base_phys ? (mip_phys - base_phys) : 0u;

  for (uint32_t lv = 0; lv <= level; ++lv) {
    const uint32_t storage = std::min(lv, packed_first);
    const uint32_t pitch_texels =
        lv == 0 ? (((info.fetch[0] >> 22) & 511u) * 32u)
                : std::max((1u << CeilLog2(info.width)) >> storage, 1u);
    uint32_t pitch = AlignUp((pitch_texels + block_w - 1u) / block_w, 32u) * block_bytes;
    if (!tiled && lv > 0) {
      pitch = AlignUp(pitch, 256u);
    }
    if (pitch == 0) {
      return false;
    }
    if (lv > 1 && storage != storage_prev) {
      const uint32_t prev_h = std::max((1u << CeilLog2(info.height)) >> storage_prev, 1u);
      mip_offset += AlignUp(prev_pitch * AlignUp((prev_h + block_w - 1u) / block_w, 32u), 4096u);
    }
    if (lv == level) {
      level_pitch = pitch;
      auto [px, py] =
          lv >= packed_first ? XenosPackedMipOffset(info.width, info.height, lv) : std::pair{0u, 0u};
      level_x_blocks = px / block_w;
      level_y_blocks = py / block_w;
      level_base_offset = lv == 0 ? 0ull : (uint64_t(mip_chain_delta) + mip_offset);
    }
    prev_pitch = pitch;
    storage_prev = storage;
  }

  mip_w_out = std::max(info.width >> level, 1u);
  mip_h_out = std::max(info.height >> level, 1u);
  const uint32_t cols = (mip_w_out + block_w - 1u) / block_w;
  const uint32_t rows = (mip_h_out + block_w - 1u) / block_w;
  const uint32_t unaligned_row_bytes = cols * block_bytes;
  row_pitch_out = AlignUp(unaligned_row_bytes, nrhi::kRowPitchAlignment);
  linear_out.assign(size_t(row_pitch_out) * rows, 0u);

  const uint32_t pitch_blocks = level_pitch / block_bytes;
  const uint32_t log2_bb = uint32_t(std::countr_zero(block_bytes));
  static constexpr uint32_t kEndianXor[4] = {0u, 1u, 3u, 2u};
  const uint32_t byte_xor = kEndianXor[endian & 3u];

  for (uint32_t by = 0; by < rows; ++by) {
    uint8_t* dst_row = linear_out.data() + size_t(by) * row_pitch_out;
    for (uint32_t bx = 0; bx < cols; ++bx) {
      const uint32_t sx = bx + level_x_blocks;
      const uint32_t sy = by + level_y_blocks;
      const uint32_t tile_off =
          tiled ? XenosTiledOffset2D(sx, sy, pitch_blocks, log2_bb)
                : (sy * level_pitch + sx * block_bytes);
      const uint64_t src_off = level_base_offset + tile_off;
      if (src_off + block_bytes > src_size) {
        return false;
      }
      uint8_t* dst = dst_row + size_t(bx) * block_bytes;
      for (uint32_t i = 0; i < block_bytes; ++i) {
        dst[i] = src_bytes[src_off + (i ^ byte_xor)];
      }
    }
  }
  return true;
}

bool NativeTextureCache::Initialize(nrhi::Device* device) {
  device_ = device;
  if (!device_) return false;

  nrhi::TextureDesc td{};
  td.width = 1;
  td.height = 1;
  td.mip_levels = 1;
  td.format = nrhi::Format::kR8G8B8A8_UNORM;
  td.initial_state = nrhi::ResourceState::kCommon;
  white_tex_ = device_->CreateTexture(td);
  if (!white_tex_) return false;

  nrhi::TextureViewDesc vd{};
  vd.texture = white_tex_;
  vd.format = nrhi::Format::kR8G8B8A8_UNORM;
  white_view_ = device_->CreateTextureView(vd);
  white_uploaded_ = false;
  return white_view_ != nullptr;
}

void NativeTextureCache::Shutdown() {
  if (!device_) return;
  for (auto* b : transient_uploads_) {
    device_->DestroyBuffer(b);
  }
  transient_uploads_.clear();
  for (auto& [k, e] : entries_) {
    if (e.view) device_->DestroyTextureView(e.view);
    if (e.texture) device_->DestroyTexture(e.texture);
  }
  entries_.clear();
  if (white_view_) {
    device_->DestroyTextureView(white_view_);
    white_view_ = nullptr;
  }
  if (white_tex_) {
    device_->DestroyTexture(white_tex_);
    white_tex_ = nullptr;
  }
  white_uploaded_ = false;
  device_ = nullptr;
}

void NativeTextureCache::BeginFrame() {
  if (!device_) return;
  for (auto* b : transient_uploads_) {
    device_->DestroyBuffer(b);
  }
  transient_uploads_.clear();
}

nrhi::TextureView* NativeTextureCache::GetOrUpload(nrhi::Cmd* cmd,
                                                   const CapturedTextureInfo& info) {
  if (!device_ || !cmd) {
    return white_view_;
  }
  if (!white_uploaded_ && white_tex_) {
    nrhi::Buffer* stage = device_->CreateBuffer(
        {nrhi::kRowPitchAlignment, nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kCopySrc});
    if (stage) {
      if (void* p = device_->Map(stage)) {
        std::memset(p, 0xFF, nrhi::kRowPitchAlignment);
        device_->Unmap(stage);
      }
      cmd->Transition(white_tex_, nrhi::ResourceState::kCommon, nrhi::ResourceState::kCopyDest);
      cmd->CopyBufferToTexture(white_tex_, 0, 0, stage, 0, nrhi::kRowPitchAlignment, 1, 1);
      cmd->Transition(white_tex_, nrhi::ResourceState::kCopyDest,
                      nrhi::ResourceState::kPixelShaderResource);
      transient_uploads_.push_back(stage);
      white_uploaded_ = true;
    }
  }

  if (!info.valid || !info.pixels_addr || !info.allocation_bytes) {
    return white_view_;
  }

  const Key key{info.pixels_addr, info.fetch[0], info.fetch[1], info.fetch[2], info.fetch[3]};
  auto it = entries_.find(key);
  if (it != entries_.end()) {
    return (!it->second.failed && it->second.view) ? it->second.view : white_view_;
  }

  if (entries_.size() >= kMaxCachedTextures) {
    for (auto& [k, e] : entries_) {
      if (e.view) device_->DestroyTextureView(e.view);
      if (e.texture) device_->DestroyTexture(e.texture);
    }
    entries_.clear();
  }

  Entry entry{};
  const uint8_t* src_host = nullptr;
  uint32_t src_avail = info.allocation_bytes;
  if (info.is_physical) {
    const uint8_t* phys_base = GetPhysicalMemBase();
    const uint32_t phys = info.pixels_addr & 0x1FFFFFFFu;
    if (!phys_base || phys >= 0x20000000u) {
      entry.failed = true;
      entries_.emplace(key, entry);
      return white_view_;
    }
    src_host = phys_base + phys;
    src_avail = std::min<uint32_t>(info.allocation_bytes, 0x20000000u - phys);
  } else {
    const uint8_t* base = GetGuestMemBase();
    if (!base || !IsGuestRangeReadable(info.pixels_addr, info.allocation_bytes)) {
      entry.failed = true;
      entries_.emplace(key, entry);
      return white_view_;
    }
    src_host = GuestToHost(base, info.pixels_addr);
  }

  nrhi::Format nrhi_fmt = nrhi::Format::kUnknown;
  uint32_t mip0_w = 0, mip0_h = 0, mip0_pitch = 0;
  std::vector<uint8_t> mip0_linear;
  if (!UntileXbox360TextureLevel(src_host, src_avail, info, 0, nrhi_fmt, mip0_w, mip0_h,
                                 mip0_pitch, mip0_linear)) {
    entry.failed = true;
    entries_.emplace(key, entry);
    return white_view_;
  }

  // Decode additional mip levels up to max_level when valid.
  const uint32_t max_level = std::min((info.fetch[4] >> 6) & 15u, 11u);
  struct DecodedMip {
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t row_pitch = 0;
    std::vector<uint8_t> bytes;
  };
  std::vector<DecodedMip> mips;
  mips.push_back({mip0_w, mip0_h, mip0_pitch, std::move(mip0_linear)});
  const uint32_t base_phys = info.fetch[1] & ~4095u;
  const uint32_t mip_phys = info.fetch[5] & ~4095u;
  const bool can_read_mips = !info.is_physical || (mip_phys >= base_phys && mip_phys < 0x20000000u);
  for (uint32_t lv = 1; can_read_mips && lv <= max_level; ++lv) {
    nrhi::Format lv_fmt = nrhi::Format::kUnknown;
    DecodedMip m{};
    if (!UntileXbox360TextureLevel(src_host, src_avail, info, lv, lv_fmt, m.w, m.h, m.row_pitch,
                                   m.bytes)) {
      break;
    }
    mips.push_back(std::move(m));
  }

  if (!device_->SupportsTextureFormat(nrhi_fmt)) {
    for (DecodedMip& m : mips) {
      DecodeToRgba8(nrhi_fmt, m.w, m.h, m.row_pitch, m.bytes);
    }
    nrhi_fmt = nrhi::Format::kR8G8B8A8_UNORM;
  }

  nrhi::TextureDesc td{};
  td.width = mip0_w;
  td.height = mip0_h;
  td.mip_levels = uint32_t(mips.size());
  td.format = nrhi_fmt;
  td.initial_state = nrhi::ResourceState::kCommon;
  entry.texture = device_->CreateTexture(td);
  if (!entry.texture) {
    entry.failed = true;
    entries_.emplace(key, entry);
    return white_view_;
  }

  // Compute total aligned staging size across all mips.
  uint64_t total_stage = 0;
  std::vector<uint64_t> mip_offsets(mips.size(), 0);
  for (size_t i = 0; i < mips.size(); ++i) {
    total_stage = (total_stage + 511ull) & ~511ull;  // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
    mip_offsets[i] = total_stage;
    total_stage += mips[i].bytes.size();
  }

  nrhi::Buffer* stage = device_->CreateBuffer(
      {std::max<uint64_t>(total_stage, nrhi::kRowPitchAlignment), nrhi::HeapKind::kUpload,
       nrhi::BufferBindClass::kCopySrc});
  if (!stage) {
    device_->DestroyTexture(entry.texture);
    entry.texture = nullptr;
    entry.failed = true;
    entries_.emplace(key, entry);
    return white_view_;
  }
  if (uint8_t* mapped = static_cast<uint8_t*>(device_->Map(stage))) {
    for (size_t i = 0; i < mips.size(); ++i) {
      std::memcpy(mapped + mip_offsets[i], mips[i].bytes.data(), mips[i].bytes.size());
    }
    device_->Unmap(stage);
  }

  cmd->Transition(entry.texture, nrhi::ResourceState::kCommon, nrhi::ResourceState::kCopyDest);
  for (uint32_t lv = 0; lv < uint32_t(mips.size()); ++lv) {
    cmd->CopyBufferToTexture(entry.texture, lv, 0, stage, mip_offsets[lv], mips[lv].row_pitch,
                             mips[lv].w, mips[lv].h);
  }
  cmd->Transition(entry.texture, nrhi::ResourceState::kCopyDest,
                  nrhi::ResourceState::kPixelShaderResource);
  transient_uploads_.push_back(stage);

  nrhi::TextureViewDesc vd{};
  vd.texture = entry.texture;
  vd.format = nrhi_fmt;
  vd.base_mip = 0;
  vd.mip_count = uint32_t(mips.size());
  const uint32_t swiz = (info.fetch[3] >> 1) & 0xFFFu;
  vd.swizzle[0] = DecodeXenosSwizzle(swiz >> 0);
  vd.swizzle[1] = DecodeXenosSwizzle(swiz >> 3);
  vd.swizzle[2] = DecodeXenosSwizzle(swiz >> 6);
  vd.swizzle[3] = DecodeXenosSwizzle(swiz >> 9);
  entry.view = device_->CreateTextureView(vd);
  if (!entry.view) {
    device_->DestroyTexture(entry.texture);
    entry.texture = nullptr;
    entry.failed = true;
  }

  entries_.emplace(key, entry);
  return (!entry.failed && entry.view) ? entry.view : white_view_;
}

}  // namespace simpsons::native
