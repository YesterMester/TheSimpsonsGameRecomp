#pragma once

// Story video upscaling, shared by the renderers (vulkan/video_upscale.cpp,
// d3d12/video_upscale.cpp, d3d11/video_upscale.cpp): when the game draws its
// 1280x720 VP6 video frames larger than the luma plane (a resolution scale
// above 1), the luma plane is upscaled to the draw's size with AMD FidelityFX
// Super Resolution 1 (EASU, then RCAS with its noise detection), and the
// draw reads that image in place of the plane.

#include <cstdint>
#include <string>

namespace rex::graphics::video_upscale {

// The game's video draw: this vertex and pixel shader, the luma plane in
// fetch constant 0 (k_8), the chroma planes in 1 and 2.
constexpr uint64_t kVideoPixelShaderHash = 0x885EFA18C27915EB;
constexpr uint64_t kVideoVertexShaderHash = 0x0677DFD4C857AE3C;
constexpr uint32_t kLumaFetchConstant = 0;

// video_upscaling, video_upscaling_sharpness, video_upscaling_debug.
bool Enabled();
float Sharpness();
int32_t DebugMode();

// Constants of the passes (register b0, push constants on Vulkan).
struct Constants {
  // FsrEasuCon.
  uint32_t easu[16];
  // Output width and height, FsrRcasCon's first value, the debug mode.
  uint32_t output_width;
  uint32_t output_height;
  uint32_t rcas;
  uint32_t debug_mode;
};
static_assert(sizeof(Constants) == 80);
void FillConstants(uint32_t input_width, uint32_t input_height, uint32_t output_width,
                   uint32_t output_height, Constants& constants);

// One-channel EASU written with FidelityFX's portable types, the same text in
// the GLSL and HLSL shaders: XeEasuTap and XeEasuLuma(pixel, con0...con3).
// Needs FsrEasuRF (four luma texels gathered) and ffx_fsr1.h before it.
const char* EasuLumaFunctions();

// The Direct3D passes (cs_5_0, entry point "main"): t0 the input, u0 the
// output, s0 a linear clamp sampler, b0 Constants.
enum class Pass : uint32_t {
  // The luma plane (a 2D array view) -> an RGBA16F image, luma in red.
  kEasu,
  // That image -> an RGBA8 image, luma in red.
  kRcas,
  // Development (video_upscaling_debug 1 and 2): the plane sampled as the
  // game samples it, or a one-pixel grid -> RGBA8.
  kCopy,

  kCount,
};
std::string HlslSource(Pass pass);
const char* PassName(Pass pass);

}  // namespace rex::graphics::video_upscale
