#pragma once

// The swap's post-processing for the Direct3D renderers: the Vulkan swap
// passes (FXAA, SMAA, the colour grading and the photo mode filters) as HLSL
// compute shaders with the same algorithms and constants, so the picture is
// the same on every renderer. The colour grading settings live here too.

#include <cstdint>
#include <string>

namespace rex::graphics::swap_post {

// The colour grading settings (color_saturation, color_vibrance,
// color_contrast, color_brightness) are not the original look.
bool IsColorGradeEnabled();

// SMAA.hlsl (thirdparty/smaa) for compute shaders: comments outside ASCII
// removed, and the edge detection's discard replaced by storing no edges.
std::string SmaaLibrarySource();

// Constants of every pass, register b0 (32-bit root constants on Direct3D 12).
struct Constants {
  uint32_t size[2];
  float size_inv[2];
  // rex::graphics::ScreenFilter, applied by the passes writing the output.
  uint32_t filter;
  uint32_t reserved[3];
};

// Bindings: t0-t2 sources, u0 destination, s0 linear clamp and s1 point clamp
// samplers, b0 Constants; 16x8 threads per group.
enum class Shader : uint32_t {
  // t0 the gamma-corrected frame with its luma in alpha -> u0 the output.
  kFxaa,
  kFxaaExtreme,
  // t0 the frame -> u0 the output: grading and the filter only.
  kColorGrade,
  // t0 the frame -> u0 edges (RGBA8).
  kSmaaEdges,
  // t0 edges, t1 SMAA's area texture, t2 its search texture -> u0 blending
  // weights (RGBA8).
  kSmaaWeights,
  // t0 the frame, t1 the weights -> u0 the output.
  kSmaaBlend,

  kCount,
};

// HLSL source of a pass for cs_5_0, entry point "main", with the colour
// grading settings built in (they need a restart).
std::string HlslSource(Shader shader);
const char* ShaderName(Shader shader);

}  // namespace rex::graphics::swap_post
