#pragma once
/**
 * @file        native/texture_decode.h
 * @brief       Decodes the game's compressed textures to RGBA8, for graphics cards
 *              without those formats (many phones)
 */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include <rex/graphics/native_rhi.h>

namespace simpsons::native {

inline void DecodeRgb565(uint32_t c, uint8_t* out) {
  const uint32_t r = c >> 11, g = (c >> 5) & 63, b = c & 31;
  out[0] = uint8_t((r << 3) | (r >> 2));
  out[1] = uint8_t((g << 2) | (g >> 4));
  out[2] = uint8_t((b << 3) | (b >> 2));
  out[3] = 255;
}

// The colour half of a BC1, BC2 or BC3 block. Only BC1 has the three-colour mode.
inline void DecodeColorBlock(const uint8_t* block, bool bc1, uint8_t out[16][4]) {
  const uint32_t c0 = block[0] | (block[1] << 8), c1 = block[2] | (block[3] << 8);
  uint8_t colors[4][4];
  DecodeRgb565(c0, colors[0]);
  DecodeRgb565(c1, colors[1]);
  const bool four = !bc1 || c0 > c1;
  for (int c = 0; c < 3; ++c) {
    const int a = colors[0][c], b = colors[1][c];
    colors[2][c] = uint8_t(four ? (2 * a + b) / 3 : (a + b) / 2);
    colors[3][c] = uint8_t(four ? (a + 2 * b) / 3 : 0);
  }
  colors[2][3] = 255;
  colors[3][3] = four ? 255 : 0;
  for (int i = 0; i < 16; ++i) {
    std::memcpy(out[i], colors[(block[4 + i / 4] >> (2 * (i % 4))) & 3], 4);
  }
}

// BC4, and the alpha half of BC3.
inline void DecodeValueBlock(const uint8_t* block, int channel, uint8_t out[16][4]) {
  const int a = block[0], b = block[1];
  uint8_t values[8] = {uint8_t(a), uint8_t(b), 0, 0, 0, 0, 0, 255};
  const int steps = a > b ? 7 : 5;
  for (int i = 1; i < steps; ++i) {
    values[i + 1] = uint8_t(((steps - i) * a + i * b) / steps);
  }
  uint64_t bits = 0;
  for (int i = 0; i < 6; ++i) {
    bits |= uint64_t(block[2 + i]) << (8 * i);
  }
  for (int i = 0; i < 16; ++i) {
    out[i][channel] = values[(bits >> (3 * i)) & 7];
  }
}

// Rewrites one level as RGBA8. `bytes` and `row_pitch` are replaced.
inline void DecodeToRgba8(rex::graphics::nrhi::Format format, uint32_t width, uint32_t height,
                          uint32_t& row_pitch, std::vector<uint8_t>& bytes) {
  using rex::graphics::nrhi::Format;
  constexpr uint32_t kAlign = rex::graphics::nrhi::kRowPitchAlignment;
  const uint32_t pitch = (width * 4 + kAlign - 1) / kAlign * kAlign;
  std::vector<uint8_t> rgba(size_t(pitch) * height);
  if (format == Format::kB5G6R5_UNORM) {
    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* row = bytes.data() + size_t(y) * row_pitch;
      for (uint32_t x = 0; x < width; ++x) {
        DecodeRgb565(row[2 * x] | (row[2 * x + 1] << 8), &rgba[size_t(y) * pitch + 4 * x]);
      }
    }
  } else {
    const uint32_t block_bytes =
        format == Format::kBC1_UNORM || format == Format::kBC4_UNORM ? 8 : 16;
    for (uint32_t y = 0; y < height; y += 4) {
      for (uint32_t x = 0; x < width; x += 4) {
        const uint8_t* block =
            bytes.data() + size_t(y / 4) * row_pitch + size_t(x / 4) * block_bytes;
        uint8_t texels[16][4];
        if (format == Format::kBC4_UNORM || format == Format::kBC5_UNORM) {
          for (auto& texel : texels) {
            texel[0] = texel[1] = texel[2] = 0;
            texel[3] = 255;
          }
          DecodeValueBlock(block, 0, texels);
          if (format == Format::kBC5_UNORM) {
            DecodeValueBlock(block + 8, 1, texels);
          }
        } else {
          const bool bc1 = format == Format::kBC1_UNORM;
          DecodeColorBlock(bc1 ? block : block + 8, bc1, texels);
          if (format == Format::kBC3_UNORM) {
            DecodeValueBlock(block, 3, texels);
          } else if (format == Format::kBC2_UNORM) {
            for (int i = 0; i < 16; ++i) {
              texels[i][3] = uint8_t(((block[i / 2] >> (4 * (i & 1))) & 15) * 17);
            }
          }
        }
        for (uint32_t ty = 0; ty < std::min(4u, height - y); ++ty) {
          std::memcpy(&rgba[size_t(y + ty) * pitch + 4 * x], texels[ty * 4],
                      size_t(std::min(4u, width - x)) * 4);
        }
      }
    }
  }
  row_pitch = pitch;
  bytes = std::move(rgba);
}

}  // namespace simpsons::native
