// By matas234 (TheSimpsonsGameRecomp fork).
// CPU version of the game's particle vertex shader (6F79F4AB2FC4F35E), which
// sub_82772CA8 draws as quad lists of 64-byte particle records.
#pragma once

#include <array>
#include <cstdint>

namespace simpsons::native {

// Vertex shader constants c0-c25 as the draw set them.
struct ParticleShaderConstants {
  std::array<std::array<float, 4>, 26> c{};
};

struct ParticleCorner {
  float view[3] = {};  // RenderWare view space, before the game's c4-c7 projection
  float uv[2] = {};
  float color[4] = {};
};

// The draw paths this transcription covers (the c10.z != 0 texture coordinate
// variant, ucode 70-76, is not transcribed).
bool ParticleConstantsSupported(const ParticleShaderConstants& constants);

// c25.x >= 0 selects pixel shader 3E6C0912CA954C51, which depth-tests the particle
// itself (ucode 55-62 pass it the screen position) and scales its colour by c25.x
// where it is behind geometry. Returns that scale, or a negative value.
inline float ParticleOccludedColorScale(const ParticleShaderConstants& constants) {
  return constants.c[25][0];
}

// record: the 16 big-endian-decoded dwords of one particle; corner: 0-3.
ParticleCorner EvaluateParticleCorner(const ParticleShaderConstants& constants,
                                      const std::array<uint32_t, 16>& record,
                                      uint32_t corner);

}  // namespace simpsons::native
