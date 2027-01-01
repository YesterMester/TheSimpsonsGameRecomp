// Enhancement overrides of single draws' shader constants, the same for every
// renderer: the width of the game's ink outlines, the lighting of its cel
// shading, and development overrides. They are written to the register file
// through WriteRegister before the draw, so each renderer uploads them like
// the game's own constants, and the game's values are written back after the
// draw (SubmitDrawToBackend). WriteRegister skips unchanged constants and
// marks a renderer's constant buffers for upload otherwise.

#include <algorithm>
#include <bit>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/pipeline/texture/cache.h>
#include <rex/graphics/register_file.h>
#include <rex/logging.h>

// The game's ink outlines (simpsons/src/ink_outlines.cpp): its edge pass marks
// a pixel where the packed value of a neighbour differs, sampling the four
// directions in c20-c23 at c50.x guest pixels (0.5: the pixel and the one to
// its right or below, a line one pixel wide). Scaling c50.x for that draw makes
// the lines wider; past the original it also samples the four diagonals the
// game keeps in c24-c27 (loop constant i31: 4 -> 8), for even widths.
REXCVAR_DEFINE_DOUBLE(ink_line_weight, 1.0, "GPU",
                      "Width of the ink outlines as a multiple of the original")
    .range(1.0, 4.0);

// The pass after that (simpsons_aa) blurs the marks by one guest pixel each way,
// which draws a grey rim around every line. At higher render resolutions the
// rim grows with the picture and the lines look out of focus, so the blur then
// takes one rendered pixel instead (c50.x and c49.x are the size of the marks'
// texture). The lines keep their width, and 1x keeps the original picture.
REXCVAR_DEFINE_BOOL(ink_line_sharp, true, "GPU",
                    "Keep the ink outlines sharp at higher render resolutions");

// Lighting of the game's cel shading (applied by its ink composite), as
// multiples of the original.
REXCVAR_DEFINE_DOUBLE(light_shadow_strength, 1.0, "GPU",
                      "Darkness of the characters' shadows on the ground as a multiple of the "
                      "original (0 = none)")
    .range(0.0, 3.0);
REXCVAR_DEFINE_DOUBLE(light_rim, 1.0, "GPU",
                      "Rim light on the characters' edges as a multiple of the original "
                      "(0 = none)")
    .range(0.0, 4.0);
REXCVAR_DEFINE_DOUBLE(light_scene, 1.0, "GPU",
                      "Light on the scenery as a multiple of the original")
    .range(0.6, 1.4);

REXCVAR_DEFINE_STRING(debug_constant_override, "", "GPU/Debug",
                      "Development: pixel shader float constants to set for draws of a shader, "
                      "as \"HASH:c25.x=0.8,c27.w=1;HASH2:...\" (restored after each draw)");

REXCVAR_DEFINE_STRING(debug_draw_constants, "", "GPU/Debug",
                      "Pixel shader hashes (hex, comma-separated): log the non-zero pixel shader "
                      "float constants and the loop constants of their draws when they change");

namespace rex::graphics {

namespace {

// The ink edge pass (simpsons_edge).
constexpr uint64_t kInkEdgePixelShader = 0x6116B6CC7219148B;
// The blur of its marks (simpsons_aa).
constexpr uint64_t kInkBlurPixelShader = 0x380049563CA2AB0A;
// The vertex shader of the ink composite (simpsons_edgeAA), which also shades
// the picture from the packed world buffer and the palettes. Its pixel shader
// (346B23B40037EB24) changes with a coloured ink (ink_outlines.cpp patches its
// microcode, not these constants), so the draw is told by its vertex shader,
// which no other pass uses.
constexpr uint64_t kInkCompositeVertexShader = 0xE0C00E84687B435A;

constexpr uint32_t PixelConstant(uint32_t constant, uint32_t lane = 0) {
  return XE_GPU_REG_SHADER_CONSTANT_256_X + 4 * constant + lane;
}

void LogDrawConstants(const RegisterFile& regs, const Shader& vertex_shader,
                      const Shader& pixel_shader) {
  const std::string hash = fmt::format("{:016X}", pixel_shader.ucode_data_hash());
  if (REXCVAR_GET(debug_draw_constants).find(hash) == std::string::npos) {
    return;
  }
  std::string text;
  for (uint32_t i = 0; i < 256; ++i) {
    float c[4];
    for (uint32_t j = 0; j < 4; ++j) {
      c[j] = std::bit_cast<float>(regs.values[PixelConstant(i, j)]);
    }
    if (c[0] != 0.0f || c[1] != 0.0f || c[2] != 0.0f || c[3] != 0.0f) {
      text += fmt::format(" c{}=({:g},{:g},{:g},{:g})", i, c[0], c[1], c[2], c[3]);
    }
  }
  for (uint32_t i = 0; i < 32; ++i) {
    const uint32_t loop = regs.values[XE_GPU_REG_SHADER_CONSTANT_LOOP_00 + i];
    if (loop) {
      text += fmt::format(" i{}=(count {}, start {}, step {})", i, loop & 0xFF,
                          (loop >> 8) & 0xFF, int8_t((loop >> 16) & 0xFF));
    }
  }
  static std::unordered_map<std::string, std::string> logged;
  std::string& last = logged[hash];
  if (last != text) {
    REXGPU_INFO("Draw constants of PS {} (VS {:016X}):{}", hash, vertex_shader.ucode_data_hash(),
                text);
    last = std::move(text);
  }
}

}  // namespace

void CommandProcessor::OverrideDrawConstants(std::vector<std::pair<uint32_t, uint32_t>>& saved) {
  const Shader* vertex_shader = active_vertex_shader_;
  const Shader* pixel_shader = active_pixel_shader_;
  if (!vertex_shader || !pixel_shader) {
    return;
  }
  const RegisterFile& regs = *register_file_;
  const auto set = [&](uint32_t index, uint32_t value) {
    saved.emplace_back(index, regs.values[index]);
    WriteRegister(index, value);
  };

  if (pixel_shader->ucode_data_hash() == kInkEdgePixelShader) {
    const float weight = float(REXCVAR_GET(ink_line_weight));
    if (weight > 1.0f) {
      constexpr uint32_t kLoopRegister = XE_GPU_REG_SHADER_CONSTANT_LOOP_00 + 31;
      const uint32_t width = regs.values[PixelConstant(50)];
      const uint32_t loop = regs.values[kLoopRegister];
      set(PixelConstant(50), std::bit_cast<uint32_t>(std::bit_cast<float>(width) * weight));
      if ((loop & 0xFF) == 4) {
        set(kLoopRegister, (loop & ~UINT32_C(0xFF)) | 8);
      }
    }
  }

  if (pixel_shader->ucode_data_hash() == kInkBlurPixelShader && REXCVAR_GET(ink_line_sharp)) {
    // Read once: a new resolution in the settings applies after a restart.
    static const std::pair<uint32_t, uint32_t> resolution_scale = [] {
      std::pair<uint32_t, uint32_t> scale(1, 1);
      TextureCache::GetConfigDrawResolutionScale(scale.first, scale.second);
      return scale;
    }();
    const auto scale = [&](uint32_t constant, uint32_t factor) {
      const uint32_t index = PixelConstant(constant);
      if (factor > 1) {
        set(index, std::bit_cast<uint32_t>(std::bit_cast<float>(regs.values[index]) * factor));
      }
    };
    scale(50, resolution_scale.first);
    scale(49, resolution_scale.second);
  }

  // Lighting: the ink composite takes the scene's light level in c25.x (0.55),
  // the characters' rim light in c26.x (0.1) and the brightness of their
  // shadows on the ground in c27.x (0.75), the same in every level checked.
  if (vertex_shader->ucode_data_hash() == kInkCompositeVertexShader) {
    const auto scale = [&](uint32_t constant, float factor, bool from_one) {
      const float value = std::bit_cast<float>(regs.values[PixelConstant(constant)]);
      // from_one: scales the distance from 1 (a shadow's darkness).
      const float scaled = from_one ? 1.0f - (1.0f - value) * factor : value * factor;
      set(PixelConstant(constant), std::bit_cast<uint32_t>(std::max(scaled, 0.0f)));
    };
    if (const float scene = float(REXCVAR_GET(light_scene)); scene != 1.0f) {
      scale(25, scene, false);
    }
    if (const float rim = float(REXCVAR_GET(light_rim)); rim != 1.0f) {
      scale(26, rim, false);
    }
    if (const float shadow = float(REXCVAR_GET(light_shadow_strength)); shadow != 1.0f) {
      scale(27, shadow, true);
    }
  }

  // debug_constant_override: "HASH:c25.x=0.8,c27.w=1;HASH2:..." (development).
  if (const std::string& overrides = REXCVAR_GET(debug_constant_override); !overrides.empty()) {
    const std::string hash = fmt::format("{:016X}:", pixel_shader->ucode_data_hash());
    for (size_t at = overrides.find(hash); at != std::string::npos;
         at = overrides.find(hash, at + 1)) {
      const size_t end = std::min(overrides.find(';', at), overrides.size());
      size_t item = at + hash.size();
      while (item < end) {
        const size_t item_end = std::min(overrides.find(',', item), end);
        uint32_t index = 0;
        char component = 'x';
        float value = 0.0f;
        const std::string text = overrides.substr(item, item_end - item);
        if (std::sscanf(text.c_str(), "c%u.%c=%f", &index, &component, &value) == 3 &&
            index < 256 && component >= 'w' && component <= 'z') {
          const uint32_t lane = component == 'w' ? 3 : uint32_t(component - 'x');
          set(PixelConstant(index, lane), std::bit_cast<uint32_t>(value));
        }
        item = item_end + 1;
      }
    }
  }

  if (!REXCVAR_GET(debug_draw_constants).empty()) {
    LogDrawConstants(regs, *vertex_shader, *pixel_shader);
  }
}

void CommandProcessor::RestoreDrawConstants(std::vector<std::pair<uint32_t, uint32_t>>& saved) {
  for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
    WriteRegister(it->first, it->second);
  }
  saved.clear();
}

}  // namespace rex::graphics
