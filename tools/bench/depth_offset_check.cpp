// Checks that depth offsets keep layers apart at every distance, and that the
// color pass over the triangles of a depth pass isn't lost to rounding.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>

using namespace rex::graphics;

namespace {

void Check(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAILED: %s\n", what);
    std::exit(1);
  }
}

struct Draw {
  bool reverse = true;           // Depth is 1 - z, like in the game.
  bool allow_reverse_z = false;  // True on Vulkan.
  bool write = true;
  bool color = true;
  float offset = 0.0f;
  float viewport_scale = 1.0f;
  xenos::CompareFunction zfunc = xenos::CompareFunction::kGreaterEqual;
};

draw_util::ViewportInfo Setup(const Draw& draw, bool apply) {
  auto regs = std::make_unique<RegisterFile>();
  auto set = [&](uint32_t index, uint32_t value) { regs->values[index] = value; };
  auto setf = [&](uint32_t index, float value) { std::memcpy(&regs->values[index], &value, 4); };
  reg::PA_CL_VTE_CNTL vte = {};
  vte.vport_x_scale_ena = vte.vport_x_offset_ena = 1;
  vte.vport_y_scale_ena = vte.vport_y_offset_ena = 1;
  vte.vport_z_scale_ena = vte.vport_z_offset_ena = 1;
  set(XE_GPU_REG_PA_CL_VTE_CNTL, vte.value);
  reg::PA_CL_CLIP_CNTL clip = {};
  clip.dx_clip_space_def = 1;
  set(XE_GPU_REG_PA_CL_CLIP_CNTL, clip.value);
  setf(XE_GPU_REG_PA_CL_VPORT_XSCALE, 640.0f);
  setf(XE_GPU_REG_PA_CL_VPORT_XOFFSET, 640.0f);
  setf(XE_GPU_REG_PA_CL_VPORT_YSCALE, -360.0f);
  setf(XE_GPU_REG_PA_CL_VPORT_YOFFSET, 360.0f);
  setf(XE_GPU_REG_PA_CL_VPORT_ZSCALE, draw.reverse ? -draw.viewport_scale : draw.viewport_scale);
  setf(XE_GPU_REG_PA_CL_VPORT_ZOFFSET, draw.reverse ? draw.viewport_scale : 0.0f);
  reg::RB_DEPTH_INFO depth_info = {};
  depth_info.depth_format = xenos::DepthRenderTargetFormat::kD24FS8;
  set(XE_GPU_REG_RB_DEPTH_INFO, depth_info.value);
  reg::PA_SU_SC_MODE_CNTL mode = {};
  mode.poly_offset_front_enable = mode.poly_offset_back_enable = draw.offset != 0.0f;
  set(XE_GPU_REG_PA_SU_SC_MODE_CNTL, mode.value);
  setf(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET, draw.offset);
  setf(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET, draw.offset);
  reg::RB_DEPTHCONTROL depth = {};
  depth.z_enable = 1;
  depth.z_write_enable = draw.write;
  depth.zfunc = draw.zfunc;
  draw_util::ViewportInfo info;
  draw_util::GetHostViewportInfo(*regs, 1, 1, !draw.allow_reverse_z, 16384, 16384,
                                 draw.allow_reverse_z, depth, false, true, false, info);
  if (apply)
    draw_util::ApplyHostDepthOffset(*regs, true, depth, draw.color ? 15 : 0, info);
  return info;
}

// What the vertex shader and the host do. Negative if it gets clipped.
float Depth(const draw_util::ViewportInfo& info, float z, float w) {
  float clip = z * info.ndc_scale[2] + info.ndc_offset[2] * w;
  float ndc = clip / w;
  if (ndc < 0.0f || ndc > 1.0f)
    return -1.0f;
  return info.z_min + ndc * (info.z_max - info.z_min);
}

constexpr float kNear = 0.1f, kFar = 2000.0f;
float ClipZ(float distance) { return (distance - kNear) * (kFar / (kFar - kNear)); }

}  // namespace

int main() {
  for (bool allow_reverse_z : {false, true}) {
    for (bool reverse : {true, false}) {
      Draw base;
      base.allow_reverse_z = allow_reverse_z;
      base.reverse = reverse;
      base.zfunc =
          reverse ? xenos::CompareFunction::kGreaterEqual : xenos::CompareFunction::kLessEqual;
      const float sign = reverse ? 1.0f : -1.0f;  // Towards the viewer.
      for (float viewport_scale : {1.0f, 0.25f}) {
        base.viewport_scale = viewport_scale;
        const auto ground = Setup(base, false);
        // The offset has the size that the game has set at any distance.
        for (float offset : {2.5e-5f, -0.0009f, -0.016f}) {
          Draw decal = base;
          decal.write = false;
          decal.offset = offset * sign;
          const auto info = Setup(decal, true);
          for (float distance : {0.5f, 5.0f, 50.0f, 400.0f}) {
            float z = ClipZ(distance);
            float before = Depth(ground, z, distance), after = Depth(info, z, distance);
            // Behind the far plane, which is what an empty depth buffer has.
            if (after < 0.0f) {
              Check(offset < 0.0f, "an offset towards the viewer must not hide anything");
              continue;
            }
            float moved = (after - before) * 2.0f;  // The host has 0...2 in 0...1.
            Check(std::abs(moved - offset * sign) < 3e-7f, "an offset must not depend on distance");
          }
        }
        // The depth pass moves back, but not past the far plane.
        Draw depth_pass = base;
        depth_pass.color = false;
        const auto info = Setup(depth_pass, true);
        for (float distance : {kNear, 1.0f, 10.0f, 100.0f, 1500.0f}) {
          float z = ClipZ(distance);
          float before = Depth(ground, z, distance), after = Depth(info, z, distance);
          Check(after >= 0.0f && (reverse ? after < before : after > before),
                "a depth pass must move back a little");
          // How far back that is in the world.
          float clip_distance = [&] {
            float low = distance, high = distance * 1.1f;
            for (int i = 0; i < 40; ++i) {
              float middle = (low + high) * 0.5f;
              float depth = Depth(ground, ClipZ(middle), middle);
              ((reverse ? depth > after : depth < after) ? low : high) = middle;
            }
            return low;
          }();
          Check(clip_distance - distance < 0.002f * distance + 2e-5f * distance * distance,
                "a depth pass must not move far");
        }
      }
      base.viewport_scale = 1.0f;

      // A depth pass, then the color pass, with shaders that multiply the same
      // position by the same matrix in a different order.
      Draw depth_pass = base;
      depth_pass.color = false;
      int lost[2] = {}, count = 0;
      for (int applied = 0; applied < 2; ++applied) {
        const auto first = Setup(depth_pass, applied), second = Setup(base, applied);
        if (applied) {
          const auto plain = Setup(base, false);
          Check(!std::memcmp(&plain, &second, sizeof(plain)), "a color pass must not move");
        }
        std::srand(1);
        count = 0;
        auto random = [](float low, float high) {
          return low + (high - low) * float(std::rand()) / float(RAND_MAX);
        };
        for (int view = 0; view < 400; ++view) {
          float yaw = random(0.0f, 6.28f), pitch = random(-1.2f, 0.3f);
          const float axis[3] = {std::sin(yaw) * std::cos(pitch), std::sin(pitch),
                                 std::cos(yaw) * std::cos(pitch)};
          const float eye[3] = {random(-500, 500), random(-50, 50), random(-500, 500)};
          const float k = kFar / (kFar - kNear);
          const float along = -(axis[0] * eye[0] + axis[1] * eye[1] + axis[2] * eye[2]);
          const float w_row[4] = {axis[0], axis[1], axis[2], along};
          const float z_row[4] = {axis[0] * k, axis[1] * k, axis[2] * k, (along - kNear) * k};
          for (int i = 0; i < 500; ++i) {
            const float distance = std::exp(random(std::log(0.3f), std::log(400.0f)));
            const float side[3] = {random(-0.5f, 0.5f), random(-0.3f, 0.3f), random(-0.5f, 0.5f)};
            float v[3];
            for (int j = 0; j < 3; ++j)
              v[j] = eye[j] + (axis[j] + side[j]) * distance;
            auto one = [&](const float* row) {  // Separate multiplications and additions.
              volatile float x = row[0] * v[0], y = row[1] * v[1], z = row[2] * v[2];
              volatile float sum = x + y;
              sum = sum + z;
              return float(sum + row[3]);
            };
            auto other = [&](const float* row) {  // Fused, starting with the translation.
              return std::fma(row[0], v[0], std::fma(row[1], v[1], std::fma(row[2], v[2], row[3])));
            };
            if (one(w_row) < kNear * 1.5f)
              continue;
            ++count;
            float a = Depth(first, one(z_row), one(w_row));
            float b = Depth(second, other(z_row), other(w_row));
            lost[applied] += reverse ? b < a : b > a;
          }
        }
      }
      std::printf("%s%s: the color pass loses %d of %d points, now %d\n",
                  reverse ? "reversed depth" : "normal depth", allow_reverse_z ? ", Vulkan" : "",
                  lost[0], count, lost[1]);
      Check(lost[0] > count / 10, "rounding must matter in this test");
      Check(!lost[1], "a second pass must not be lost to rounding");

      // Everything else stays exactly as it was.
      for (auto zfunc : {xenos::CompareFunction::kAlways, xenos::CompareFunction::kEqual}) {
        Draw draw = depth_pass;
        draw.zfunc = zfunc;
        const auto before = Setup(draw, false), after = Setup(draw, true);
        Check(!std::memcmp(&before, &after, sizeof(before)), "other depth tests must not move");
      }
    }
  }
  std::puts("Depth offsets passed");
  return 0;
}
