#pragma once
/**
 * @file        native/texture_cache.h
 * @brief       Xbox 360 EA 0xEA2F texture untiler & nrhi::Texture GPU cache
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <rex/graphics/native_rhi.h>

namespace simpsons::native {

struct CapturedTextureInfo {
  bool valid = false;
  bool is_physical = false;
  uint32_t raster_addr = 0;
  uint32_t pixels_addr = 0;
  uint32_t allocation_bytes = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  std::array<uint32_t, 6> fetch{};
};

// Pure helper (unit-tested): untiles and endian-swaps one mip level of an
// Xbox 360 Xenos texture into a linear host buffer with `row_pitch_out` aligned
// to nrhi::kRowPitchAlignment (256 bytes).
bool UntileXbox360TextureLevel(const uint8_t* src_bytes, uint32_t src_size,
                               const CapturedTextureInfo& info, uint32_t level,
                               rex::graphics::nrhi::Format& format_out, uint32_t& mip_w_out,
                               uint32_t& mip_h_out, uint32_t& row_pitch_out,
                               std::vector<uint8_t>& linear_out);

class NativeTextureCache final {
 public:
  bool Initialize(rex::graphics::nrhi::Device* device);
  void Shutdown();

  // Reclaims staging upload buffers from previous frames.
  void BeginFrame();

  // Returns a valid TextureView (falling back to the 1x1 white texture when
  // `info` is invalid or cannot be decoded).
  rex::graphics::nrhi::TextureView* GetOrUpload(rex::graphics::nrhi::Cmd* cmd,
                                                const CapturedTextureInfo& info);

  rex::graphics::nrhi::TextureView* white_view() const { return white_view_; }
  uint32_t cached_count() const { return uint32_t(entries_.size()); }

 private:
  struct Key {
    uint32_t pixels_addr = 0;
    uint32_t fetch0 = 0;
    uint32_t fetch1 = 0;
    uint32_t fetch2 = 0;
    uint32_t fetch3 = 0;

    bool operator==(const Key& o) const {
      return pixels_addr == o.pixels_addr && fetch0 == o.fetch0 && fetch1 == o.fetch1 &&
             fetch2 == o.fetch2 && fetch3 == o.fetch3;
    }
  };

  struct KeyHash {
    size_t operator()(const Key& k) const {
      size_t h = k.pixels_addr;
      h = (h * 16777619u) ^ k.fetch0;
      h = (h * 16777619u) ^ k.fetch1;
      h = (h * 16777619u) ^ k.fetch2;
      h = (h * 16777619u) ^ k.fetch3;
      return h;
    }
  };

  struct Entry {
    rex::graphics::nrhi::Texture* texture = nullptr;
    rex::graphics::nrhi::TextureView* view = nullptr;
    bool failed = false;
  };

  rex::graphics::nrhi::Device* device_ = nullptr;
  rex::graphics::nrhi::Texture* white_tex_ = nullptr;
  rex::graphics::nrhi::TextureView* white_view_ = nullptr;
  bool white_uploaded_ = false;
  std::unordered_map<Key, Entry, KeyHash> entries_;
  std::vector<rex::graphics::nrhi::Buffer*> transient_uploads_;
};

}  // namespace simpsons::native
