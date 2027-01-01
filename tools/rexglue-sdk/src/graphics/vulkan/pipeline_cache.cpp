/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/string.h>
#include <rex/math.h>
#include <rex/thread.h>
#include <rex/memory.h>
#include <rex/perf/counter.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/pipeline_util.h>
#include <rex/graphics/pipeline/shader/spirv.h>
#include <rex/graphics/pipeline/shader/spirv_builder.h>
#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/pipeline_cache.h>
#include <rex/graphics/shader_storage.h>
#include <rex/graphics/shader_warmup.h>
#include <rex/graphics/translator_hash.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/types.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_BOOL(gpu_log_pipeline_state, false, "GPU/Vulkan",
                    "Log the state of every graphics pipeline created (diagnostic)");

REXCVAR_DEFINE_BOOL(texture_fetch_fast_path, true, "GPU/Vulkan",
                    "Translate pixel shaders whose textures are all unsigned without the "
                    "per-component signedness handling, so their texture fetches can overlap, "
                    "and those whose textures all have one mip level, no anisotropic filtering "
                    "and the same magnification and minification filter sampling level 0 "
                    "without gradients (both give the same results)");

REXCVAR_DEFINE_INT32(
    vulkan_pipeline_creation_threads, -1, "GPU/Vulkan",
    "Number of pipeline creation threads for Vulkan async pipeline creation (-1 for auto)")
    .range(-1, 32)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

// Answers "is ahead-of-time shader conversion tractable" -- the translator
// specializes each shader on a modification key, so what matters is not how
// many shaders the game has but how many VARIANTS it actually instantiates.
// The pipeline map already holds exactly that pairing, so dumping it at
// shutdown is authoritative, unlike parsing the on-disk cache (whose record
// layout is compiler-ABI dependent) or dump_shaders (which on Vulkan never
// records the modification at all).
REXCVAR_DEFINE_STRING(shader_inventory_csv, "", "GPU",
                      "Path to write the (shader, specialization) inventory to at exit "
                      "(empty = disabled). Diagnostic.");

// The full-state companion to shader_inventory_csv: every unique pipeline the
// session instantiated, with the complete fixed-function state - blending,
// depth/stencil, rasterization, topology, and the render pass formats. One
// JSON object per line. This is the ground truth a native (non-emulated)
// renderer replays its pipelines from, so it captures what the game actually
// sets rather than what a harness assumes.
// The native renderer's ahead-of-time shader directory: when set, shader
// translations are loaded as precompiled SPIR-V modules from
// <dir>/<ucode_hash>_<vs|ps>_<modification>.spv instead of running the
// microcode translator at draw time (native replacement shaders, built by
// tools/native-renderer/native_shaders/build_native_shaders.py); anything
// missing falls back to the runtime translator transparently. Empty uses the
// native_shaders folder next to the executable, where release packages put it.
REXCVAR_DECLARE(bool, native_vertex_buffers);

REXCVAR_DEFINE_STRING(aot_shader_path, "", "GPU",
                      "Directory of ahead-of-time compiled shader modules (empty = the "
                      "native_shaders folder next to the executable if there is one, otherwise "
                      "translate at runtime).");

REXCVAR_DEFINE_STRING(aot_export_path, "", "GPU",
                      "Write every shader translated at runtime to this directory as an "
                      "ahead-of-time shader set in the format aot_shader_path serves "
                      "(<hash>_<vs|ps>_<modification>.spv and <hash>_<vs|ps>.bind, in "
                      "scale<X>x<Y> for other draw resolution scales), to build a complete set "
                      "from the shader storage or from play");

REXCVAR_DEFINE_BOOL(aot_export_storage, false, "GPU/Vulkan",
                    "With aot_export_path, bake common modifications of stored shaders even "
                    "when no recorded pipeline references them (offline tool)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(vulkan_pipeline_warmup, !REX_PLATFORM_ANDROID, "GPU/Vulkan",
                    "Prepare the packaged Vulkan pipelines before play without compiling every "
                    "shader variant")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(shader_precompile, REX_PLATFORM_ANDROID, "GPU/Vulkan",
                    "Prepare known shader variants and pipeline states for this device before "
                    "the game starts, retaining compatible translations for later launches")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(aot_export_modifications, "", "GPU/Vulkan",
                      "With aot_export_storage, also translate the hash, stage and hexadecimal "
                      "modification triples in this file (offline tool)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(pipeline_inventory_json, "", "GPU",
                      "Path to write the full pipeline state inventory to at exit "
                      "(empty = disabled). Diagnostic.");

REXCVAR_DEFINE_BOOL(vulkan_tessellation_wireframe, false, "GPU/Vulkan",
                    "Render tessellation as wireframe")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics::vulkan {

namespace {

constexpr std::string_view kPlaceholderPixelShaderSource = R"(#version 460
layout(location = 0) out vec4 oC0;
void main() {
  // Avoid full-screen black flashes while async pipelines are warming up.
  discard;
}
)";

constexpr bool IsTriangleDomainHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainCPIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
}

constexpr bool IsQuadDomainHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainCPIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainPatchIndexed;
}

constexpr bool IsPatchIndexedHostVertexShaderType(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  return host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed ||
         host_vertex_shader_type == Shader::HostVertexShaderType::kQuadDomainPatchIndexed;
}

std::string GetTessellationSystemConstantsBlockGlsl() {
  std::string source;
  source += "layout(set = 0, binding = 0, std140) uniform XeSystemConstants {\n";
  source += fmt::format("  layout(offset = {}) uint xe_vertex_index_endian;\n",
                        offsetof(SpirvShaderTranslator::SystemConstants, vertex_index_endian));
  source += fmt::format("  layout(offset = {}) int xe_vertex_base_index;\n",
                        offsetof(SpirvShaderTranslator::SystemConstants, vertex_base_index));
  source += fmt::format("  layout(offset = {}) uint xe_vertex_index_min;\n",
                        offsetof(SpirvShaderTranslator::SystemConstants, vertex_index_min));
  source += fmt::format("  layout(offset = {}) uint xe_vertex_index_max;\n",
                        offsetof(SpirvShaderTranslator::SystemConstants, vertex_index_max));
  source +=
      fmt::format("  layout(offset = {}) float xe_tessellation_factor_range_min;\n",
                  offsetof(SpirvShaderTranslator::SystemConstants, tessellation_factor_range_min));
  source +=
      fmt::format("  layout(offset = {}) float xe_tessellation_factor_range_max;\n",
                  offsetof(SpirvShaderTranslator::SystemConstants, tessellation_factor_range_max));
  source += "} xe_system_cbuffer;\n";
  return source;
}

std::string GetTessellationIndexedVertexShaderGlsl() {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGlsl();
  source += R"(
layout(location = 0) out float xe_out_value;

uint xe_swap_8_in_16(uint value) {
  return ((value << 8u) & 0xFF00FF00u) | ((value >> 8u) & 0x00FF00FFu);
}

uint xe_swap_16_in_32(uint value) {
  return ((value & 0x0000FFFFu) << 16u) | (value >> 16u);
}

void main() {
  uint value = uint(gl_VertexIndex);
  uint endian = xe_system_cbuffer.xe_vertex_index_endian;
  if (endian == 1u || endian == 2u || endian == 3u) {
    value = xe_swap_8_in_16(value);
  }
  if (endian == 2u || endian == 3u) {
    value = xe_swap_16_in_32(value);
  }
  value = uint(int(value) + xe_system_cbuffer.xe_vertex_base_index);
  value &= 0x00FFFFFFu;
  value = max(value, xe_system_cbuffer.xe_vertex_index_min);
  value = min(value, xe_system_cbuffer.xe_vertex_index_max);
  xe_out_value = float(value);
}
)";
  return source;
}

std::string GetTessellationAdaptiveVertexShaderGlsl() {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGlsl();
  source += R"(
layout(location = 0) out float xe_out_value;

uint xe_swap_8_in_16(uint value) {
  return ((value << 8u) & 0xFF00FF00u) | ((value >> 8u) & 0x00FF00FFu);
}

uint xe_swap_16_in_32(uint value) {
  return ((value & 0x0000FFFFu) << 16u) | (value >> 16u);
}

void main() {
  uint value = uint(gl_VertexIndex);
  uint endian = xe_system_cbuffer.xe_vertex_index_endian;
  if (endian == 1u || endian == 2u || endian == 3u) {
    value = xe_swap_8_in_16(value);
  }
  if (endian == 2u || endian == 3u) {
    value = xe_swap_16_in_32(value);
  }
  float tessellation_factor = float(value) + 1.0;
  tessellation_factor = max(
      tessellation_factor, xe_system_cbuffer.xe_tessellation_factor_range_min);
  tessellation_factor = min(
      tessellation_factor, xe_system_cbuffer.xe_tessellation_factor_range_max);
  xe_out_value = tessellation_factor;
}
)";
  return source;
}

std::string GetTessellationControlShaderGlsl(Shader::HostVertexShaderType host_vertex_shader_type,
                                             xenos::TessellationMode tessellation_mode,
                                             uint32_t input_control_points,
                                             uint32_t output_control_points) {
  std::string source;
  source += "#version 450\n";
  source += GetTessellationSystemConstantsBlockGlsl();
  source += "layout(location = 0) in float xe_input_value[];\n";
  source += "layout(location = 0) patch out vec4 xe_out_patch_control_point_indices;\n";
  // In GLSL, primitive mode / spacing / winding are TES layout qualifiers.
  // TCS only supports `layout(vertices = N) out`.
  source += fmt::format("layout(vertices = {}) out;\n", output_control_points);

  source += R"(
void main() {
  gl_out[gl_InvocationID].gl_Position = vec4(0.0);
  if (gl_InvocationID != 0u) {
    return;
  }

  vec4 patch_control_point_indices = vec4(0.0);
)";
  if (tessellation_mode == xenos::TessellationMode::kAdaptive) {
    source += R"(
  uint patch_index = uint(int(gl_PrimitiveID) + xe_system_cbuffer.xe_vertex_base_index);
  patch_index &= 0x00FFFFFFu;
  patch_index = max(patch_index, xe_system_cbuffer.xe_vertex_index_min);
  patch_index = min(patch_index, xe_system_cbuffer.xe_vertex_index_max);
  patch_control_point_indices.x = float(patch_index);
)";
    if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = xe_input_value[1];
  gl_TessLevelOuter[1] = xe_input_value[2];
  gl_TessLevelOuter[2] = xe_input_value[0];
  gl_TessLevelInner[0] = min(min(xe_input_value[2], xe_input_value[1]),
                             xe_input_value[0]);
)";
    } else {
      source += R"(
  gl_TessLevelOuter[0] = xe_input_value[3];
  gl_TessLevelOuter[1] = xe_input_value[0];
  gl_TessLevelOuter[2] = xe_input_value[1];
  gl_TessLevelOuter[3] = xe_input_value[2];
  gl_TessLevelInner[0] = min(xe_input_value[2], xe_input_value[0]);
  gl_TessLevelInner[1] = min(xe_input_value[1], xe_input_value[3]);
)";
    }
  } else {
    if (IsPatchIndexedHostVertexShaderType(host_vertex_shader_type)) {
      source += "  patch_control_point_indices.x = xe_input_value[0];\n";
    } else {
      source += "  patch_control_point_indices.x = xe_input_value[0];\n";
      if (input_control_points >= 2) {
        source += "  patch_control_point_indices.y = xe_input_value[1];\n";
      }
      if (input_control_points >= 3) {
        source += "  patch_control_point_indices.z = xe_input_value[2];\n";
      }
      if (input_control_points >= 4) {
        source += "  patch_control_point_indices.w = xe_input_value[3];\n";
      }
    }
    source += R"(
  float tessellation_factor = xe_system_cbuffer.xe_tessellation_factor_range_max;
)";
    if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
      source += R"(
  gl_TessLevelOuter[0] = tessellation_factor;
  gl_TessLevelOuter[1] = tessellation_factor;
  gl_TessLevelOuter[2] = tessellation_factor;
  gl_TessLevelInner[0] = tessellation_factor;
)";
    } else {
      source += R"(
  gl_TessLevelOuter[0] = tessellation_factor;
  gl_TessLevelOuter[1] = tessellation_factor;
  gl_TessLevelOuter[2] = tessellation_factor;
  gl_TessLevelOuter[3] = tessellation_factor;
  gl_TessLevelInner[0] = tessellation_factor;
  gl_TessLevelInner[1] = tessellation_factor;
)";
    }
  }
  source += R"(
  xe_out_patch_control_point_indices = patch_control_point_indices;
}
)";
  return source;
}

// Smooth tessellation: guest triangles drawn as three-point patches and curved
// as PN triangles (Vlachos et al., "Curved PN Triangles", 2001) from the world
// positions and normals the guest vertex shader writes to interpolators.
// Everything else the vertex shader writes is interpolated linearly.

// Members of the system constants used by the smooth tessellation shaders,
// declared as scalars so explicit offsets need only 4-byte alignment.
std::string GetSmoothTessellationSystemConstantsBlockGlsl() {
  using SystemConstants = SpirvShaderTranslator::SystemConstants;
  std::string source = fmt::format(
      "layout(set = {}, binding = {}, std140) uniform XeSystemConstants {{\n",
      uint32_t(SpirvShaderTranslator::kDescriptorSetConstants),
      uint32_t(SpirvShaderTranslator::kConstantBufferSystem));
  source += fmt::format("  layout(offset = {}) uint xe_flags;\n", offsetof(SystemConstants, flags));
  for (uint32_t i = 0; i < 3; ++i) {
    source += fmt::format("  layout(offset = {}) float xe_ndc_scale_{};\n",
                          offsetof(SystemConstants, ndc_scale) + sizeof(float) * i, "xyz"[i]);
  }
  for (uint32_t i = 0; i < 3; ++i) {
    source += fmt::format("  layout(offset = {}) float xe_ndc_offset_{};\n",
                          offsetof(SystemConstants, ndc_offset) + sizeof(float) * i, "xyz"[i]);
  }
  for (uint32_t i = 0; i < 2; ++i) {
    source += fmt::format(
        "  layout(offset = {}) float xe_point_screen_diameter_to_ndc_radius_{};\n",
        offsetof(SystemConstants, point_screen_diameter_to_ndc_radius) + sizeof(float) * i,
        "xy"[i]);
  }
  source += "} xe_system_constants;\n";
  return source;
}

std::string GetSmoothTessellationInterfaceGlsl(uint32_t interpolator_count, bool control) {
  std::string source;
  source += "in gl_PerVertex {\n  vec4 gl_Position;\n} gl_in[gl_MaxPatchVertices];\n";
  source += control ? "out gl_PerVertex {\n  vec4 gl_Position;\n} gl_out[];\n"
                    : "out gl_PerVertex {\n  vec4 gl_Position;\n};\n";
  for (uint32_t i = 0; i < interpolator_count; ++i) {
    source += fmt::format("layout(location = {0}) in vec4 xe_in_{0}[];\n", i);
    source += fmt::format("layout(location = {0}) out vec4 xe_out_{0}{1};\n", i,
                          control ? "[]" : "");
  }
  return source;
}

// The tessellation level of an edge grows with its length on screen and with
// how much the normals at its ends differ: roughly sqrt(pixels * radians *
// density), which keeps the curve within about a pixel. Shared edges get
// exactly the same level in both triangles (precise, and symmetric in the two
// ends), so the meshes stay closed.
std::string GetSmoothTessellationControlShaderGlsl(uint32_t interpolator_count,
                                                   uint32_t normal_location, uint32_t level) {
  static const float kMaxLevels[] = {1.0f, 4.0f, 8.0f, 16.0f};
  static const float kDensities[] = {0.0f, 0.25f, 0.5f, 1.0f};
  level = std::min(level, uint32_t(3));
  std::string source = "#version 450\n";
  source += "layout(vertices = 3) out;\n";
  source += GetSmoothTessellationSystemConstantsBlockGlsl();
  source += GetSmoothTessellationInterfaceGlsl(interpolator_count, true);
  source += fmt::format("const float kMaxLevel = {:.1f};\n", kMaxLevels[level]);
  source += fmt::format("const float kDensity = {:.3f};\n", kDensities[level]);
  source += fmt::format("#define XE_NORMAL xe_in_{}\n", normal_location);
  source += R"(
float XeEdgeLevel(vec3 normal_a, vec3 normal_b, vec2 screen_a, vec2 screen_b, bool on_screen) {
  if (!on_screen) {
    return 1.0;
  }
  precise float normal_lengths = dot(normal_a, normal_a) * dot(normal_b, normal_b);
  precise float cosine = dot(normal_a, normal_b) * inversesqrt(max(normal_lengths, 1.0e-30));
  // About the angle between the normals for small angles.
  precise float bend = sqrt(2.0 * max(1.0 - cosine, 0.0));
  precise float edge_length = distance(screen_a, screen_b);
  precise float level = sqrt(edge_length * bend * kDensity);
  return clamp(level, 1.0, kMaxLevel);
}

void main() {
  gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
)";
  for (uint32_t i = 0; i < interpolator_count; ++i) {
    source += fmt::format("  xe_out_{0}[gl_InvocationID] = xe_in_{0}[gl_InvocationID];\n", i);
  }
  source += R"(
  if (gl_InvocationID != 0) {
    return;
  }
  vec4 p0 = gl_in[0].gl_Position;
  vec4 p1 = gl_in[1].gl_Position;
  vec4 p2 = gl_in[2].gl_Position;
  // Strip connectors make no patch. Leave visibility to the clipper: the
  // curved surface may extend beyond the original triangle's bounds.
  if (p0 == p1 || p1 == p2 || p2 == p0) {
    gl_TessLevelOuter[0] = 0.0;
    gl_TessLevelOuter[1] = 0.0;
    gl_TessLevelOuter[2] = 0.0;
    gl_TessLevelInner[0] = 0.0;
    return;
  }
  // Pixels per unit of the normalized device coordinates.
  vec2 pixels = 0.5 / max(vec2(xe_system_constants.xe_point_screen_diameter_to_ndc_radius_x,
                                xe_system_constants.xe_point_screen_diameter_to_ndc_radius_y),
                           vec2(1.0e-9));
  bool visible0 = p0.w > 1.0e-6;
  bool visible1 = p1.w > 1.0e-6;
  bool visible2 = p2.w > 1.0e-6;
  vec2 s0 = visible0 ? p0.xy / p0.w * pixels : vec2(0.0);
  vec2 s1 = visible1 ? p1.xy / p1.w * pixels : vec2(0.0);
  vec2 s2 = visible2 ? p2.xy / p2.w * pixels : vec2(0.0);
  vec3 n0 = XE_NORMAL[0].xyz;
  vec3 n1 = XE_NORMAL[1].xyz;
  vec3 n2 = XE_NORMAL[2].xyz;
  // Outer level i is for the edge opposite vertex i. Its level depends only
  // on that edge, including when the other vertex is behind the camera.
  float level0 = XeEdgeLevel(n1, n2, s1, s2, visible1 && visible2);
  float level1 = XeEdgeLevel(n2, n0, s2, s0, visible2 && visible0);
  float level2 = XeEdgeLevel(n0, n1, s0, s1, visible0 && visible1);
  gl_TessLevelOuter[0] = level0;
  gl_TessLevelOuter[1] = level1;
  gl_TessLevelOuter[2] = level2;
  gl_TessLevelInner[0] = max(level0, max(level1, level2));
}
)";
  return source;
}

// clip_constant and world_constant are indices in the vertex shader's float
// constant buffer, of the rows making the clip position and the world position
// from the same model-space vector.
std::string GetSmoothTessellationEvaluationShaderGlsl(uint32_t interpolator_count,
                                                      uint32_t position_location,
                                                      uint32_t normal_location,
                                                      uint32_t clip_constant,
                                                      uint32_t world_constant,
                                                      uint32_t float_constant_count) {
  std::string source = "#version 450\n";
  // With Vulkan's upper-left domain origin, cw preserves the input triangle's
  // vertex order under the (u, v, w) -> (vertex 0, 1, 2) mapping below.
  source += "layout(triangles, fractional_odd_spacing, cw) in;\n";
  source += GetSmoothTessellationSystemConstantsBlockGlsl();
  source += fmt::format(
      "layout(set = {}, binding = {}, std140) uniform XeFloatConstants {{\n"
      "  vec4 xe_float_constants[{}];\n"
      "}};\n",
      uint32_t(SpirvShaderTranslator::kDescriptorSetConstants),
      uint32_t(SpirvShaderTranslator::kConstantBufferFloatVertex),
      std::max(float_constant_count, uint32_t(1)));
  source += GetSmoothTessellationInterfaceGlsl(interpolator_count, false);
  source += fmt::format("#define XE_POSITION_IN xe_in_{}\n", position_location);
  source += fmt::format("#define XE_POSITION_OUT xe_out_{}\n", position_location);
  source += fmt::format("#define XE_NORMAL_IN xe_in_{}\n", normal_location);
  source += fmt::format("#define XE_NORMAL_OUT xe_out_{}\n", normal_location);
  source += fmt::format("const int kClipConstant = {};\n", clip_constant);
  source += fmt::format("const int kWorldConstant = {};\n", world_constant);
  // The position must be W rather than 1/W, with XY and Z not divided by it,
  // for a displacement to stay linear.
  source += fmt::format(
      "const uint kPositionFormatMask = {}u;\nconst uint kPositionFormatLinear = {}u;\n",
      uint32_t(SpirvShaderTranslator::kSysFlag_XYDividedByW |
               SpirvShaderTranslator::kSysFlag_ZDividedByW |
               SpirvShaderTranslator::kSysFlag_WNotReciprocal),
      uint32_t(SpirvShaderTranslator::kSysFlag_WNotReciprocal));
  source += R"(
vec3 XeNormalize(vec3 v) {
  return v * inversesqrt(max(dot(v, v), 1.0e-30));
}

// The cubic curve of an edge from a (weight s) to b (weight t), for domain
// points on that edge. The two triangles sharing an edge see its ends in
// opposite orders; summing the same terms in another order rounds
// differently and leaves hairline cracks a pixel centre can fall into (the
// background then shows through, and the ink outline pass draws a dot). The
// ends are put in one order by their positions, so both triangles compute
// exactly the same point.
vec3 XeEdgeCurve(vec3 p_a, vec3 n_a, vec3 p_b, vec3 n_b, float s, float t) {
  if (p_a.x > p_b.x || (p_a.x == p_b.x && (p_a.y > p_b.y || (p_a.y == p_b.y && p_a.z > p_b.z)))) {
    vec3 p = p_a;
    p_a = p_b;
    p_b = p;
    vec3 n = n_a;
    n_a = n_b;
    n_b = n;
    float w = s;
    s = t;
    t = w;
  }
  precise vec3 b_ab = (2.0 * p_a + p_b - dot(p_b - p_a, n_a) * n_a) / 3.0;
  precise vec3 b_ba = (2.0 * p_b + p_a - dot(p_a - p_b, n_b) * n_b) / 3.0;
  precise vec3 curve = p_a * (s * s * s) + b_ab * (3.0 * s * s * t) + b_ba * (3.0 * s * t * t) +
                       p_b * (t * t * t);
  return curve;
}

// The midpoint normal of an edge for the quadratic normal patch.
vec3 XeEdgeNormal(vec3 p_a, vec3 n_a, vec3 p_b, vec3 n_b) {
  vec3 edge = p_b - p_a;
  float v = 2.0 * dot(edge, n_a + n_b) / max(dot(edge, edge), 1.0e-30);
  return XeNormalize(n_a + n_b - v * edge);
}

void main() {
  precise vec3 b = gl_TessCoord;
)";
  for (uint32_t i = 0; i < interpolator_count; ++i) {
    source += fmt::format(
        "  xe_out_{0} = b.x * xe_in_{0}[0] + b.y * xe_in_{0}[1] + b.z * xe_in_{0}[2];\n", i);
  }
  source += R"(
  precise vec4 position = b.x * gl_in[0].gl_Position + b.y * gl_in[1].gl_Position +
                          b.z * gl_in[2].gl_Position;

  vec3 p0 = XE_POSITION_IN[0].xyz;
  vec3 p1 = XE_POSITION_IN[1].xyz;
  vec3 p2 = XE_POSITION_IN[2].xyz;
  vec3 n0 = XeNormalize(XE_NORMAL_IN[0].xyz);
  vec3 n1 = XeNormalize(XE_NORMAL_IN[1].xyz);
  vec3 n2 = XeNormalize(XE_NORMAL_IN[2].xyz);
  // Each edge's inner control points: the points at a third of the edge,
  // projected onto the tangent plane of the nearer corner. They depend only on
  // the edge's ends, so shared edges curve the same way in both triangles.
  vec3 b210 = (2.0 * p0 + p1 - dot(p1 - p0, n0) * n0) / 3.0;
  vec3 b120 = (2.0 * p1 + p0 - dot(p0 - p1, n1) * n1) / 3.0;
  vec3 b021 = (2.0 * p1 + p2 - dot(p2 - p1, n1) * n1) / 3.0;
  vec3 b012 = (2.0 * p2 + p1 - dot(p1 - p2, n2) * n2) / 3.0;
  vec3 b102 = (2.0 * p2 + p0 - dot(p0 - p2, n2) * n2) / 3.0;
  vec3 b201 = (2.0 * p0 + p2 - dot(p2 - p0, n0) * n0) / 3.0;
  vec3 e = (b210 + b120 + b021 + b012 + b102 + b201) / 6.0;
  vec3 b111 = e + (e - (p0 + p1 + p2) / 3.0) * 0.5;
  float u = b.x, v = b.y, w = b.z;
  vec3 curved;
  // Points on an edge: the same bits in both triangles (XeEdgeCurve). The
  // tessellator gives a shared edge's points exactly complementary
  // coordinates, so the zero test is the same on both sides too.
  if (w == 0.0) {
    curved = XeEdgeCurve(p0, n0, p1, n1, u, v);
  } else if (u == 0.0) {
    curved = XeEdgeCurve(p1, n1, p2, n2, v, w);
  } else if (v == 0.0) {
    curved = XeEdgeCurve(p2, n2, p0, n0, w, u);
  } else {
    curved = p0 * (u * u * u) + p1 * (v * v * v) + p2 * (w * w * w) +
             b210 * (3.0 * u * u * v) + b120 * (3.0 * u * v * v) + b201 * (3.0 * u * u * w) +
             b021 * (3.0 * v * v * w) + b102 * (3.0 * u * w * w) + b012 * (3.0 * v * w * w) +
             b111 * (6.0 * u * v * w);
  }
  // With one coordinate zero, its term is an exact zero and the other two
  // products add the same either way round.
  precise vec3 linear = u * p0 + v * p1 + w * p2;
  precise vec3 displacement = curved - linear;

  // World displacement to clip space: both come from one model-space vector,
  // the world position through the rows c[world...world+2] and the clip
  // position through c[clip...clip+3].
  mat3 world_rows = transpose(mat3(xe_float_constants[kWorldConstant].xyz,
                                   xe_float_constants[kWorldConstant + 1].xyz,
                                   xe_float_constants[kWorldConstant + 2].xyz));
  vec3 model = vec3(0.0);
  if ((xe_system_constants.xe_flags & kPositionFormatMask) == kPositionFormatLinear &&
      abs(determinant(world_rows)) > 1.0e-24) {
    model = inverse(world_rows) * displacement;
  } else {
    displacement = vec3(0.0);
  }
  vec4 clip = vec4(dot(xe_float_constants[kClipConstant].xyz, model),
                   dot(xe_float_constants[kClipConstant + 1].xyz, model),
                   dot(xe_float_constants[kClipConstant + 2].xyz, model),
                   dot(xe_float_constants[kClipConstant + 3].xyz, model));
  // The guest to host viewport transformation the vertex shader applied.
  clip.xyz = clip.xyz * vec3(xe_system_constants.xe_ndc_scale_x,
                             xe_system_constants.xe_ndc_scale_y,
                             xe_system_constants.xe_ndc_scale_z) +
             vec3(xe_system_constants.xe_ndc_offset_x, xe_system_constants.xe_ndc_offset_y,
                  xe_system_constants.xe_ndc_offset_z) * clip.w;
  gl_Position = position + clip;
  XE_POSITION_OUT.xyz += displacement;

  // Quadratic normals, so the shading follows the curve.
  vec3 n110 = XeEdgeNormal(p0, n0, p1, n1);
  vec3 n011 = XeEdgeNormal(p1, n1, p2, n2);
  vec3 n101 = XeEdgeNormal(p2, n2, p0, n0);
  XE_NORMAL_OUT.xyz = XeNormalize(n0 * (u * u) + n1 * (v * v) + n2 * (w * w) + n110 * (u * v) +
                                  n011 * (v * w) + n101 * (w * u));
}
)";
  return source;
}

}  // namespace

VulkanPipelineCache::VulkanPipelineCache(VulkanCommandProcessor& command_processor,
                                         const RegisterFile& register_file,
                                         VulkanRenderTargetCache& render_target_cache,
                                         VkShaderStageFlags guest_shader_vertex_stages)
    : command_processor_(command_processor),
      register_file_(register_file),
      render_target_cache_(render_target_cache),
      guest_shader_vertex_stages_(guest_shader_vertex_stages) {}

VulkanPipelineCache::~VulkanPipelineCache() {
  Shutdown();
}

bool VulkanPipelineCache::Initialize() {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();

  {
    // Explicit driver pipeline cache with disk persistence (the file lives
    // next to the shader storage). Loading it makes vkCreateGraphicsPipelines
    // near-free for every pipeline seen in any earlier session.
    const ui::vulkan::VulkanDevice::Functions& idfn = vulkan_device->functions();
    std::vector<uint8_t> initial;
    if (!vk_pipeline_cache_path_.empty()) {
      FILE* pc_file = rex::filesystem::OpenFile(vk_pipeline_cache_path_, "rb");
      if (pc_file) {
        fseek(pc_file, 0, SEEK_END);
        long pc_size = ftell(pc_file);
        fseek(pc_file, 0, SEEK_SET);
        if (pc_size > 0) {
          initial.resize(size_t(pc_size));
          if (fread(initial.data(), 1, initial.size(), pc_file) != initial.size()) {
            initial.clear();
          }
        }
        fclose(pc_file);
      }
    }
    VkPipelineCacheCreateInfo pc_info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pc_info.initialDataSize = initial.size();
    pc_info.pInitialData = initial.empty() ? nullptr : initial.data();
    if (idfn.vkCreatePipelineCache(vulkan_device->device(), &pc_info, nullptr,
                                   &vk_pipeline_cache_) != VK_SUCCESS) {
      // Retry without possibly-incompatible initial data (driver update).
      pc_info.initialDataSize = 0;
      pc_info.pInitialData = nullptr;
      if (idfn.vkCreatePipelineCache(vulkan_device->device(), &pc_info, nullptr,
                                     &vk_pipeline_cache_) != VK_SUCCESS) {
        vk_pipeline_cache_ = VK_NULL_HANDLE;
      }
    } else if (!initial.empty()) {
      REXGPU_INFO("VulkanPipelineCache: loaded {} bytes of driver pipeline cache", initial.size());
    }
  }

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

  shader_translator_ = std::make_unique<SpirvShaderTranslator>(
      SpirvShaderTranslator::Features(vulkan_device),
      render_target_cache_.msaa_2x_attachments_supported(),
      render_target_cache_.msaa_2x_no_attachments_supported(), edram_fragment_shader_interlock,
      render_target_cache_.draw_resolution_scale_x(),
      render_target_cache_.draw_resolution_scale_y());

  if (edram_fragment_shader_interlock) {
    std::vector<uint8_t> depth_only_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader();
    depth_only_fragment_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, reinterpret_cast<const uint32_t*>(depth_only_fragment_shader_code.data()),
        depth_only_fragment_shader_code.size());
    if (depth_only_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_ERROR(
          "VulkanPipelineCache: Failed to create the depth/stencil-only "
          "fragment shader for the fragment shader interlock render backend "
          "implementation");
      return false;
    }
  } else {
    std::vector<uint8_t> depth_float24_truncate_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader(
            SpirvShaderTranslator::Modification::DepthStencilMode::kFloat24Truncating);
    depth_float24_truncate_fragment_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const uint32_t*>(depth_float24_truncate_fragment_shader_code.data()),
        depth_float24_truncate_fragment_shader_code.size());
    if (depth_float24_truncate_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_ERROR(
          "VulkanPipelineCache: Failed to create the float24 truncating "
          "depth-only fragment shader");
      return false;
    }
    std::vector<uint8_t> depth_float24_round_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader(
            SpirvShaderTranslator::Modification::DepthStencilMode::kFloat24Rounding);
    depth_float24_round_fragment_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const uint32_t*>(depth_float24_round_fragment_shader_code.data()),
        depth_float24_round_fragment_shader_code.size());
    if (depth_float24_round_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_ERROR(
          "VulkanPipelineCache: Failed to create the float24 rounding "
          "depth-only fragment shader");
      return false;
    }
  }

  std::vector<uint32_t> placeholder_pixel_shader_spirv;
  std::string placeholder_pixel_shader_compile_error;
  if (command_processor_.CompileGlslToSpirv(
          VK_SHADER_STAGE_FRAGMENT_BIT, kPlaceholderPixelShaderSource,
          placeholder_pixel_shader_spirv, placeholder_pixel_shader_compile_error)) {
    placeholder_pixel_shader_ = ui::vulkan::util::CreateShaderModule(
        vulkan_device, placeholder_pixel_shader_spirv.data(),
        placeholder_pixel_shader_spirv.size() * sizeof(uint32_t));
  } else {
    REXGPU_WARN("VulkanPipelineCache: Failed to compile placeholder pixel shader: {}",
                placeholder_pixel_shader_compile_error);
  }
  if (placeholder_pixel_shader_ == VK_NULL_HANDLE) {
    REXGPU_WARN(
        "VulkanPipelineCache: Failed to create placeholder pixel shader - "
        "async placeholder hot-swap will be unavailable");
  }

  uint32_t logical_processor_count = rex::thread::logical_processor_count();
  if (!logical_processor_count) {
    logical_processor_count = 6;
  }
  creation_threads_busy_ = 0;
  startup_loading_ = false;
  creation_completion_event_ = rex::thread::Event::CreateManualResetEvent(true);
  assert_not_null(creation_completion_event_);
  creation_completion_set_event_ = false;
  creation_threads_shutdown_from_ = SIZE_MAX;
  if (REXCVAR_GET(vulkan_pipeline_creation_threads) != 0) {
    size_t creation_thread_count;
    if (REXCVAR_GET(vulkan_pipeline_creation_threads) < 0) {
      creation_thread_count = std::max(logical_processor_count * 3 / 4, uint32_t(1));
#if REX_PLATFORM_ANDROID
      // Leave mobile CPU time for simulation, streaming and the audio workers.
      creation_thread_count = std::min(creation_thread_count, size_t(2));
#endif
    } else {
      creation_thread_count = std::min(uint32_t(REXCVAR_GET(vulkan_pipeline_creation_threads)),
                                       logical_processor_count);
    }
    for (size_t i = 0; i < creation_thread_count; ++i) {
      std::unique_ptr<rex::thread::Thread> creation_thread =
          rex::thread::Thread::Create({}, [this, i]() { CreationThread(i); });
      assert_not_null(creation_thread);
      creation_thread->set_name("Vulkan Pipelines");
      creation_threads_.push_back(std::move(creation_thread));
    }
  }

  return true;
}

namespace {
// Progress of the shader and pipeline preparation before the game starts,
// for a platform's loading screen.
std::atomic<uint32_t> g_shader_warmup_done{0};
std::atomic<uint32_t> g_shader_warmup_total{0};
std::atomic<bool> g_shader_warmup_active{false};
std::atomic<uint32_t> g_shader_warmup_phase{0};
}  // namespace

void VulkanPipelineCache::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                  uint32_t title_id, bool blocking,
                                                  std::span<const uint8_t> executable) {
  ShutdownShaderStorage();
  g_shader_warmup_done = 0;
  g_shader_warmup_total = 0;
  g_shader_warmup_phase = 1;
  g_shader_warmup_active = true;
  struct FinishWarmup {
    ~FinishWarmup() {
      g_shader_warmup_active = false;
      g_shader_warmup_phase = 4;
    }
  } finish_warmup;
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    startup_loading_ = false;
  }

  auto shader_storage_root = cache_root / "shaders";
  auto shader_storage_shareable_root = shader_storage_root / "shareable";
  if (!std::filesystem::exists(shader_storage_shareable_root)) {
    if (!std::filesystem::create_directories(shader_storage_shareable_root)) {
      REXGPU_ERROR(
          "Failed to create the shareable shader storage directory, persistent "
          "shader storage will be disabled: {}",
          rex::path_to_utf8(shader_storage_shareable_root));
      return;
    }
  }

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  const bool precompile = REXCVAR_GET(shader_precompile);
  device_aot_root_.clear();
  device_aot_set_dir_.clear();
  if (precompile) {
    const std::string configuration = GetTranslatorConfiguration();
    device_aot_root_ = shader_storage_root / "device" /
                       fmt::format("{:08X}-{:016X}", title_id,
                                   XXH3_64bits(configuration.data(), configuration.size()));
  }

  // Initialize the pipeline storage stream - read pipeline descriptions and
  // collect used shader modifications to translate.
  std::vector<PipelineStoredDescription> pipeline_stored_descriptions;
  // <Shader hash, modification bits>.
  std::set<std::pair<ShaderCacheKey, uint64_t>> shader_translations_needed;
  auto pipeline_storage_file_path =
      shader_storage_shareable_root /
      fmt::format("{:08X}.{}.vk.xpso", title_id, edram_fragment_shader_interlock ? "fsi" : "fbo");
  vk_pipeline_cache_path_ =
      shader_storage_shareable_root /
      fmt::format("{:08X}.{}.vkpso.bin", title_id, edram_fragment_shader_interlock ? "fsi" : "fbo");
  {
    // The driver pipeline cache object is created empty at Initialize because
    // the storage path (and thus the saved data) is only known here. Recreate
    // it with the saved data now, before the storage warm-up starts creating
    // pipelines, so the warm-up compiles hit the cache.
    FILE* pc_file = rex::filesystem::OpenFile(vk_pipeline_cache_path_, "rb");
    if (pc_file) {
      fseek(pc_file, 0, SEEK_END);
      long pc_size = ftell(pc_file);
      fseek(pc_file, 0, SEEK_SET);
      std::vector<uint8_t> pc_initial;
      if (pc_size > 0) {
        pc_initial.resize(size_t(pc_size));
        if (fread(pc_initial.data(), 1, pc_initial.size(), pc_file) != pc_initial.size()) {
          pc_initial.clear();
        }
      }
      fclose(pc_file);
      if (!pc_initial.empty()) {
        const ui::vulkan::VulkanDevice* const pc_device = command_processor_.GetVulkanDevice();
        const ui::vulkan::VulkanDevice::Functions& pc_dfn = pc_device->functions();
        VkPipelineCacheCreateInfo pc_info = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        pc_info.initialDataSize = pc_initial.size();
        pc_info.pInitialData = pc_initial.data();
        VkPipelineCache warm_cache = VK_NULL_HANDLE;
        if (pc_dfn.vkCreatePipelineCache(pc_device->device(), &pc_info, nullptr, &warm_cache) ==
            VK_SUCCESS) {
          if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
            pc_dfn.vkDestroyPipelineCache(pc_device->device(), vk_pipeline_cache_, nullptr);
          }
          vk_pipeline_cache_ = warm_cache;
          REXGPU_INFO("VulkanPipelineCache: loaded {} bytes of driver pipeline cache",
                      pc_initial.size());
        }
      }
    }
  }
  pipeline_storage_file_ = rex::filesystem::OpenFile(pipeline_storage_file_path, "a+b");
  if (!pipeline_storage_file_) {
    REXGPU_ERROR(
        "Failed to open the Vulkan pipeline description storage file for "
        "writing, persistent shader storage will be disabled: {}",
        rex::path_to_utf8(pipeline_storage_file_path));
    return;
  }
  // An append/update stream may start at EOF on some C runtimes.
  std::rewind(pipeline_storage_file_);
  pipeline_storage_file_flush_needed_ = false;
  // 'XEPS'.
  const uint32_t pipeline_storage_magic = 0x53504558;
  const uint32_t pipeline_storage_magic_api = edram_fragment_shader_interlock ? 1u : 0u;
  const uint32_t pipeline_storage_version_swapped = rex::byte_swap(
      std::max(PipelineDescription::kVersion, SpirvShaderTranslator::Modification::kVersion));
  struct {
    uint32_t magic;
    uint32_t magic_api;
    uint32_t version_swapped;
  } pipeline_storage_file_header;
  if (fread(&pipeline_storage_file_header, sizeof(pipeline_storage_file_header), 1,
            pipeline_storage_file_) &&
      pipeline_storage_file_header.magic == pipeline_storage_magic &&
      pipeline_storage_file_header.magic_api == pipeline_storage_magic_api &&
      pipeline_storage_file_header.version_swapped == pipeline_storage_version_swapped) {
    rex::filesystem::Seek(pipeline_storage_file_, 0, SEEK_END);
    int64_t pipeline_storage_told_end = rex::filesystem::Tell(pipeline_storage_file_);
    size_t pipeline_storage_told_count =
        size_t(pipeline_storage_told_end >= int64_t(sizeof(pipeline_storage_file_header))
                   ? (uint64_t(pipeline_storage_told_end) - sizeof(pipeline_storage_file_header)) /
                         sizeof(PipelineStoredDescription)
                   : 0);
    if (pipeline_storage_told_count &&
        rex::filesystem::Seek(pipeline_storage_file_, int64_t(sizeof(pipeline_storage_file_header)),
                              SEEK_SET)) {
      pipeline_stored_descriptions.resize(pipeline_storage_told_count);
      pipeline_stored_descriptions.resize(
          fread(pipeline_stored_descriptions.data(), sizeof(PipelineStoredDescription),
                pipeline_storage_told_count, pipeline_storage_file_));
      size_t pipeline_storage_read_count = pipeline_stored_descriptions.size();
      size_t pipeline_storage_kept_count = 0;
      size_t pipeline_storage_skipped_unsupported_count = 0;
      size_t pipeline_storage_skipped_corrupted_count = 0;
      for (size_t i = 0; i < pipeline_storage_read_count; ++i) {
        const PipelineStoredDescription pipeline_stored_description =
            pipeline_stored_descriptions[i];
        // Validate file integrity, stop and truncate the stream if data is
        // corrupted.
        if (XXH3_64bits(&pipeline_stored_description.description,
                        sizeof(pipeline_stored_description.description)) !=
            pipeline_stored_description.description_hash) {
          pipeline_storage_skipped_corrupted_count = pipeline_storage_read_count - i;
          pipeline_storage_read_count = i;
          break;
        }
        if (!ArePipelineRequirementsMet(pipeline_stored_description.description)) {
          ++pipeline_storage_skipped_unsupported_count;
          continue;
        }
        pipeline_stored_descriptions[pipeline_storage_kept_count++] = pipeline_stored_description;
        // Mark the shader modifications as needed for translation.
        shader_translations_needed.emplace(
            ShaderCacheKey{pipeline_stored_description.description.vertex_shader_hash,
                           xenos::ShaderType::kVertex},
            pipeline_stored_description.description.vertex_shader_modification);
        if (pipeline_stored_description.description.pixel_shader_hash) {
          shader_translations_needed.emplace(
              ShaderCacheKey{pipeline_stored_description.description.pixel_shader_hash,
                             xenos::ShaderType::kPixel},
              pipeline_stored_description.description.pixel_shader_modification);
        }
      }
      pipeline_stored_descriptions.resize(pipeline_storage_kept_count);
      if (pipeline_storage_skipped_unsupported_count || pipeline_storage_skipped_corrupted_count) {
        REXGPU_INFO(
            "VulkanPipelineCache: Pipeline storage filtering kept {} descriptions (skipped {} "
            "unsupported, {} corrupted)",
            pipeline_storage_kept_count, pipeline_storage_skipped_unsupported_count,
            pipeline_storage_skipped_corrupted_count);
      }
    }
  }

  // Initialize the Xenos shader storage stream.
  auto shader_storage_file_path =
      shader_storage_shareable_root / fmt::format("{:08X}.xsh", title_id);
  // Only seed from the loaded title if the pack contains compatible recipes.
  // Leave full shader variant generation under shader_precompile.
  std::ifstream recipes;
  bool compatible_recipes = false;
  const auto recipe_root = GetAotShaderRoot();
  if (!edram_fragment_shader_interlock && !recipe_root.empty() &&
      (precompile || REXCVAR_GET(vulkan_pipeline_warmup))) {
    recipes.open(recipe_root / "warmup-pipelines.txt");
    std::string magic;
    uint32_t version = 0;
    size_t description_size = 0;
    compatible_recipes = (recipes >> magic >> std::hex >> version >> std::dec >> description_size) &&
                         magic == "REX_VULKAN_PIPELINES" &&
                         version == PipelineDescription::kVersion &&
                         description_size == sizeof(PipelineDescription);
    if (compatible_recipes && REXCVAR_GET(vulkan_pipeline_warmup) && !executable.empty()) {
      SeedShaderStorageFromExecutable(shader_storage_file_path, executable.data(),
                                      executable.size(), recipe_root / "warmup-vertex-patches.txt");
    }
  }
  shader_storage_file_ = rex::filesystem::OpenFile(shader_storage_file_path, "a+b");
  if (!shader_storage_file_) {
    REXGPU_ERROR(
        "Failed to open the guest shader storage file for writing, persistent "
        "shader storage will be disabled: {}",
        rex::path_to_utf8(shader_storage_file_path));
    fclose(pipeline_storage_file_);
    pipeline_storage_file_ = nullptr;
    return;
  }
  std::rewind(shader_storage_file_);
  ++shader_storage_index_;
  shader_storage_file_flush_needed_ = false;
  struct {
    uint32_t magic;
    uint32_t version_swapped;
  } shader_storage_file_header;
  // 'XESH'.
  const uint32_t shader_storage_magic = 0x48534558;
  if (fread(&shader_storage_file_header, sizeof(shader_storage_file_header), 1,
            shader_storage_file_) &&
      shader_storage_file_header.magic == shader_storage_magic &&
      rex::byte_swap(shader_storage_file_header.version_swapped) == ShaderStoredHeader::kVersion) {
    uint64_t shader_storage_valid_bytes = sizeof(shader_storage_file_header);
    // Load shaders written by previous runs until the end of the file or until
    // a corrupted one is detected.
    ShaderStoredHeader shader_header;
    std::vector<uint32_t> ucode_dwords;
    ucode_dwords.reserve(0xFFFF);
    while (true) {
      if (!fread(&shader_header, sizeof(shader_header), 1, shader_storage_file_)) {
        break;
      }
      // Reject corrupt lengths before resizing, as the executable seeder does.
      if (!shader_header.ucode_dword_count || shader_header.ucode_dword_count > 0xFFFF) {
        break;
      }
      size_t ucode_byte_count = shader_header.ucode_dword_count * sizeof(uint32_t);
      ucode_dwords.resize(shader_header.ucode_dword_count);
      if (!fread(ucode_dwords.data(), ucode_byte_count, 1, shader_storage_file_)) {
        break;
      }
      uint64_t ucode_data_hash = XXH3_64bits(ucode_dwords.data(), ucode_byte_count);
      if (shader_header.ucode_data_hash != ucode_data_hash) {
        // Validation failed.
        break;
      }
      shader_storage_valid_bytes += sizeof(shader_header) + ucode_byte_count;
      VulkanShader* shader = LoadShader(shader_header.type, ucode_dwords.data(),
                                        shader_header.ucode_dword_count, ucode_data_hash);
      if (shader->ucode_storage_index() == shader_storage_index_) {
        // Appeared twice in this file for some reason - skip.
        continue;
      }
      // Loaded from the current storage - don't write again.
      shader->set_ucode_storage_index(shader_storage_index_);
    }
    rex::filesystem::TruncateStdioFile(shader_storage_file_, shader_storage_valid_bytes);
  } else {
    rex::filesystem::TruncateStdioFile(shader_storage_file_, 0);
    shader_storage_file_header.magic = shader_storage_magic;
    shader_storage_file_header.version_swapped = rex::byte_swap(ShaderStoredHeader::kVersion);
    fwrite(&shader_storage_file_header, sizeof(shader_storage_file_header), 1,
           shader_storage_file_);
  }

  if (compatible_recipes) {
    // A recipe references programs by hash. Only build states supported by
    // this device and backed by validated programs in the local storage.
    std::set<uint64_t> known;
    for (const auto& stored : pipeline_stored_descriptions) {
      known.insert(stored.description_hash);
    }
    uint64_t hash;
    std::string bytes;
    size_t added = 0;
    while (recipes >> std::hex >> hash >> bytes) {
      if (bytes.size() != sizeof(PipelineDescription) * 2 || known.contains(hash)) {
        continue;
      }
      PipelineStoredDescription stored{};
      auto* output = reinterpret_cast<uint8_t*>(&stored.description);
      bool valid = true;
      auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9')
          return c - '0';
        if (c >= 'A' && c <= 'F')
          return c - 'A' + 10;
        if (c >= 'a' && c <= 'f')
          return c - 'a' + 10;
        return -1;
      };
      for (size_t i = 0; i < sizeof(PipelineDescription); ++i) {
        int high = digit(bytes[i * 2]), low = digit(bytes[i * 2 + 1]);
        if (high < 0 || low < 0) {
          valid = false;
          break;
        }
        output[i] = uint8_t((high << 4) | low);
      }
      const auto& description = stored.description;
      if (!valid || description.GetHash() != hash ||
          !shaders_.contains({description.vertex_shader_hash, xenos::ShaderType::kVertex}) ||
          (description.pixel_shader_hash &&
           !shaders_.contains({description.pixel_shader_hash, xenos::ShaderType::kPixel})) ||
          !ArePipelineRequirementsMet(description)) {
        continue;
      }
      stored.description_hash = hash;
      known.insert(hash);
      pipeline_stored_descriptions.push_back(stored);
      shader_translations_needed.emplace(
          ShaderCacheKey{description.vertex_shader_hash, xenos::ShaderType::kVertex},
          description.vertex_shader_modification);
      if (description.pixel_shader_hash) {
        shader_translations_needed.emplace(
            ShaderCacheKey{description.pixel_shader_hash, xenos::ShaderType::kPixel},
            description.pixel_shader_modification);
      }
      ++added;
    }
    REXGPU_INFO("[shader-precompile] added {} compatible pipeline recipes", added);
  }

  // A storage made from the executable has programs but no recorded pipeline
  // state. Bake ordinary vertex and pixel modifications using their actual
  // interpolator masks. Other draw state and dynamically indexed register
  // counts still come from recorded pipelines, or translate at first use.
  if ((precompile || (REXCVAR_GET(aot_export_storage) && !REXCVAR_GET(aot_export_path).empty())) &&
      render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    std::unordered_set<uint32_t> interpolator_masks = {0};
    reg::SQ_PROGRAM_CNTL program_cntl = {};
    program_cntl.ps_num_reg = 63;
    reg::SQ_CONTEXT_MISC context_misc = {};
    uint32_t vertex_programs = 0, static_vertex_programs = 0;
    uint32_t memory_export_programs = 0, pixel_vertex_fetch_programs = 0;
    for (const auto& [hash, shader] : shaders_) {
      if (!shader->is_ucode_analyzed()) {
        shader->AnalyzeUcode(ucode_disasm_buffer_);
      }
      bool vertex = shader->type() == xenos::ShaderType::kVertex;
      vertex_programs += vertex;
      static_vertex_programs += vertex && shader->has_static_vertex_addresses();
      memory_export_programs += shader->memexport_eM_written() != 0;
      pixel_vertex_fetch_programs += !vertex && !shader->vertex_bindings().empty();
      if (shader->type() != xenos::ShaderType::kPixel ||
          shader->uses_register_dynamic_addressing()) {
        continue;
      }
      uint32_t param_gen_pos;
      uint32_t mask = shader->GetInterpolatorInputMask(program_cntl, context_misc, param_gen_pos);
      interpolator_masks.insert(mask);
      SpirvShaderTranslator::Modification modification(
          shader_translator_->GetDefaultPixelShaderModification(0));
      modification.pixel.interpolator_mask = mask;
      shader_translations_needed.emplace(hash, modification.value);
      if (shader->implicit_early_z_write_allowed()) {
        modification.pixel.depth_stencil_mode =
            SpirvShaderTranslator::Modification::DepthStencilMode::kEarlyHint;
        shader_translations_needed.emplace(hash, modification.value);
      }
    }
    uint32_t dynamic_shaders = 0;
    for (const auto& [hash, shader] : shaders_) {
      if (shader->uses_register_dynamic_addressing()) {
        ++dynamic_shaders;
        continue;
      }
      if (shader->type() != xenos::ShaderType::kVertex) {
        continue;
      }
      SpirvShaderTranslator::Modification modification(
          shader_translator_->GetDefaultVertexShaderModification(0));
      for (uint32_t mask : interpolator_masks) {
        modification.vertex.interpolator_mask = mask & shader->writes_interpolators();
        shader_translations_needed.emplace(hash, modification.value);
      }
    }
    REXGPU_INFO(
        "[aot-storage] {} stored programs, {} common modifications, {} dynamic "
        "programs need recorded register counts",
        shaders_.size(), shader_translations_needed.size(), dynamic_shaders);
    REXGPU_INFO(
        "[aot-storage] {} vertex programs ({} static addresses), {} pixel programs, "
        "{} memory export programs, {} pixel vertex fetch programs",
        vertex_programs, static_vertex_programs, shaders_.size() - vertex_programs,
        memory_export_programs, pixel_vertex_fetch_programs);
  }

  // Preserve previously shipped variants even if this cache has no recorded
  // pipeline using them. Recompile from microcode with the current translator;
  // an old module must never acquire the new version or configuration label.
  const auto modifications_path = precompile ? GetAotShaderRoot() / "warmup-modifications.txt"
                                             : rex::to_path(REXCVAR_GET(aot_export_modifications));
  if ((precompile || (REXCVAR_GET(aot_export_storage) && !REXCVAR_GET(aot_export_path).empty())) &&
      !modifications_path.empty()) {
    std::ifstream requests(modifications_path);
    if (!requests) {
      REXGPU_ERROR("Could not read requested AOT shader modifications");
    }
    std::string line;
    while (std::getline(requests, line)) {
      if (line.empty() || line.front() == '#')
        continue;
      uint64_t hash, modification;
      std::string stage, extra;
      std::istringstream fields(line);
      if (!(fields >> std::hex >> hash >> stage >> modification) || (fields >> extra) ||
          (stage != "vs" && stage != "ps")) {
        REXGPU_ERROR("Invalid requested AOT shader modification: {}", line);
        continue;
      }
      const ShaderCacheKey key{
          hash, stage == "vs" ? xenos::ShaderType::kVertex : xenos::ShaderType::kPixel};
      const auto shader = shaders_.find(key);
      if (shader == shaders_.end()) {
        if (!precompile) {
          REXGPU_ERROR("Requested AOT shader {:016X} ({}) is missing from the source cache", hash,
                       stage);
        }
        continue;
      }
      shader_translations_needed.emplace(key, modification);
    }
  }

  // Translate shader modifications needed for stored pipelines or the bake.
  g_shader_warmup_phase = 2;
  g_shader_warmup_total =
      uint32_t(shader_translations_needed.size() + pipeline_stored_descriptions.size());
  for (const auto& translation_needed : shader_translations_needed) {
    struct CompletedStep {
      ~CompletedStep() { g_shader_warmup_done.fetch_add(1, std::memory_order_relaxed); }
    } completed_step;
    auto shader_it = shaders_.find(translation_needed.first);
    if (shader_it == shaders_.end()) {
      continue;
    }
    auto* shader = shader_it->second;
    if (!shader->is_ucode_analyzed()) {
      shader->AnalyzeUcode(ucode_disasm_buffer_);
    }
    bool translation_is_new = false;
    auto* translation = static_cast<VulkanShader::VulkanTranslation*>(
        shader->GetOrCreateTranslation(translation_needed.second, &translation_is_new));
    // Ahead-of-time modules serve stored modifications too, so they're used
    // in play and not only by shaders first seen this session.
    if (!translation->is_translated() &&
        !TryLoadAotTranslation(
            *translation, shader->type() == xenos::ShaderType::kVertex ? "vs" : "ps") &&
        (++aot_misses_, !TranslateAnalyzedShader(*shader_translator_, *translation))) {
      if (translation_is_new) {
        shader->DestroyTranslation(translation_needed.second);
      }
    }
    // Native stream addressing changes only the vertex fetch loads. Keep both
    // versions: resource ownership and bounds may require a fallback on any
    // draw. Prewarm the other version too, and include it in exported sets.
    if (shader->type() == xenos::ShaderType::kVertex) {
      SpirvShaderTranslator::Modification native(translation_needed.second);
      auto host_type = native.vertex.host_vertex_shader_type;
      if ((host_type == Shader::HostVertexShaderType::kVertex ||
           host_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
           host_type == Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) &&
          (native.vertex.native_vertex_streams ||
           (shader->has_static_vertex_addresses() &&
            (REXCVAR_GET(native_vertex_buffers) || !REXCVAR_GET(aot_export_path).empty())))) {
        native.vertex.native_vertex_streams = !native.vertex.native_vertex_streams;
        bool native_is_new = false;
        auto* native_translation = static_cast<VulkanShader::VulkanTranslation*>(
            shader->GetOrCreateTranslation(native.value, &native_is_new));
        if (!native_translation->is_translated() &&
            !TryLoadAotTranslation(*native_translation, "vs") &&
            (++aot_misses_, !TranslateAnalyzedShader(*shader_translator_, *native_translation)) &&
            native_is_new) {
          shader->DestroyTranslation(native.value);
        }
      }
    }
  }

  // With aot_export_path, also export the texture fetch variants of the stored
  // pixel shader modifications - plain, level 0 and both, which draws choose
  // by the state of their textures - so a set made from a storage recorded
  // without them still serves every draw its fastest exact module.
  if (!REXCVAR_GET(aot_export_path).empty()) {
    for (const auto& translation_needed : shader_translations_needed) {
      auto shader_it = shaders_.find(translation_needed.first);
      if (shader_it == shaders_.end() ||
          shader_it->second->type() != xenos::ShaderType::kPixel ||
          shader_it->second->texture_bindings().empty()) {
        continue;
      }
      VulkanShader* shader = shader_it->second;
      SpirvShaderTranslator::Modification stored(translation_needed.second);
      for (uint32_t bits = 1; bits < 4; ++bits) {
        SpirvShaderTranslator::Modification variant = stored;
        variant.pixel.textures_plain |= bits & 1;
        variant.pixel.textures_level0 |= bits >> 1;
        bool variant_is_new = false;
        auto* variant_translation = static_cast<VulkanShader::VulkanTranslation*>(
            shader->GetOrCreateTranslation(variant.value, &variant_is_new));
        if (!variant_translation->is_translated() &&
            !TranslateAnalyzedShader(*shader_translator_, *variant_translation) &&
            variant_is_new) {
          shader->DestroyTranslation(variant.value);
        }
      }
    }
  }

  // Preload both buffer paths for stored draws. A ready shader module still
  // needs a driver pipeline; waiting for its first native draw would cause
  // an async placeholder and skip that frame's presentation.
  std::vector<PipelineDescription> pipeline_descriptions;
  pipeline_descriptions.reserve(pipeline_stored_descriptions.size() * 2);
  for (const PipelineStoredDescription& stored : pipeline_stored_descriptions) {
    pipeline_descriptions.push_back(stored.description);
    if (edram_fragment_shader_interlock) {
      continue;
    }
    auto shader_it =
        shaders_.find({stored.description.vertex_shader_hash, xenos::ShaderType::kVertex});
    if (shader_it == shaders_.end()) {
      continue;
    }
    SpirvShaderTranslator::Modification native(stored.description.vertex_shader_modification);
    if (native.vertex.host_vertex_shader_type != Shader::HostVertexShaderType::kVertex ||
        (!native.vertex.native_vertex_streams &&
         (!REXCVAR_GET(native_vertex_buffers) ||
          !shader_it->second->has_static_vertex_addresses()))) {
      continue;
    }
    native.vertex.native_vertex_streams = !native.vertex.native_vertex_streams;
    PipelineDescription description = stored.description;
    description.vertex_shader_modification = native.value;
    pipeline_descriptions.push_back(description);
  }

  // Create the pipelines.
  g_shader_warmup_phase = 3;
  std::vector<PipelineCreationArguments> pipeline_creations;
  pipeline_creations.reserve(pipeline_descriptions.size());
  for (const PipelineDescription& pipeline_description : pipeline_descriptions) {
    auto find_it = pipelines_.find(pipeline_description);
    if (find_it != pipelines_.end()) {
      continue;
    }
    auto& pipeline = *pipelines_.emplace(pipeline_description, Pipeline()).first;
    PipelineCreationArguments creation_arguments;
    if (!TryGetPipelineCreationArgumentsForDescription(pipeline_description, &pipeline,
                                                       creation_arguments)) {
      pipelines_.erase(pipeline_description);
      continue;
    }
    uint32_t bound_rts = 0;
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (pipeline_description.render_targets[i].color_write_mask) {
        bound_rts |= uint32_t(1) << i;
      }
    }
    uint32_t shader_writes_color_targets =
        creation_arguments.pixel_shader
            ? creation_arguments.pixel_shader->shader().writes_color_targets()
            : 0;
    bool shader_writes_depth = creation_arguments.pixel_shader
                                   ? creation_arguments.pixel_shader->shader().writes_depth()
                                   : pipeline_description.depth_write_enable != 0;
    creation_arguments.priority = pipeline_util::CalculatePipelinePriority(
        bound_rts, shader_writes_color_targets, shader_writes_depth);
    pipeline_creations.push_back(creation_arguments);
  }

  g_shader_warmup_total =
      g_shader_warmup_done.load(std::memory_order_relaxed) + uint32_t(pipeline_creations.size());
  if (!pipeline_creations.empty()) {
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      startup_loading_ = true;
    }
    uint32_t logical_processor_count = rex::thread::logical_processor_count();
    if (!logical_processor_count) {
      // Pick some reasonable amount if couldn't determine the number of cores.
      logical_processor_count = 6;
    }
    size_t creation_thread_count;
    if (REXCVAR_GET(vulkan_pipeline_creation_threads) == 0) {
      creation_thread_count = 1;
    } else if (REXCVAR_GET(vulkan_pipeline_creation_threads) < 0) {
      creation_thread_count = std::max(logical_processor_count * 3 / 4, uint32_t(1));
#if REX_PLATFORM_ANDROID
      creation_thread_count = std::min(creation_thread_count, size_t(2));
#endif
    } else {
      creation_thread_count = std::min(uint32_t(REXCVAR_GET(vulkan_pipeline_creation_threads)),
                                       logical_processor_count);
    }
    if (!blocking) {
      // Vulkan currently doesn't support deferred pipeline handles at draw time,
      // so complete preload creation regardless of blocking mode.
      creation_thread_count = std::max(creation_thread_count, size_t(1));
    }
    creation_thread_count = std::min(creation_thread_count, pipeline_creations.size());

    std::atomic<size_t> next_creation_index(0);
    std::atomic<size_t> created_pipeline_count(0);
    auto creation_worker = [this, &pipeline_creations, &next_creation_index,
                            &created_pipeline_count]() {
      while (true) {
        size_t creation_index = next_creation_index.fetch_add(1);
        if (creation_index >= pipeline_creations.size()) {
          break;
        }
        if (EnsurePipelineCreated(pipeline_creations[creation_index])) {
          created_pipeline_count.fetch_add(1);
        }
        g_shader_warmup_done.fetch_add(1, std::memory_order_relaxed);
      }
    };

    if (creation_thread_count <= 1) {
      creation_worker();
    } else {
      std::vector<std::unique_ptr<rex::thread::Thread>> creation_threads;
      creation_threads.reserve(creation_thread_count);
      for (size_t i = 0; i < creation_thread_count; ++i) {
        std::unique_ptr<rex::thread::Thread> creation_thread =
            rex::thread::Thread::Create({}, creation_worker);
        assert_not_null(creation_thread);
        creation_thread->set_name("Vulkan Pipelines");
        creation_threads.push_back(std::move(creation_thread));
      }
      for (const auto& creation_thread : creation_threads) {
        rex::thread::Wait(creation_thread.get(), false);
      }
    }

    REXGPU_INFO("Created {} graphics pipelines from Vulkan storage ({} requested)",
                created_pipeline_count.load(), pipeline_creations.size());
    // Keep what was just compiled, in case the process is killed early.
    if (created_pipeline_count.load()) {
      SaveDriverPipelineCache();
    }
    driver_cache_saved_pipelines_ = pipelines_created_.load(std::memory_order_relaxed);
    driver_cache_saved_at_ = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      startup_loading_ = false;
    }
  }

  // If any pipeline descriptions were corrupted (or the whole file has excess
  // bytes in the end), truncate to the last valid pipeline description.
  // Compact filtered records and add the recipes atomically. Simply truncating
  // to the kept count would leave holes or extend the file with zero records.
  pipeline_storage_file_header.magic = pipeline_storage_magic;
  pipeline_storage_file_header.magic_api = pipeline_storage_magic_api;
  pipeline_storage_file_header.version_swapped = pipeline_storage_version_swapped;
  auto temporary = pipeline_storage_file_path;
  temporary += ".tmp";
  if (FILE* compacted = rex::filesystem::OpenFile(temporary, "wb")) {
    bool written = fwrite(&pipeline_storage_file_header, sizeof(pipeline_storage_file_header), 1,
                          compacted) == 1;
    if (!pipeline_stored_descriptions.empty()) {
      written = fwrite(pipeline_stored_descriptions.data(), sizeof(PipelineStoredDescription),
                       pipeline_stored_descriptions.size(),
                       compacted) == pipeline_stored_descriptions.size() &&
                written;
    }
    written = fclose(compacted) == 0 && written;
    if (written) {
      fclose(pipeline_storage_file_);
      std::error_code error;
      std::filesystem::rename(temporary, pipeline_storage_file_path, error);
      pipeline_storage_file_ = rex::filesystem::OpenFile(pipeline_storage_file_path, "a+b");
      if (!pipeline_storage_file_) {
        REXGPU_WARN("Could not reopen pipeline storage after preparation");
        fclose(shader_storage_file_);
        shader_storage_file_ = nullptr;
        return;
      }
    }
  }

  shader_storage_cache_root_ = cache_root;
  shader_storage_title_id_ = title_id;

  g_shader_warmup_active = false;

  // Start the storage writing thread.
  storage_write_flush_shaders_ = false;
  storage_write_flush_pipelines_ = false;
  storage_write_save_driver_cache_ = false;
  storage_write_thread_shutdown_ = false;
  storage_write_thread_ = rex::thread::Thread::Create({}, [this]() { StorageWriteThread(); });
  assert_not_null(storage_write_thread_);
  storage_write_thread_->set_name("Vulkan Storage writer");
}

void VulkanPipelineCache::ShutdownShaderStorage() {
  if (storage_write_thread_) {
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_thread_shutdown_ = true;
    }
    storage_write_request_cond_.notify_all();
    rex::thread::Wait(storage_write_thread_.get(), false);
    storage_write_thread_.reset();
  }
  storage_write_shader_queue_.clear();
  storage_write_pipeline_queue_.clear();

  if (pipeline_storage_file_) {
    fclose(pipeline_storage_file_);
    pipeline_storage_file_ = nullptr;
    pipeline_storage_file_flush_needed_ = false;
  }

  if (shader_storage_file_) {
    fclose(shader_storage_file_);
    shader_storage_file_ = nullptr;
    shader_storage_file_flush_needed_ = false;
  }

  shader_storage_cache_root_.clear();
  shader_storage_title_id_ = 0;
}

void VulkanPipelineCache::SaveDriverPipelineCache() {
  std::lock_guard<std::mutex> lock(driver_cache_save_mutex_);
  if (vk_pipeline_cache_ == VK_NULL_HANDLE || vk_pipeline_cache_path_.empty()) {
    return;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  // Compiler workers may grow the cache between the size query and the read.
  // Retry once. A partial snapshot must not replace a complete cache on disk.
  std::vector<uint8_t> pc_data;
  size_t pc_size = 0;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (dfn.vkGetPipelineCacheData(vulkan_device->device(), vk_pipeline_cache_, &pc_size,
                                   nullptr) != VK_SUCCESS || !pc_size) {
      return;
    }
    pc_data.resize(pc_size);
    VkResult result = dfn.vkGetPipelineCacheData(vulkan_device->device(), vk_pipeline_cache_,
                                                 &pc_size, pc_data.data());
    if (result == VK_INCOMPLETE && !attempt) {
      continue;
    }
    if (result != VK_SUCCESS || !pc_size) {
      return;
    }
    pc_data.resize(pc_size);
    break;
  }
  // Through a temporary file, so a process killed while writing keeps the
  // previous cache instead of a truncated one.
  std::filesystem::path temporary = vk_pipeline_cache_path_;
  temporary += ".tmp";
  FILE* pc_file = rex::filesystem::OpenFile(temporary, "wb");
  if (!pc_file) {
    return;
  }
  bool written = fwrite(pc_data.data(), 1, pc_size, pc_file) == pc_size;
  written = fclose(pc_file) == 0 && written;
  std::error_code error;
  if (written) {
    std::filesystem::rename(temporary, vk_pipeline_cache_path_, error);
  }
  if (!written || error) {
    std::filesystem::remove(temporary, error);
    return;
  }
  REXGPU_INFO("VulkanPipelineCache: saved {} bytes of driver pipeline cache", pc_size);
}

void VulkanPipelineCache::EndSubmission() {
  // Keep the driver's compiled pipelines on disk while playing: at most every
  // 30 seconds, and only after new ones were created.
  if (storage_write_thread_) {
    size_t created = pipelines_created_.load(std::memory_order_relaxed);
    auto now = std::chrono::steady_clock::now();
    if (created != driver_cache_saved_pipelines_ &&
        now - driver_cache_saved_at_ >= std::chrono::seconds(30)) {
      driver_cache_saved_pipelines_ = created;
      driver_cache_saved_at_ = now;
      {
        std::lock_guard<std::mutex> lock(storage_write_request_lock_);
        storage_write_save_driver_cache_ = true;
      }
      storage_write_request_cond_.notify_one();
    }
  }

  if (shader_storage_file_flush_needed_ || pipeline_storage_file_flush_needed_) {
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      if (shader_storage_file_flush_needed_) {
        storage_write_flush_shaders_ = true;
      }
      if (pipeline_storage_file_flush_needed_) {
        storage_write_flush_pipelines_ = true;
      }
    }
    storage_write_request_cond_.notify_one();
    shader_storage_file_flush_needed_ = false;
    pipeline_storage_file_flush_needed_ = false;
  }

  if (!creation_threads_.empty()) {
    bool startup_loading = false;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      startup_loading = startup_loading_;
    }
    if (startup_loading) {
      creation_request_cond_.notify_one();
    } else {
      // Help worker threads on the processor thread to reduce warm-up latency.
      CreateQueuedPipelinesOnProcessorThread();
      bool await_creation_completion_event;
      {
        std::lock_guard<std::mutex> lock(creation_request_lock_);
        // The queue is empty because of CreateQueuedPipelinesOnProcessorThread,
        // only check in-flight creation by worker threads.
        await_creation_completion_event = creation_threads_busy_ != 0;
        if (await_creation_completion_event) {
          creation_completion_event_->Reset();
          creation_completion_set_event_ = true;
        }
      }
      if (await_creation_completion_event) {
        creation_request_cond_.notify_one();
        rex::thread::Wait(creation_completion_event_.get(), false);
      }
    }
  }

  ProcessDeferredPipelineDestructions(false);
}

void VulkanPipelineCache::WriteShaderInventory() const {
  std::string path = REXCVAR_GET(shader_inventory_csv);
  if (path.empty()) {
    return;
  }
  FILE* file = fopen(path.c_str(), "w");
  if (!file) {
    REXGPU_WARN("Failed to open shader inventory file: {}", path);
    return;
  }
  fputs("vs_hash,vs_modification,ps_hash,ps_modification\n", file);
  for (const auto& pipeline_pair : pipelines_) {
    const PipelineDescription& description = pipeline_pair.first;
    fprintf(file, "%016llX,%016llX,%016llX,%016llX\n",
            static_cast<unsigned long long>(description.vertex_shader_hash),
            static_cast<unsigned long long>(description.vertex_shader_modification),
            static_cast<unsigned long long>(description.pixel_shader_hash),
            static_cast<unsigned long long>(description.pixel_shader_modification));
  }
  fclose(file);
  REXGPU_INFO("Wrote shader inventory ({} pipeline variants, {} translated shaders) to {}",
              pipelines_.size(), shaders_.size(), path);
}

void VulkanPipelineCache::WritePipelineInventory() const {
  std::string path = REXCVAR_GET(pipeline_inventory_json);
  if (path.empty()) {
    return;
  }
  FILE* file = fopen(path.c_str(), "w");
  if (!file) {
    REXGPU_WARN("Failed to open pipeline inventory file: {}", path);
    return;
  }
  for (const auto& pipeline_pair : pipelines_) {
    const PipelineDescription& d = pipeline_pair.first;
    const VulkanRenderTargetCache::RenderPassKey& rp = d.render_pass_key;
    fprintf(file,
            "{\"vs\":\"%016llX\",\"vs_mod\":\"%016llX\",\"ps\":\"%016llX\","
            "\"ps_mod\":\"%016llX\","
            "\"msaa_samples\":%u,\"depth_and_color_used\":%u,\"depth_format\":%u,"
            "\"color_formats\":[%u,%u,%u,%u],\"color_transfer_formats\":%u,"
            "\"geometry_shader\":%u,\"primitive_topology\":%u,\"primitive_restart\":%u,"
            "\"tessellation_mode\":%u,"
            "\"depth_clamp\":%u,\"polygon_mode\":%u,\"cull_front\":%u,\"cull_back\":%u,"
            "\"front_face_cw\":%u,\"rasterizer_discard\":%u,"
            "\"depth_write\":%u,\"depth_compare\":%u,\"stencil_test\":%u,"
            "\"stencil_front\":[%u,%u,%u,%u],\"stencil_back\":[%u,%u,%u,%u],"
            "\"sample_rate_shading\":%u,",
            static_cast<unsigned long long>(d.vertex_shader_hash),
            static_cast<unsigned long long>(d.vertex_shader_modification),
            static_cast<unsigned long long>(d.pixel_shader_hash),
            static_cast<unsigned long long>(d.pixel_shader_modification),
            uint32_t(rp.msaa_samples), uint32_t(rp.depth_and_color_used),
            uint32_t(rp.depth_format), uint32_t(rp.color_0_view_format),
            uint32_t(rp.color_1_view_format), uint32_t(rp.color_2_view_format),
            uint32_t(rp.color_3_view_format), uint32_t(rp.color_rts_use_transfer_formats),
            uint32_t(d.geometry_shader), uint32_t(d.primitive_topology),
            uint32_t(d.primitive_restart), uint32_t(d.tessellation_mode),
            uint32_t(d.depth_clamp_enable), uint32_t(d.polygon_mode), uint32_t(d.cull_front),
            uint32_t(d.cull_back), uint32_t(d.front_face_clockwise),
            uint32_t(d.rasterizer_discard), uint32_t(d.depth_write_enable),
            uint32_t(d.depth_compare_op), uint32_t(d.stencil_test_enable),
            uint32_t(d.stencil_front_fail_op), uint32_t(d.stencil_front_pass_op),
            uint32_t(d.stencil_front_depth_fail_op), uint32_t(d.stencil_front_compare_op),
            uint32_t(d.stencil_back_fail_op), uint32_t(d.stencil_back_pass_op),
            uint32_t(d.stencil_back_depth_fail_op), uint32_t(d.stencil_back_compare_op),
            uint32_t(d.sample_rate_shading));
    fputs("\"render_targets\":[", file);
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      const PipelineRenderTarget& rt = d.render_targets[i];
      fprintf(file,
              "%s{\"src_color\":%u,\"dst_color\":%u,\"color_op\":%u,\"src_alpha\":%u,"
              "\"dst_alpha\":%u,\"alpha_op\":%u,\"write_mask\":%u}",
              i ? "," : "", uint32_t(rt.src_color_blend_factor),
              uint32_t(rt.dst_color_blend_factor), uint32_t(rt.color_blend_op),
              uint32_t(rt.src_alpha_blend_factor), uint32_t(rt.dst_alpha_blend_factor),
              uint32_t(rt.alpha_blend_op), uint32_t(rt.color_write_mask));
    }
    fputs("]}\n", file);
  }
  fclose(file);
  REXGPU_INFO("Wrote pipeline state inventory ({} pipelines) to {}", pipelines_.size(), path);
}

void VulkanPipelineCache::Shutdown() {
  if (aot_exported_) {
    REXGPU_INFO("VulkanPipelineCache: exported {} shader translations to {}", aot_exported_,
                REXCVAR_GET(aot_export_path));
  }
  if (!aot_set_dir_.empty() || !translated_set_dir_.empty()) {
    REXGPU_INFO("VulkanPipelineCache: AOT shader loads {} hit / {} translated at runtime",
                aot_hits_, aot_misses_);
  }
  WriteShaderInventory();
  WritePipelineInventory();
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
    const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
    SaveDriverPipelineCache();
    dfn.vkDestroyPipelineCache(vulkan_device->device(), vk_pipeline_cache_, nullptr);
    vk_pipeline_cache_ = VK_NULL_HANDLE;
  }

  // Shut down creation threads before destroying any pipelines they may touch.
  if (!creation_threads_.empty()) {
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      creation_threads_shutdown_from_ = 0;
    }
    creation_request_cond_.notify_all();
    for (size_t i = 0; i < creation_threads_.size(); ++i) {
      rex::thread::Wait(creation_threads_[i].get(), false);
    }
    creation_threads_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    while (!creation_queue_.empty()) {
      creation_queue_.pop();
    }
    creation_threads_busy_ = 0;
    startup_loading_ = false;
    creation_completion_set_event_ = false;
    creation_threads_shutdown_from_ = SIZE_MAX;
  }
  creation_completion_event_.reset();

  ShutdownShaderStorage();

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  ProcessDeferredPipelineDestructions(true);

  // Destroy all pipelines.
  last_pipeline_ = nullptr;
  for (const auto& [key, pipeline] : vertex_memexport_compute_pipelines_) {
    if (pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline, nullptr);
    }
  }
  vertex_memexport_compute_pipelines_.clear();
  for (const auto& pipeline_pair : pipelines_) {
    VkPipeline pipeline = pipeline_pair.second.pipeline.load(std::memory_order_acquire);
    if (pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline, nullptr);
    }
  }
  pipelines_.clear();

  // Destroy all internal shaders.
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         depth_only_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         depth_float24_truncate_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         depth_float24_round_fragment_shader_);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                         placeholder_pixel_shader_);
  if (tessellation_indexed_vertex_shader_ != VK_NULL_HANDLE) {
    dfn.vkDestroyShaderModule(device, tessellation_indexed_vertex_shader_, nullptr);
    tessellation_indexed_vertex_shader_ = VK_NULL_HANDLE;
  }
  if (tessellation_adaptive_vertex_shader_ != VK_NULL_HANDLE) {
    dfn.vkDestroyShaderModule(device, tessellation_adaptive_vertex_shader_, nullptr);
    tessellation_adaptive_vertex_shader_ = VK_NULL_HANDLE;
  }
  tessellation_indexed_vertex_shader_attempted_ = false;
  tessellation_adaptive_vertex_shader_attempted_ = false;
  for (const auto& tessellation_control_shader_pair : tessellation_control_shaders_) {
    if (tessellation_control_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, tessellation_control_shader_pair.second, nullptr);
    }
  }
  tessellation_control_shaders_.clear();
  for (const auto& smooth_tessellation_shader_pair : smooth_tessellation_shaders_) {
    if (smooth_tessellation_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, smooth_tessellation_shader_pair.second, nullptr);
    }
  }
  smooth_tessellation_shaders_.clear();
  smooth_tessellation_translations_.clear();
  for (const auto& geometry_shader_pair : geometry_shaders_) {
    if (geometry_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, geometry_shader_pair.second, nullptr);
    }
  }
  geometry_shaders_.clear();

  // Destroy all translated shaders.
  for (auto it : shaders_) {
    delete it.second;
  }
  shaders_.clear();
  shader_storage_index_ = 0;
  texture_binding_layout_map_.clear();
  texture_binding_layouts_.clear();

  // Shut down shader translation.
  shader_translator_.reset();
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address, uint32_t dword_count) {
  // Hash the input memory and lookup the shader.
  return LoadShader(shader_type, host_address, dword_count,
                    XXH3_64bits(host_address, dword_count * sizeof(uint32_t)));
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const uint32_t* host_address, uint32_t dword_count,
                                              uint64_t data_hash) {
  const ShaderCacheKey key{data_hash, shader_type};
  auto it = shaders_.find(key);
  if (it != shaders_.end()) {
    // Shader has been previously loaded.
    return it->second;
  }
  // Always create the shader and stash it away.
  // We need to track it even if it fails translation so we know not to try
  // again.
  VulkanShader* shader = new VulkanShader(command_processor_.GetVulkanDevice(), shader_type,
                                          data_hash, host_address, dword_count);
  shaders_.emplace(key, shader);
  return shader;
}

SpirvShaderTranslator::Modification VulkanPipelineCache::GetCurrentVertexShaderModification(
    const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
    uint32_t interpolator_mask, bool ps_param_gen_used) const {
  assert_true(shader.type() == xenos::ShaderType::kVertex);
  assert_true(shader.is_ucode_analyzed());
  const auto& regs = register_file_;
  const auto& device_properties = command_processor_.GetVulkanDevice()->properties();

  SpirvShaderTranslator::Modification modification(
      shader_translator_->GetDefaultVertexShaderModification(
          shader.GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().vs_num_reg),
          host_vertex_shader_type));

  modification.vertex.interpolator_mask = interpolator_mask;
  if (Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type)) {
    modification.vertex.tessellation_mode = uint32_t(regs.Get<reg::VGT_HOS_CNTL>().tess_mode);
  } else {
    modification.vertex.tessellation_mode = 0;
  }

  auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  uint32_t user_clip_planes = pa_cl_clip_cntl.clip_disable ? 0 : pa_cl_clip_cntl.ucp_ena;
  if (user_clip_planes) {
    if (pa_cl_clip_cntl.ucp_cull_only_ena && device_properties.shaderCullDistance) {
      modification.vertex.user_clip_plane_cull = 1;
    } else if (!device_properties.shaderClipDistance && device_properties.shaderCullDistance) {
      // Fallback if clip distances are unavailable.
      modification.vertex.user_clip_plane_cull = 1;
    } else if (!device_properties.shaderClipDistance) {
      // No supported clip/cull built-in for user clip planes.
      user_clip_planes = 0;
      modification.vertex.user_clip_plane_cull = 0;
    } else {
      modification.vertex.user_clip_plane_cull = 0;
    }
  } else {
    modification.vertex.user_clip_plane_cull = 0;
  }
  modification.vertex.user_clip_plane_count = rex::bit_count(user_clip_planes);
  modification.vertex.point_ps_ucp_mode = pa_cl_clip_cntl.ps_ucp_mode;

  if (host_vertex_shader_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip) {
    modification.vertex.output_point_parameters = uint32_t(ps_param_gen_used);
  } else {
    modification.vertex.output_point_parameters =
        uint32_t((shader.writes_point_size_edge_flag_kill_vertex() & 0b001) &&
                 regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  }
  modification.vertex.vertex_kill_and = uint32_t(
      device_properties.shaderCullDistance &&
      (shader.writes_point_size_edge_flag_kill_vertex() & 0b100) && !pa_cl_clip_cntl.vtx_kill_or);

  return modification;
}

SpirvShaderTranslator::Modification VulkanPipelineCache::GetCurrentPixelShaderModification(
    const Shader& shader, uint32_t interpolator_mask, uint32_t param_gen_pos,
    reg::RB_DEPTHCONTROL normalized_depth_control) const {
  assert_true(shader.type() == xenos::ShaderType::kPixel);
  assert_true(shader.is_ucode_analyzed());
  const auto& regs = register_file_;

  SpirvShaderTranslator::Modification modification(
      shader_translator_->GetDefaultPixelShaderModification(
          shader.GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().ps_num_reg)));

  modification.pixel.interpolator_mask = interpolator_mask;
  modification.pixel.interpolators_centroid =
      interpolator_mask & ~xenos::GetInterpolatorSamplingPattern(
                              regs.Get<reg::RB_SURFACE_INFO>().msaa_samples,
                              regs.Get<reg::SQ_CONTEXT_MISC>().sc_sample_cntl,
                              regs.Get<reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);

  if (param_gen_pos < xenos::kMaxInterpolators) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = param_gen_pos;
    modification.pixel.param_gen_point =
        uint32_t(regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  } else {
    modification.pixel.param_gen_enable = 0;
    modification.pixel.param_gen_interpolator = 0;
    modification.pixel.param_gen_point = 0;
  }

  // The plain texture variant: every component of every texture the shader
  // fetches is unsigned. The texture cache gives the shader the same swizzled
  // signs (and unsigned ones for textures it doesn't bind).
  if (REXCVAR_GET(texture_fetch_fast_path) && !shader.texture_bindings().empty() &&
      command_processor_.GetVulkanDevice()->properties().imageViewFormatSwizzle) {
    constexpr uint8_t kSwizzledSignsUnsigned =
        uint8_t(xenos::TextureSign::kUnsigned) * uint8_t(0b01010101);
    bool textures_plain = true;
    for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
      if (texture_util::SwizzleSigns(regs.GetTextureFetch(binding.fetch_constant)) !=
          kSwizzledSignsUnsigned) {
        textures_plain = false;
        break;
      }
    }
    modification.pixel.textures_plain = uint32_t(textures_plain);
  }

  // The level 0 variant: every texture the shader fetches has a single mip
  // level (no mip address), no anisotropic filtering (without mips, the texture
  // cache takes it only from the fetch constant) and the same magnification
  // and minification filter (the texture cache samples linearly exactly where
  // the fetch constant says linear), so gradients can't change the results.
  if (REXCVAR_GET(texture_fetch_fast_path) && !shader.texture_bindings().empty()) {
    bool textures_level0 = true;
    for (const Shader::TextureBinding& binding : shader.texture_bindings()) {
      xenos::xe_gpu_texture_fetch_t fetch = regs.GetTextureFetch(binding.fetch_constant);
      if ((fetch.mip_address & 0x1FFFF) != 0 ||
          fetch.aniso_filter != xenos::AnisoFilter::kDisabled ||
          (fetch.mag_filter == xenos::TextureFilter::kLinear) !=
              (fetch.min_filter == xenos::TextureFilter::kLinear)) {
        textures_level0 = false;
        break;
      }
    }
    modification.pixel.textures_level0 = uint32_t(textures_level0);
  }

  if (render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    using DepthStencilMode = SpirvShaderTranslator::Modification::DepthStencilMode;
    if (render_target_cache_.depth_float24_convert_in_pixel_shader() &&
        normalized_depth_control.z_enable &&
        regs.Get<reg::RB_DEPTH_INFO>().depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
      // For host D32 depth, emulate guest D24FS8 float24 depth behavior.
      modification.pixel.depth_stencil_mode = render_target_cache_.depth_float24_round()
                                                  ? DepthStencilMode::kFloat24Rounding
                                                  : DepthStencilMode::kFloat24Truncating;
    } else {
      if (shader.implicit_early_z_write_allowed() &&
          (!shader.writes_color_target(0) ||
           !draw_util::DoesCoverageDependOnAlpha(regs.Get<reg::RB_COLORCONTROL>()))) {
        modification.pixel.depth_stencil_mode = DepthStencilMode::kEarlyHint;
      } else {
        modification.pixel.depth_stencil_mode = DepthStencilMode::kNoModifiers;
      }
    }
  }

  return modification;
}

std::filesystem::path VulkanPipelineCache::GetAotShaderRoot() const {
  auto aot_dir = rex::to_path(REXCVAR_GET(aot_shader_path));
  if (aot_dir.empty()) {
    std::filesystem::path packaged_dir = rex::filesystem::GetExecutableFolder() / "native_shaders";
    std::error_code packaged_dir_error;
    if (!std::filesystem::is_directory(packaged_dir, packaged_dir_error)) {
      return {};
    }
    aot_dir = packaged_dir;
  }
  return aot_dir;
}

std::string VulkanPipelineCache::GetTranslatorConfiguration() const {
  // Only what the translated modules depend on, so a set made on one device is
  // served on every device that would translate the same modules: the shared
  // memory binding count instead of the exact storage buffer range, no
  // features the translator doesn't read (or only asserts), and sample
  // interlock only for the interlocked render target path. set_format changes
  // with the fields (tools/native-renderer/check_translated_set.py checks the
  // shipped set for it).
  SpirvShaderTranslator::Features features(command_processor_.GetVulkanDevice());
  bool fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  std::string configuration = fmt::format(
      "set_format=3 translator_source={} spirv_version={:X} shared_memory_bindings_log2={} "
      "full_draw_index_uint32={} image_view_format_swizzle={} "
      "vertex_pipeline_stores_and_atomics={} fragment_stores_and_atomics={} "
      "signed_zero_inf_nan_preserve_float32={} denorm_flush_to_zero_float32={} "
      "rounding_mode_rte_float32={} demote_to_helper_invocation={} sample_rate_shading={} "
      "msaa_2x_attachments={} msaa_2x_no_attachments={} render_target_path={}",
      REX_SHADER_TRANSLATOR_HASH, features.spirv_version,
      SpirvShaderTranslator::GetSharedMemoryStorageBufferCountLog2(
          features.max_storage_buffer_range),
      int(features.full_draw_index_uint32), int(features.image_view_format_swizzle),
      int(features.vertex_pipeline_stores_and_atomics), int(features.fragment_stores_and_atomics),
      int(features.signed_zero_inf_nan_preserve_float32),
      int(features.denorm_flush_to_zero_float32), int(features.rounding_mode_rte_float32),
      int(features.demote_to_helper_invocation), int(features.sample_rate_shading),
      int(render_target_cache_.msaa_2x_attachments_supported()),
      int(render_target_cache_.msaa_2x_no_attachments_supported()),
      fragment_shader_interlock ? "fsi" : "host");
  if (fragment_shader_interlock) {
    configuration += fmt::format(" fragment_shader_sample_interlock={}",
                                 int(features.fragment_shader_sample_interlock));
  }
  return configuration;
}

std::filesystem::path VulkanPipelineCache::FindTranslatedShaderSet() {
  std::filesystem::path root = GetAotShaderRoot();
  if (root.empty()) {
    return {};
  }
  std::filesystem::path set_dir = root / "translated";
  uint32_t scale_x = render_target_cache_.draw_resolution_scale_x();
  uint32_t scale_y = render_target_cache_.draw_resolution_scale_y();
  if (scale_x != 1 || scale_y != 1) {
    set_dir /= fmt::format("scale{}x{}", scale_x, scale_y);
  }
  std::error_code set_dir_error;
  if (!std::filesystem::is_directory(set_dir, set_dir_error)) {
    return {};
  }
  uint32_t version = 0;
  FILE* version_file = rex::filesystem::OpenFile(set_dir / "translator_version.txt", "rb");
  if (version_file) {
    if (fscanf(version_file, "%u", &version) != 1) {
      version = 0;
    }
    fclose(version_file);
  }
  std::string set_configuration;
  FILE* configuration_file =
      rex::filesystem::OpenFile(set_dir / "translator_configuration.txt", "rb");
  if (configuration_file) {
    char line[1024];
    if (fgets(line, sizeof(line), configuration_file)) {
      set_configuration = line;
      while (!set_configuration.empty() &&
             (set_configuration.back() == '\n' || set_configuration.back() == '\r')) {
        set_configuration.pop_back();
      }
    }
    fclose(configuration_file);
  }
  const std::string current_configuration = GetTranslatorConfiguration();
  bool compatible = set_configuration == current_configuration;
  if (!compatible && version == SpirvShaderTranslator::kTranslatedModuleVersion) {
    // Keep the source, math controls, SPIR-V version and all other fields exact.
    // Two device differences can be harmless for a read-only shader: unused
    // vertex exports, and a smaller descriptor array for compact native inputs.
    // Eligibility is checked per translation below; never apply this to a
    // physical-address shader just because the directory is usable.
    using Fields = std::map<std::string, std::string>;
    auto parse = [](const std::string& text, Fields& fields) {
      std::istringstream input(text);
      std::string field;
      while (input >> field) {
        size_t equals = field.find('=');
        if (!equals || equals == std::string::npos || equals + 1 == field.size() ||
            !fields.emplace(field.substr(0, equals), field.substr(equals + 1)).second) {
          return false;
        }
      }
      return !fields.empty();
    };
    Fields stored, current;
    if (parse(set_configuration, stored) && parse(current_configuration, current)) {
      const char* writes = "vertex_pipeline_stores_and_atomics";
      const char* bindings = "shared_memory_bindings_log2";
      auto flag = [](const std::string& value) { return value == "0" || value == "1"; };
      auto binding_count = [](const std::string& value) {
        return value == "0" || value == "1" || value == "2";
      };
      if (flag(stored[writes]) && flag(current[writes]) && binding_count(stored[bindings]) &&
          binding_count(current[bindings]) && stored[bindings] <= current[bindings]) {
        bool writes_differ = stored[writes] != current[writes];
        bool bindings_differ = stored[bindings] != current[bindings];
        stored.erase(writes);
        current.erase(writes);
        stored.erase(bindings);
        current.erase(bindings);
        compatible =
            stored == current && (!bindings_differ || current["render_target_path"] == "host");
        if (compatible) {
          translated_set_vertex_writes_differ_ = writes_differ;
          translated_set_memory_bindings_differ_ = bindings_differ;
        }
      }
    }
  }
  if (version != SpirvShaderTranslator::kTranslatedModuleVersion || !compatible) {
    REXGPU_INFO(
        "VulkanPipelineCache: not using the translated shader set in {}: made by another "
        "translator version or configuration; shaders it has are translated at runtime",
        set_dir.string());
    return {};
  }
  REXGPU_INFO("VulkanPipelineCache: serving translated shaders from {}", set_dir.string());
  if (translated_set_vertex_writes_differ_ || translated_set_memory_bindings_differ_) {
    REXGPU_INFO(
        "VulkanPipelineCache: translated shaders require per-shader device checks "
        "(vertex writes differ: {}, memory bindings differ: {})",
        translated_set_vertex_writes_differ_, translated_set_memory_bindings_differ_);
  }
  return set_dir;
}

std::filesystem::path VulkanPipelineCache::FindAotShaderSet(
    const std::filesystem::path& root) const {
  std::filesystem::path aot_dir = root.empty() ? GetAotShaderRoot() : root;
  if (aot_dir.empty()) {
    return {};
  }
  // A module only fits the translator configuration it was made for, beyond
  // the shader and the modification its file name keys: the draw resolution
  // scale (the set for a scale other than 1x1 is in the scale<X>x<Y>
  // subdirectory), the render target path (render_target_path.txt, "host" if
  // absent - modules for host render targets write color outputs, which the
  // fragment shader interlock path doesn't have), and the image view swizzles
  // and float controls the modules rely on.
  std::filesystem::path set_dir(aot_dir);
  uint32_t scale_x = render_target_cache_.draw_resolution_scale_x();
  uint32_t scale_y = render_target_cache_.draw_resolution_scale_y();
  if (scale_x != 1 || scale_y != 1) {
    set_dir /= fmt::format("scale{}x{}", scale_x, scale_y);
  }
  std::error_code set_dir_error;
  if (!std::filesystem::is_directory(set_dir, set_dir_error)) {
    REXGPU_WARN(
        "VulkanPipelineCache: no ahead-of-time shader set for draw resolution scale {}x{} in {}; "
        "shaders are translated at runtime",
        scale_x, scale_y, set_dir.string());
    return {};
  }
  // A set made by an older translator can still contain fixed bugs, so it is
  // only used when made by this translator version.
  uint32_t version = 0;
  FILE* version_file = rex::filesystem::OpenFile(set_dir / "translator_version.txt", "rb");
  if (version_file) {
    if (fscanf(version_file, "%u", &version) != 1) {
      version = 0;
    }
    fclose(version_file);
  }
  if (version != SpirvShaderTranslator::kTranslatedModuleVersion) {
    REXGPU_WARN(
        "VulkanPipelineCache: ignoring the ahead-of-time shader set in {}: made by translator "
        "version {}, current is {}; shaders are translated at runtime",
        set_dir.string(), version, SpirvShaderTranslator::kTranslatedModuleVersion);
    return {};
  }
  char set_render_target_path[16] = "host";
  FILE* path_file = rex::filesystem::OpenFile(set_dir / "render_target_path.txt", "rb");
  if (path_file) {
    if (fscanf(path_file, "%15s", set_render_target_path) != 1) {
      std::strcpy(set_render_target_path, "host");
    }
    fclose(path_file);
  }
  const char* render_target_path =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock ? "fsi"
                                                                                       : "host";
  if (std::strcmp(set_render_target_path, render_target_path)) {
    REXGPU_WARN(
        "VulkanPipelineCache: ignoring the ahead-of-time shader set in {}: made for the {} "
        "render target path, the current one is {}; shaders are translated at runtime",
        set_dir.string(), set_render_target_path, render_target_path);
    return {};
  }
  SpirvShaderTranslator::Features features(command_processor_.GetVulkanDevice());
  // Native replacements are compiled for Vulkan 1.2 / SPIR-V 1.5. Vulkan
  // 1.1 devices can expose the required float controls without accepting
  // that module version. Older sets used the same compilation target.
  uint32_t native_spirv_version = spv::Spv_1_5;
  FILE* spirv_version_file = rex::filesystem::OpenFile(set_dir / "spirv_version.txt", "rb");
  if (spirv_version_file) {
    if (fscanf(spirv_version_file, "%x", &native_spirv_version) != 1) {
      native_spirv_version = UINT32_MAX;
    }
    fclose(spirv_version_file);
  }
  if (native_spirv_version > uint32_t(features.spirv_version)) {
    REXGPU_WARN(
        "VulkanPipelineCache: ignoring the ahead-of-time shader set in {}: its SPIR-V "
        "version {:X} exceeds the device's {:X}; shaders are translated at runtime",
        set_dir.string(), native_spirv_version, uint32_t(features.spirv_version));
    return {};
  }
  if (!features.image_view_format_swizzle || !features.signed_zero_inf_nan_preserve_float32 ||
      !features.denorm_flush_to_zero_float32 || !features.rounding_mode_rte_float32) {
    REXGPU_WARN(
        "VulkanPipelineCache: ignoring the ahead-of-time shader set in {}: the device lacks "
        "image view swizzles or float controls its modules rely on; shaders are translated at "
        "runtime",
        set_dir.string());
    return {};
  }
  REXGPU_INFO("VulkanPipelineCache: serving ahead-of-time shaders from {}", set_dir.string());
  return set_dir;
}

bool VulkanPipelineCache::TryLoadAotTranslation(VulkanShader::VulkanTranslation& translation,
                                                const char* stage) {
  if (!aot_set_checked_) {
    aot_set_checked_ = true;
    aot_set_dir_ = FindAotShaderSet();
    if (!device_aot_root_.empty()) {
      device_aot_set_dir_ = FindAotShaderSet(device_aot_root_);
    }
    translated_set_dir_ = FindTranslatedShaderSet();
  }
  if (aot_set_dir_.empty() && device_aot_set_dir_.empty() && translated_set_dir_.empty()) {
    return false;
  }
  // The directory the module comes from, which also has its binding sidecar.
  std::filesystem::path module_set_dir = aot_set_dir_;
  auto open_aot_module = [&](uint64_t modification) -> FILE* {
    if (aot_set_dir_.empty()) {
      return nullptr;
    }
    return rex::filesystem::OpenFile(
        aot_set_dir_ /
            fmt::format("{:016X}_{}_{:016X}.spv", translation.shader().ucode_data_hash(), stage,
                        modification),
        "rb");
  };
  FILE* aot_file = open_aot_module(translation.modification());
  if (!aot_file && !device_aot_set_dir_.empty()) {
    aot_file = rex::filesystem::OpenFile(
        device_aot_set_dir_ / fmt::format("{:016X}_{}_{:016X}.spv",
                                          translation.shader().ucode_data_hash(), stage,
                                          translation.modification()),
        "rb");
    if (aot_file) {
      module_set_dir = device_aot_set_dir_;
    }
  }
  bool translated_compatible = true;
  if (translated_set_vertex_writes_differ_ || translated_set_memory_bindings_differ_) {
    const auto& shader = translation.shader();
    translated_compatible = shader.memexport_eM_written() == 0;
    if (translated_compatible && translated_set_memory_bindings_differ_) {
      // PrepareNativeVertexStreams limits read-only snapshots, including the
      // expanded primitive index stream, to the device's storage-buffer range.
      // All addresses therefore select descriptor zero, even at the minimum
      // 128 MiB range.
      // A shader's array may be smaller than the pipeline layout (VUID 07991).
      // Pixel shaders without vertex fetches never read this buffer at all.
      SpirvShaderTranslator::Modification modification(translation.modification());
      translated_compatible =
          shader.type() == xenos::ShaderType::kVertex
              ? modification.vertex.native_vertex_streams && shader.has_static_vertex_addresses()
              : shader.vertex_bindings().empty();
    }
  }
  if (!aot_file && !translated_set_dir_.empty() && translated_compatible) {
    // Modules of runtime translations, for exactly this modification.
    aot_file = rex::filesystem::OpenFile(
        translated_set_dir_ / fmt::format("{:016X}_{}_{:016X}.spv",
                                          translation.shader().ucode_data_hash(), stage,
                                          translation.modification()),
        "rb");
    if (aot_file) {
      module_set_dir = translated_set_dir_;
    }
  }
  if (!aot_file && translation.shader().type() == xenos::ShaderType::kPixel) {
    // A module made without the plain or the level 0 texture variant handles
    // every texture signedness and filtering, so it serves those draws too:
    // try without the level 0 bit, then without the plain bit, then without
    // both.
    SpirvShaderTranslator::Modification modification(translation.modification());
    for (uint32_t clear : {1u, 2u, 3u}) {
      SpirvShaderTranslator::Modification general(modification);
      bool changed = false;
      if ((clear & 1) && general.pixel.textures_level0) {
        general.pixel.textures_level0 = 0;
        changed = true;
      }
      if ((clear & 2) && general.pixel.textures_plain) {
        general.pixel.textures_plain = 0;
        changed = true;
      }
      if (changed && (aot_file = open_aot_module(general.value))) {
        break;
      }
    }
  }
  if (!aot_file) {
    return false;
  }
  fseek(aot_file, 0, SEEK_END);
  long aot_size = ftell(aot_file);
  fseek(aot_file, 0, SEEK_SET);
  std::vector<uint8_t> aot_data;
  bool ok = false;
  if (aot_size > 0 && !(aot_size & 3)) {
    aot_data.resize(size_t(aot_size));
    ok = fread(aot_data.data(), 1, aot_data.size(), aot_file) == aot_data.size();
  }
  fclose(aot_file);
  if (!ok) {
    return false;
  }
  // The binding sidecar is mandatory: PostTranslation never runs for a
  // served module, and without the texture/sampler binding lists pipeline
  // layout construction walks empty structures (which crashed - in a loop,
  // through the guest exception handler - on the first boot that served
  // one). Missing sidecar means the set predates it: fall back to runtime
  // translation for safety.
  SpirvShader* spirv_shader = dynamic_cast<SpirvShader*>(&translation.shader());
  if (!spirv_shader) {
    return false;
  }
  std::filesystem::path bind_path =
      module_set_dir /
      fmt::format("{:016X}_{}.bind", translation.shader().ucode_data_hash(), stage);
  FILE* bind_file = rex::filesystem::OpenFile(bind_path, "rb");
  if (!bind_file) {
    return false;
  }
  std::vector<SpirvShader::TextureBinding> aot_textures;
  std::vector<SpirvShader::SamplerBinding> aot_samplers;
  bool bind_ok = false;
  {
    uint32_t magic = 0, tex_count = 0, samp_count = 0;
    if (fread(&magic, 4, 1, bind_file) == 1 && magic == 0x444E4258 &&
        fread(&tex_count, 4, 1, bind_file) == 1 && tex_count <= 64) {
      aot_textures.resize(tex_count);
      if (!tex_count || fread(aot_textures.data(), sizeof(aot_textures[0]), tex_count,
                              bind_file) == tex_count) {
        if (fread(&samp_count, 4, 1, bind_file) == 1 && samp_count <= 64) {
          aot_samplers.resize(samp_count);
          bind_ok = !samp_count || fread(aot_samplers.data(), sizeof(aot_samplers[0]),
                                         samp_count, bind_file) == samp_count;
        }
      }
    }
    fclose(bind_file);
  }
  if (!bind_ok) {
    return false;
  }
  spirv_shader->InstallBindingsFromPrecompiled(std::move(aot_textures),
                                               std::move(aot_samplers));
  translation.InstallPrecompiledBinary(std::move(aot_data));
  // The same setup as after a runtime translation: without the binding
  // layout IDs the command processor never bound a served shader's textures.
  if (!SetUpTranslatedShader(translation)) {
    return false;
  }
  ++aot_hits_;
  return true;
}

bool VulkanPipelineCache::EnsureShadersTranslated(VulkanShader::VulkanTranslation* vertex_shader,
                                                  VulkanShader::VulkanTranslation* pixel_shader) {
  // Edge flags are not supported yet (because polygon primitives are not).
  assert_true(register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdge &&
              register_file_.Get<reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                  xenos::VertexShaderExportMode::kPosition2VectorsEdgeKill);
  assert_false(register_file_.Get<reg::SQ_PROGRAM_CNTL>().gen_index_vtx);
  // Modification-aware translated-binary dump (dump_shaders alone only
  // writes ucode on Vulkan): the ground truth to diff an ahead-of-time
  // module against when a served pipeline misbehaves.
  auto dump_translated = [](Shader::Translation& translation, const char* stage) {
    const std::string& dump_dir = REXCVAR_GET(dump_shaders);
    if (dump_dir.empty() || !translation.is_valid()) {
      return;
    }
    std::filesystem::path dump_path =
        std::filesystem::path(dump_dir) /
        fmt::format("{:016X}_{}_{:016X}.translated.spv",
                    translation.shader().ucode_data_hash(), stage, translation.modification());
    FILE* dump_file = rex::filesystem::OpenFile(dump_path, "wb");
    if (dump_file) {
      fwrite(translation.translated_binary().data(), 1, translation.translated_binary().size(),
             dump_file);
      fclose(dump_file);
    }
  };
  if (!vertex_shader->is_translated()) {
    vertex_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
    if (!TryLoadAotTranslation(*vertex_shader, "vs") &&
        (++aot_misses_, !TranslateAnalyzedShader(*shader_translator_, *vertex_shader))) {
      REXGPU_ERROR("Failed to translate the vertex shader!");
      return false;
    }
    dump_translated(*vertex_shader, "vs");
  }
  if (!vertex_shader->is_valid()) {
    // Translation attempted previously, but not valid.
    return false;
  }
  if (pixel_shader != nullptr) {
    if (!pixel_shader->is_translated()) {
      // Analysis must run regardless of the AOT path - modification
      // derivation and texture binding info read it.
      pixel_shader->shader().AnalyzeUcode(ucode_disasm_buffer_);
      if (!TryLoadAotTranslation(*pixel_shader, "ps") &&
          (++aot_misses_, !TranslateAnalyzedShader(*shader_translator_, *pixel_shader))) {
        REXGPU_ERROR("Failed to translate the pixel shader!");
        return false;
      }
      dump_translated(*pixel_shader, "ps");
    }
    if (!pixel_shader->is_valid()) {
      // Translation attempted previously, but not valid.
      return false;
    }
  }
  return true;
}

bool VulkanPipelineCache::ConfigurePipeline(
    VulkanShader::VulkanTranslation* vertex_shader, VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, VkPipeline& pipeline_out,
    const PipelineLayoutProvider*& pipeline_layout_out, void** pipeline_handle_out,
    bool force_rasterizer_discard) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Ensure shaders are translated - needed now for GetCurrentStateDescription.
  if (!EnsureShadersTranslated(vertex_shader, pixel_shader)) {
    return false;
  }
  if (shader_storage_file_ &&
      vertex_shader->shader().ucode_storage_index() != shader_storage_index_) {
    vertex_shader->shader().set_ucode_storage_index(shader_storage_index_);
    assert_not_null(storage_write_thread_);
    shader_storage_file_flush_needed_ = true;
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_shader_queue_.push_back(&vertex_shader->shader());
    }
    storage_write_request_cond_.notify_all();
  }
  if (pixel_shader && shader_storage_file_ &&
      pixel_shader->shader().ucode_storage_index() != shader_storage_index_) {
    pixel_shader->shader().set_ucode_storage_index(shader_storage_index_);
    assert_not_null(storage_write_thread_);
    shader_storage_file_flush_needed_ = true;
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_shader_queue_.push_back(&pixel_shader->shader());
    }
    storage_write_request_cond_.notify_all();
  }

  PipelineDescription description;
  if (!GetCurrentStateDescription(vertex_shader, pixel_shader, primitive_processing_result,
                                  normalized_depth_control, normalized_color_mask, render_pass_key,
                                  description, force_rasterizer_discard)) {
    REXGPU_ERROR(
        "VulkanPipelineCache: GetCurrentStateDescription failed "
        "(guest_prim={}, host_prim={}, host_vs_type={}, tess_mode={}, host_reset={}, "
        "render_pass_key=0x{:08X})",
        uint32_t(primitive_processing_result.guest_primitive_type),
        uint32_t(primitive_processing_result.host_primitive_type),
        uint32_t(primitive_processing_result.host_vertex_shader_type),
        uint32_t(primitive_processing_result.tessellation_mode),
        uint32_t(primitive_processing_result.host_primitive_reset_enabled), render_pass_key.key);
    return false;
  }
  if (last_pipeline_ && last_pipeline_->first == description) {
    VkPipeline last_pipeline = last_pipeline_->second.pipeline.load(std::memory_order_acquire);
    const PipelineLayoutProvider* last_pipeline_layout =
        last_pipeline_->second.pipeline_layout.load(std::memory_order_acquire);
    if (last_pipeline != VK_NULL_HANDLE && last_pipeline_layout != nullptr) {
      pipeline_out = last_pipeline;
      pipeline_layout_out = last_pipeline_layout;
      if (pipeline_handle_out) {
        *pipeline_handle_out = const_cast<Pipeline*>(&last_pipeline_->second);
      }
      return true;
    }
  }

  bool use_async = REXCVAR_GET(async_shader_compilation) && !creation_threads_.empty() &&
                   pixel_shader && placeholder_pixel_shader_ != VK_NULL_HANDLE &&
                   !vertex_shader->shader().memexport_eM_written() &&
                   !pixel_shader->shader().memexport_eM_written();
  uint8_t async_priority = pipeline_util::kPriorityLowest;
  if (use_async) {
    uint32_t bound_rts =
        pipeline_util::GetBoundRTMaskFromNormalizedColorMask(normalized_color_mask);
    uint32_t shader_writes_color_targets =
        pixel_shader ? pixel_shader->shader().writes_color_targets() : 0;
    bool shader_writes_depth = pixel_shader ? pixel_shader->shader().writes_depth()
                                            : normalized_depth_control.z_write_enable != 0;
    async_priority = pipeline_util::CalculatePipelinePriority(
        bound_rts, shader_writes_color_targets, shader_writes_depth);
  }

  auto it = pipelines_.find(description);
  if (it != pipelines_.end()) {
    PROFILE_PIPELINE_CACHE_HIT();
    VkPipeline found_pipeline = it->second.pipeline.load(std::memory_order_acquire);
    if (found_pipeline == VK_NULL_HANDLE) {
      PipelineCreationArguments creation_arguments;
      if (!TryGetPipelineCreationArgumentsForDescription(description, &*it, creation_arguments) ||
          !EnsurePipelineCreated(creation_arguments)) {
        return false;
      }
      found_pipeline = it->second.pipeline.load(std::memory_order_acquire);
    }
    const PipelineLayoutProvider* found_pipeline_layout =
        it->second.pipeline_layout.load(std::memory_order_acquire);
    last_pipeline_ = &*it;
    pipeline_out = found_pipeline;
    pipeline_layout_out = found_pipeline_layout;
    if (pipeline_handle_out) {
      *pipeline_handle_out = &it->second;
    }
    return pipeline_out != VK_NULL_HANDLE && pipeline_layout_out != nullptr;
  }

  // Create the pipeline if not already existing.
  PROFILE_PIPELINE_CACHE_MISS();
  auto& pipeline = *pipelines_.emplace(description, Pipeline()).first;
  PipelineCreationArguments creation_arguments_real;
  if (!TryGetPipelineCreationArgumentsForDescription(description, &pipeline,
                                                     creation_arguments_real)) {
    pipelines_.erase(description);
    return false;
  }

  bool queued_async_creation = false;
  if (use_async) {
    creation_arguments_real.priority = async_priority;
    PipelineCreationArguments creation_arguments_placeholder;
    if (TryGetPipelineCreationArgumentsForDescription(description, &pipeline,
                                                      creation_arguments_placeholder, true)) {
      pipeline.second.is_placeholder.store(true, std::memory_order_release);
      if (EnsurePipelineCreated(creation_arguments_placeholder, placeholder_pixel_shader_)) {
        {
          std::lock_guard<std::mutex> lock(creation_request_lock_);
          creation_queue_.push(creation_arguments_real);
        }
        creation_request_cond_.notify_one();
        queued_async_creation = true;
      } else {
        pipeline.second.is_placeholder.store(false, std::memory_order_release);
      }
    }
  }

  if (!queued_async_creation && !EnsurePipelineCreated(creation_arguments_real)) {
    pipelines_.erase(description);
    return false;
  }
  if (!queued_async_creation) {
    pipeline.second.is_placeholder.store(false, std::memory_order_release);
  }

  if (pipeline_storage_file_) {
    assert_not_null(storage_write_thread_);
    pipeline_storage_file_flush_needed_ = true;
    {
      std::lock_guard<std::mutex> lock(storage_write_request_lock_);
      storage_write_pipeline_queue_.emplace_back();
      PipelineStoredDescription& stored_description = storage_write_pipeline_queue_.back();
      stored_description.description_hash = description.GetHash();
      std::memcpy(&stored_description.description, &description, sizeof(description));
    }
    storage_write_request_cond_.notify_all();
  }
  last_pipeline_ = &pipeline;
  pipeline_out = pipeline.second.pipeline.load(std::memory_order_acquire);
  pipeline_layout_out = pipeline.second.pipeline_layout.load(std::memory_order_acquire);
  if (pipeline_handle_out) {
    *pipeline_handle_out = &pipeline.second;
  }
  return pipeline_out != VK_NULL_HANDLE && pipeline_layout_out != nullptr;
}

bool VulkanPipelineCache::IsCreatingPipelines() const {
  std::lock_guard<std::mutex> lock(creation_request_lock_);
  if (creation_threads_.empty()) {
    return startup_loading_;
  }
  return startup_loading_ || !creation_queue_.empty() || creation_threads_busy_ != 0;
}

void VulkanPipelineCache::GetPipelineAndLayoutByHandle(
    void* handle, VkPipeline& pipeline_out, const PipelineLayoutProvider*& pipeline_layout_out,
    bool* is_placeholder_out) const {
  if (!handle) {
    pipeline_out = VK_NULL_HANDLE;
    pipeline_layout_out = nullptr;
    if (is_placeholder_out) {
      *is_placeholder_out = false;
    }
    return;
  }
  const auto* pipeline = reinterpret_cast<const Pipeline*>(handle);
  pipeline_out = pipeline->pipeline.load(std::memory_order_acquire);
  pipeline_layout_out = pipeline->pipeline_layout.load(std::memory_order_acquire);
  if (is_placeholder_out) {
    *is_placeholder_out = pipeline->is_placeholder.load(std::memory_order_acquire);
  }
}

VkPipeline VulkanPipelineCache::GetVertexMemExportComputePipeline(VulkanShader& shader,
                                                                  VkPipelineLayout layout,
                                                                  bool native_vertex_streams) {
  auto modification = GetCurrentVertexShaderModification(
      shader, Shader::HostVertexShaderType::kMemExportCompute, 0, false);
  modification.vertex.user_clip_plane_count = 0;
  modification.vertex.user_clip_plane_cull = 0;
  modification.vertex.vertex_kill_and = 0;
  modification.vertex.output_point_parameters = 0;
  modification.vertex.native_vertex_streams = native_vertex_streams;
  auto translation = static_cast<VulkanShader::VulkanTranslation*>(
      shader.GetOrCreateTranslation(modification.value));
  if (!EnsureShadersTranslated(translation, nullptr)) {
    return VK_NULL_HANDLE;
  }
  auto key = std::make_pair(translation, layout);
  auto found = vertex_memexport_compute_pipelines_.find(key);
  if (found != vertex_memexport_compute_pipelines_.end()) {
    return found->second;
  }
  const auto device = command_processor_.GetVulkanDevice();
  VkComputePipelineCreateInfo info = {};
  info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  info.stage.module = translation->shader_module();
  info.stage.pName = "main";
  info.layout = layout;
  VkPipeline pipeline = VK_NULL_HANDLE;
  if (device->functions().vkCreateComputePipelines(device->device(), vk_pipeline_cache_, 1, &info,
                                                   nullptr, &pipeline) != VK_SUCCESS) {
    REXGPU_ERROR("Failed to create vertex memory export compute pipeline for {:016X}",
                 shader.ucode_data_hash());
    return VK_NULL_HANDLE;
  }
  vertex_memexport_compute_pipelines_.emplace(key, pipeline);
  return pipeline;
}

bool VulkanPipelineCache::TranslateAnalyzedShader(SpirvShaderTranslator& translator,
                                                  VulkanShader::VulkanTranslation& translation) {
  VulkanShader& shader = static_cast<VulkanShader&>(translation.shader());

  // Perform translation.
  // If this fails the shader will be marked as invalid and ignored later.
  if (!translator.TranslateAnalyzedShader(translation)) {
    REXGPU_ERROR("Shader {:016X} translation failed; marking as ignored", shader.ucode_data_hash());
    return false;
  }
  if (!SetUpTranslatedShader(translation)) {
    return false;
  }
  ExportAotTranslation(translation);
  return true;
}

void VulkanPipelineCache::ExportAotTranslation(
    const VulkanShader::VulkanTranslation& translation) {
  std::filesystem::path export_root = rex::to_path(REXCVAR_GET(aot_export_path));
  if (export_root.empty()) {
    export_root = device_aot_root_;
  }
  if (export_root.empty() || !translation.is_valid()) {
    return;
  }
  std::lock_guard<std::mutex> lock(aot_export_mutex_);
  // The same layout as FindAotShaderSet expects.
  std::filesystem::path set_dir(export_root);
  uint32_t scale_x = render_target_cache_.draw_resolution_scale_x();
  uint32_t scale_y = render_target_cache_.draw_resolution_scale_y();
  if (scale_x != 1 || scale_y != 1) {
    set_dir /= fmt::format("scale{}x{}", scale_x, scale_y);
  }
  if (!aot_export_dir_ready_) {
    std::error_code create_error;
    std::filesystem::create_directories(set_dir, create_error);
    FILE* version_file = rex::filesystem::OpenFile(set_dir / "translator_version.txt", "wb");
    if (version_file) {
      fprintf(version_file, "%u\n", SpirvShaderTranslator::kTranslatedModuleVersion);
      fclose(version_file);
    }
    FILE* configuration_file =
        rex::filesystem::OpenFile(set_dir / "translator_configuration.txt", "wb");
    if (configuration_file) {
      fprintf(configuration_file, "%s\n", GetTranslatorConfiguration().c_str());
      fclose(configuration_file);
    }
    FILE* path_file = rex::filesystem::OpenFile(set_dir / "render_target_path.txt", "wb");
    if (path_file) {
      fputs(render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock
                ? "fsi\n"
                : "host\n",
            path_file);
      fclose(path_file);
    }
    aot_export_dir_ready_ = true;
    REXGPU_INFO("VulkanPipelineCache: exporting runtime shader translations to {}",
                set_dir.string());
  }
  const Shader& shader = translation.shader();
  const char* stage = shader.type() == xenos::ShaderType::kVertex ? "vs" : "ps";
  uint64_t hash = shader.ucode_data_hash();
  const std::vector<uint8_t>& binary = translation.translated_binary();
  const auto module_path =
      set_dir / fmt::format("{:016X}_{}_{:016X}.spv", hash, stage, translation.modification());
  auto module_temporary = module_path;
  module_temporary += ".tmp";
  FILE* module_file = rex::filesystem::OpenFile(module_temporary, "wb");
  if (!module_file) {
    return;
  }
  bool written = fwrite(binary.data(), 1, binary.size(), module_file) == binary.size();
  written = fclose(module_file) == 0 && written;
  std::error_code module_error;
  if (written) {
    std::filesystem::rename(module_temporary, module_path, module_error);
  }
  if (!written || module_error) {
    std::filesystem::remove(module_temporary, module_error);
    return;
  }
  // The binding sidecar TryLoadAotTranslation needs (the same for every
  // modification of the shader).
  const auto& spirv_shader = static_cast<const SpirvShader&>(shader);
  const auto& textures = spirv_shader.GetTextureBindingsAfterTranslation();
  const auto& samplers = spirv_shader.GetSamplerBindingsAfterTranslation();
  const auto bind_path = set_dir / fmt::format("{:016X}_{}.bind", hash, stage);
  auto bind_temporary = bind_path;
  bind_temporary += ".tmp";
  FILE* bind_file = rex::filesystem::OpenFile(bind_temporary, "wb");
  if (bind_file) {
    uint32_t magic = 0x444E4258;
    uint32_t texture_count = uint32_t(textures.size());
    uint32_t sampler_count = uint32_t(samplers.size());
    bool bind_written =
        fwrite(&magic, 4, 1, bind_file) == 1 && fwrite(&texture_count, 4, 1, bind_file) == 1 &&
        fwrite(textures.data(), sizeof(textures[0]), texture_count, bind_file) == texture_count &&
        fwrite(&sampler_count, 4, 1, bind_file) == 1 &&
        fwrite(samplers.data(), sizeof(samplers[0]), sampler_count, bind_file) == sampler_count;
    bind_written = fclose(bind_file) == 0 && bind_written;
    std::error_code error;
    if (bind_written) {
      std::filesystem::rename(bind_temporary, bind_path, error);
    }
    if (!bind_written || error) {
      std::filesystem::remove(bind_temporary, error);
    }
  }
  ++aot_exported_;
}

bool VulkanPipelineCache::SetUpTranslatedShader(VulkanShader::VulkanTranslation& translation) {
  VulkanShader& shader = static_cast<VulkanShader&>(translation.shader());
  if (translation.GetOrCreateShaderModule() == VK_NULL_HANDLE) {
    return false;
  }

  // TODO(Triang3l): Log that the shader has been successfully translated in
  // common code.

  // Set up the texture binding layout.
  if (shader.EnterBindingLayoutUserUIDSetup()) {
    // Obtain the unique IDs of the binding layout if there are any texture
    // bindings, for invalidation in the command processor.
    size_t texture_binding_layout_uid = kLayoutUIDEmpty;
    const std::vector<VulkanShader::TextureBinding>& texture_bindings =
        shader.GetTextureBindingsAfterTranslation();
    size_t texture_binding_count = texture_bindings.size();
    if (texture_binding_count) {
      size_t texture_binding_layout_bytes =
          texture_binding_count * sizeof(*texture_bindings.data());
      uint64_t texture_binding_layout_hash =
          XXH3_64bits(texture_bindings.data(), texture_binding_layout_bytes);
      auto found_range = texture_binding_layout_map_.equal_range(texture_binding_layout_hash);
      for (auto it = found_range.first; it != found_range.second; ++it) {
        if (it->second.vector_span_length == texture_binding_count &&
            !std::memcmp(texture_binding_layouts_.data() + it->second.vector_span_offset,
                         texture_bindings.data(), texture_binding_layout_bytes)) {
          texture_binding_layout_uid = it->second.uid;
          break;
        }
      }
      if (texture_binding_layout_uid == kLayoutUIDEmpty) {
        static_assert(kLayoutUIDEmpty == 0,
                      "Layout UID is size + 1 because it's assumed that 0 is the UID for "
                      "an empty layout");
        texture_binding_layout_uid = texture_binding_layout_map_.size() + 1;
        LayoutUID new_uid;
        new_uid.uid = texture_binding_layout_uid;
        new_uid.vector_span_offset = texture_binding_layouts_.size();
        new_uid.vector_span_length = texture_binding_count;
        texture_binding_layouts_.resize(new_uid.vector_span_offset + texture_binding_count);
        std::memcpy(texture_binding_layouts_.data() + new_uid.vector_span_offset,
                    texture_bindings.data(), texture_binding_layout_bytes);
        texture_binding_layout_map_.emplace(texture_binding_layout_hash, new_uid);
      }
    }
    shader.SetTextureBindingLayoutUserUID(texture_binding_layout_uid);

    // Use the sampler count for samplers because it's the only thing that must
    // be the same for layouts to be compatible in this case
    // (instruction-specified parameters are used as overrides for creating
    // actual samplers).
    static_assert(kLayoutUIDEmpty == 0,
                  "Empty layout UID is assumed to be 0 because for bindful samplers, the "
                  "UID is their count");
    shader.SetSamplerBindingLayoutUserUID(shader.GetSamplerBindingsAfterTranslation().size());
  }

  return true;
}

void VulkanPipelineCache::WritePipelineRenderTargetDescription(
    reg::RB_BLENDCONTROL blend_control, uint32_t write_mask,
    PipelineRenderTarget& render_target_out) const {
  if (write_mask) {
    assert_zero(write_mask & ~uint32_t(0b1111));
    // 32 because of 0x1F mask, for safety (all unknown to zero).
    static const PipelineBlendFactor kBlendFactorMap[32] = {
        /*  0 */ PipelineBlendFactor::kZero,
        /*  1 */ PipelineBlendFactor::kOne,
        /*  2 */ PipelineBlendFactor::kZero,  // ?
        /*  3 */ PipelineBlendFactor::kZero,  // ?
        /*  4 */ PipelineBlendFactor::kSrcColor,
        /*  5 */ PipelineBlendFactor::kOneMinusSrcColor,
        /*  6 */ PipelineBlendFactor::kSrcAlpha,
        /*  7 */ PipelineBlendFactor::kOneMinusSrcAlpha,
        /*  8 */ PipelineBlendFactor::kDstColor,
        /*  9 */ PipelineBlendFactor::kOneMinusDstColor,
        /* 10 */ PipelineBlendFactor::kDstAlpha,
        /* 11 */ PipelineBlendFactor::kOneMinusDstAlpha,
        /* 12 */ PipelineBlendFactor::kConstantColor,
        /* 13 */ PipelineBlendFactor::kOneMinusConstantColor,
        /* 14 */ PipelineBlendFactor::kConstantAlpha,
        /* 15 */ PipelineBlendFactor::kOneMinusConstantAlpha,
        /* 16 */ PipelineBlendFactor::kSrcAlphaSaturate,
    };
    render_target_out.src_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_srcblend)];
    render_target_out.dst_color_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.color_destblend)];
    render_target_out.color_blend_op = blend_control.color_comb_fcn;
    render_target_out.src_alpha_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.alpha_srcblend)];
    render_target_out.dst_alpha_blend_factor =
        kBlendFactorMap[uint32_t(blend_control.alpha_destblend)];
    render_target_out.alpha_blend_op = blend_control.alpha_comb_fcn;
    if (!command_processor_.GetVulkanDevice()->properties().constantAlphaColorBlendFactors) {
      if (blend_control.color_srcblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.src_color_blend_factor = PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_srcblend == xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.src_color_blend_factor = PipelineBlendFactor::kOneMinusConstantColor;
      }
      if (blend_control.color_destblend == xenos::BlendFactor::kConstantAlpha) {
        render_target_out.dst_color_blend_factor = PipelineBlendFactor::kConstantColor;
      } else if (blend_control.color_destblend == xenos::BlendFactor::kOneMinusConstantAlpha) {
        render_target_out.dst_color_blend_factor = PipelineBlendFactor::kOneMinusConstantColor;
      }
    }
  } else {
    render_target_out.src_color_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_color_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.color_blend_op = xenos::BlendOp::kAdd;
    render_target_out.src_alpha_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_alpha_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.alpha_blend_op = xenos::BlendOp::kAdd;
  }
  render_target_out.color_write_mask = write_mask;
}

bool VulkanPipelineCache::GetCurrentStateDescription(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, PipelineDescription& description_out,
    bool force_rasterizer_discard) const {
  description_out.Reset();

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  const RegisterFile& regs = register_file_;
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();

  description_out.vertex_shader_hash = vertex_shader->shader().ucode_data_hash();
  description_out.vertex_shader_modification = vertex_shader->modification();
  SpirvShaderTranslator::Modification vertex_shader_modification(
      description_out.vertex_shader_modification);
  Shader::HostVertexShaderType host_vertex_shader_type =
      vertex_shader_modification.vertex.host_vertex_shader_type;
  if (pixel_shader) {
    description_out.pixel_shader_hash = pixel_shader->shader().ucode_data_hash();
    description_out.pixel_shader_modification = pixel_shader->modification();
    SpirvShaderTranslator::Modification pixel_shader_modification(
        description_out.pixel_shader_modification);
    using DepthStencilMode = SpirvShaderTranslator::Modification::DepthStencilMode;
    description_out.sample_rate_shading =
        !pixel_shader->shader().writes_depth() &&
        (pixel_shader_modification.pixel.depth_stencil_mode ==
             DepthStencilMode::kFloat24Truncating ||
         pixel_shader_modification.pixel.depth_stencil_mode == DepthStencilMode::kFloat24Rounding);
  }
  description_out.render_pass_key = render_pass_key;

  bool tessellated = primitive_processing_result.IsTessellated();
  PipelineGeometryShader geometry_shader = PipelineGeometryShader::kNone;
  PipelinePrimitiveTopology primitive_topology;
  if (tessellated) {
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kQuadList:
      case xenos::PrimitiveType::kTrianglePatch:
      case xenos::PrimitiveType::kQuadPatch:
        primitive_topology = PipelinePrimitiveTopology::kPatchList;
        break;
      default:
        return false;
    }
    description_out.tessellation_mode = primitive_processing_result.tessellation_mode;
  } else {
    // Fallback expansion in the vertex shader for primitive types that may be
    // emulated through geometry shaders on GS-capable hosts.
    if (host_vertex_shader_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
        host_vertex_shader_type == Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) {
      if (primitive_processing_result.host_primitive_type != xenos::PrimitiveType::kTriangleStrip ||
          !primitive_processing_result.host_primitive_reset_enabled) {
        assert_always();
        return false;
      }
      primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
    } else {
      switch (primitive_processing_result.host_primitive_type) {
        case xenos::PrimitiveType::kPointList:
          geometry_shader = PipelineGeometryShader::kPointList;
          primitive_topology = PipelinePrimitiveTopology::kPointList;
          break;
        case xenos::PrimitiveType::kLineList:
          primitive_topology = PipelinePrimitiveTopology::kLineList;
          break;
        case xenos::PrimitiveType::kLineStrip:
          primitive_topology = PipelinePrimitiveTopology::kLineStrip;
          break;
        case xenos::PrimitiveType::kTriangleList:
          primitive_topology = PipelinePrimitiveTopology::kTriangleList;
          break;
        case xenos::PrimitiveType::kTriangleFan:
          // Triangle fans on Vulkan are expected to be converted to triangle
          // lists in primitive processing for parity with D3D12 behavior.
          assert_always();
          return false;
        case xenos::PrimitiveType::kTriangleStrip:
          primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
          break;
        case xenos::PrimitiveType::kRectangleList:
          geometry_shader = PipelineGeometryShader::kRectangleList;
          primitive_topology = PipelinePrimitiveTopology::kTriangleList;
          break;
        case xenos::PrimitiveType::kQuadList:
          geometry_shader = PipelineGeometryShader::kQuadList;
          primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
          break;
        default:
          return false;
      }
    }
  }
  // A triangle list curved as patches - the command processor checked the
  // vertex shader with GetSmoothTessellationShaders.
  if (primitive_processing_result.triangle_patches && smooth_tessellation_level_ && !tessellated &&
      primitive_processing_result.host_primitive_type == xenos::PrimitiveType::kTriangleList &&
      geometry_shader == PipelineGeometryShader::kNone) {
    primitive_topology = PipelinePrimitiveTopology::kPatchList;
    description_out.smooth_tessellation = smooth_tessellation_level_;
  }
  description_out.geometry_shader = geometry_shader;
  description_out.primitive_topology = primitive_topology;
  description_out.primitive_restart = primitive_processing_result.host_primitive_reset_enabled;

  description_out.depth_clamp_enable =
      device_properties.depthClamp && regs.Get<reg::PA_CL_CLIP_CNTL>().clip_disable;

  // Tessellated draws are patch-domain polygonal primitives regardless of guest
  // register ambiguity in non-explicit major mode configurations.
  bool primitive_polygonal = tessellated ? true : draw_util::IsPrimitivePolygonal(regs);
  bool rasterization_enabled =
      !force_rasterizer_discard && draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  if (!rasterization_enabled) {
    // Keep parity with D3D12 by fully disabling rasterization for draws where
    // only non-raster stages (for instance, vertex memexport) can have side
    // effects.
    // HAND PATCH: also forced for this game's "priming draws" (invalid-type
    // fetch constants admitted so a streaming entity's memexport can run) --
    // see command_processor.cpp IssueDraw. Their rasterized output is
    // meaningless and can be numerically degenerate (see
    // SanitizeVertexPosition), so skip the fixed-function
    // clip/rasterize/scan-convert stages entirely at the pipeline level
    // instead of only shrinking their visible footprint with a 1x1 scissor --
    // the latter still runs the primitive through the same scan converter
    // that was observed to wedge on this hardware.
    description_out.rasterizer_discard = 1;
    return true;
  }
  if (primitive_polygonal) {
    // Vulkan only allows the polygon mode to be set for both faces - pick the
    // most special one (more likely to represent the developer's deliberate
    // intentions - fill is very generic, wireframe is common in debug, points
    // are for pretty unusual things, but closer to debug purposes too - on the
    // Xenos, points have the lowest register value and triangles have the
    // highest) based on which faces are not culled.
    bool cull_front = pa_su_sc_mode_cntl.cull_front;
    bool cull_back = pa_su_sc_mode_cntl.cull_back;
    description_out.cull_front = cull_front;
    description_out.cull_back = cull_back;
    if (device_properties.fillModeNonSolid) {
      xenos::PolygonType polygon_type = xenos::PolygonType::kTriangles;
      if (!cull_front) {
        polygon_type = std::min(polygon_type, pa_su_sc_mode_cntl.polymode_front_ptype);
      }
      if (!cull_back) {
        polygon_type = std::min(polygon_type, pa_su_sc_mode_cntl.polymode_back_ptype);
      }
      if (pa_su_sc_mode_cntl.poly_mode != xenos::PolygonModeEnable::kDualMode) {
        polygon_type = xenos::PolygonType::kTriangles;
      }
      switch (polygon_type) {
        case xenos::PolygonType::kPoints:
        case xenos::PolygonType::kLines:
          // Keep non-triangle polygon fill behavior aligned with D3D12 (which
          // maps both point and line polygon modes to wireframe).
          description_out.polygon_mode = PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kTriangles:
          description_out.polygon_mode = PipelinePolygonMode::kFill;
          break;
        default:
          assert_unhandled_case(polygon_type);
          return false;
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_mode == xenos::PolygonModeEnable::kDualMode &&
          ((!cull_front &&
            pa_su_sc_mode_cntl.polymode_front_ptype != xenos::PolygonType::kTriangles) ||
           (!cull_back &&
            pa_su_sc_mode_cntl.polymode_back_ptype != xenos::PolygonType::kTriangles))) {
        REXGPU_ERROR("Guest line/point polygon mode requires fillModeNonSolid");
        return false;
      }
      description_out.polygon_mode = PipelinePolygonMode::kFill;
    }
    description_out.front_face_clockwise = pa_su_sc_mode_cntl.face != 0;
  } else {
    description_out.polygon_mode = PipelinePolygonMode::kFill;
  }
  if ((tessellated || description_out.smooth_tessellation) &&
      REXCVAR_GET(vulkan_tessellation_wireframe) && device_properties.fillModeNonSolid) {
    description_out.polygon_mode = PipelinePolygonMode::kLine;
  }

  if (render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    if (render_pass_key.depth_and_color_used & 1) {
      if (normalized_depth_control.z_enable) {
        description_out.depth_write_enable = normalized_depth_control.z_write_enable;
        description_out.depth_compare_op = normalized_depth_control.zfunc;
      } else {
        description_out.depth_compare_op = xenos::CompareFunction::kAlways;
      }
      if (normalized_depth_control.stencil_enable) {
        description_out.stencil_test_enable = 1;
        description_out.stencil_front_fail_op = normalized_depth_control.stencilfail;
        description_out.stencil_front_pass_op = normalized_depth_control.stencilzpass;
        description_out.stencil_front_depth_fail_op = normalized_depth_control.stencilzfail;
        description_out.stencil_front_compare_op = normalized_depth_control.stencilfunc;
        if (primitive_polygonal && normalized_depth_control.backface_enable) {
          description_out.stencil_back_fail_op = normalized_depth_control.stencilfail_bf;
          description_out.stencil_back_pass_op = normalized_depth_control.stencilzpass_bf;
          description_out.stencil_back_depth_fail_op = normalized_depth_control.stencilzfail_bf;
          description_out.stencil_back_compare_op = normalized_depth_control.stencilfunc_bf;
        } else {
          description_out.stencil_back_fail_op = description_out.stencil_front_fail_op;
          description_out.stencil_back_pass_op = description_out.stencil_front_pass_op;
          description_out.stencil_back_depth_fail_op = description_out.stencil_front_depth_fail_op;
          description_out.stencil_back_compare_op = description_out.stencil_front_compare_op;
        }
      }
    }

    // Color blending and write masks (filled only for the attachments present
    // in the render pass object).
    uint32_t render_pass_color_rts = render_pass_key.depth_and_color_used >> 1;
    assert_true(device_properties.independentBlend);
    uint32_t render_pass_color_rts_remaining = render_pass_color_rts;
    uint32_t color_rt_index;
    while (rex::bit_scan_forward(render_pass_color_rts_remaining, &color_rt_index)) {
      render_pass_color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      WritePipelineRenderTargetDescription(
          regs.Get<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::rt_register_indices[color_rt_index]),
          (normalized_color_mask >> (color_rt_index * 4)) & 0b1111,
          description_out.render_targets[color_rt_index]);
    }
  }

  return true;
}

bool VulkanPipelineCache::ArePipelineRequirementsMet(const PipelineDescription& description) const {
  VkShaderStageFlags vertex_shader_stage =
      Shader::IsHostVertexShaderTypeDomain(
          SpirvShaderTranslator::Modification(description.vertex_shader_modification)
              .vertex.host_vertex_shader_type)
          ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
          : VK_SHADER_STAGE_VERTEX_BIT;
  if (!(guest_shader_vertex_stages_ & vertex_shader_stage)) {
    return false;
  }
  if (description.smooth_tessellation &&
      (vertex_shader_stage != VK_SHADER_STAGE_VERTEX_BIT ||
       description.primitive_topology != PipelinePrimitiveTopology::kPatchList ||
       !(guest_shader_vertex_stages_ & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT))) {
    return false;
  }

  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();

  if (!device_properties.geometryShader &&
      description.geometry_shader != PipelineGeometryShader::kNone) {
    return false;
  }

  // Keep fan handling consistent with D3D12 by always using primitive
  // processor conversion to triangle lists instead of native fan topologies.
  if (description.primitive_topology == PipelinePrimitiveTopology::kTriangleFan) {
    return false;
  }

  if (!device_properties.depthClamp && description.depth_clamp_enable) {
    return false;
  }

  if (!device_properties.pointPolygons && description.polygon_mode == PipelinePolygonMode::kPoint) {
    return false;
  }

  if (!device_properties.fillModeNonSolid &&
      description.polygon_mode != PipelinePolygonMode::kFill) {
    return false;
  }

  assert_true(device_properties.independentBlend);

  if (!device_properties.constantAlphaColorBlendFactors) {
    uint32_t color_rts_remaining = description.render_pass_key.depth_and_color_used >> 1;
    uint32_t color_rt_index;
    while (rex::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
      color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
      const PipelineRenderTarget& color_rt = description.render_targets[color_rt_index];
      if (color_rt.src_color_blend_factor == PipelineBlendFactor::kConstantAlpha ||
          color_rt.src_color_blend_factor == PipelineBlendFactor::kOneMinusConstantAlpha ||
          color_rt.dst_color_blend_factor == PipelineBlendFactor::kConstantAlpha ||
          color_rt.dst_color_blend_factor == PipelineBlendFactor::kOneMinusConstantAlpha) {
        return false;
      }
    }
  }

  return true;
}

uint32_t VulkanPipelineCache::GetTessellationPatchControlPointCount(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  switch (tessellation_mode) {
    case xenos::TessellationMode::kDiscrete:
    case xenos::TessellationMode::kContinuous:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return 3;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return 4;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 1;
        default:
          return 0;
      }
    case xenos::TessellationMode::kAdaptive:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 3;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 4;
        default:
          return 0;
      }
    default:
      return 0;
  }
}

VkShaderModule VulkanPipelineCache::GetTessellationVertexShader(bool adaptive) {
  bool& attempted = adaptive ? tessellation_adaptive_vertex_shader_attempted_
                             : tessellation_indexed_vertex_shader_attempted_;
  VkShaderModule& shader_module =
      adaptive ? tessellation_adaptive_vertex_shader_ : tessellation_indexed_vertex_shader_;
  if (attempted) {
    return shader_module;
  }
  attempted = true;

  std::vector<uint32_t> shader_spirv;
  std::string compile_error;
  std::string source = adaptive ? GetTessellationAdaptiveVertexShaderGlsl()
                                : GetTessellationIndexedVertexShaderGlsl();
  if (!command_processor_.CompileGlslToSpirv(VK_SHADER_STAGE_VERTEX_BIT, source, shader_spirv,
                                             compile_error)) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to compile tessellation {} vertex "
        "shader: {}",
        adaptive ? "adaptive" : "indexed", compile_error);
    shader_module = VK_NULL_HANDLE;
    return shader_module;
  }

  shader_module = ui::vulkan::util::CreateShaderModule(command_processor_.GetVulkanDevice(),
                                                       shader_spirv.data(),
                                                       sizeof(uint32_t) * shader_spirv.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create tessellation {} vertex "
        "shader module",
        adaptive ? "adaptive" : "indexed");
  }
  return shader_module;
}

VkShaderModule VulkanPipelineCache::GetTessellationControlShader(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  TessellationControlShaderKey key;
  key.host_vertex_shader_type = host_vertex_shader_type;
  key.tessellation_mode = tessellation_mode;
  auto it = tessellation_control_shaders_.find(key);
  if (it != tessellation_control_shaders_.end()) {
    return it->second;
  }

  uint32_t input_control_points =
      GetTessellationPatchControlPointCount(host_vertex_shader_type, tessellation_mode);
  uint32_t output_control_points = 0;
  if (tessellation_mode == xenos::TessellationMode::kAdaptive) {
    output_control_points = 1;
  } else if (IsPatchIndexedHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 1;
  } else if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 3;
  } else if (IsQuadDomainHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 4;
  }
  if (!input_control_points || !output_control_points) {
    tessellation_control_shaders_.emplace(key, VK_NULL_HANDLE);
    return VK_NULL_HANDLE;
  }

  std::vector<uint32_t> shader_spirv;
  std::string compile_error;
  std::string source = GetTessellationControlShaderGlsl(
      host_vertex_shader_type, tessellation_mode, input_control_points, output_control_points);
  if (!command_processor_.CompileGlslToSpirv(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, source,
                                             shader_spirv, compile_error)) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to compile tessellation control shader "
        "0x{:08X}: {}",
        key.key, compile_error);
    tessellation_control_shaders_.emplace(key, VK_NULL_HANDLE);
    return VK_NULL_HANDLE;
  }

  VkShaderModule shader_module = ui::vulkan::util::CreateShaderModule(
      command_processor_.GetVulkanDevice(), shader_spirv.data(),
      sizeof(uint32_t) * shader_spirv.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create tessellation control shader "
        "module 0x{:08X}",
        key.key);
  }
  tessellation_control_shaders_.emplace(key, shader_module);
  return shader_module;
}

bool VulkanPipelineCache::GetSmoothTessellationShaders(
    const VulkanShader::VulkanTranslation& vertex_shader, VkShaderModule& control_shader_out,
    VkShaderModule& evaluation_shader_out, uint32_t level) {
  control_shader_out = VK_NULL_HANDLE;
  evaluation_shader_out = VK_NULL_HANDLE;
  if (!level) {
    level = smooth_tessellation_level_;
  }
  if (!level || !(guest_shader_vertex_stages_ & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)) {
    return false;
  }
  const auto& shader = static_cast<const VulkanShader&>(vertex_shader.shader());
  std::lock_guard<std::mutex> lock(smooth_tessellation_shaders_mutex_);
  auto key = std::make_tuple(shader.ucode_data_hash(), vertex_shader.modification(), level);
  auto translation_it = smooth_tessellation_translations_.find(key);
  if (translation_it != smooth_tessellation_translations_.end()) {
    control_shader_out = translation_it->second.control;
    evaluation_shader_out = translation_it->second.evaluation;
    return control_shader_out != VK_NULL_HANDLE && evaluation_shader_out != VK_NULL_HANDLE;
  }
  SmoothTessellationShaderPair& pair = smooth_tessellation_translations_[key];

  // Only the interpolators and the position go to the next stage: no point
  // parameters, and no clip or cull distances, which the evaluation shader
  // doesn't write.
  const SmoothTessellationLayout* layout = shader.GetSmoothTessellationLayout();
  SpirvShaderTranslator::Modification modification(vertex_shader.modification());
  uint32_t interpolator_mask = modification.vertex.interpolator_mask;
  if (!layout ||
      modification.vertex.host_vertex_shader_type != Shader::HostVertexShaderType::kVertex ||
      modification.vertex.output_point_parameters || modification.vertex.user_clip_plane_count ||
      modification.vertex.vertex_kill_and ||
      !(interpolator_mask & (UINT32_C(1) << layout->position_interpolator)) ||
      !(interpolator_mask & (UINT32_C(1) << layout->normal_interpolator))) {
    return false;
  }
  // The rows are registers the shader reads, so they stay consecutive when the
  // shader's float constants are packed.
  const Shader::ConstantRegisterMap& constant_map = shader.constant_register_map();
  uint32_t clip_constant = constant_map.GetPackedFloatConstantIndex(layout->clip_constant);
  uint32_t world_constant = constant_map.GetPackedFloatConstantIndex(layout->world_constant);
  for (uint32_t i = 0; i < 4; ++i) {
    if (clip_constant == UINT32_MAX || world_constant == UINT32_MAX ||
        constant_map.GetPackedFloatConstantIndex(layout->clip_constant + i) != clip_constant + i ||
        (i < 3 && constant_map.GetPackedFloatConstantIndex(layout->world_constant + i) !=
                      world_constant + i)) {
      return false;
    }
  }
  uint32_t interpolator_count = rex::bit_count(interpolator_mask);
  uint32_t position_location = rex::bit_count(
      interpolator_mask & ((UINT32_C(1) << layout->position_interpolator) - 1));
  uint32_t normal_location =
      rex::bit_count(interpolator_mask & ((UINT32_C(1) << layout->normal_interpolator) - 1));

  auto get_module = [&](VkShaderStageFlagBits stage, std::string source) {
    auto it = smooth_tessellation_shaders_.find(source);
    if (it != smooth_tessellation_shaders_.end()) {
      return it->second;
    }
    VkShaderModule shader_module = VK_NULL_HANDLE;
    std::vector<uint32_t> shader_spirv;
    std::string compile_error;
    if (command_processor_.CompileGlslToSpirv(stage, source, shader_spirv, compile_error)) {
      shader_module = ui::vulkan::util::CreateShaderModule(command_processor_.GetVulkanDevice(),
                                                           shader_spirv.data(),
                                                           sizeof(uint32_t) * shader_spirv.size());
      if (shader_module == VK_NULL_HANDLE) {
        REXGPU_ERROR("VulkanPipelineCache: Failed to create a smooth tessellation shader module");
      }
    } else {
      REXGPU_ERROR("VulkanPipelineCache: Failed to compile a smooth tessellation shader: {}",
                   compile_error);
    }
    smooth_tessellation_shaders_.emplace(std::move(source), shader_module);
    return shader_module;
  };
  pair.control = get_module(
      VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
      GetSmoothTessellationControlShaderGlsl(interpolator_count, normal_location, level));
  pair.evaluation = get_module(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
                               GetSmoothTessellationEvaluationShaderGlsl(
                                   interpolator_count, position_location, normal_location,
                                   clip_constant, world_constant, constant_map.float_count));
  control_shader_out = pair.control;
  evaluation_shader_out = pair.evaluation;
  return control_shader_out != VK_NULL_HANDLE && evaluation_shader_out != VK_NULL_HANDLE;
}

bool VulkanPipelineCache::GetGeometryShaderKey(
    PipelineGeometryShader geometry_shader_type,
    SpirvShaderTranslator::Modification vertex_shader_modification,
    SpirvShaderTranslator::Modification pixel_shader_modification, GeometryShaderKey& key_out) {
  if (geometry_shader_type == PipelineGeometryShader::kNone) {
    return false;
  }
  // For kPointListAsTriangleStrip, output_point_parameters has a different
  // meaning (the coordinates, not the size). However, the AsTriangleStrip host
  // vertex shader types are needed specifically when geometry shaders are not
  // supported as fallbacks.
  if (vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
      vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) {
    assert_always();
    return false;
  }
  GeometryShaderKey key;
  key.type = geometry_shader_type;
  key.interpolator_count = rex::bit_count(vertex_shader_modification.vertex.interpolator_mask);
  key.user_clip_plane_count = vertex_shader_modification.vertex.user_clip_plane_count;
  key.user_clip_plane_cull = vertex_shader_modification.vertex.user_clip_plane_cull;
  key.has_vertex_kill_and = vertex_shader_modification.vertex.vertex_kill_and;
  key.has_point_size = vertex_shader_modification.vertex.output_point_parameters;
  key.has_point_coordinates = pixel_shader_modification.pixel.param_gen_point;
  key.point_ps_ucp_mode = vertex_shader_modification.vertex.point_ps_ucp_mode;
  key_out = key;
  return true;
}

VkShaderModule VulkanPipelineCache::GetGeometryShader(GeometryShaderKey key) {
  auto it = geometry_shaders_.find(key);
  if (it != geometry_shaders_.end()) {
    return it->second;
  }

  std::vector<spv::Id> id_vector_temp;
  std::vector<unsigned int> uint_vector_temp;

  spv::ExecutionMode input_primitive_execution_mode = spv::ExecutionMode(0);
  uint32_t input_primitive_vertex_count = 0;
  spv::ExecutionMode output_primitive_execution_mode = spv::ExecutionMode(0);
  uint32_t output_max_vertices = 0;
  switch (key.type) {
    case PipelineGeometryShader::kPointList:
      // Point to a strip of 2 triangles.
      input_primitive_execution_mode = spv::ExecutionModeInputPoints;
      input_primitive_vertex_count = 1;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kRectangleList:
      // Triangle to a strip of 2 triangles.
      input_primitive_execution_mode = spv::ExecutionModeTriangles;
      input_primitive_vertex_count = 3;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kQuadList:
      // 4 vertices passed via a line list with adjacency to a strip of 2
      // triangles.
      input_primitive_execution_mode = spv::ExecutionModeInputLinesAdjacency;
      input_primitive_vertex_count = 4;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    default:
      assert_unhandled_case(key.type);
  }

  uint32_t clip_distance_count = key.user_clip_plane_cull ? 0 : key.user_clip_plane_count;
  uint32_t point_user_cull_distance_count =
      key.type == PipelineGeometryShader::kPointList && key.user_clip_plane_cull
          ? key.user_clip_plane_count
          : 0;
  uint32_t cull_distance_count = point_user_cull_distance_count + key.has_vertex_kill_and;
  bool point_recalculate_clip_distances = key.type == PipelineGeometryShader::kPointList &&
                                          clip_distance_count && key.point_ps_ucp_mode >= 2;
  bool point_recalculate_cull_distances = key.type == PipelineGeometryShader::kPointList &&
                                          point_user_cull_distance_count &&
                                          key.point_ps_ucp_mode >= 3;

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->properties();
  const ui::vulkan::VulkanDevice::Extensions& device_extensions = vulkan_device->extensions();
  spv::SpvBuildLogger builder_logger;
  spv::SpvBuildLogger* builder_logger_ptr = nullptr;
  spv::SpvVersion spirv_version;
  if (device_properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    spirv_version = spv::Spv_1_5;
  } else if (device_extensions.ext_1_2_KHR_spirv_1_4) {
    spirv_version = spv::Spv_1_4;
  } else if (device_properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    spirv_version = spv::Spv_1_3;
  } else {
    spirv_version = spv::Spv_1_0;
    // Keep the build log around for compatibility diagnostics on older paths.
    builder_logger_ptr = &builder_logger;
  }
  SpirvBuilder builder(spirv_version, (SpirvShaderTranslator::kSpirvMagicToolId << 16) | 1,
                       builder_logger_ptr);
  spv::Id ext_inst_glsl_std_450 = builder.import("GLSL.std.450");
  builder.addCapability(spv::CapabilityGeometry);
  if (clip_distance_count) {
    builder.addCapability(spv::CapabilityClipDistance);
  }
  if (cull_distance_count) {
    builder.addCapability(spv::CapabilityCullDistance);
  }
  bool denorm_flush_to_zero_float32 = device_properties.shaderDenormFlushToZeroFloat32;
  bool signed_zero_inf_nan_preserve_float32 =
      device_properties.shaderSignedZeroInfNanPreserveFloat32;
  bool rounding_mode_rte_float32 = device_properties.shaderRoundingModeRTEFloat32;
  if (spirv_version < spv::Spv_1_4) {
    if (denorm_flush_to_zero_float32 || signed_zero_inf_nan_preserve_float32 ||
        rounding_mode_rte_float32) {
      builder.addExtension("SPV_KHR_float_controls");
    }
  }
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  builder.setSource(spv::SourceLanguageUnknown, 0);

  std::vector<spv::Id> main_interface;

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_bool4 = builder.makeVectorType(type_bool, 4);
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);
  spv::Id type_float3 = builder.makeVectorType(type_float, 3);
  spv::Id type_float4 = builder.makeVectorType(type_float, 4);
  spv::Id type_float4_array_6 =
      builder.makeArrayType(type_float4, builder.makeUintConstant(6), sizeof(float) * 4);
  builder.addDecoration(type_float4_array_6, spv::DecorationArrayStride, sizeof(float) * 4);
  spv::Id type_clip_distances =
      clip_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(clip_distance_count), 0)
          : spv::NoType;
  spv::Id type_cull_distances =
      cull_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(cull_distance_count), 0)
          : spv::NoType;

  // System constants.
  // For points:
  // - float2 point_constant_diameter
  // - float2 point_screen_diameter_to_ndc_radius
  // - float3 ndc_scale
  // - float3 ndc_offset
  // - float4[6] user_clip_planes
  enum PointConstant : uint32_t {
    kPointConstantConstantDiameter,
    kPointConstantScreenDiameterToNdcRadius,
    kPointConstantNdcScale,
    kPointConstantNdcOffset,
    kPointConstantUserClipPlanes,
    kPointConstantCount,
  };
  spv::Id type_system_constants = spv::NoType;
  if (key.type == PipelineGeometryShader::kPointList) {
    id_vector_temp.clear();
    id_vector_temp.resize(kPointConstantCount);
    id_vector_temp[kPointConstantConstantDiameter] = type_float2;
    id_vector_temp[kPointConstantScreenDiameterToNdcRadius] = type_float2;
    id_vector_temp[kPointConstantNdcScale] = type_float3;
    id_vector_temp[kPointConstantNdcOffset] = type_float3;
    id_vector_temp[kPointConstantUserClipPlanes] = type_float4_array_6;
    type_system_constants = builder.makeStructType(id_vector_temp, "XeSystemConstants");
    builder.addMemberName(type_system_constants, kPointConstantConstantDiameter,
                          "point_constant_diameter");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantConstantDiameter, spv::DecorationOffset,
        int(offsetof(SpirvShaderTranslator::SystemConstants, point_constant_diameter)));
    builder.addMemberName(type_system_constants, kPointConstantScreenDiameterToNdcRadius,
                          "point_screen_diameter_to_ndc_radius");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantScreenDiameterToNdcRadius, spv::DecorationOffset,
        int(offsetof(SpirvShaderTranslator::SystemConstants, point_screen_diameter_to_ndc_radius)));
    builder.addMemberName(type_system_constants, kPointConstantNdcScale, "ndc_scale");
    builder.addMemberDecoration(type_system_constants, kPointConstantNdcScale,
                                spv::DecorationOffset,
                                int(offsetof(SpirvShaderTranslator::SystemConstants, ndc_scale)));
    builder.addMemberName(type_system_constants, kPointConstantNdcOffset, "ndc_offset");
    builder.addMemberDecoration(type_system_constants, kPointConstantNdcOffset,
                                spv::DecorationOffset,
                                int(offsetof(SpirvShaderTranslator::SystemConstants, ndc_offset)));
    builder.addMemberName(type_system_constants, kPointConstantUserClipPlanes, "user_clip_planes");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantUserClipPlanes, spv::DecorationOffset,
        int(offsetof(SpirvShaderTranslator::SystemConstants, user_clip_planes)));
  }
  spv::Id uniform_system_constants = spv::NoResult;
  if (type_system_constants != spv::NoType) {
    builder.addDecoration(type_system_constants, spv::DecorationBlock);
    uniform_system_constants =
        builder.createVariable(spv::NoPrecision, spv::StorageClassUniform, type_system_constants,
                               "xe_uniform_system_constants");
    builder.addDecoration(uniform_system_constants, spv::DecorationDescriptorSet,
                          int(SpirvShaderTranslator::kDescriptorSetConstants));
    builder.addDecoration(uniform_system_constants, spv::DecorationBinding,
                          int(SpirvShaderTranslator::kConstantBufferSystem));
    main_interface.push_back(uniform_system_constants);
  }

  // Inputs and outputs - matching glslang order, in gl_PerVertex gl_in[],
  // user-defined outputs, user-defined inputs, out gl_PerVertex.

  spv::Id const_input_primitive_vertex_count =
      builder.makeUintConstant(input_primitive_vertex_count);

  // in gl_PerVertex gl_in[].
  // gl_Position.
  id_vector_temp.clear();
  uint32_t member_in_gl_per_vertex_position = uint32_t(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_in_gl_per_vertex_position =
      builder.makeIntConstant(int32_t(member_in_gl_per_vertex_position));
  // gl_ClipDistance.
  uint32_t member_in_gl_per_vertex_clip_distance = UINT32_MAX;
  spv::Id const_member_in_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_in_gl_per_vertex_clip_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_in_gl_per_vertex_clip_distance =
        builder.makeIntConstant(int32_t(member_in_gl_per_vertex_clip_distance));
  }
  // gl_CullDistance.
  uint32_t member_in_gl_per_vertex_cull_distance = UINT32_MAX;
  if (cull_distance_count) {
    member_in_gl_per_vertex_cull_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_cull_distances);
  }
  // Structure and array.
  spv::Id type_struct_in_gl_per_vertex = builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (clip_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                                spv::DecorationBuiltIn, spv::BuiltInClipDistance);
  }
  if (cull_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                          "gl_CullDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                                spv::DecorationBuiltIn, spv::BuiltInCullDistance);
  }
  builder.addDecoration(type_struct_in_gl_per_vertex, spv::DecorationBlock);
  spv::Id type_array_in_gl_per_vertex =
      builder.makeArrayType(type_struct_in_gl_per_vertex, const_input_primitive_vertex_count, 0);
  spv::Id in_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClassInput,
                                                    type_array_in_gl_per_vertex, "gl_in");
  main_interface.push_back(in_gl_per_vertex);

  uint32_t output_location = 0;

  // Interpolators outputs.
  std::array<spv::Id, xenos::kMaxInterpolators> out_interpolators;
  for (uint32_t i = 0; i < key.interpolator_count; ++i) {
    spv::Id out_interpolator =
        builder.createVariable(spv::NoPrecision, spv::StorageClassOutput, type_float4,
                               fmt::format("xe_out_interpolator_{}", i).c_str());
    out_interpolators[i] = out_interpolator;
    builder.addDecoration(out_interpolator, spv::DecorationLocation, int(output_location));
    builder.addDecoration(out_interpolator, spv::DecorationInvariant);
    main_interface.push_back(out_interpolator);
    ++output_location;
  }

  // Point coordinate output.
  spv::Id out_point_coordinates = spv::NoResult;
  if (key.has_point_coordinates) {
    out_point_coordinates = builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                                                   type_float2, "xe_out_point_coordinates");
    builder.addDecoration(out_point_coordinates, spv::DecorationLocation, int(output_location));
    builder.addDecoration(out_point_coordinates, spv::DecorationInvariant);
    main_interface.push_back(out_point_coordinates);
    ++output_location;
  }

  uint32_t input_location = 0;

  // Interpolator inputs.
  std::array<spv::Id, xenos::kMaxInterpolators> in_interpolators;
  for (uint32_t i = 0; i < key.interpolator_count; ++i) {
    spv::Id in_interpolator = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float4, const_input_primitive_vertex_count, 0),
        fmt::format("xe_in_interpolator_{}", i).c_str());
    in_interpolators[i] = in_interpolator;
    builder.addDecoration(in_interpolator, spv::DecorationLocation, int(input_location));
    main_interface.push_back(in_interpolator);
    ++input_location;
  }

  // Point size input.
  spv::Id in_point_size = spv::NoResult;
  if (key.has_point_size) {
    in_point_size = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float, const_input_primitive_vertex_count, 0),
        "xe_in_point_size");
    builder.addDecoration(in_point_size, spv::DecorationLocation, int(input_location));
    main_interface.push_back(in_point_size);
    ++input_location;
  }

  // out gl_PerVertex.
  // gl_Position.
  id_vector_temp.clear();
  uint32_t member_out_gl_per_vertex_position = uint32_t(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_out_gl_per_vertex_position =
      builder.makeIntConstant(int32_t(member_out_gl_per_vertex_position));
  // gl_ClipDistance.
  uint32_t member_out_gl_per_vertex_clip_distance = UINT32_MAX;
  spv::Id const_member_out_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_out_gl_per_vertex_clip_distance = uint32_t(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_out_gl_per_vertex_clip_distance =
        builder.makeIntConstant(int32_t(member_out_gl_per_vertex_clip_distance));
  }
  // Structure.
  spv::Id type_struct_out_gl_per_vertex = builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (clip_distance_count) {
    builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_out_gl_per_vertex,
                                member_out_gl_per_vertex_clip_distance, spv::DecorationBuiltIn,
                                spv::BuiltInClipDistance);
  }
  builder.addDecoration(type_struct_out_gl_per_vertex, spv::DecorationBlock);
  spv::Id out_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                                                     type_struct_out_gl_per_vertex, "");
  builder.addDecoration(out_gl_per_vertex, spv::DecorationInvariant);
  main_interface.push_back(out_gl_per_vertex);

  // Begin the main function.
  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function = builder.makeFunctionEntry(
      spv::NoPrecision, type_void, "main", main_param_types, main_precisions, &main_entry);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModelGeometry, main_function, "main");
  for (spv::Id interface_id : main_interface) {
    entry_point->addIdOperand(interface_id);
  }
  builder.addExecutionMode(main_function, input_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeInvocations, 1);
  builder.addExecutionMode(main_function, output_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeOutputVertices,
                           int(output_max_vertices));
  if (denorm_flush_to_zero_float32) {
    builder.addCapability(spv::CapabilityDenormFlushToZero);
    builder.addExecutionMode(main_function, spv::ExecutionModeDenormFlushToZero, 32);
  }
  if (signed_zero_inf_nan_preserve_float32) {
    builder.addCapability(spv::CapabilitySignedZeroInfNanPreserve);
    builder.addExecutionMode(main_function, spv::ExecutionModeSignedZeroInfNanPreserve, 32);
  }
  if (rounding_mode_rte_float32) {
    builder.addCapability(spv::CapabilityRoundingModeRTE);
    builder.addExecutionMode(main_function, spv::ExecutionModeRoundingModeRTE, 32);
  }

  // Note that after every OpEmitVertex, all output variables are undefined.

  // Discard the whole primitive if any vertex has a NaN position (may also be
  // set to NaN for emulation of vertex killing with the OR operator).
  for (uint32_t i = 0; i < input_primitive_vertex_count; ++i) {
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(int32_t(i)));
    id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
    spv::Id position_is_nan = builder.createUnaryOp(
        spv::OpAny, type_bool,
        builder.createUnaryOp(
            spv::OpIsNan, type_bool4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision)));
    spv::Block& discard_predecessor = *builder.getBuildPoint();
    spv::Block& discard_then_block = builder.makeNewBlock();
    spv::Block& discard_merge_block = builder.makeNewBlock();
    builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlDontFlattenMask);
    {
      std::unique_ptr<spv::Instruction> branch_conditional_op(
          std::make_unique<spv::Instruction>(spv::OpBranchConditional));
      branch_conditional_op->addIdOperand(position_is_nan);
      branch_conditional_op->addIdOperand(discard_then_block.getId());
      branch_conditional_op->addIdOperand(discard_merge_block.getId());
      branch_conditional_op->addImmediateOperand(1);
      branch_conditional_op->addImmediateOperand(2);
      discard_predecessor.addInstruction(std::move(branch_conditional_op));
    }
    discard_then_block.addPredecessor(&discard_predecessor);
    discard_merge_block.addPredecessor(&discard_predecessor);
    builder.setBuildPoint(&discard_then_block);
    builder.createNoResultOp(spv::OpReturn);
    builder.setBuildPoint(&discard_merge_block);
  }

  // Cull the whole primitive if any cull distance for all vertices in the
  // primitive is < 0.
  // For point lists with ps_ucp_mode 3, user cull plane distances are
  // calculated per expanded vertex later.
  if (cull_distance_count) {
    spv::Id const_member_in_gl_per_vertex_cull_distance =
        builder.makeIntConstant(int32_t(member_in_gl_per_vertex_cull_distance));
    spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
    spv::Id cull_condition = spv::NoResult;
    uint32_t cull_distance_start =
        point_recalculate_cull_distances ? point_user_cull_distance_count : 0;
    if (cull_distance_start < cull_distance_count) {
      for (uint32_t i = cull_distance_start; i < cull_distance_count; ++i) {
        for (uint32_t j = 0; j < input_primitive_vertex_count; ++j) {
          id_vector_temp.clear();
          id_vector_temp.push_back(builder.makeIntConstant(int32_t(j)));
          id_vector_temp.push_back(const_member_in_gl_per_vertex_cull_distance);
          id_vector_temp.push_back(builder.makeIntConstant(int32_t(i)));
          spv::Id cull_distance_is_negative = builder.createBinOp(
              spv::OpFOrdLessThan, type_bool,
              builder.createLoad(builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex,
                                                           id_vector_temp),
                                 spv::NoPrecision),
              const_float_0);
          if (cull_condition != spv::NoResult) {
            cull_condition = builder.createBinOp(spv::OpLogicalAnd, type_bool, cull_condition,
                                                 cull_distance_is_negative);
          } else {
            cull_condition = cull_distance_is_negative;
          }
        }
      }
      assert_true(cull_condition != spv::NoResult);
      spv::Block& discard_predecessor = *builder.getBuildPoint();
      spv::Block& discard_then_block = builder.makeNewBlock();
      spv::Block& discard_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::OpBranchConditional));
        branch_conditional_op->addIdOperand(cull_condition);
        branch_conditional_op->addIdOperand(discard_then_block.getId());
        branch_conditional_op->addIdOperand(discard_merge_block.getId());
        branch_conditional_op->addImmediateOperand(1);
        branch_conditional_op->addImmediateOperand(2);
        discard_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      discard_then_block.addPredecessor(&discard_predecessor);
      discard_merge_block.addPredecessor(&discard_predecessor);
      builder.setBuildPoint(&discard_then_block);
      builder.createNoResultOp(spv::OpReturn);
      builder.setBuildPoint(&discard_merge_block);
    }
  }

  switch (key.type) {
    case PipelineGeometryShader::kPointList: {
      // Expand the point sprite, with left-to-right, top-to-bottom UVs.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_float_0 = builder.makeFloatConstant(0.0f);

      // Load the point diameter in guest pixels.
      id_vector_temp.clear();
      id_vector_temp.push_back(builder.makeIntConstant(int32_t(kPointConstantConstantDiameter)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_guest_diameter_x =
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      id_vector_temp.back() = const_int_1;
      spv::Id point_guest_diameter_y =
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      if (key.has_point_size) {
        // The vertex shader's header writes -1.0 to point_size by default, so
        // any non-negative value means that it was overwritten by the
        // translated vertex shader, and needs to be used instead of the
        // constant size. The per-vertex diameter is already clamped in the
        // vertex shader (combined with making it non-negative).
        id_vector_temp.clear();
        // 0 is the input primitive vertex index.
        id_vector_temp.push_back(const_int_0);
        spv::Id point_vertex_diameter = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_point_size, id_vector_temp),
            spv::NoPrecision);
        spv::Id point_vertex_diameter_written = builder.createBinOp(
            spv::OpFOrdGreaterThanEqual, type_bool, point_vertex_diameter, const_float_0);
        point_guest_diameter_x =
            builder.createTriOp(spv::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_x);
        point_guest_diameter_y =
            builder.createTriOp(spv::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_y);
      }

      // 4D5307F1 has zero-size snowflakes, drop them quicker, and also drop
      // points with a constant size of zero since point lists may also be used
      // as just "compute" with memexport.
      spv::Id point_size_not_zero =
          builder.createBinOp(spv::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_x, const_float_0),
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_y, const_float_0));
      spv::Block& point_size_zero_predecessor = *builder.getBuildPoint();
      spv::Block& point_size_zero_then_block = builder.makeNewBlock();
      spv::Block& point_size_zero_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&point_size_zero_merge_block,
                                   spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::OpBranchConditional));
        branch_conditional_op->addIdOperand(point_size_not_zero);
        branch_conditional_op->addIdOperand(point_size_zero_merge_block.getId());
        branch_conditional_op->addIdOperand(point_size_zero_then_block.getId());
        branch_conditional_op->addImmediateOperand(2);
        branch_conditional_op->addImmediateOperand(1);
        point_size_zero_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      point_size_zero_then_block.addPredecessor(&point_size_zero_predecessor);
      point_size_zero_merge_block.addPredecessor(&point_size_zero_predecessor);
      builder.setBuildPoint(&point_size_zero_then_block);
      builder.createNoResultOp(spv::OpReturn);
      builder.setBuildPoint(&point_size_zero_merge_block);

      // Transform the diameter in the guest screen coordinates to radius in the
      // normalized device coordinates, and then to the clip space by
      // multiplying by W.
      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(int32_t(kPointConstantScreenDiameterToNdcRadius)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_radius_x = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_x,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.back() = const_int_1;
      spv::Id point_radius_y = builder.createNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_y,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.clear();
      // 0 is the input primitive vertex index.
      id_vector_temp.push_back(const_int_0);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id point_position = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      spv::Id point_w = builder.createCompositeExtract(point_position, type_float, 3);
      point_radius_x =
          builder.createNoContractionBinOp(spv::OpFMul, type_float, point_radius_x, point_w);
      point_radius_y =
          builder.createNoContractionBinOp(spv::OpFMul, type_float, point_radius_y, point_w);

      // Load the inputs for the guest point.
      // Interpolators.
      std::array<spv::Id, xenos::kMaxInterpolators> point_interpolators;
      id_vector_temp.clear();
      // 0 is the input primitive vertex index.
      id_vector_temp.push_back(const_int_0);
      for (uint32_t i = 0; i < key.interpolator_count; ++i) {
        point_interpolators[i] = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_interpolators[i], id_vector_temp),
            spv::NoPrecision);
      }
      // Positions.
      spv::Id point_x = builder.createCompositeExtract(point_position, type_float, 0);
      spv::Id point_y = builder.createCompositeExtract(point_position, type_float, 1);
      std::array<spv::Id, 2> point_edge_x, point_edge_y;
      for (uint32_t i = 0; i < 2; ++i) {
        spv::Op point_radius_add_op = i ? spv::OpFAdd : spv::OpFSub;
        point_edge_x[i] = builder.createNoContractionBinOp(point_radius_add_op, type_float, point_x,
                                                           point_radius_x);
        point_edge_y[i] = builder.createNoContractionBinOp(point_radius_add_op, type_float, point_y,
                                                           point_radius_y);
      };
      spv::Id point_z = builder.createCompositeExtract(point_position, type_float, 2);
      // Clip distances.
      spv::Id point_clip_distances = spv::NoResult;
      std::vector<spv::Id> point_user_clip_planes;
      point_user_clip_planes.reserve(clip_distance_count);
      spv::Id point_ndc_scale = spv::NoResult;
      spv::Id point_ndc_offset = spv::NoResult;
      if (point_recalculate_clip_distances || point_recalculate_cull_distances) {
        id_vector_temp.clear();
        id_vector_temp.push_back(builder.makeIntConstant(int32_t(kPointConstantNdcScale)));
        point_ndc_scale =
            builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(builder.makeIntConstant(int32_t(kPointConstantNdcOffset)));
        point_ndc_offset =
            builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        uint32_t point_user_clip_plane_count =
            point_recalculate_cull_distances ? point_user_cull_distance_count : clip_distance_count;
        for (uint32_t i = 0; i < point_user_clip_plane_count; ++i) {
          id_vector_temp.clear();
          id_vector_temp.push_back(builder.makeIntConstant(int32_t(kPointConstantUserClipPlanes)));
          id_vector_temp.push_back(builder.makeIntConstant(int32_t(i)));
          point_user_clip_planes.push_back(builder.createLoad(
              builder.createAccessChain(spv::StorageClassUniform, uniform_system_constants,
                                        id_vector_temp),
              spv::NoPrecision));
        }
      } else if (clip_distance_count) {
        id_vector_temp.clear();
        // 0 is the input primitive vertex index.
        id_vector_temp.push_back(const_int_0);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        point_clip_distances = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
      }

      if (point_recalculate_cull_distances) {
        // Cull if any user clip plane has all expanded vertices outside.
        std::array<spv::Id, 4> point_guest_positions;
        for (uint32_t i = 0; i < 4; ++i) {
          uint32_t point_vertex_x = i >> 1;
          uint32_t point_vertex_y = i & 1;
          id_vector_temp.clear();
          id_vector_temp.push_back(point_edge_x[point_vertex_x]);
          id_vector_temp.push_back(point_edge_y[point_vertex_y]);
          id_vector_temp.push_back(point_z);
          id_vector_temp.push_back(point_w);
          spv::Id point_vertex_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.createNoContractionBinOp(
              spv::OpFSub, type_float3, point_vertex_position_xyz,
              builder.createNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.createNoContractionBinOp(
              spv::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          point_guest_positions[i] = builder.createCompositeConstruct(type_float4, id_vector_temp);
        }
        spv::Id point_cull_condition = spv::NoResult;
        for (uint32_t i = 0; i < point_user_cull_distance_count; ++i) {
          spv::Id point_plane_cull_condition = spv::NoResult;
          for (uint32_t j = 0; j < 4; ++j) {
            spv::Id point_distance_is_negative = builder.createBinOp(
                spv::OpFOrdLessThan, type_bool,
                builder.createBinOp(spv::OpDot, type_float, point_guest_positions[j],
                                    point_user_clip_planes[i]),
                const_float_0);
            if (point_plane_cull_condition != spv::NoResult) {
              point_plane_cull_condition =
                  builder.createBinOp(spv::OpLogicalAnd, type_bool, point_plane_cull_condition,
                                      point_distance_is_negative);
            } else {
              point_plane_cull_condition = point_distance_is_negative;
            }
          }
          if (point_cull_condition != spv::NoResult) {
            point_cull_condition = builder.createBinOp(
                spv::OpLogicalOr, type_bool, point_cull_condition, point_plane_cull_condition);
          } else {
            point_cull_condition = point_plane_cull_condition;
          }
        }
        assert_true(point_cull_condition != spv::NoResult);
        spv::Block& point_cull_predecessor = *builder.getBuildPoint();
        spv::Block& point_cull_then_block = builder.makeNewBlock();
        spv::Block& point_cull_merge_block = builder.makeNewBlock();
        builder.createSelectionMerge(&point_cull_merge_block, spv::SelectionControlDontFlattenMask);
        {
          std::unique_ptr<spv::Instruction> branch_conditional_op(
              std::make_unique<spv::Instruction>(spv::OpBranchConditional));
          branch_conditional_op->addIdOperand(point_cull_condition);
          branch_conditional_op->addIdOperand(point_cull_then_block.getId());
          branch_conditional_op->addIdOperand(point_cull_merge_block.getId());
          branch_conditional_op->addImmediateOperand(1);
          branch_conditional_op->addImmediateOperand(2);
          point_cull_predecessor.addInstruction(std::move(branch_conditional_op));
        }
        point_cull_then_block.addPredecessor(&point_cull_predecessor);
        point_cull_merge_block.addPredecessor(&point_cull_predecessor);
        builder.setBuildPoint(&point_cull_then_block);
        builder.createNoResultOp(spv::OpReturn);
        builder.setBuildPoint(&point_cull_merge_block);
      }

      for (uint32_t i = 0; i < 4; ++i) {
        // Same interpolators for the entire sprite.
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(point_interpolators[j], out_interpolators[j]);
        }
        // Top-left, bottom-left, top-right, bottom-right order (chosen
        // arbitrarily, simply based on counterclockwise meaning front with
        // frontFace = VkFrontFace(0), but faceness is ignored for non-polygon
        // primitive types).
        uint32_t point_vertex_x = i >> 1;
        uint32_t point_vertex_y = i & 1;
        // Point coordinates.
        if (key.has_point_coordinates) {
          id_vector_temp.clear();
          id_vector_temp.push_back(builder.makeFloatConstant(float(point_vertex_x)));
          id_vector_temp.push_back(builder.makeFloatConstant(float(point_vertex_y)));
          builder.createStore(builder.makeCompositeConstant(type_float2, id_vector_temp),
                              out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(point_edge_x[point_vertex_x]);
        id_vector_temp.push_back(point_edge_y[point_vertex_y]);
        id_vector_temp.push_back(point_z);
        id_vector_temp.push_back(point_w);
        spv::Id point_vertex_position =
            builder.createCompositeConstruct(type_float4, id_vector_temp);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            point_vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        if (point_recalculate_clip_distances) {
          // Convert host clip space back to guest clip space before applying
          // user clip planes.
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.createNoContractionBinOp(
              spv::OpFSub, type_float3, point_vertex_position_xyz,
              builder.createNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.createNoContractionBinOp(
              spv::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          spv::Id point_guest_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          for (uint32_t j = 0; j < clip_distance_count; ++j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
            id_vector_temp.push_back(builder.makeIntConstant(int32_t(j)));
            builder.createStore(builder.createBinOp(spv::OpDot, type_float, point_guest_position,
                                                    point_user_clip_planes[j]),
                                builder.createAccessChain(spv::StorageClassOutput,
                                                          out_gl_per_vertex, id_vector_temp));
          }
        } else if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(point_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kRectangleList: {
      // Construct a strip with the fourth vertex generated by mirroring a
      // vertex across the longest edge (the diagonal).
      //
      // Possible options:
      //
      // 0---1
      // |  /|
      // | / |  - 12 is the longest edge, strip 0123 (most commonly used)
      // |/  |    v3 = v0 + (v1 - v0) + (v2 - v0), or v3 = -v0 + v1 + v2
      // 2--[3]
      //
      // 1---2
      // |  /|
      // | / |  - 20 is the longest edge, strip 1203
      // |/  |
      // 0--[3]
      //
      // 2---0
      // |  /|
      // | / |  - 01 is the longest edge, strip 2013
      // |/  |
      // 1--[3]

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_int_2 = builder.makeIntConstant(2);
      spv::Id const_int_3 = builder.makeIntConstant(3);

      // Get squares of edge lengths to choose the longest edge.
      // [0] - 12, [1] - 20, [2] - 01.
      spv::Id edge_lengths[3];
      id_vector_temp.resize(3);
      id_vector_temp[1] = const_member_in_gl_per_vertex_position;
      for (uint32_t i = 0; i < 3; ++i) {
        id_vector_temp[0] = builder.makeIntConstant(int32_t((1 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_0_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_0_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = builder.makeIntConstant(int32_t((2 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_1_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_1_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        spv::Id edge_x = builder.createBinOp(spv::OpFSub, type_float, edge_1_x, edge_0_x);
        spv::Id edge_y = builder.createBinOp(spv::OpFSub, type_float, edge_1_y, edge_0_y);
        edge_lengths[i] = builder.createBinOp(
            spv::OpFAdd, type_float, builder.createBinOp(spv::OpFMul, type_float, edge_x, edge_x),
            builder.createBinOp(spv::OpFMul, type_float, edge_y, edge_y));
      }

      // Choose the index of the first vertex in the strip based on which edge
      // is the longest, and calculate the indices of the other vertices.
      spv::Id vertex_indices[3];
      // If 12 > 20 && 12 > 01, then 12 is the longest edge, and the strip is
      // 0123. Otherwise, if 20 > 01, then 20 is the longest, and the strip is
      // 1203, but if not, 01 is the longest, and the strip is 2013.
      vertex_indices[0] = builder.createTriOp(
          spv::OpSelect, type_int,
          builder.createBinOp(spv::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[1]),
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[2])),
          const_int_0,
          builder.createTriOp(spv::OpSelect, type_int,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[1], edge_lengths[2]),
                              const_int_1, const_int_2));
      for (uint32_t i = 1; i < 3; ++i) {
        // vertex_indices[i] = (vertex_indices[0] + i) % 3
        spv::Id vertex_index_without_wrapping = builder.createBinOp(
            spv::OpIAdd, type_int, vertex_indices[0], builder.makeIntConstant(int32_t(i)));
        vertex_indices[i] = builder.createTriOp(
            spv::OpSelect, type_int,
            builder.createBinOp(spv::OpSLessThan, type_bool, vertex_index_without_wrapping,
                                const_int_3),
            vertex_index_without_wrapping,
            builder.createBinOp(spv::OpISub, type_int, vertex_index_without_wrapping, const_int_3));
      }

      // Initialize the point coordinates output for safety if this shader type
      // is used with has_point_coordinates for some reason.
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      // Emit the triangle in the strip that consists of the original vertices.
      for (uint32_t i = 0; i < 3; ++i) {
        spv::Id vertex_index = vertex_indices[i];
        // Interpolators.
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(spv::StorageClassInput,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        // Point coordinates.
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(vertex_index);
          id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
          spv::Id vertex_clip_distances = builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }

      // Construct the fourth vertex.
      // Interpolators.
      for (uint32_t i = 0; i < key.interpolator_count; ++i) {
        spv::Id in_interpolator = in_interpolators[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        spv::Id vertex_interpolator_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_interpolator_v01 = builder.createNoContractionBinOp(
            spv::OpFSub, type_float4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
                spv::NoPrecision),
            vertex_interpolator_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_interpolator_v3 = builder.createNoContractionBinOp(
            spv::OpFAdd, type_float4, vertex_interpolator_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
                spv::NoPrecision));
        builder.createStore(vertex_interpolator_v3, out_interpolators[i]);
      }
      // Point coordinates.
      if (key.has_point_coordinates) {
        builder.createStore(const_point_coordinates_zero, out_point_coordinates);
      }
      // Position.
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_indices[0]);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id vertex_position_v0 = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      id_vector_temp[0] = vertex_indices[1];
      spv::Id vertex_position_v01 = builder.createNoContractionBinOp(
          spv::OpFSub, type_float4,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision),
          vertex_position_v0);
      id_vector_temp[0] = vertex_indices[2];
      spv::Id vertex_position_v3 = builder.createNoContractionBinOp(
          spv::OpFAdd, type_float4, vertex_position_v01,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
      builder.createStore(
          vertex_position_v3,
          builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
      // Clip distances.
      for (uint32_t i = 0; i < clip_distance_count; ++i) {
        spv::Id const_int_i = builder.makeIntConstant(int32_t(i));
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        spv::Id vertex_clip_distance_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_clip_distance_v01 = builder.createNoContractionBinOp(
            spv::OpFSub, type_float,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision),
            vertex_clip_distance_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_clip_distance_v3 = builder.createNoContractionBinOp(
            spv::OpFAdd, type_float, vertex_clip_distance_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        builder.createStore(
            vertex_clip_distance_v3,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
      }
      // Emit the vertex.
      builder.createNoResultOp(spv::OpEmitVertex);
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kQuadList: {
      // Initialize the point coordinates output for safety if this shader type
      // is used with has_point_coordinates for some reason.
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      // Build the triangle strip from the original quad vertices in the
      // 0, 1, 3, 2 order (like specified for GL_QUAD_STRIP).
      // TODO(Triang3l): Find the correct decomposition of quads into triangles
      // on the real hardware.
      for (uint32_t i = 0; i < 4; ++i) {
        spv::Id const_vertex_index = builder.makeIntConstant(int32_t(i ^ (i >> 1)));
        // Interpolators.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        for (uint32_t j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(spv::StorageClassInput,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        // Point coordinates.
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        // Position.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        // Clip distances.
        if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(const_vertex_index);
          id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
          spv::Id vertex_clip_distances = builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        // Emit the vertex.
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    default:
      assert_unhandled_case(key.type);
  }

  // End the main function.
  builder.leaveFunction();

  // Serialize the shader code.
  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);

  // Create the shader module, and store the handle even if creation fails not
  // to try to create it again later.
  VkShaderModule shader_module = ui::vulkan::util::CreateShaderModule(
      command_processor_.GetVulkanDevice(), reinterpret_cast<const uint32_t*>(shader_code.data()),
      sizeof(uint32_t) * shader_code.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create the primitive type geometry "
        "shader 0x{:08X}",
        key.key);
  }
  geometry_shaders_.emplace(key, shader_module);
  return shader_module;
}

bool VulkanPipelineCache::TryGetPipelineCreationArgumentsForDescription(
    const PipelineDescription& description,
    std::pair<const PipelineDescription, Pipeline>* pipeline,
    PipelineCreationArguments& creation_arguments, bool for_placeholder) {
  auto fail = [&](const char* reason) {
    REXGPU_ERROR(
        "VulkanPipelineCache: TryGetPipelineCreationArgumentsForDescription "
        "failed: {} (vs={:016X}, ps={:016X}, topo={}, geom={}, tess_mode={}, "
        "for_placeholder={}, render_pass_key=0x{:08X})",
        reason, description.vertex_shader_hash, description.pixel_shader_hash,
        uint32_t(description.primitive_topology), uint32_t(description.geometry_shader),
        uint32_t(description.tessellation_mode), uint32_t(for_placeholder),
        description.render_pass_key.key);
    return false;
  };

  if (!pipeline) {
    return fail("null_pipeline_storage");
  }
  if (!ArePipelineRequirementsMet(description)) {
    return fail("pipeline_requirements_not_met");
  }

  auto vertex_shader_it =
      shaders_.find({description.vertex_shader_hash, xenos::ShaderType::kVertex});
  if (vertex_shader_it == shaders_.end()) {
    return fail("vertex_shader_not_found");
  }
  auto* vertex_shader = static_cast<VulkanShader::VulkanTranslation*>(
      vertex_shader_it->second->GetTranslation(description.vertex_shader_modification));
  if (!vertex_shader || !vertex_shader->is_translated() || !vertex_shader->is_valid()) {
    return fail("vertex_shader_translation_missing_or_invalid");
  }
  SpirvShaderTranslator::Modification vertex_shader_modification(
      description.vertex_shader_modification);
  Shader::HostVertexShaderType host_vertex_shader_type =
      vertex_shader_modification.vertex.host_vertex_shader_type;
  bool tessellated = Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type);

  VulkanShader::VulkanTranslation* pixel_shader = nullptr;
  if (description.pixel_shader_hash && !for_placeholder) {
    auto pixel_shader_it =
        shaders_.find({description.pixel_shader_hash, xenos::ShaderType::kPixel});
    if (pixel_shader_it == shaders_.end()) {
      return fail("pixel_shader_not_found");
    }
    pixel_shader = static_cast<VulkanShader::VulkanTranslation*>(
        pixel_shader_it->second->GetTranslation(description.pixel_shader_modification));
    if (!pixel_shader || !pixel_shader->is_translated() || !pixel_shader->is_valid()) {
      return fail("pixel_shader_translation_missing_or_invalid");
    }
  }
  SpirvShaderTranslator::Modification pixel_shader_modification(
      description.pixel_shader_modification);

  VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
  VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
  uint32_t tessellation_patch_control_points = 0;
  if (tessellated) {
    xenos::TessellationMode tessellation_mode = description.tessellation_mode;
    tessellation_patch_control_points =
        GetTessellationPatchControlPointCount(host_vertex_shader_type, tessellation_mode);
    if (!tessellation_patch_control_points) {
      return fail("tessellation_patch_control_points_zero");
    }
    tessellation_vertex_shader =
        GetTessellationVertexShader(tessellation_mode == xenos::TessellationMode::kAdaptive);
    if (tessellation_vertex_shader == VK_NULL_HANDLE) {
      return fail("tessellation_vertex_shader_unavailable");
    }
    tessellation_control_shader =
        GetTessellationControlShader(host_vertex_shader_type, tessellation_mode);
    if (tessellation_control_shader == VK_NULL_HANDLE) {
      return fail("tessellation_control_shader_unavailable");
    }
  }

  VkShaderModule tessellation_evaluation_shader = VK_NULL_HANDLE;
  if (description.smooth_tessellation) {
    if (tessellated ||
        !GetSmoothTessellationShaders(*vertex_shader, tessellation_control_shader,
                                      tessellation_evaluation_shader,
                                      description.smooth_tessellation)) {
      return fail("smooth_tessellation_shaders_unavailable");
    }
    tessellation_patch_control_points = 3;
  }

  VkShaderModule geometry_shader = VK_NULL_HANDLE;
  GeometryShaderKey geometry_shader_key;
  if (GetGeometryShaderKey(description.geometry_shader, vertex_shader_modification,
                           pixel_shader_modification, geometry_shader_key)) {
    geometry_shader = GetGeometryShader(geometry_shader_key);
    if (geometry_shader == VK_NULL_HANDLE) {
      return fail("geometry_shader_unavailable");
    }
  }

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  bool use_dynamic_rendering =
      REXCVAR_GET(vulkan_dynamic_rendering) && vulkan_device->properties().dynamicRendering;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  if (!use_dynamic_rendering) {
    render_pass =
        render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock
            ? render_target_cache_.GetFragmentShaderInterlockRenderPass()
            : render_target_cache_.GetHostRenderTargetsRenderPass(description.render_pass_key);
    if (render_pass == VK_NULL_HANDLE) {
      return fail("render_pass_unavailable");
    }
  }

  const PipelineLayoutProvider* pipeline_layout = command_processor_.GetPipelineLayout(
      (!for_placeholder && pixel_shader) ? static_cast<const VulkanShader&>(pixel_shader->shader())
                                               .GetTextureBindingsAfterTranslation()
                                               .size()
                                         : 0,
      (!for_placeholder && pixel_shader) ? static_cast<const VulkanShader&>(pixel_shader->shader())
                                               .GetSamplerBindingsAfterTranslation()
                                               .size()
                                         : 0,
      static_cast<const VulkanShader&>(vertex_shader->shader())
          .GetTextureBindingsAfterTranslation()
          .size(),
      static_cast<const VulkanShader&>(vertex_shader->shader())
          .GetSamplerBindingsAfterTranslation()
          .size());
  if (!pipeline_layout) {
    return fail("pipeline_layout_unavailable");
  }

  creation_arguments.pipeline = pipeline;
  creation_arguments.pipeline_layout = pipeline_layout;
  creation_arguments.vertex_shader = vertex_shader;
  creation_arguments.pixel_shader = for_placeholder ? nullptr : pixel_shader;
  creation_arguments.tessellation_vertex_shader = tessellation_vertex_shader;
  creation_arguments.tessellation_control_shader = tessellation_control_shader;
  creation_arguments.tessellation_evaluation_shader = tessellation_evaluation_shader;
  creation_arguments.tessellation_patch_control_points = tessellation_patch_control_points;
  creation_arguments.geometry_shader = geometry_shader;
  creation_arguments.render_pass = render_pass;
  return true;
}

bool VulkanPipelineCache::EnsurePipelineCreated(const PipelineCreationArguments& creation_arguments,
                                                VkShaderModule fragment_shader_override) {
  VkPipeline existing_pipeline =
      creation_arguments.pipeline->second.pipeline.load(std::memory_order_acquire);
  bool is_placeholder =
      creation_arguments.pipeline->second.is_placeholder.load(std::memory_order_acquire);
  bool creating_placeholder = fragment_shader_override != VK_NULL_HANDLE;
  if (existing_pipeline != VK_NULL_HANDLE) {
    if (!is_placeholder || creating_placeholder) {
      return true;
    }
  }

  // This function preferably should validate the description to prevent
  // unsupported behavior that may be dangerous/crashing because pipelines can
  // be created from the disk storage.

  if (creation_arguments.pixel_shader) {
    REXGPU_INFO("Creating graphics pipeline state with VS {:016X}, PS {:016X}",
                creation_arguments.vertex_shader->shader().ucode_data_hash(),
                creation_arguments.pixel_shader->shader().ucode_data_hash());
  } else {
    REXGPU_INFO("Creating graphics pipeline state with VS {:016X}",
                creation_arguments.vertex_shader->shader().ucode_data_hash());
  }

  const PipelineDescription& description = creation_arguments.pipeline->first;
  if (REXCVAR_GET(gpu_log_pipeline_state)) {
    REXGPU_INFO(
        "[pipeline-state] vs={:016X}/{:016X} ps={:016X}/{:016X} gs={} topo={} restart={} "
        "tess={} depth_clamp={} poly={} cull_front={} cull_back={} cw={} discard={} "
        "depth_write={} depth_op={} stencil={} rt_used={:#x} msaa={} sample_rate={}",
        description.vertex_shader_hash, description.vertex_shader_modification,
        description.pixel_shader_hash, description.pixel_shader_modification,
        uint32_t(description.geometry_shader), uint32_t(description.primitive_topology),
        uint32_t(description.primitive_restart), uint32_t(description.tessellation_mode),
        uint32_t(description.depth_clamp_enable), uint32_t(description.polygon_mode),
        uint32_t(description.cull_front), uint32_t(description.cull_back),
        uint32_t(description.front_face_clockwise), uint32_t(description.rasterizer_discard),
        uint32_t(description.depth_write_enable), uint32_t(description.depth_compare_op),
        uint32_t(description.stencil_test_enable),
        uint32_t(description.render_pass_key.depth_and_color_used),
        uint32_t(description.render_pass_key.msaa_samples),
        uint32_t(description.sample_rate_shading));
  }
  if (!ArePipelineRequirementsMet(description)) {
    assert_always(
        "When creating a new pipeline, the description must not require "
        "unsupported features, and when loading the pipeline storage, "
        "pipelines with unsupported features must be filtered out");
    return false;
  }

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

  bool tessellated = description.primitive_topology == PipelinePrimitiveTopology::kPatchList;
  bool smooth_tessellation = description.smooth_tessellation != 0;

  std::array<VkPipelineShaderStageCreateInfo, 5> shader_stages;
  uint32_t shader_stage_count = 0;

  // Vertex or tessellation evaluation shader (plus helper stages for tessellation).
  assert_true(creation_arguments.vertex_shader->is_translated());
  if (!creation_arguments.vertex_shader->is_valid()) {
    return false;
  }
  if (smooth_tessellation) {
    // The guest vertex shader, then the patch curved by the host's shaders.
    if (creation_arguments.tessellation_control_shader == VK_NULL_HANDLE ||
        creation_arguments.tessellation_evaluation_shader == VK_NULL_HANDLE ||
        creation_arguments.tessellation_patch_control_points != 3) {
      return false;
    }
    const VkShaderStageFlagBits stages[] = {VK_SHADER_STAGE_VERTEX_BIT,
                                            VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
                                            VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT};
    const VkShaderModule modules[] = {creation_arguments.vertex_shader->shader_module(),
                                      creation_arguments.tessellation_control_shader,
                                      creation_arguments.tessellation_evaluation_shader};
    for (uint32_t i = 0; i < 3; ++i) {
      VkPipelineShaderStageCreateInfo& shader_stage = shader_stages[shader_stage_count++];
      shader_stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      shader_stage.pNext = nullptr;
      shader_stage.flags = 0;
      shader_stage.stage = stages[i];
      shader_stage.module = modules[i];
      assert_true(shader_stage.module != VK_NULL_HANDLE);
      shader_stage.pName = "main";
      shader_stage.pSpecializationInfo = nullptr;
    }
  } else if (tessellated) {
    if (creation_arguments.tessellation_vertex_shader == VK_NULL_HANDLE ||
        creation_arguments.tessellation_control_shader == VK_NULL_HANDLE ||
        !creation_arguments.tessellation_patch_control_points) {
      return false;
    }

    VkPipelineShaderStageCreateInfo& shader_stage_vertex = shader_stages[shader_stage_count++];
    shader_stage_vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_vertex.pNext = nullptr;
    shader_stage_vertex.flags = 0;
    shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stage_vertex.module = creation_arguments.tessellation_vertex_shader;
    shader_stage_vertex.pName = "main";
    shader_stage_vertex.pSpecializationInfo = nullptr;

    VkPipelineShaderStageCreateInfo& shader_stage_tess_control =
        shader_stages[shader_stage_count++];
    shader_stage_tess_control.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tess_control.pNext = nullptr;
    shader_stage_tess_control.flags = 0;
    shader_stage_tess_control.stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    shader_stage_tess_control.module = creation_arguments.tessellation_control_shader;
    shader_stage_tess_control.pName = "main";
    shader_stage_tess_control.pSpecializationInfo = nullptr;

    VkPipelineShaderStageCreateInfo& shader_stage_tess_eval = shader_stages[shader_stage_count++];
    shader_stage_tess_eval.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tess_eval.pNext = nullptr;
    shader_stage_tess_eval.flags = 0;
    shader_stage_tess_eval.stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    shader_stage_tess_eval.module = creation_arguments.vertex_shader->shader_module();
    assert_true(shader_stage_tess_eval.module != VK_NULL_HANDLE);
    shader_stage_tess_eval.pName = "main";
    shader_stage_tess_eval.pSpecializationInfo = nullptr;
  } else {
    VkPipelineShaderStageCreateInfo& shader_stage_vertex = shader_stages[shader_stage_count++];
    shader_stage_vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_vertex.pNext = nullptr;
    shader_stage_vertex.flags = 0;
    shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stage_vertex.module = creation_arguments.vertex_shader->shader_module();
    assert_true(shader_stage_vertex.module != VK_NULL_HANDLE);
    shader_stage_vertex.pName = "main";
    shader_stage_vertex.pSpecializationInfo = nullptr;
  }
  // Geometry shader.
  if (creation_arguments.geometry_shader != VK_NULL_HANDLE) {
    if (tessellated) {
      return false;
    }
    VkPipelineShaderStageCreateInfo& shader_stage_geometry = shader_stages[shader_stage_count++];
    shader_stage_geometry.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_geometry.pNext = nullptr;
    shader_stage_geometry.flags = 0;
    shader_stage_geometry.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    shader_stage_geometry.module = creation_arguments.geometry_shader;
    shader_stage_geometry.pName = "main";
    shader_stage_geometry.pSpecializationInfo = nullptr;
  }
  // Fragment shader.
  VkPipelineShaderStageCreateInfo& shader_stage_fragment = shader_stages[shader_stage_count++];
  shader_stage_fragment.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stage_fragment.pNext = nullptr;
  shader_stage_fragment.flags = 0;
  shader_stage_fragment.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stage_fragment.module = VK_NULL_HANDLE;
  shader_stage_fragment.pName = "main";
  shader_stage_fragment.pSpecializationInfo = nullptr;
  if (fragment_shader_override != VK_NULL_HANDLE) {
    shader_stage_fragment.module = fragment_shader_override;
  } else if (creation_arguments.pixel_shader) {
    assert_true(creation_arguments.pixel_shader->is_translated());
    if (!creation_arguments.pixel_shader->is_valid()) {
      return false;
    }
    shader_stage_fragment.module = creation_arguments.pixel_shader->shader_module();
    assert_true(shader_stage_fragment.module != VK_NULL_HANDLE);
  } else {
    if (edram_fragment_shader_interlock) {
      shader_stage_fragment.module = depth_only_fragment_shader_;
    } else if (render_target_cache_.depth_float24_convert_in_pixel_shader() &&
               (description.render_pass_key.depth_and_color_used & 1) &&
               (description.depth_compare_op != xenos::CompareFunction::kAlways ||
                description.depth_write_enable) &&
               description.render_pass_key.depth_format ==
                   xenos::DepthRenderTargetFormat::kD24FS8) {
      shader_stage_fragment.module = render_target_cache_.depth_float24_round()
                                         ? depth_float24_round_fragment_shader_
                                         : depth_float24_truncate_fragment_shader_;
      if (shader_stage_fragment.module == VK_NULL_HANDLE) {
        return false;
      }
    }
  }
  if (shader_stage_fragment.module == VK_NULL_HANDLE) {
    --shader_stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
  vertex_input_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state;
  input_assembly_state.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.pNext = nullptr;
  input_assembly_state.flags = 0;
  switch (description.primitive_topology) {
    case PipelinePrimitiveTopology::kPointList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kTriangleStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleFan:
      // Keep parity with D3D12 by requiring triangle fan to list conversion in
      // PrimitiveProcessor rather than emitting native fan pipelines.
      assert_always();
      return false;
    case PipelinePrimitiveTopology::kLineListWithAdjacency:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kPatchList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
      assert_false(description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    default:
      assert_unhandled_case(description.primitive_topology);
      return false;
  }
  input_assembly_state.primitiveRestartEnable = description.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state;
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.pNext = nullptr;
  viewport_state.flags = 0;
  viewport_state.viewportCount = 1;
  viewport_state.pViewports = nullptr;
  viewport_state.scissorCount = 1;
  viewport_state.pScissors = nullptr;

  VkPipelineRasterizationStateCreateInfo rasterization_state = {};
  rasterization_state.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization_state.rasterizerDiscardEnable = description.rasterizer_discard ? VK_TRUE : VK_FALSE;
  rasterization_state.depthClampEnable = description.depth_clamp_enable ? VK_TRUE : VK_FALSE;
  switch (description.polygon_mode) {
    case PipelinePolygonMode::kFill:
      rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
      break;
    case PipelinePolygonMode::kLine:
      rasterization_state.polygonMode = VK_POLYGON_MODE_LINE;
      break;
    case PipelinePolygonMode::kPoint:
      rasterization_state.polygonMode = VK_POLYGON_MODE_POINT;
      break;
    default:
      assert_unhandled_case(description.polygon_mode);
      return false;
  }
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  if (description.cull_front) {
    rasterization_state.cullMode |= VK_CULL_MODE_FRONT_BIT;
  }
  if (description.cull_back) {
    rasterization_state.cullMode |= VK_CULL_MODE_BACK_BIT;
  }
  rasterization_state.frontFace =
      description.front_face_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  // Depth bias is dynamic (even toggling - pipeline creation is expensive).
  // "If no depth attachment is present, r is undefined" in the depth bias
  // formula, though Z has no effect on anything if a depth attachment is not
  // used (the guest shader can't access Z), enabling only when there's a
  // depth / stencil attachment for correctness.
  rasterization_state.depthBiasEnable =
      (!edram_fragment_shader_interlock && (description.render_pass_key.depth_and_color_used & 0b1))
          ? VK_TRUE
          : VK_FALSE;
  // TODO(Triang3l): Wide lines.
  rasterization_state.lineWidth = 1.0f;

  bool subpass_has_attachments =
      !edram_fragment_shader_interlock && description.render_pass_key.depth_and_color_used != 0;
  VkSampleMask sample_mask = UINT32_MAX;
  VkPipelineMultisampleStateCreateInfo multisample_state = {};
  multisample_state.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
  if (description.rasterizer_discard) {
    // Keep rasterizer-discard pipelines independent from guest MSAA state, as
    // done by D3D12 when rasterization is disabled.
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  } else if (!edram_fragment_shader_interlock && !subpass_has_attachments) {
    // Keep parity with D3D12 host-render-target path, where draws without
    // color/depth attachments must run at 1x sample count.
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  } else if (description.render_pass_key.msaa_samples == xenos::MsaaSamples::k2X &&
             !render_target_cache_.IsMsaa2xSupported(subpass_has_attachments)) {
    // Using sample 0 as 0 and 3 as 1 for 2x instead (not exactly the same
    // sample locations, but still top-left and bottom-right - however, this can
    // be adjusted with custom sample locations).
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    // Keep parity with D3D12 ROV: sample masks are ignored without attachments.
    if (subpass_has_attachments) {
      sample_mask = 0b1001;
      multisample_state.pSampleMask = &sample_mask;
    }
  } else {
    multisample_state.rasterizationSamples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(description.render_pass_key.msaa_samples));
  }
  if (description.sample_rate_shading &&
      multisample_state.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT) {
    multisample_state.sampleShadingEnable = VK_TRUE;
    multisample_state.minSampleShading = 1.0f;
  }

  VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
  depth_stencil_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil_state.pNext = nullptr;
  if (!edram_fragment_shader_interlock) {
    if (description.depth_write_enable ||
        description.depth_compare_op != xenos::CompareFunction::kAlways) {
      depth_stencil_state.depthTestEnable = VK_TRUE;
      depth_stencil_state.depthWriteEnable = description.depth_write_enable ? VK_TRUE : VK_FALSE;
      depth_stencil_state.depthCompareOp =
          VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(description.depth_compare_op));
    }
    if (description.stencil_test_enable) {
      depth_stencil_state.stencilTestEnable = VK_TRUE;
      depth_stencil_state.front.failOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_front_fail_op));
      depth_stencil_state.front.passOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_front_pass_op));
      depth_stencil_state.front.depthFailOp = VkStencilOp(
          uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_front_depth_fail_op));
      depth_stencil_state.front.compareOp = VkCompareOp(
          uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(description.stencil_front_compare_op));
      depth_stencil_state.back.failOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_back_fail_op));
      depth_stencil_state.back.passOp =
          VkStencilOp(uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_back_pass_op));
      depth_stencil_state.back.depthFailOp = VkStencilOp(
          uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(description.stencil_back_depth_fail_op));
      depth_stencil_state.back.compareOp = VkCompareOp(
          uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(description.stencil_back_compare_op));
    }
  }

  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  VkPipelineColorBlendAttachmentState color_blend_attachments[xenos::kMaxColorRenderTargets] = {};
  if (!edram_fragment_shader_interlock) {
    uint32_t color_rts_used = description.render_pass_key.depth_and_color_used >> 1;
    {
      static const VkBlendFactor kBlendFactorMap[] = {
          VK_BLEND_FACTOR_ZERO,
          VK_BLEND_FACTOR_ONE,
          VK_BLEND_FACTOR_SRC_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
          VK_BLEND_FACTOR_DST_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
          VK_BLEND_FACTOR_SRC_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
          VK_BLEND_FACTOR_DST_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
          VK_BLEND_FACTOR_CONSTANT_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
          VK_BLEND_FACTOR_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
      };
      // 8 entries for safety since 3 bits from the guest are passed directly.
      static const VkBlendOp kBlendOpMap[] = {VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_SUBTRACT,
                                              VK_BLEND_OP_MIN,
                                              VK_BLEND_OP_MAX,
                                              VK_BLEND_OP_REVERSE_SUBTRACT,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD};
      assert_true(vulkan_device->properties().independentBlend);
      uint32_t color_rts_remaining = color_rts_used;
      uint32_t color_rt_index;
      while (rex::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
        color_rts_remaining &= ~(uint32_t(1) << color_rt_index);
        VkPipelineColorBlendAttachmentState& color_blend_attachment =
            color_blend_attachments[color_rt_index];
        const PipelineRenderTarget& color_rt = description.render_targets[color_rt_index];
        if (color_rt.src_color_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_color_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.color_blend_op != xenos::BlendOp::kAdd ||
            color_rt.src_alpha_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_alpha_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.alpha_blend_op != xenos::BlendOp::kAdd) {
          color_blend_attachment.blendEnable = VK_TRUE;
          color_blend_attachment.srcColorBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.src_color_blend_factor)];
          color_blend_attachment.dstColorBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.dst_color_blend_factor)];
          color_blend_attachment.colorBlendOp = kBlendOpMap[uint32_t(color_rt.color_blend_op)];
          color_blend_attachment.srcAlphaBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.src_alpha_blend_factor)];
          color_blend_attachment.dstAlphaBlendFactor =
              kBlendFactorMap[uint32_t(color_rt.dst_alpha_blend_factor)];
          color_blend_attachment.alphaBlendOp = kBlendOpMap[uint32_t(color_rt.alpha_blend_op)];
        }
        color_blend_attachment.colorWriteMask = VkColorComponentFlags(color_rt.color_write_mask);
      }
    }
    color_blend_state.attachmentCount = 32 - rex::lzcnt(color_rts_used);
    color_blend_state.pAttachments = color_blend_attachments;
  }

  std::array<VkDynamicState, 7> dynamic_states;
  VkPipelineDynamicStateCreateInfo dynamic_state;
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.pNext = nullptr;
  dynamic_state.flags = 0;
  dynamic_state.dynamicStateCount = 0;
  dynamic_state.pDynamicStates = dynamic_states.data();
  // Regardless of whether some of this state actually has any effect on the
  // pipeline, marking all as dynamic because otherwise, binding any pipeline
  // with such state not marked as dynamic will cause the dynamic state to be
  // invalidated (again, even if it has no effect).
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
  if (!edram_fragment_shader_interlock) {
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
  }

  VkPipelineTessellationStateCreateInfo tessellation_state = {};
  if (tessellated) {
    tessellation_state.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    tessellation_state.patchControlPoints = creation_arguments.tessellation_patch_control_points;
  }

  VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
  VkFormat color_attachment_formats[xenos::kMaxColorRenderTargets] = {};
  bool use_dynamic_rendering =
      REXCVAR_GET(vulkan_dynamic_rendering) && vulkan_device->properties().dynamicRendering;
  if (use_dynamic_rendering) {
    pipeline_rendering_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pipeline_rendering_create_info.pNext = nullptr;
    pipeline_rendering_create_info.viewMask = 0;

    uint32_t color_attachment_count = 0;
    const auto& key = description.render_pass_key;
    xenos::ColorRenderTargetFormat color_formats[] = {
        key.color_0_view_format, key.color_1_view_format, key.color_2_view_format,
        key.color_3_view_format};
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (key.depth_and_color_used & (1 << (1 + i))) {
        color_attachment_formats[i] = render_target_cache_.GetColorVulkanFormat(color_formats[i]);
        color_attachment_count = i + 1;
      }
    }
    pipeline_rendering_create_info.colorAttachmentCount = color_attachment_count;
    pipeline_rendering_create_info.pColorAttachmentFormats =
        color_attachment_count ? color_attachment_formats : nullptr;

    if (key.depth_and_color_used & 0b1) {
      VkFormat depth_format = render_target_cache_.GetDepthVulkanFormat(key.depth_format);
      pipeline_rendering_create_info.depthAttachmentFormat = depth_format;
      pipeline_rendering_create_info.stencilAttachmentFormat = depth_format;
    }
  }

  VkGraphicsPipelineCreateInfo pipeline_create_info;
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext = use_dynamic_rendering ? &pipeline_rendering_create_info : nullptr;
  pipeline_create_info.flags = 0;
  pipeline_create_info.stageCount = shader_stage_count;
  pipeline_create_info.pStages = shader_stages.data();
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pTessellationState = tessellated ? &tessellation_state : nullptr;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  if (creation_arguments.pipeline_layout == nullptr) {
    return false;
  }
  pipeline_create_info.layout = creation_arguments.pipeline_layout->GetPipelineLayout();
  pipeline_create_info.renderPass =
      use_dynamic_rendering ? VK_NULL_HANDLE : creation_arguments.render_pass;
  pipeline_create_info.subpass = 0;
  pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  pipeline_create_info.basePipelineIndex = -1;

  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  VkPipeline pipeline;
  VkResult create_result = dfn.vkCreateGraphicsPipelines(device, vk_pipeline_cache_, 1,
                                                         &pipeline_create_info, nullptr, &pipeline);
  pipelines_created_.fetch_add(1, std::memory_order_relaxed);
  if (create_result != VK_SUCCESS) {
    uint64_t ps_hash = creation_arguments.pixel_shader
                           ? creation_arguments.pixel_shader->shader().ucode_data_hash()
                           : 0;
    REXGPU_ERROR(
        "VulkanPipelineCache: vkCreateGraphicsPipelines failed (result={}, vs={:016X}, "
        "ps={:016X}, topo={}, geom={}, tess_mode={}, patch_cp={}, render_pass_key=0x{:08X}, "
        "dynamic_rendering={})",
        int32_t(create_result), creation_arguments.vertex_shader->shader().ucode_data_hash(),
        ps_hash, uint32_t(description.primitive_topology), uint32_t(description.geometry_shader),
        uint32_t(description.tessellation_mode),
        creation_arguments.tessellation_patch_control_points, description.render_pass_key.key,
        uint32_t(use_dynamic_rendering));
    return false;
  }
  bool was_placeholder =
      creation_arguments.pipeline->second.is_placeholder.load(std::memory_order_acquire);
  VkPipeline old_pipeline =
      creation_arguments.pipeline->second.pipeline.exchange(pipeline, std::memory_order_acq_rel);
  creation_arguments.pipeline->second.pipeline_layout.store(creation_arguments.pipeline_layout,
                                                            std::memory_order_release);
  if (creating_placeholder) {
    creation_arguments.pipeline->second.is_placeholder.store(true, std::memory_order_release);
  } else {
    creation_arguments.pipeline->second.is_placeholder.store(false, std::memory_order_release);
    if (was_placeholder && old_pipeline != VK_NULL_HANDLE) {
      std::lock_guard<std::mutex> lock(deferred_destroy_lock_);
      deferred_destroy_pipelines_.emplace_back(command_processor_.GetCurrentSubmission(),
                                               old_pipeline);
    }
  }

  return true;
}

void VulkanPipelineCache::CreationThread(size_t thread_index) {
  while (true) {
    PipelineCreationArguments creation_arguments;
    {
      std::unique_lock<std::mutex> lock(creation_request_lock_);
      if (thread_index >= creation_threads_shutdown_from_ || creation_queue_.empty()) {
        if (creation_completion_set_event_ && creation_threads_busy_ == 0) {
          creation_completion_set_event_ = false;
          creation_completion_event_->Set();
        }
        if (thread_index >= creation_threads_shutdown_from_) {
          return;
        }
        creation_request_cond_.wait(lock);
        continue;
      }
      creation_arguments = creation_queue_.top();
      creation_queue_.pop();
      ++creation_threads_busy_;
    }

    bool created = EnsurePipelineCreated(creation_arguments);
    if (!created) {
      bool has_placeholder =
          creation_arguments.pipeline->second.is_placeholder.load(std::memory_order_acquire);
      VkPipeline pipeline =
          creation_arguments.pipeline->second.pipeline.load(std::memory_order_acquire);
      if (has_placeholder && pipeline != VK_NULL_HANDLE) {
        // Keep the placeholder resident and stop waiting for a real pipeline.
        creation_arguments.pipeline->second.is_placeholder.store(false, std::memory_order_release);
      } else {
        creation_arguments.pipeline->second.pipeline.store(VK_NULL_HANDLE,
                                                           std::memory_order_release);
      }
    }

    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      --creation_threads_busy_;
    }
  }
}

void VulkanPipelineCache::CreateQueuedPipelinesOnProcessorThread() {
  assert_false(creation_threads_.empty());
  while (true) {
    PipelineCreationArguments creation_arguments;
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      if (creation_queue_.empty()) {
        break;
      }
      creation_arguments = creation_queue_.top();
      creation_queue_.pop();
    }
    bool created = EnsurePipelineCreated(creation_arguments);
    if (!created) {
      bool has_placeholder =
          creation_arguments.pipeline->second.is_placeholder.load(std::memory_order_acquire);
      VkPipeline pipeline =
          creation_arguments.pipeline->second.pipeline.load(std::memory_order_acquire);
      if (has_placeholder && pipeline != VK_NULL_HANDLE) {
        creation_arguments.pipeline->second.is_placeholder.store(false, std::memory_order_release);
      } else {
        creation_arguments.pipeline->second.pipeline.store(VK_NULL_HANDLE,
                                                           std::memory_order_release);
      }
    }
  }
}

void VulkanPipelineCache::ProcessDeferredPipelineDestructions(bool force_all) {
  std::vector<VkPipeline> pipelines_to_destroy;
  uint64_t completed_submission = command_processor_.GetCompletedSubmission();
  {
    std::lock_guard<std::mutex> lock(deferred_destroy_lock_);
    if (deferred_destroy_pipelines_.empty()) {
      return;
    }
    auto it = deferred_destroy_pipelines_.begin();
    while (it != deferred_destroy_pipelines_.end()) {
      if (force_all || it->first <= completed_submission) {
        pipelines_to_destroy.push_back(it->second);
        it = deferred_destroy_pipelines_.erase(it);
      } else if (!force_all) {
        // The queue is sorted by submission index.
        break;
      } else {
        ++it;
      }
    }
  }
  if (pipelines_to_destroy.empty()) {
    return;
  }
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const ui::vulkan::VulkanDevice::Functions& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  for (VkPipeline pipeline : pipelines_to_destroy) {
    if (pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline, nullptr);
    }
  }
}

void VulkanPipelineCache::StorageWriteThread() {
  ShaderStoredHeader shader_header;
  // Don't leak anything in unused bits.
  std::memset(&shader_header, 0, sizeof(shader_header));

  std::vector<uint32_t> ucode_guest_endian;
  ucode_guest_endian.reserve(0xFFFF);

  bool flush_shaders = false;
  bool flush_pipelines = false;

  while (true) {
    if (flush_shaders) {
      flush_shaders = false;
      assert_not_null(shader_storage_file_);
      fflush(shader_storage_file_);
    }
    if (flush_pipelines) {
      flush_pipelines = false;
      assert_not_null(pipeline_storage_file_);
      fflush(pipeline_storage_file_);
    }

    const Shader* shader = nullptr;
    PipelineStoredDescription pipeline_description;
    bool write_pipeline = false;
    bool save_driver_cache = false;
    {
      std::unique_lock<std::mutex> lock(storage_write_request_lock_);
      if (storage_write_thread_shutdown_) {
        return;
      }
      save_driver_cache = storage_write_save_driver_cache_;
      storage_write_save_driver_cache_ = false;
      if (!storage_write_shader_queue_.empty()) {
        shader = storage_write_shader_queue_.front();
        storage_write_shader_queue_.pop_front();
      } else if (storage_write_flush_shaders_) {
        storage_write_flush_shaders_ = false;
        flush_shaders = true;
      }
      if (!storage_write_pipeline_queue_.empty()) {
        std::memcpy(&pipeline_description, &storage_write_pipeline_queue_.front(),
                    sizeof(pipeline_description));
        storage_write_pipeline_queue_.pop_front();
        write_pipeline = true;
      } else if (storage_write_flush_pipelines_) {
        storage_write_flush_pipelines_ = false;
        flush_pipelines = true;
      }
      if (!shader && !write_pipeline) {
        // A requested flush happens before sleeping: an Android process is
        // often killed rather than shut down, losing anything still buffered.
        if (!flush_shaders && !flush_pipelines && !save_driver_cache) {
          storage_write_request_cond_.wait(lock);
        }
        if (!save_driver_cache) {
          continue;
        }
      }
    }
    if (save_driver_cache) {
      SaveDriverPipelineCache();
      if (!shader && !write_pipeline) {
        continue;
      }
    }

    if (shader) {
      shader_header.ucode_data_hash = shader->ucode_data_hash();
      shader_header.ucode_dword_count = shader->ucode_dword_count();
      shader_header.type = shader->type();
      assert_not_null(shader_storage_file_);
      fwrite(&shader_header, sizeof(shader_header), 1, shader_storage_file_);
      if (shader_header.ucode_dword_count) {
        ucode_guest_endian.resize(shader_header.ucode_dword_count);
        // Need to swap because the hash is calculated for the shader with guest
        // endianness.
        memory::copy_and_swap(ucode_guest_endian.data(), shader->ucode_dwords(),
                              shader_header.ucode_dword_count);
        fwrite(ucode_guest_endian.data(), shader_header.ucode_dword_count * sizeof(uint32_t), 1,
               shader_storage_file_);
      }
    }

    if (write_pipeline) {
      assert_not_null(pipeline_storage_file_);
      fwrite(&pipeline_description, sizeof(pipeline_description), 1, pipeline_storage_file_);
    }
  }
}

}  // namespace rex::graphics::vulkan

// How far the shader and pipeline preparation before the game starts has got,
// for a loading screen: steps done and in all, and whether it is running.
extern "C" void rex_graphics_shader_warmup_progress(uint32_t* done, uint32_t* total,
                                                    uint32_t* phase) {
  using namespace rex::graphics::vulkan;
  if (done) {
    *done = g_shader_warmup_done.load(std::memory_order_relaxed);
  }
  if (total) {
    *total = g_shader_warmup_total.load(std::memory_order_relaxed);
  }
  if (phase) {
    *phase = g_shader_warmup_phase.load(std::memory_order_acquire);
  }
}

extern "C" void rex_graphics_shader_warmup_finish() {
  rex::graphics::vulkan::g_shader_warmup_phase.store(4, std::memory_order_release);
}
