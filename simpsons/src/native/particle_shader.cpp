// By matas234 (TheSimpsonsGameRecomp fork).
// Line-for-line transcription of the particle vertex shader microcode. Register
// names follow the disassembly; the "ucode" comments give its instruction numbers.
#include "particle_shader.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace simpsons::native {
namespace {

using Vec = std::array<float, 4>;

// Literal constants the shader carries (c251-c255), read from the GPU register file.
constexpr Vec kC251 = {0.25f, 2.71828f, -0.00894028f, 0.159155f};
constexpr Vec kC252 = {0.0f, 1.0f, 6.28319f, 4.0f};
constexpr Vec kC253 = {-0.5f, -3.14159f, 0.5f, 0.109918f};
constexpr Vec kC254 = {0.5f, -3.0f, -2.0f, -0.5f};
constexpr float kC255X = 0.00784314f;

struct Registers {
  Vec r[10]{};
};

float AsFloat(uint32_t bits) {
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

void LoadInputs(const ParticleShaderConstants& k, const std::array<uint32_t, 16>& rec,
                uint32_t corner, Registers& s) {
  Vec* r = s.r;
  r[0] = {float(corner), 0.0f, 0.0f, 0.0f};
  r[0][2] = r[0][0] + kC254[1];  // ucode 9
  r[0][3] = r[0][0] + kC254[2];
  r[6] = {AsFloat(rec[0]), AsFloat(rec[1]), AsFloat(rec[2]), AsFloat(rec[3])};
  r[9] = {AsFloat(rec[4]), AsFloat(rec[5]), AsFloat(rec[6]), AsFloat(rec[7])};
  r[2] = {AsFloat(rec[10]), AsFloat(rec[9]), AsFloat(rec[8]), AsFloat(rec[11])};
  r[5] = {AsFloat(rec[12]), AsFloat(rec[13]), AsFloat(rec[14]), k.c[18][2] * kC254[0]};
  const uint32_t color = rec[15];
  r[3] = {float(color & 0xFFu) / 255.0f, float((color >> 8) & 0xFFu) / 255.0f,
          float((color >> 16) & 0xFFu) / 255.0f, float(color >> 24) / 255.0f};
}

// ucode 16-26: age-driven size, spin and fade terms.
void ComputeAgeTerms(const ParticleShaderConstants& k, Registers& s) {
  Vec* r = s.r;
  const auto& c = k.c;
  const float age = r[2][3];
  r[1][3] = age * c[19][2] + c[19][3];
  r[7] = {r[7][0], age * c[12][0], age * c[12][2], age * c[12][1]};
  r[4] = {r[2][0] * age, age * c[13][0], age * c[13][1], age * c[13][2]};
  r[1][1] = std::min(age, c[17][2]);
  r[1][0] = c[18][0] * age;
  r[0][1] = (r[5][3] * age + r[5][1]) * age + r[5][0];
  r[2][0] = -r[1][1] * c[17][3] + kC252[1];
  r[1][0] = std::min(r[1][0], kC251[1]);
  r[2][3] = kC251[2] * r[1][0];
  r[8] = {(r[9][2] - c[12][2]) * c[18][3], (r[9][0] - c[12][0]) * c[18][3],
          (r[9][1] - c[12][1]) * c[18][3], r[8][3]};
  r[0][1] = std::max(r[0][1], kC252[0]);
  r[2][0] = r[2][0] * r[9][3];
}

// ucode 27-35: colour curve, clamped and scaled to the output colour.
void ComputeColor(const ParticleShaderConstants& k, Registers& s) {
  Vec* r = s.r;
  const auto& c = k.c;
  r[9] = {r[4][0] + c[16][3], r[4][1] + c[16][0], r[4][2] + c[16][1],
          r[4][3] + c[16][2]};
  r[7][0] = r[2][0] * r[1][1];
  r[4] = {r[9][1] * r[3][0], r[9][2] * r[3][1], r[9][3] * r[3][2],
          std::min(r[9][0], r[1][3])};
  r[1][1] = r[0][1];
  for (int i = 0; i < 4; ++i) r[7][i] += r[6][(i == 0) ? 3 : (i == 1) ? 0 : (i == 2) ? 2 : 1];
  r[1][3] = r[5][2];
  for (int i = 0; i < 4; ++i) r[4][i] *= c[8][i];
  r[0][1] = r[7][0];
  const Vec swizzled = {r[4][3], r[4][0], r[4][1], r[4][2]};
  const Vec low = {c[14][3], c[14][0], c[14][1], c[14][2]};
  const Vec high = {c[15][3], c[15][0], c[15][1], c[15][2]};
  for (int i = 0; i < 4; ++i) r[4][i] = std::min(std::max(swizzled[i], low[i]), high[i]);
  r[4] = {r[4][1] * kC255X, r[4][2] * kC255X, r[4][3] * kC255X, r[4][0] * kC255X};
  r[2][0] = kC251[3] * r[0][1];
}

// ucode 33-43: rotation angle and which corner of the quad this vertex is.
void ComputeCorner(const ParticleShaderConstants& k, Registers& s) {
  Vec* r = s.r;
  const auto& c = k.c;
  r[2][0] += kC253[2];
  r[2][3] += kC253[3];
  r[0][1] = std::min(r[1][1], r[1][3]);
  r[1][1] = r[2][0] - std::floor(r[2][0]);
  const float scale = r[2][3] * r[1][0];
  const float angle = r[1][1] * kC252[2];
  r[1][3] = r[1][2] * kC252[3];
  r[1][2] = angle;
  r[1][1] = scale;
  r[3][0] = r[0][3] - r[1][3];
  r[3][2] = r[0][2] - r[1][3];
  r[3][1] = r[0][0] - r[1][3];
  r[6][1] = r[1][1] + kC253[0];
  r[6][2] = r[1][2] + kC253[1];
  r[0][2] = (r[3][0] == kC252[0]) ? 1.0f : 0.0f;
  r[5][0] = std::cos(r[6][2]);
  r[0][0] = (r[3][1] != kC252[0]) ? 1.0f : 0.0f;
  r[5][1] = std::sin(r[6][2]);
  if (r[3][0] == 0.0f) r[0][0] = kC252[1];
  const bool last = r[3][2] == 0.0f;
  r[2][0] = last ? kC252[1] : r[0][2];
  r[2][3] = last ? kC252[0] : r[0][0];
  r[0][0] = r[2][3] * kC254[2] + c[17][0];
  r[0][2] = r[2][0] * kC254[2] + c[17][1];
}

// ucode 44-54: rotated corner offset, then the camera-facing position.
void ComputeViewPosition(const ParticleShaderConstants& k, Registers& s) {
  Vec* r = s.r;
  const auto& c = k.c;
  r[6][0] = c[9][0] * r[0][1];
  r[9] = {r[0][0] * r[5][0], r[0][2] * r[5][0], r[0][0] * r[5][1], r[0][2] * r[5][1]};
  r[1][2] = r[9][2] + r[9][1];
  r[1][1] = r[9][0] - r[9][3];
  const Vec old6 = r[6];
  r[6][0] = old6[0] * r[1][1];
  r[6][1] = old6[0] * r[1][2];
  r[6][2] = old6[1] * r[1][0];
  const float stretch = r[6][2] + kC252[1];
  const Vec offset = {r[8][1] * stretch, r[8][0] * stretch, r[8][2] * stretch, 0.0f};
  r[7] = {offset[0] * r[1][0] + r[7][1], offset[1] * r[1][0] + r[7][2],
          offset[2] * r[1][0] + r[7][3], r[7][3]};
  Vec p{};
  for (int i = 0; i < 3; ++i) {
    const int col = (i == 0) ? 2 : (i == 1) ? 0 : 1;
    p[i] = r[7][1] * c[2][col] + r[7][2] * c[1][col] + r[7][0] * c[0][col];
  }
  r[0][0] = c[3][2] + p[0];
  r[0][1] = (p[2] + c[3][1]) + r[6][1];
  r[0][2] = (p[1] + c[3][0]) + r[6][0];
}

// ucode 63-68: texture coordinates, mirrored when the colour's alpha byte is set.
void ComputeTexCoords(const ParticleShaderConstants& k, Registers& s) {
  Vec* r = s.r;
  const auto& c = k.c;
  float sign = c[20][2];
  if (r[3][3] > 0.0f) {
    sign = -c[20][2];
    r[2][2] = -r[2][2];
  }
  const float u_offset = r[2][3] * sign;
  const float v_offset = c[20][3] * r[2][0];
  const float old_y = r[2][1];
  r[2][1] = u_offset + r[2][2];
  r[2][2] = v_offset + old_y;
}

}  // namespace

bool ParticleConstantsSupported(const ParticleShaderConstants& constants) {
  return constants.c[10][2] == 0.0f;
}

ParticleCorner EvaluateParticleCorner(const ParticleShaderConstants& constants,
                                      const std::array<uint32_t, 16>& record,
                                      uint32_t corner) {
  Registers s;
  LoadInputs(constants, record, corner, s);
  ComputeAgeTerms(constants, s);
  ComputeColor(constants, s);
  ComputeCorner(constants, s);
  ComputeViewPosition(constants, s);
  ComputeTexCoords(constants, s);
  ParticleCorner out;
  // The game's projection takes r0.z as view x, r0.y as y and r0.x as depth.
  out.view[0] = s.r[0][2];
  out.view[1] = s.r[0][1];
  out.view[2] = s.r[0][0];
  out.uv[0] = s.r[2][1];
  out.uv[1] = s.r[2][2];
  for (int i = 0; i < 4; ++i) out.color[i] = s.r[4][i];
  return out;
}

}  // namespace simpsons::native
