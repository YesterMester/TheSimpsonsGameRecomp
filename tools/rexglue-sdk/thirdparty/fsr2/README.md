# FSR 2

AMD FidelityFX Super Resolution 2.2.1 (MIT licence, `LICENSE.txt`), the temporal upscaler.

Copies of the shader sources in `src/ffx-fsr2-api/shaders` from
https://github.com/GPUOpen-Effects/FidelityFX-FSR2 at tag v2.2.1
(1680d1edd5c034f88ebbbb793d8b88f8842cf804), fetched 2026-11-18, unmodified. `SHA256SUMS` lists
them. Only the passes the renderers run are here: the luminance pyramid, reconstruct and dilate,
depth clip, lock, accumulate and RCAS. Each pass comes as GLSL (`*_pass.glsl`) and HLSL
(`*_pass.hlsl`), with the headers they include.

The Vulkan renderer (`src/graphics/vulkan/temporal_upscale.cpp`) compiles the GLSL passes at
runtime with glslang. Its build embeds every file here (`src/graphics/CMakeLists.txt`), and the
compiler resolves `#include` against those embedded copies. The host side is written in
`src/graphics/temporal_upscale.cpp` from `ffx_fsr2.cpp` in the same release: constants, jitter
sequence, lookup tables and pass order.
