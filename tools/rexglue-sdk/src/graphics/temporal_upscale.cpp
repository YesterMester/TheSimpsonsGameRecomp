/**
 * Temporal upscaling (temporal_upscale.h): options, the jitter sequence, the
 * camera matrices and FSR 2's host-side constants, the same for every
 * renderer. The FSR 2 parts follow ffx_fsr2.cpp of FSR 2.2.1 (thirdparty/fsr2).
 */

#include <rex/graphics/temporal_upscale.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/fsr2_sources.h>

#include "thirdparty/fsr2/ffx_fsr2_maximum_bias.h"

REXCVAR_DEFINE_STRING(temporal_upscaling, "off", "GPU",
                      "Temporal anti-aliasing and upscaling of the 3D scene: off, or fsr2 "
                      "(AMD FidelityFX Super Resolution 2 with the game's depth and exact "
                      "camera motion vectors; the HUD is drawn over it unchanged)")
    .allowed({"off", "fsr2"});
REXCVAR_DEFINE_STRING(temporal_upscaling_quality, "native", "GPU",
                      "Output size of temporal upscaling as a multiple of the rendering "
                      "resolution: native (1x, anti-aliasing only), quality (1.5x), balanced "
                      "(1.7x), performance (2x) or ultra_performance (3x)")
    .allowed({"native", "quality", "balanced", "performance", "ultra_performance"});
REXCVAR_DEFINE_DOUBLE(temporal_upscaling_sharpness, 0.5, "GPU",
                      "Sharpening after temporal upscaling (RCAS), 0 (none) to 1 (the most)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_INT32(temporal_upscaling_debug, 0, "GPU/Debug",
                     "Temporal upscaling debug view: 0 off, 1 motion vectors, 2 HUD mask, "
                     "3 depth, 4 no jitter, 5 no history")
    .range(0, 5);

namespace rex::graphics::temporal_upscale {

Mode GetMode() {
  return REXCVAR_GET(temporal_upscaling) == "fsr2" ? Mode::kFsr2 : Mode::kOff;
}

float GetOutputRatio() {
  const std::string& quality = REXCVAR_GET(temporal_upscaling_quality);
  if (quality == "quality") {
    return 1.5f;
  }
  if (quality == "balanced") {
    return 1.7f;
  }
  if (quality == "performance") {
    return 2.0f;
  }
  if (quality == "ultra_performance") {
    return 3.0f;
  }
  return 1.0f;
}

float GetSharpness() {
  return float(std::clamp(REXCVAR_GET(temporal_upscaling_sharpness), 0.0, 1.0));
}

int32_t GetDebugView() { return REXCVAR_GET(temporal_upscaling_debug); }

namespace {

float Halton(int32_t index, int32_t base) {
  float f = 1.0f, result = 0.0f;
  for (int32_t current_index = index; current_index > 0;) {
    f /= float(base);
    result = result + f * float(current_index % base);
    current_index = int32_t(std::floor(float(current_index) / float(base)));
  }
  return result;
}

// Rows, double precision.
void Multiply(const double a[16], const double b[16], double out[16]) {
  double result[16];
  for (uint32_t r = 0; r < 4; ++r) {
    for (uint32_t c = 0; c < 4; ++c) {
      double sum = 0.0;
      for (uint32_t k = 0; k < 4; ++k) {
        sum += a[r * 4 + k] * b[k * 4 + c];
      }
      result[r * 4 + c] = sum;
    }
  }
  std::memcpy(out, result, sizeof(result));
}

bool Invert(const double m[16], double out[16]) {
  double inv[16];
  inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] +
           m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] -
           m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] +
           m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] -
            m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] -
           m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] +
           m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] -
           m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] +
            m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] +
           m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] -
           m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] +
            m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] -
            m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] -
           m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] +
           m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] -
            m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] +
            m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
  if (!std::isfinite(det) || std::abs(det) < 1e-30) {
    return false;
  }
  for (uint32_t i = 0; i < 16; ++i) {
    out[i] = inv[i] / det;
  }
  return true;
}

double Length3(const double* row) {
  return std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);
}

// The camera position (where clip x, y and w are 0) and its forward direction
// (the w row).
bool GetCameraPose(const double vp[16], double position_out[3], double forward_out[3]) {
  // Solve rows 0, 1, 3 . (p, 1) = 0 (Cramer's rule).
  const double* r0 = vp;
  const double* r1 = vp + 4;
  const double* r3 = vp + 12;
  const double det = r0[0] * (r1[1] * r3[2] - r1[2] * r3[1]) -
                     r0[1] * (r1[0] * r3[2] - r1[2] * r3[0]) +
                     r0[2] * (r1[0] * r3[1] - r1[1] * r3[0]);
  if (std::abs(det) < 1e-30) {
    return false;
  }
  const double b[3] = {-r0[3], -r1[3], -r3[3]};
  position_out[0] = (b[0] * (r1[1] * r3[2] - r1[2] * r3[1]) -
                     r0[1] * (b[1] * r3[2] - r1[2] * b[2]) +
                     r0[2] * (b[1] * r3[1] - r1[1] * b[2])) /
                    det;
  position_out[1] = (r0[0] * (b[1] * r3[2] - r1[2] * b[2]) -
                     b[0] * (r1[0] * r3[2] - r1[2] * r3[0]) +
                     r0[2] * (r1[0] * b[2] - b[1] * r3[0])) /
                    det;
  position_out[2] = (r0[0] * (r1[1] * b[2] - b[1] * r3[1]) -
                     r0[1] * (r1[0] * b[2] - b[1] * r3[0]) +
                     b[0] * (r1[0] * r3[1] - r1[1] * r3[0])) /
                    det;
  const double length = Length3(r3);
  if (length <= 0.0) {
    return false;
  }
  for (uint32_t i = 0; i < 3; ++i) {
    forward_out[i] = r3[i] / length;
  }
  return true;
}

void ViewportMatrix(const Camera& camera, double out[16]) {
  std::memset(out, 0, sizeof(double) * 16);
  for (uint32_t i = 0; i < 3; ++i) {
    out[i * 4 + i] = camera.viewport_scale[i];
    out[i * 4 + 3] = camera.viewport_offset[i];
  }
  out[15] = 1.0;
}

}  // namespace

int32_t GetJitterPhaseCount(uint32_t render_width, uint32_t display_width) {
  const float base_phase_count = 8.0f;
  return std::max(
      int32_t(base_phase_count * std::pow(float(display_width) / float(render_width), 2.0f)), 1);
}

void GetJitterOffset(int32_t index, int32_t phase_count, float& x_out, float& y_out) {
  phase_count = std::max(phase_count, 1);
  x_out = Halton((index % phase_count) + 1, 2) - 0.5f;
  y_out = Halton((index % phase_count) + 1, 3) - 0.5f;
}

bool ViewProjectionFromDraw(const float clip_rows[16], const float world_rows[12],
                            double view_projection_out[16]) {
  double clip[16], world[16];
  for (uint32_t i = 0; i < 16; ++i) {
    clip[i] = clip_rows[i];
    world[i] = i < 12 ? world_rows[i] : (i == 15 ? 1.0 : 0.0);
  }
  double world_inverse[16];
  if (!Invert(world, world_inverse)) {
    return false;
  }
  Multiply(clip, world_inverse, view_projection_out);
  for (uint32_t i = 0; i < 16; ++i) {
    if (!std::isfinite(view_projection_out[i])) {
      return false;
    }
  }
  // A camera's forward row has the scale of the world (no projection divides
  // by a scaled w): reject anything else, such as a draw whose "world" rows are
  // something else.
  const double forward_length = Length3(view_projection_out + 12);
  return forward_length > 0.5 && forward_length < 2.0;
}

bool SameViewProjection(const double a[16], const double b[16]) {
  double scale = 0.0, difference = 0.0;
  for (uint32_t i = 0; i < 16; ++i) {
    scale = std::max(scale, std::abs(a[i]));
    difference = std::max(difference, std::abs(a[i] - b[i]));
  }
  return difference <= scale * 1e-4;
}

bool IsCameraCut(const Camera& current, const Camera& previous) {
  if (!current.valid || !previous.valid) {
    return true;
  }
  double position[2][3], forward[2][3];
  if (!GetCameraPose(current.view_projection, position[0], forward[0]) ||
      !GetCameraPose(previous.view_projection, position[1], forward[1])) {
    return true;
  }
  const double cos_angle = forward[0][0] * forward[1][0] + forward[0][1] * forward[1][1] +
                           forward[0][2] * forward[1][2];
  const double dx = position[0][0] - position[1][0];
  const double dy = position[0][1] - position[1][1];
  const double dz = position[0][2] - position[1][2];
  // More than 30 degrees or 5 units (metres in this game) between two frames.
  return cos_angle < 0.866 || dx * dx + dy * dy + dz * dz > 25.0;
}

bool BuildReprojection(const Camera& current, const Camera& previous, float matrix_out[16]) {
  if (!current.valid || !previous.valid) {
    return false;
  }
  // (x, y, depth, 1) = V * VP_current * world / w, so
  // M = V * VP_previous * VP_current^-1 * V^-1.
  double viewport[16], viewport_inverse[16];
  ViewportMatrix(current, viewport);
  if (!Invert(viewport, viewport_inverse)) {
    return false;
  }
  double current_inverse[16];
  if (!Invert(current.view_projection, current_inverse)) {
    return false;
  }
  double m[16];
  Multiply(viewport, previous.view_projection, m);
  Multiply(m, current_inverse, m);
  Multiply(m, viewport_inverse, m);
  for (uint32_t i = 0; i < 16; ++i) {
    if (!std::isfinite(m[i])) {
      return false;
    }
    matrix_out[i] = float(m[i]);
  }
  return true;
}

Lens GetLens(const Camera& camera, uint32_t width, uint32_t height) {
  Lens lens;
  // Defaults for a missing camera: a 60 degree horizontal field of view and
  // the game's reversed infinite depth with a near plane at 0.1.
  lens.device_to_view_depth[0] = -FLT_EPSILON;
  lens.device_to_view_depth[1] = 0.1f;
  lens.inverted_depth = true;
  lens.tan_half_fov_horizontal = 0.577f;
  const float aspect = height ? float(width) / float(height) : 16.0f / 9.0f;
  lens.device_to_view_depth[2] = lens.tan_half_fov_horizontal;
  lens.device_to_view_depth[3] = lens.tan_half_fov_horizontal / aspect;
  if (!camera.valid) {
    return lens;
  }
  const double* vp = camera.view_projection;
  const double forward_length = Length3(vp + 12);
  const double x_length = Length3(vp);
  const double y_length = Length3(vp + 4);
  if (forward_length <= 0.0 || x_length <= 0.0 || y_length <= 0.0) {
    return lens;
  }
  // z = alpha * w + beta, device depth = scale * z / w + offset = A + B / w.
  const double alpha =
      (vp[8] * vp[12] + vp[9] * vp[13] + vp[10] * vp[14]) / (forward_length * forward_length);
  const double beta = vp[11] - alpha * vp[15];
  const double a = double(camera.viewport_scale[2]) * alpha + double(camera.viewport_offset[2]);
  const double b = double(camera.viewport_scale[2]) * beta / forward_length;
  if (b == 0.0) {
    return lens;
  }
  lens.inverted_depth = b > 0.0;
  // View depth = B / (device depth - A), kept finite at the far plane.
  lens.device_to_view_depth[0] = float(a + (lens.inverted_depth ? -FLT_EPSILON : FLT_EPSILON));
  lens.device_to_view_depth[1] = float(b);
  // FSR 2's 1 / a and 1 / b of the projection.
  lens.device_to_view_depth[2] = float(forward_length / x_length);
  lens.device_to_view_depth[3] = float(forward_length / y_length);
  lens.tan_half_fov_horizontal = lens.device_to_view_depth[2];
  return lens;
}

void SetupFsr2Spd(uint32_t render_width, uint32_t render_height, Fsr2SpdConstants& constants_out,
                  uint32_t& dispatch_x_out, uint32_t& dispatch_y_out) {
  // SpdSetup with rectInfo = (0, 0, width, height) and mips = -1.
  const uint32_t rect[4] = {0, 0, render_width, render_height};
  constants_out.work_group_offset[0] = rect[0] / 64;
  constants_out.work_group_offset[1] = rect[1] / 64;
  const uint32_t end_index_x = (rect[0] + rect[2] - 1) / 64;
  const uint32_t end_index_y = (rect[1] + rect[3] - 1) / 64;
  dispatch_x_out = end_index_x + 1 - constants_out.work_group_offset[0];
  dispatch_y_out = end_index_y + 1 - constants_out.work_group_offset[1];
  constants_out.num_work_groups = dispatch_x_out * dispatch_y_out;
  const uint32_t resolution = std::max(rect[2], rect[3]);
  constants_out.mips =
      uint32_t(std::min(std::floor(std::log2(float(resolution))), 12.0f));
  constants_out.render_size[0] = render_width;
  constants_out.render_size[1] = render_height;
}

namespace {
uint16_t FloatToHalf(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  const uint32_t sign = (bits >> 16) & 0x8000;
  int32_t exponent = int32_t((bits >> 23) & 0xFF) - 127 + 15;
  uint32_t mantissa = bits & 0x7FFFFF;
  if (exponent <= 0) {
    return uint16_t(sign);
  }
  if (exponent >= 31) {
    return uint16_t(sign | 0x7C00);
  }
  // Round to nearest.
  mantissa += 0x1000;
  if (mantissa & 0x800000) {
    mantissa = 0;
    if (++exponent >= 31) {
      return uint16_t(sign | 0x7C00);
    }
  }
  return uint16_t(sign | (uint32_t(exponent) << 10) | (mantissa >> 13));
}
}  // namespace

void SetupFsr2Rcas(float sharpness, Fsr2RcasConstants& constants_out) {
  // ffxFsr2ContextDispatch: sharpness 0...1 to stops 2...0, then FsrRcasCon.
  float stops = -2.0f * sharpness + 2.0f;
  const float linear = std::exp2(-stops);
  std::memcpy(&constants_out.rcas_config[0], &linear, sizeof(linear));
  const uint32_t half = FloatToHalf(linear);
  constants_out.rcas_config[1] = half | (half << 16);
  constants_out.rcas_config[2] = 0;
  constants_out.rcas_config[3] = 0;
}

void GetFsr2LanczosLut(int16_t out[kFsr2LanczosLutWidth]) {
  constexpr float kPi = 3.141592653589793f;
  for (uint32_t i = 0; i < kFsr2LanczosLutWidth; ++i) {
    const float x = 2.0f * float(i) / float(kFsr2LanczosLutWidth - 1);
    const float y = std::abs(x) < FLT_EPSILON
                        ? 1.0f
                        : (std::sin(kPi * x) / (kPi * x)) *
                              (std::sin(0.5f * kPi * x) / (0.5f * kPi * x));
    out[i] = int16_t(std::round(y * 32767.0f));
  }
}

void GetFsr2MaximumBiasLut(int16_t out[kFsr2MaximumBiasLutSize * kFsr2MaximumBiasLutSize]) {
  static_assert(FFX_FSR2_MAXIMUM_BIAS_TEXTURE_WIDTH == kFsr2MaximumBiasLutSize);
  static_assert(FFX_FSR2_MAXIMUM_BIAS_TEXTURE_HEIGHT == kFsr2MaximumBiasLutSize);
  for (uint32_t i = 0; i < kFsr2MaximumBiasLutSize * kFsr2MaximumBiasLutSize; ++i) {
    out[i] = int16_t(std::round(ffxFsr2MaximumBias[i] / 2.0f * 32767.0f));
  }
}

std::string_view GetFsr2SourceFile(std::string_view name) {
  for (const auto& file : kFsr2Source) {
    if (name == file.name) {
      return file.text;
    }
  }
  return {};
}

}  // namespace rex::graphics::temporal_upscale
