# FSR 1

AMD FidelityFX Super Resolution 1.0 (MIT licence, `LICENSE.txt`): EASU, edge-adaptive spatial
upsampling, and RCAS, robust contrast-adaptive sharpening.

Copies of `ffx-fsr/ffx_a.h` and `ffx-fsr/ffx_fsr1.h` from
https://github.com/GPUOpen-Effects/FidelityFX-FSR (master, commit a21ffb8f6c13233ba336352bdff293894c706575),
fetched 2026-11-16, unmodified; `LICENSE.txt` is the repository's `license.txt`. `SHA256SUMS`
lists them.

The Vulkan story video upscaling (`src/graphics/vulkan/video_upscale.cpp`) compiles them as GLSL
compute shaders at runtime (`A_GPU`, `A_GLSL`, the 32-bit `FSR_EASU_F` and `FSR_RCAS_F` paths);
its build embeds their text (`src/graphics/CMakeLists.txt`).
