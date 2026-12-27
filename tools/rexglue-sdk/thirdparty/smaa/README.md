# SMAA

Enhanced Subpixel Morphological Antialiasing by Jorge Jimenez, Jose I. Echevarria,
Belen Masia, Fernando Navarro and Diego Gutierrez (MIT licence, `LICENSE.txt`).

Copies of `SMAA.hlsl`, `Textures/AreaTex.h` and `Textures/SearchTex.h` from
https://github.com/iryoku/smaa (master), fetched 2026-11-15, unmodified except that their
line endings are LF; `SHA256SUMS` lists them.

The Vulkan swap pass (`src/graphics/vulkan/swap_smaa.cpp`) compiles `SMAA.hlsl` as GLSL
compute shaders at runtime (`SMAA_GLSL_4`); its build embeds the file's text
(`src/graphics/CMakeLists.txt`).
