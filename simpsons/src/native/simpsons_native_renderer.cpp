/**
 * @file        native/simpsons_native_renderer.cpp
 * @brief       Data-driven RenderWare 3.7 native scene renderer for The Simpsons Game
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include "simpsons_native_renderer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/native_guest_renderer.h>
#include <rex/graphics/native_rhi.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/window.h>

#include "../guest_memory.h"
#include "scene_capture.h"
#include "shaders/native_shaders.h"
#include "texture_cache.h"

REXCVAR_DEFINE_BOOL(native_render_test_scene, false, "GPU",
                    "Render a procedural Springfield cel-shaded + ink-outline test scene when "
                    "no 3D gameplay meshes are active (verifies D3D12/Vulkan native RHI live)")
    .debug_only();

REXCVAR_DEFINE_INT32(native_render_debug_view, 0, "GPU",
                     "Native renderer debug view: 0=final cel+ink, 1=normal/edge buffer, "
                     "2=ink mask only")
    .range(0, 2)
    .debug_only();

REXCVAR_DEFINE_DOUBLE(native_render_ink_strength, 1.0, "GPU",
                      "Ink outline intensity for the native scene renderer (0=off, 1=full)")
    .range(0.0, 1.0)
    .debug_only();

REXCVAR_DEFINE_INT32(native_render_msaa, 4, "GPU",
                     "Native scene renderer MSAA sample count (1, 2, 4, or 8)")
    .range(1, 8)
    .debug_only();

REXCVAR_DEFINE_BOOL(native_render_shadows, true, "GPU",
                    "Enable real-time 2048x2048 reversed-Z PCF directional shadow map in native "
                    "scene renderer")
    .debug_only();

REXCVAR_DEFINE_DOUBLE(native_render_scale, 1.0, "GPU",
                      "Internal 3D render resolution scale for native renderer (0.5 to 3.0)")
    .range(0.5, 3.0)
    .debug_only();

REXCVAR_DEFINE_BOOL(native_render_overlay_2d, true, "GPU",
                    "Render captured 2D HUD text, subtitles, and canvas overlays in native mode")
    .debug_only();

REXCVAR_DEFINE_INT32(native_capture_frame_delay, 3, "GPU",
                     "Number of rendered native frames to wait before writing "
                     "native_capture_frame_path")
    .range(1, 600)
    .debug_only();

REXCVAR_DEFINE_STRING(native_capture_frame_path, "", "GPU",
                      "Optional output BMP path to capture a native rendered frame for parity "
                      "comparison")
    .debug_only();

namespace simpsons::native {

namespace {

namespace nrhi = rex::graphics::nrhi;

std::atomic<uint32_t> g_host_window_height_{0};

constexpr uint32_t kMaxDrawsPerFrameUpload = 4096;
constexpr uint32_t kMaxBonesPerFrameUpload = 16384;
constexpr uint32_t kMaxOverlayBatchesUpload = 512;
constexpr uint32_t kMaxParticleVerticesUpload = 32768;
constexpr uint32_t kMaxOverlayVerticesUpload = 32768;
constexpr uint32_t kUploadRingFrames = 6;
constexpr uint32_t kCbStride = nrhi::kBufferOffsetAlignment;  // 256 bytes
// Constant buffer ring slot for the particle projection, after the overlay slots.
constexpr uint32_t kParticleCbSlot = 2 + kMaxDrawsPerFrameUpload + kMaxOverlayBatchesUpload;
// The display gamma ramp (1024 packed entries) follows the particle slot.
constexpr uint32_t kGammaCbSlot = kParticleCbSlot + 1;
constexpr uint32_t kGammaRampBytes = 1024 * sizeof(uint32_t);
constexpr uint32_t kShadowMapSize = 1024;  // The game's maps are 1024x1024.

// EA Xbox 360 vertex declaration native types (low 6 bits = Xenos VertexFormat).
constexpr uint32_t kDeclTypeFloat3 = 0x002A23B9;
constexpr uint32_t kDeclTypeFloat2 = 0x002C23A5;
constexpr uint32_t kDeclTypeNormal2_10_10_10 = 0x002A2187;

struct NativeVertex {
  float pos[3];         // loc 0: POSITION (kR32G32B32_FLOAT)
  float normal[3];      // loc 1: NORMAL (kR32G32B32_FLOAT)
  float uv[2];          // loc 2: TEXCOORD0 (kR32G32_FLOAT)
  float weights[4];     // loc 3: BLENDWEIGHT (kR32G32B32A32_FLOAT)
  uint8_t indices[4];   // loc 4: BLENDINDICES (kR8G8B8A8_UINT)
  uint8_t color[4];     // loc 5: COLOR0 (kR8G8B8A8_UNORM)
  float uv1[2];         // loc 6: TEXCOORD1 (kR32G32_FLOAT)
};
static_assert(sizeof(NativeVertex) == 64);

struct alignas(16) FrameConstants {
  float view_proj[16];
  float light_view_proj[16];
  float camera_pos[4];
  float sun_dir[4];        // xyz=direction to the light, w=shadow_strength
  float cel_params[4];     // x=N.L threshold, y=shadowed, z=facing away
  float shadow_params[4];  // x=shadow fade, y=ink fade (x depth), w=1/shadow_map_size
  float sun_view_proj[16];  // Sun shadow map (props), right half of the shadow atlas
};
static_assert(sizeof(FrameConstants) <= kCbStride);

struct alignas(16) DrawConstants {
  float world[16];
  float base_color[4];
  float object_meta[4];   // x=ink id, y=alpha_cutout, z=unlit, w=bone_offset
  float skin_meta[4];     // x=bone_count, y=detail_has_alpha (1=ARGB8/DXT5, 0=DXT1),
                          // z=1 for alpha-blended draws, w=1 for sun map casters
  float detail_params[4];    // xy=uv scale, z=intensity (>0 active)
  float detail_contrast[4];  // rgb=contrast, w=world projection flag
  float detail_bias[4];      // rgb=bias
  float toon_light[4];       // bump toon c44
  float toon_bands[4];       // bump toon c45
  float toon_params[4];      // bump toon c46
  float toon_spec[4];        // x=c47.x, y=c47.y, z=c50.x, w=1 bump toon, 2 character
  float albedo_params[4];    // x=PaletteMode, y=receives shadow, z=N.L band,
                             // w: +1 sky cloud layers (UV offsets in toon_light),
                             // +2 sky, drawn on the far plane
  float morph_meta[4];       // x=first bone entry of the morph offsets, y=vertex count,
                             // z=1 when the shader packs direct color
};
static_assert(sizeof(DrawConstants) <= kCbStride);

struct alignas(16) CompositeConstants {
  float texel_size[4];  // xy=1/render_w,1/render_h, z=ink_strength, w=debug_view
  float ink_color[4];   // rgb=ink
};

struct alignas(16) Overlay2DConstants {
  float viewport_map[4];  // xy = 1/raster_w, 1/raster_h; zw = scale_x, scale_y
  float viewport_off[4];  // xy = offset_x, offset_y; zw = 0
};

struct MeshKey {
  uint32_t alloc_addr = 0;
  uint32_t vb_addr = 0;
  uint32_t ib_addr = 0;
  uint32_t prim_type = 0;
  uint32_t start_index = 0;
  uint32_t prim_count = 0;
  int32_t base_vertex = 0;

  bool operator==(const MeshKey& o) const {
    return alloc_addr == o.alloc_addr && vb_addr == o.vb_addr && ib_addr == o.ib_addr &&
           prim_type == o.prim_type && start_index == o.start_index &&
           prim_count == o.prim_count && base_vertex == o.base_vertex;
  }
};

struct MeshKeyHash {
  size_t operator()(const MeshKey& k) const {
    size_t h = k.alloc_addr;
    h = (h * 16777619u) ^ k.vb_addr;
    h = (h * 16777619u) ^ k.ib_addr;
    h = (h * 16777619u) ^ (k.start_index * 2654435761u);
    h = (h * 16777619u) ^ (k.prim_count ^ (uint32_t(k.base_vertex) << 16) ^ (k.prim_type << 24));
    return h;
  }
};

struct CachedGpuMesh {
  nrhi::Buffer* vb = nullptr;
  nrhi::Buffer* ib = nullptr;
  uint32_t index_count = 0;
  uint32_t vertex_count = 0;
  bool has_skin_attrs = false;
  bool failed = false;
};

uint32_t SanitizeMsaa(int32_t requested) {
  if (requested >= 8) return 8;
  if (requested >= 4) return 4;
  if (requested >= 2) return 2;
  return 1;
}

uint32_t MsaaSlot(uint32_t samples) {
  switch (samples) {
    case 2:
      return 1;
    case 4:
      return 2;
    case 8:
      return 3;
    default:
      return 0;
  }
}

void MulMat4(const float a[16], const float b[16], float out[16]) {
  float r[16]{};
  for (int row = 0; row < 4; ++row) {
    for (int col = 0; col < 4; ++col) {
      r[row * 4 + col] = a[row * 4 + 0] * b[0 * 4 + col] + a[row * 4 + 1] * b[1 * 4 + col] +
                         a[row * 4 + 2] * b[2 * 4 + col] + a[row * 4 + 3] * b[3 * 4 + col];
    }
  }
  std::memcpy(out, r, sizeof(r));
}

void BuildViewFromRwLtm(const std::array<float, 16>& ltm, float view_out[16], float pos_out[3]) {
  const float rx = ltm[0], ry = ltm[1], rz = ltm[2];
  const float ux = ltm[4], uy = ltm[5], uz = ltm[6];
  const float ax = ltm[8], ay = ltm[9], az = ltm[10];
  const float px = ltm[12], py = ltm[13], pz = ltm[14];
  pos_out[0] = px;
  pos_out[1] = py;
  pos_out[2] = pz;

  const float tx = -(px * rx + py * ry + pz * rz);
  const float ty = -(px * ux + py * uy + pz * uz);
  const float tz = -(px * ax + py * ay + pz * az);

  view_out[0] = rx;   view_out[1] = ux;   view_out[2] = ax;   view_out[3] = 0.0f;
  view_out[4] = ry;   view_out[5] = uy;   view_out[6] = ay;   view_out[7] = 0.0f;
  view_out[8] = rz;   view_out[9] = uz;   view_out[10] = az;  view_out[11] = 0.0f;
  view_out[12] = tx;  view_out[13] = ty;  view_out[14] = tz;  view_out[15] = 1.0f;
}

void BuildReversedZProj(float view_win_x, float view_win_y, float near_p, float far_p,
                        float out_aspect, float raster_aspect, float proj_out[16]) {
  std::memset(proj_out, 0, sizeof(float) * 16);
  const float safe_vy = std::max(1e-3f, view_win_y);
  float vx = std::max(1e-3f, view_win_x);
  if (out_aspect > 0.1f && raster_aspect > 0.1f && std::fabs(out_aspect - raster_aspect) > 0.02f) {
    vx = safe_vy * out_aspect;
  }
  const float sx = 1.0f / vx;
  const float sy = 1.0f / safe_vy;
  const float n = std::max(0.05f, near_p);
  const float f = std::max(n + 1.0f, far_p);
  const float a = -n / (f - n);
  const float b = (f * n) / (f - n);
  // RenderWare 3.7 RwCamera view space uses +X = left, +Y = up, +Z = forward,
  // so NDC X requires negating sx to match Xenos/Xbox 360 screen orientation.
  proj_out[0] = -sx;
  proj_out[5] = sy;
  proj_out[10] = a;
  proj_out[11] = 1.0f;
  proj_out[14] = b;
}

void FillBumpToonConstants(const CapturedDrawItem& item, DrawConstants& dcb) {
  std::memcpy(dcb.toon_light, item.toon_light, sizeof(dcb.toon_light));
  std::memcpy(dcb.toon_bands, item.toon_bands, sizeof(dcb.toon_bands));
  std::memcpy(dcb.toon_params, item.toon_params, sizeof(dcb.toon_params));
  std::memcpy(dcb.toon_spec, item.toon_spec, sizeof(dcb.toon_spec));
  dcb.toon_spec[3] = 1.0f;
}

void FillCharacterRimConstants(const CapturedDrawItem& item, DrawConstants& dcb) {
  std::memcpy(dcb.toon_light, item.toon_light, sizeof(dcb.toon_light));
  std::memcpy(dcb.toon_bands, item.toon_bands, sizeof(dcb.toon_bands));
  std::memcpy(dcb.toon_params, item.toon_params, sizeof(dcb.toon_params));
  std::memcpy(dcb.toon_spec, item.toon_spec, sizeof(dcb.toon_spec));
  dcb.toon_spec[3] = 2.0f;
}

// D477's specular highlight: scale c47.x, power c50.x and the c40.z light offset.
void FillGlossConstants(const CapturedDrawItem& item, DrawConstants& dcb) {
  dcb.toon_spec[0] = item.gloss[0];
  dcb.toon_spec[2] = item.gloss[1];
  dcb.toon_spec[3] = 3.0f;
  dcb.toon_light[0] = item.gloss[2];
}

void FillWaterConstants(const CapturedDrawItem& item, DrawConstants& dcb) {
  std::memcpy(dcb.toon_light, item.water_uv, sizeof(dcb.toon_light));
  std::memcpy(dcb.toon_bands, item.water_scale, sizeof(dcb.toon_bands));
  std::memcpy(dcb.toon_params, item.water_params, sizeof(dcb.toon_params));
  dcb.toon_spec[3] = 4.0f;
}

// The liquid chocolate's lighting rides in the detail slots, unused by water.
void FillLiquidLightConstants(const CapturedDrawItem& item, DrawConstants& dcb) {
  std::memcpy(dcb.detail_bias, item.liquid_light, sizeof(dcb.detail_bias));
  std::memcpy(dcb.detail_contrast, item.liquid_shading, sizeof(dcb.detail_contrast));
  dcb.detail_params[2] = 0.0f;
  dcb.toon_spec[0] = item.liquid_spec_power;
  dcb.toon_spec[3] = 5.0f;
}

void BuildDirectionalShadowMatrix(const float cam_pos[3], const float sun_dir_in[3],
                                  float half_extent, float out_vp[16]);

// Game shadow projection rows (clip_i = row_i . p) to native's row-vector
// matrix, flipping z for native's reversed-Z shadow pass (both are orthographic).
void ConvertGameShadowMatrix(const float rows[16], float out[16]) {
  for (int i = 0; i < 4; ++i) {
    out[i * 4 + 0] = rows[0 * 4 + i];
    out[i * 4 + 1] = rows[1 * 4 + i];
    out[i * 4 + 2] = rows[3 * 4 + i] - rows[2 * 4 + i];
    out[i * 4 + 3] = rows[3 * 4 + i];
  }
}

// Uses the game's own shadow projections when captured; otherwise a top-down
// map for characters and a sun-direction map for props around the camera.
void BuildShadowMatrices(const CapturedLighting* lighting, FrameConstants& fcb) {
  const float kStraightDown[3] = {0.0f, 1.0f, 0.0f};
  if (lighting && lighting->has_topdown_shadow) {
    ConvertGameShadowMatrix(lighting->topdown_shadow, fcb.light_view_proj);
  } else {
    BuildDirectionalShadowMatrix(fcb.camera_pos, kStraightDown, lighting ? 48.0f : 6.0f,
                                 fcb.light_view_proj);
  }
  if (lighting && lighting->has_sun_shadow) {
    ConvertGameShadowMatrix(lighting->sun_shadow, fcb.sun_view_proj);
  } else {
    BuildDirectionalShadowMatrix(fcb.camera_pos, fcb.sun_dir, 20.0f, fcb.sun_view_proj);
  }
}

// Palette-mode materials carry a 64x64 8:8:8:8 palette; their UVs pick cells.
bool IsPaletteTexture(const CapturedTextureInfo& tex) {
  constexpr uint32_t kFormat8888 = 6;
  return tex.valid && tex.width == 64 && tex.height == 64 &&
         (tex.fetch[1] & 63u) == kFormat8888;
}

// albedo_params.x: 1 for a palette texture in a palette-mode shader, 2 when a
// direct-color shader (G-buffer .w >= 0.6) with a second-UV cell samples one,
// 3 for a direct-color shader that writes the plain id with no second-UV cell.
float PaletteMode(const CapturedDrawItem& item) {
  constexpr uint64_t kPlainIdDirect[] = {
      0xFB2DC319A4D877C5ull,  // world direct plain-id (sign faces)
      0x6EB50C0DF537A62Cull,  // skinned textured character parts (e.g. Kearney's head)
      0x0E75861B8A58C6E5ull,  // world direct plain-id (c43/c44 variant of FB2D)
      0x3F89121E43D17A53ull,  // unshadowed direct plain-id
  };
  if (std::find(std::begin(kPlainIdDirect), std::end(kPlainIdDirect),
                item.pixel_shader) != std::end(kPlainIdDirect)) {
    return 3.0f;
  }
  if (!IsPaletteTexture(item.albedo_tex)) {
    return 0.0f;
  }
  constexpr uint64_t kCellIdDirect[] = {
      0xE170B95B0BC27F3Cull,  // main detail world
      0xE902670C54F23E05ull,  // shadowed world direct
      0xD47763174A0A2B92ull,  // glossy direct
      0xE1C255A88844EA9Bull,  // bump toon
      0xA0A8E6C3F172FDAAull,  // skinned direct + uv1 cell
      0xCD5EA3497774BA76ull,  // skinned direct + detail + uv1 cell
      0x62E1393EE3354574ull,  // unshadowed glossy direct + uv1 cell
      0x907EE6BD920E5370ull,  // unshadowed direct + uv1 cell
  };
  const bool direct = std::find(std::begin(kCellIdDirect), std::end(kCellIdDirect),
                                item.pixel_shader) != std::end(kCellIdDirect);
  return direct ? 2.0f : 1.0f;
}

// Direct-color shaders whose color goes through the G-buffer's 5-bit fields.
// The bump toon (E1C2) packs in its own shading path.
bool PacksDirectColor(const CapturedDrawItem& item) {
  constexpr uint64_t kPackingShaders[] = {
      0xE170B95B0BC27F3Cull, 0xE902670C54F23E05ull, 0xD47763174A0A2B92ull,
      0xFB2DC319A4D877C5ull, 0x0E75861B8A58C6E5ull, 0x6EB50C0DF537A62Cull,
      0x3F89121E43D17A53ull, 0xA0A8E6C3F172FDAAull, 0xCD5EA3497774BA76ull,
      0x62E1393EE3354574ull, 0x907EE6BD920E5370ull};
  return std::find(std::begin(kPackingShaders), std::end(kPackingShaders),
                   item.pixel_shader) != std::end(kPackingShaders);
}

// Blended world/dynamic shaders whose Xenos microcode fetches only .xyz_ from
// tf0 and takes opacity purely from c40.w * vertex.a (never multiplying tex.a).
bool IgnoresTexAlpha(uint64_t ps) {
  return ps == 0xD8B18E4920409946ull || ps == 0xF552B01444911D8Dull;
}

// The game puts only characters (48-byte skinned vertices) in its top-down
// map; other skinned meshes and the caster-pass props go in the sun map.
bool IsSunShadowCaster(const CapturedDrawItem& item) {
  constexpr uint32_t kCharacterVertexStride = 48;
  return item.shadow_only ||
         (item.skinned && item.mesh.vertex_stride != kCharacterVertexStride);
}

// Cel lighting as the game's composite applies it: x 0.75 (c27) in cast shadow,
// x 0.55 (c25) where the material uses N.L and N.L is at most c253.w.
void FillLightingConstants(const CapturedLighting& lighting, bool shadows_enabled,
                           FrameConstants& fcb) {
  constexpr float kLitThreshold = 0.125f;
  constexpr float kShadowedBrightness = 0.75f;
  constexpr float kFacingAwayBrightness = 0.55f;
  constexpr float kDefaultLightDir[3] = {0.45f, 0.78f, 0.42f};
  const float* dir = lighting.has_light_dir ? lighting.light_dir : kDefaultLightDir;
  fcb.sun_dir[0] = dir[0];
  fcb.sun_dir[1] = dir[1];
  fcb.sun_dir[2] = dir[2];
  fcb.sun_dir[3] = shadows_enabled ? 1.0f : 0.0f;
  fcb.cel_params[0] = kLitThreshold;
  fcb.cel_params[1] = kShadowedBrightness;
  fcb.cel_params[2] = kFacingAwayBrightness;
  fcb.cel_params[3] = 0.0f;
  // The game's composite fades cast shadow by saturate(160 depth) (c21) and ink
  // by saturate(140 depth) (c20), so both disappear with distance.
  fcb.shadow_params[0] = 160.0f;
  fcb.shadow_params[1] = 140.0f;
  fcb.shadow_params[3] = 1.0f / float(kShadowMapSize);
}

void BuildDirectionalShadowMatrix(const float cam_pos[3], const float sun_dir_in[3],
                                  float half_extent, float out_vp[16]) {
  float slen = std::sqrt(sun_dir_in[0] * sun_dir_in[0] + sun_dir_in[1] * sun_dir_in[1] +
                         sun_dir_in[2] * sun_dir_in[2]);
  if (slen < 1e-4f) slen = 1.0f;
  const float sx = sun_dir_in[0] / slen;
  const float sy = sun_dir_in[1] / slen;
  const float sz = sun_dir_in[2] / slen;
  // Forward looks from sun toward scene.
  const float fx = -sx, fy = -sy, fz = -sz;
  const float up_ref_x = std::fabs(fy) > 0.98f ? 1.0f : 0.0f;
  const float up_ref_y = std::fabs(fy) > 0.98f ? 0.0f : 1.0f;
  const float up_ref_z = 0.0f;
  // right = normalize(cross(up_ref, fwd))
  float rx = up_ref_y * fz - up_ref_z * fy;
  float ry = up_ref_z * fx - up_ref_x * fz;
  float rz = up_ref_x * fy - up_ref_y * fx;
  float rlen = std::sqrt(rx * rx + ry * ry + rz * rz);
  if (rlen < 1e-4f) rlen = 1.0f;
  rx /= rlen;
  ry /= rlen;
  rz /= rlen;
  // up = cross(fwd, right)
  const float ux = fy * rz - fz * ry;
  const float uy = fz * rx - fx * rz;
  const float uz = fx * ry - fy * rx;

  // Snap target center to shadow-map texel grid in light space to prevent shimmer.
  const float texel_world = (2.0f * half_extent) / float(kShadowMapSize);
  const float cx_ls = std::floor((cam_pos[0] * rx + cam_pos[1] * ry + cam_pos[2] * rz) /
                                 texel_world) *
                      texel_world;
  const float cy_ls = std::floor((cam_pos[0] * ux + cam_pos[1] * uy + cam_pos[2] * uz) /
                                 texel_world) *
                      texel_world;
  const float cz_ls = cam_pos[0] * fx + cam_pos[1] * fy + cam_pos[2] * fz;
  const float eye_x = rx * cx_ls + ux * cy_ls + fx * (cz_ls - 85.0f);
  const float eye_y = ry * cx_ls + uy * cy_ls + fy * (cz_ls - 85.0f);
  const float eye_z = rz * cx_ls + uz * cy_ls + fz * (cz_ls - 85.0f);

  float view[16]{};
  view[0] = rx;  view[1] = ux;  view[2] = fx;  view[3] = 0.0f;
  view[4] = ry;  view[5] = uy;  view[6] = fy;  view[7] = 0.0f;
  view[8] = rz;  view[9] = uz;  view[10] = fz; view[11] = 0.0f;
  view[12] = -(eye_x * rx + eye_y * ry + eye_z * rz);
  view[13] = -(eye_x * ux + eye_y * uy + eye_z * uz);
  view[14] = -(eye_x * fx + eye_y * fy + eye_z * fz);
  view[15] = 1.0f;

  // Orthographic reversed-Z projection: near -> 1.0, far -> 0.0.
  const float near_z = 1.0f;
  const float far_z = 220.0f;
  float proj[16]{};
  proj[0] = 1.0f / half_extent;
  proj[5] = 1.0f / half_extent;
  proj[10] = -1.0f / (far_z - near_z);
  proj[14] = far_z / (far_z - near_z);
  proj[15] = 1.0f;

  MulMat4(view, proj, out_vp);
}

// Clip-space batches (glow strips) hold the game's clip x, y and w; dividing x
// and y by the projection scale gives the view position the particle pass expects.
void ToParticleViewSpace(const NativeFrameScene& scene, const float proj[4],
                         uint32_t vertex_total, CapturedParticleVertex* mapped) {
  if (proj[0] == 0.0f || proj[1] == 0.0f) return;
  for (const auto& batch : scene.particle_batches) {
    if (!batch.clip_space || batch.first_vertex + batch.vertex_count > vertex_total)
      continue;
    const uint32_t end = batch.first_vertex + batch.vertex_count;
    for (uint32_t i = batch.first_vertex; i < end; ++i) {
      const CapturedParticleVertex& src = scene.particle_vertices[i];
      mapped[i].view[0] = src.view[0] / proj[0];
      mapped[i].view[1] = src.view[1] / proj[1];
    }
  }
}

void DecodePackedNormal2_10_10_10(uint32_t word, float out[3]) {
  auto unpack = [](int32_t v) -> float {
    v = (v << 22) >> 22;
    return v <= -511 ? -1.0f : (float(v) / 511.0f);
  };
  const float nx = unpack(int32_t(word & 0x3FFu));
  const float ny = unpack(int32_t((word >> 10) & 0x3FFu));
  const float nz = unpack(int32_t((word >> 20) & 0x3FFu));
  const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
  // The game keeps a zero normal at zero (its N.L is then 0); the hub's brick
  // decals store zero normals.
  const float scale = len > 1e-4f ? 1.0f / len : 0.0f;
  out[0] = nx * scale;
  out[1] = ny * scale;
  out[2] = nz * scale;
}

uint16_t LoadBe16(const uint8_t* p) {
  return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

float HalfToFloat(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x03FFu;
  uint32_t bits = 0;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      float f = float(mant) / 1024.0f * (1.0f / 16384.0f);
      return sign ? -f : f;
    }
  } else if (exp == 31) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

// Writes an R10G10B10A2_UNORM readback buffer to a 24-bit uncompressed BMP file.
bool WriteR10G10B10A2ToBmp(const std::filesystem::path& path, const uint8_t* src, uint32_t width,
                           uint32_t height, uint32_t src_row_pitch) {
  if (!src || !width || !height) return false;
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  FILE* fp = nullptr;
#if defined(_WIN32)
  if (_wfopen_s(&fp, path.c_str(), L"wb") != 0) fp = nullptr;
#else
  fp = std::fopen(path.c_str(), "wb");
#endif
  if (!fp) return false;

  const uint32_t bmp_stride = (width * 3u + 3u) & ~3u;
  const uint32_t img_bytes = bmp_stride * height;
  const uint32_t file_size = 54u + img_bytes;

  uint8_t header[54]{};
  header[0] = 'B';
  header[1] = 'M';
  std::memcpy(header + 2, &file_size, 4);
  const uint32_t pixel_offset = 54u;
  std::memcpy(header + 10, &pixel_offset, 4);
  const uint32_t dib_size = 40u;
  std::memcpy(header + 14, &dib_size, 4);
  const int32_t w_i32 = int32_t(width);
  const int32_t h_neg = -int32_t(height);  // Top-down BMP
  std::memcpy(header + 18, &w_i32, 4);
  std::memcpy(header + 22, &h_neg, 4);
  const uint16_t planes = 1;
  const uint16_t bpp = 24;
  std::memcpy(header + 26, &planes, 2);
  std::memcpy(header + 28, &bpp, 2);
  std::memcpy(header + 34, &img_bytes, 4);

  bool ok = std::fwrite(header, 1, sizeof(header), fp) == sizeof(header);
  std::vector<uint8_t> row(bmp_stride, 0u);
  for (uint32_t y = 0; y < height && ok; ++y) {
    const auto* src_px = reinterpret_cast<const uint32_t*>(src + size_t(y) * src_row_pitch);
    for (uint32_t x = 0; x < width; ++x) {
      const uint32_t p = src_px[x];
      const uint32_t r10 = (p >> 0) & 0x3FFu;
      const uint32_t g10 = (p >> 10) & 0x3FFu;
      const uint32_t b10 = (p >> 20) & 0x3FFu;
      row[x * 3 + 0] = uint8_t((b10 * 255u + 511u) / 1023u);
      row[x * 3 + 1] = uint8_t((g10 * 255u + 511u) / 1023u);
      row[x * 3 + 2] = uint8_t((r10 * 255u + 511u) / 1023u);
    }
    ok = std::fwrite(row.data(), 1, bmp_stride, fp) == bmp_stride;
  }
  std::fclose(fp);
  return ok;
}

bool DecodeEaMesh(const CapturedDrawItem& draw, std::vector<NativeVertex>& verts_out,
                  std::vector<uint32_t>& indices_out, bool& has_skin_attrs_out) {
  has_skin_attrs_out = false;
  const uint8_t* base = GetGuestMemBase();
  if (!base) return false;

  const auto& m = draw.mesh;
  if (!IsGuestRangeReadable(m.decl_addr, m.decl_count * 12) ||
      !IsGuestRangeReadable(m.vertex_bytes_addr, m.vertex_byte_size) ||
      !IsGuestRangeReadable(m.index_bytes_addr, m.index_byte_size)) {
    return false;
  }

  int32_t pos_offset = -1;
  uint32_t pos_fmt = 0;
  int32_t nrm_offset = -1;
  uint32_t nrm_fmt = 0;
  int32_t uv_offset = -1;
  uint32_t uv_fmt = 0;
  int32_t uv1_offset = -1;
  uint32_t uv1_fmt = 0;
  int32_t weight_offset = -1;
  uint32_t weight_fmt = 0;
  int32_t idx_offset = -1;
  int32_t color_offset = -1;

  for (uint32_t i = 0; i < m.decl_count; ++i) {
    const uint32_t e = m.decl_addr + i * 12;
    const uint32_t stream_off = LoadGuestU32(base, e + 0);
    const uint32_t native_type = LoadGuestU32(base, e + 4);
    const uint32_t semantic = LoadGuestU32(base, e + 8);
    const uint16_t stream = uint16_t(stream_off >> 16);
    const uint16_t offset = uint16_t(stream_off & 0xFFFFu);
    const uint32_t fmt = native_type & 63u;
    if (stream != 0 || offset >= m.vertex_stride) {
      continue;
    }
    if (semantic == 0x00000000u && (fmt == 57 || fmt == 38 || fmt == 32)) {
      const uint32_t sz = fmt == 57 ? 12u : (fmt == 38 ? 16u : 8u);
      if (offset + sz <= m.vertex_stride) {
        pos_offset = int32_t(offset);
        pos_fmt = fmt;
      }
    } else if (semantic == 0x00030000u && (fmt == 7 || fmt == 57 || fmt == 32)) {
      const uint32_t sz = fmt == 7 ? 4u : (fmt == 57 ? 12u : 8u);
      if (offset + sz <= m.vertex_stride) {
        nrm_offset = int32_t(offset);
        nrm_fmt = fmt;
      }
    } else if (semantic == 0x00050000u && (fmt == 37 || fmt == 31 || fmt == 25)) {
      const uint32_t sz = fmt == 37 ? 8u : 4u;
      if (offset + sz <= m.vertex_stride) {
        uv_offset = int32_t(offset);
        uv_fmt = fmt;
      }
    } else if (semantic == 0x00050100u && (fmt == 37 || fmt == 31 || fmt == 25)) {
      const uint32_t sz = fmt == 37 ? 8u : 4u;
      if (offset + sz <= m.vertex_stride) {
        uv1_offset = int32_t(offset);
        uv1_fmt = fmt;
      }
    } else if (semantic == 0x00010000u && (fmt == 6 || fmt == 26 || fmt == 38)) {
      const uint32_t sz = fmt == 6 ? 4u : (fmt == 26 ? 8u : 16u);
      if (offset + sz <= m.vertex_stride) {
        weight_offset = int32_t(offset);
        weight_fmt = fmt;
      }
    } else if (semantic == 0x00020000u && fmt == 6 && offset + 4 <= m.vertex_stride) {
      idx_offset = int32_t(offset);
    } else if (semantic == 0x000A0000u && fmt == 6 && offset + 4 <= m.vertex_stride) {
      color_offset = int32_t(offset);
    }
  }
  if (pos_offset < 0) {
    return false;
  }
  has_skin_attrs_out = (weight_offset >= 0 && idx_offset >= 0);

  const uint32_t vert_count = m.vertex_byte_size / m.vertex_stride;
  if (vert_count == 0 || vert_count > 131072) {
    return false;
  }

  // Xbox 360 D3DDevice_DrawIndexedVertices (sub_8244D360) passes index_count in r7
  // (submesh + 24), NOT primitive count.
  const bool index32 = ((m.index_format & 0x80000000u) != 0) || m.index_format == 102u;
  const uint32_t idx_stride = index32 ? 4u : 2u;
  const uint32_t total_ib_indices = m.index_byte_size / idx_stride;
  const uint32_t needed_indices = draw.prim_count;
  if (needed_indices < 3 || draw.start_index + needed_indices > total_ib_indices) {
    return false;
  }

  const uint8_t* ib_host = GuestToHost(base, m.index_bytes_addr);
  auto read_index = [&](uint32_t idx_pos) -> uint32_t {
    const uint8_t* p = ib_host + idx_pos * idx_stride;
    if (index32) {
      return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) |
             uint32_t(p[3]);
    }
    return LoadBe16(p);
  };
  const uint32_t restart_idx = index32 ? 0xFFFFFFFFu : 0xFFFFu;
  // Xbox 360 Xenos PrimitiveType: 4 = TriangleList, 5 = TriangleFan, 6 = TriangleStrip, 13 = QuadList.
  const bool is_fan = (draw.prim_type == 5);
  const bool is_strip = (draw.prim_type == 6);
  const bool is_quad = (draw.prim_type == 13);

  indices_out.clear();
  indices_out.reserve(needed_indices * ((is_strip || is_fan) ? 3u : 1u));

  auto push_tri = [&](uint32_t i0, uint32_t i1, uint32_t i2) {
    if (i0 == i1 || i1 == i2 || i0 == i2) return;
    if (i0 >= vert_count || i1 >= vert_count || i2 >= vert_count) return;
    indices_out.push_back(i0);
    indices_out.push_back(i1);
    indices_out.push_back(i2);
  };

  if (is_fan) {
    uint32_t run = 0;
    uint32_t hub = 0, prev = 0;
    for (uint32_t k = 0; k < needed_indices; ++k) {
      const uint32_t raw = read_index(draw.start_index + k);
      if (raw == restart_idx) {
        run = 0;
        continue;
      }
      const int64_t adj = int64_t(raw) + int64_t(draw.base_vertex);
      if (adj < 0 || adj >= int64_t(vert_count)) {
        run = 0;
        continue;
      }
      const uint32_t idx = uint32_t(adj);
      if (run == 0) {
        hub = idx;
      } else if (run >= 2) {
        push_tri(hub, prev, idx);
      }
      prev = idx;
      ++run;
    }
  } else if (is_strip) {
    bool parity = false;
    uint32_t run = 0;
    uint32_t prev2 = 0, prev1 = 0;
    for (uint32_t k = 0; k < needed_indices; ++k) {
      const uint32_t raw = read_index(draw.start_index + k);
      if (raw == restart_idx) {
        run = 0;
        parity = false;
        continue;
      }
      const int64_t adj = int64_t(raw) + int64_t(draw.base_vertex);
      if (adj < 0 || adj >= int64_t(vert_count)) {
        run = 0;
        parity = false;
        continue;
      }
      const uint32_t idx = uint32_t(adj);
      if (run >= 2) {
        if (parity) {
          push_tri(prev2, idx, prev1);
        } else {
          push_tri(prev2, prev1, idx);
        }
        parity = !parity;
      }
      prev2 = prev1;
      prev1 = idx;
      ++run;
    }
  } else if (is_quad) {
    const uint32_t quads = needed_indices / 4u;
    for (uint32_t q = 0; q < quads; ++q) {
      const int64_t a = int64_t(read_index(draw.start_index + q * 4 + 0)) + draw.base_vertex;
      const int64_t b = int64_t(read_index(draw.start_index + q * 4 + 1)) + draw.base_vertex;
      const int64_t c = int64_t(read_index(draw.start_index + q * 4 + 2)) + draw.base_vertex;
      const int64_t d = int64_t(read_index(draw.start_index + q * 4 + 3)) + draw.base_vertex;
      if (a >= 0 && b >= 0 && c >= 0 && d >= 0) {
        push_tri(uint32_t(a), uint32_t(b), uint32_t(c));
        push_tri(uint32_t(a), uint32_t(c), uint32_t(d));
      }
    }
  } else {
    const uint32_t tris = needed_indices / 3u;
    for (uint32_t t = 0; t < tris; ++t) {
      const int64_t a = int64_t(read_index(draw.start_index + t * 3 + 0)) + draw.base_vertex;
      const int64_t b = int64_t(read_index(draw.start_index + t * 3 + 1)) + draw.base_vertex;
      const int64_t c = int64_t(read_index(draw.start_index + t * 3 + 2)) + draw.base_vertex;
      if (a >= 0 && b >= 0 && c >= 0) {
        push_tri(uint32_t(a), uint32_t(b), uint32_t(c));
      }
    }
  }
  if (indices_out.empty()) {
    return false;
  }

  verts_out.resize(vert_count);
  for (uint32_t v = 0; v < vert_count; ++v) {
    const uint32_t va = m.vertex_bytes_addr + v * m.vertex_stride;
    auto& dst = verts_out[v];
    if (pos_fmt == 32) {
      const uint8_t* p = GuestToHost(base, va + uint32_t(pos_offset));
      dst.pos[0] = HalfToFloat(LoadBe16(p + 0));
      dst.pos[1] = HalfToFloat(LoadBe16(p + 2));
      dst.pos[2] = HalfToFloat(LoadBe16(p + 4));
    } else {
      dst.pos[0] = LoadGuestFloat(base, va + uint32_t(pos_offset) + 0);
      dst.pos[1] = LoadGuestFloat(base, va + uint32_t(pos_offset) + 4);
      dst.pos[2] = LoadGuestFloat(base, va + uint32_t(pos_offset) + 8);
    }
    if (nrm_offset >= 0) {
      if (nrm_fmt == 7) {
        DecodePackedNormal2_10_10_10(LoadGuestU32(base, va + uint32_t(nrm_offset)), dst.normal);
      } else if (nrm_fmt == 57) {
        dst.normal[0] = LoadGuestFloat(base, va + uint32_t(nrm_offset) + 0);
        dst.normal[1] = LoadGuestFloat(base, va + uint32_t(nrm_offset) + 4);
        dst.normal[2] = LoadGuestFloat(base, va + uint32_t(nrm_offset) + 8);
      } else {
        const uint8_t* p = GuestToHost(base, va + uint32_t(nrm_offset));
        dst.normal[0] = HalfToFloat(LoadBe16(p + 0));
        dst.normal[1] = HalfToFloat(LoadBe16(p + 2));
        dst.normal[2] = HalfToFloat(LoadBe16(p + 4));
      }
    } else {
      dst.normal[0] = 0.0f;
      dst.normal[1] = 1.0f;
      dst.normal[2] = 0.0f;
    }
    if (uv_offset >= 0) {
      if (uv_fmt == 37) {
        dst.uv[0] = LoadGuestFloat(base, va + uint32_t(uv_offset) + 0);
        dst.uv[1] = LoadGuestFloat(base, va + uint32_t(uv_offset) + 4);
      } else if (uv_fmt == 31) {
        const uint8_t* p = GuestToHost(base, va + uint32_t(uv_offset));
        dst.uv[0] = HalfToFloat(LoadBe16(p + 0));
        dst.uv[1] = HalfToFloat(LoadBe16(p + 2));
      } else {
        const uint8_t* p = GuestToHost(base, va + uint32_t(uv_offset));
        dst.uv[0] = float(int16_t(LoadBe16(p + 0))) / 32767.0f;
        dst.uv[1] = float(int16_t(LoadBe16(p + 2))) / 32767.0f;
      }
    } else {
      dst.uv[0] = 0.0f;
      dst.uv[1] = 0.0f;
    }
    if (uv1_offset >= 0) {
      if (uv1_fmt == 37) {
        dst.uv1[0] = LoadGuestFloat(base, va + uint32_t(uv1_offset) + 0);
        dst.uv1[1] = LoadGuestFloat(base, va + uint32_t(uv1_offset) + 4);
      } else if (uv1_fmt == 31) {
        const uint8_t* p = GuestToHost(base, va + uint32_t(uv1_offset));
        dst.uv1[0] = HalfToFloat(LoadBe16(p + 0));
        dst.uv1[1] = HalfToFloat(LoadBe16(p + 2));
      } else {
        const uint8_t* p = GuestToHost(base, va + uint32_t(uv1_offset));
        dst.uv1[0] = float(int16_t(LoadBe16(p + 0))) / 32767.0f;
        dst.uv1[1] = float(int16_t(LoadBe16(p + 2))) / 32767.0f;
      }
    } else {
      // The game's vertex shaders leave this interpolant unwritten: it reads 0.
      dst.uv1[0] = 0.0f;
      dst.uv1[1] = 0.0f;
    }

    if (weight_offset >= 0) {
      if (weight_fmt == 6) {
        const uint8_t* w = GuestToHost(base, va + uint32_t(weight_offset));
        dst.weights[0] = float(w[0]) / 255.0f;
        dst.weights[1] = float(w[1]) / 255.0f;
        dst.weights[2] = float(w[2]) / 255.0f;
        dst.weights[3] = float(w[3]) / 255.0f;
      } else if (weight_fmt == 26) {
        const uint8_t* w = GuestToHost(base, va + uint32_t(weight_offset));
        dst.weights[0] = float(LoadBe16(w + 0)) / 65535.0f;
        dst.weights[1] = float(LoadBe16(w + 2)) / 65535.0f;
        dst.weights[2] = float(LoadBe16(w + 4)) / 65535.0f;
        dst.weights[3] = float(LoadBe16(w + 6)) / 65535.0f;
      } else {
        dst.weights[0] = LoadGuestFloat(base, va + uint32_t(weight_offset) + 0);
        dst.weights[1] = LoadGuestFloat(base, va + uint32_t(weight_offset) + 4);
        dst.weights[2] = LoadGuestFloat(base, va + uint32_t(weight_offset) + 8);
        dst.weights[3] = LoadGuestFloat(base, va + uint32_t(weight_offset) + 12);
      }
    } else {
      dst.weights[0] = 1.0f;
      dst.weights[1] = dst.weights[2] = dst.weights[3] = 0.0f;
    }

    if (idx_offset >= 0) {
      const uint8_t* bi = GuestToHost(base, va + uint32_t(idx_offset));
      // Xbox 360 D3DDECLTYPE_UBYTE4 (0x001A2286, ENDIAN_8IN32) stores components
      // as big-endian 0xWWZZYYXX: x=bi[3], y=bi[2], z=bi[1], w=bi[0].
      dst.indices[0] = bi[3];
      dst.indices[1] = bi[2];
      dst.indices[2] = bi[1];
      dst.indices[3] = bi[0];
    } else {
      dst.indices[0] = dst.indices[1] = dst.indices[2] = dst.indices[3] = 0;
    }

    if (color_offset >= 0) {
      const uint8_t* c = GuestToHost(base, va + uint32_t(color_offset));
      // Xbox 360 D3DCOLOR is big-endian ARGB (bytes A, R, G, B).
      dst.color[0] = c[1];
      dst.color[1] = c[2];
      dst.color[2] = c[3];
      dst.color[3] = c[0];
    } else {
      dst.color[0] = dst.color[1] = dst.color[2] = dst.color[3] = 255;
    }
  }
  return true;
}

void BuildDonutMesh(std::vector<NativeVertex>& verts, std::vector<uint32_t>& indices) {
  constexpr int kSegU = 40;
  constexpr int kSegV = 24;
  constexpr float kMajor = 1.35f;
  constexpr float kMinor = 0.55f;
  constexpr float kTwoPi = 6.283185307f;

  verts.clear();
  indices.clear();
  for (int i = 0; i <= kSegU; ++i) {
    const float u = float(i) / float(kSegU) * kTwoPi;
    const float cu = std::cos(u), su = std::sin(u);
    for (int j = 0; j <= kSegV; ++j) {
      const float v = float(j) / float(kSegV) * kTwoPi;
      const float cv = std::cos(v), sv = std::sin(v);
      NativeVertex nv{};
      nv.pos[0] = (kMajor + kMinor * cv) * cu;
      nv.pos[1] = kMinor * sv;
      nv.pos[2] = (kMajor + kMinor * cv) * su;
      nv.normal[0] = cv * cu;
      nv.normal[1] = sv;
      nv.normal[2] = cv * su;
      nv.uv[0] = float(i) / float(kSegU);
      nv.uv[1] = float(j) / float(kSegV);
      nv.uv1[0] = nv.uv[0];
      nv.uv1[1] = nv.uv[1];
      nv.weights[0] = 1.0f;
      nv.color[0] = nv.color[1] = nv.color[2] = nv.color[3] = 255;
      verts.push_back(nv);
    }
  }
  const int row = kSegV + 1;
  for (int i = 0; i < kSegU; ++i) {
    for (int j = 0; j < kSegV; ++j) {
      const uint32_t a = uint32_t(i * row + j);
      const uint32_t b = uint32_t((i + 1) * row + j);
      const uint32_t c = uint32_t((i + 1) * row + j + 1);
      const uint32_t d = uint32_t(i * row + j + 1);
      indices.push_back(a);
      indices.push_back(b);
      indices.push_back(c);
      indices.push_back(a);
      indices.push_back(c);
      indices.push_back(d);
    }
  }
}

class SimpsonsNativeRenderer final : public rex::graphics::NativeGuestRenderer {
 public:
  const char* name() const override { return "Simpsons Native RW3.7"; }

  bool Initialize(nrhi::Device* device) override {
    device_ = device;
    if (!device_) return false;

    if (!texture_cache_.Initialize(device_)) {
      Shutdown();
      return false;
    }

    // 1. Scene binding layout:
    //    param 0 = b0 FrameCB, param 1 = b1 DrawCB, param 2 = t0 AlbedoTex,
    //    param 3 = t1 BoneBuffer, param 4 = t2 ShadowMap, param 5 = t3 DetailTex,
    //    param 6 = t4-t5 sky cloud layers,
    //    s0 = AnisoWrap albedo/detail, s1 = LinearClamp comparison shadow PCF
    const nrhi::BindingParam scene_params[7] = {
        {nrhi::BindingParamKind::kConstantBuffer, 0, 0, 1, nrhi::Visibility::kAll},
        {nrhi::BindingParamKind::kConstantBuffer, 1, 0, 1, nrhi::Visibility::kAll},
        {nrhi::BindingParamKind::kTextureTable, 0, 0, 1, nrhi::Visibility::kPixel},
        {nrhi::BindingParamKind::kBufferSrv, 1, 0, 1, nrhi::Visibility::kVertex},
        {nrhi::BindingParamKind::kTextureTable, 2, 0, 1, nrhi::Visibility::kPixel},
        {nrhi::BindingParamKind::kTextureTable, 3, 0, 1, nrhi::Visibility::kPixel},
        {nrhi::BindingParamKind::kTextureTable, 4, 0, 2, nrhi::Visibility::kPixel},
    };
    const nrhi::StaticSamplerDesc scene_samplers[2] = {
        {0, 0, nrhi::Filter::kAnisotropic, nrhi::AddressMode::kWrap, nrhi::AddressMode::kWrap,
         nrhi::AddressMode::kWrap, 8, false, nrhi::CompareFunc::kAlways, nrhi::Visibility::kPixel},
        {1, 0, nrhi::Filter::kLinear, nrhi::AddressMode::kClamp, nrhi::AddressMode::kClamp,
         nrhi::AddressMode::kClamp, 1, true, nrhi::CompareFunc::kGreaterEqual,
         nrhi::Visibility::kPixel},
    };
    nrhi::BindingLayoutDesc scene_ld{};
    scene_ld.params = scene_params;
    scene_ld.param_count = 7;
    scene_ld.samplers = scene_samplers;
    scene_ld.sampler_count = 2;
    scene_layout_ = device_->CreateBindingLayout(scene_ld);
    if (!scene_layout_) {
      Shutdown();
      return false;
    }

    // 2. Composite binding layout: b0 CompositeCB, t0..t2 (HDR, edge, blended layer)
    const nrhi::BindingParam comp_params[2] = {
        {nrhi::BindingParamKind::kConstantBuffer, 0, 0, 1, nrhi::Visibility::kPixel},
        {nrhi::BindingParamKind::kTextureTable, 0, 0, 3, nrhi::Visibility::kPixel},
    };
    const nrhi::StaticSamplerDesc comp_sampler{0,
                                               0,
                                               nrhi::Filter::kLinear,
                                               nrhi::AddressMode::kClamp,
                                               nrhi::AddressMode::kClamp,
                                               nrhi::AddressMode::kClamp,
                                               1,
                                               false,
                                               nrhi::CompareFunc::kAlways,
                                               nrhi::Visibility::kPixel};
    nrhi::BindingLayoutDesc comp_ld{};
    comp_ld.params = comp_params;
    comp_ld.param_count = 2;
    comp_ld.samplers = &comp_sampler;
    comp_ld.sampler_count = 1;
    composite_layout_ = device_->CreateBindingLayout(comp_ld);
    const nrhi::BindingParam pick_param = {
        nrhi::BindingParamKind::kTextureTable, 0, 0, 1, nrhi::Visibility::kPixel};
    nrhi::BindingLayoutDesc pick_ld = comp_ld;
    pick_ld.params = &pick_param;
    pick_ld.param_count = 1;
    edge_pick_layout_ = device_->CreateBindingLayout(pick_ld);
    // Gamma binding layout: b0 the ramp, t0 the finished frame.
    nrhi::BindingParam gamma_params[2] = {comp_params[0], pick_param};
    nrhi::BindingLayoutDesc gamma_ld = comp_ld;
    gamma_ld.params = gamma_params;
    gamma_layout_ = device_->CreateBindingLayout(gamma_ld);
    if (!composite_layout_ || !edge_pick_layout_ || !gamma_layout_) {
      Shutdown();
      return false;
    }

    // 2b. Overlay 2D binding layout: b0 Overlay2DCB (vertex), t0 OverlayTex (pixel), s0 linear clamp
    const nrhi::BindingParam overlay_params[2] = {
        {nrhi::BindingParamKind::kConstantBuffer, 0, 0, 1, nrhi::Visibility::kVertex},
        {nrhi::BindingParamKind::kTextureTable, 0, 0, 1, nrhi::Visibility::kPixel},
    };
    nrhi::BindingLayoutDesc overlay_ld{};
    overlay_ld.params = overlay_params;
    overlay_ld.param_count = 2;
    overlay_ld.samplers = &comp_sampler;
    overlay_ld.sampler_count = 1;
    overlay_layout_ = device_->CreateBindingLayout(overlay_ld);
    // 2c. Particle / glow-strip binding layout: same bindings, but wrap sampling
    // so scrolling strip UVs and mirrored particle quads repeat like the game.
    nrhi::StaticSamplerDesc particle_sampler = comp_sampler;
    particle_sampler.address_u = nrhi::AddressMode::kWrap;
    particle_sampler.address_v = nrhi::AddressMode::kWrap;
    particle_sampler.address_w = nrhi::AddressMode::kWrap;
    nrhi::BindingLayoutDesc particle_ld = overlay_ld;
    particle_ld.samplers = &particle_sampler;
    particle_layout_ = device_->CreateBindingLayout(particle_ld);
    if (!overlay_layout_ || !particle_layout_) {
      Shutdown();
      return false;
    }

    // 3. Compile/create clean-room shaders (HLSL on D3D12, GLSL 450 on Vulkan)
    auto make_shader = [&](nrhi::ShaderStage stage, const char* hlsl, size_t hlsl_len,
                           const char* hlsl_entry, const char* glsl,
                           size_t glsl_len) -> nrhi::Shader* {
      nrhi::ShaderDesc sd{};
      sd.stage = stage;
      sd.hlsl_source = hlsl;
      sd.hlsl_source_size = hlsl_len;
      sd.glsl_source = glsl;
      sd.glsl_source_size = glsl_len;
      sd.entry_point = hlsl_entry;
      return device_->CreateShader(sd);
    };

    shadow_vs_ = make_shader(nrhi::ShaderStage::kVertex, shaders::kSceneHlsl,
                             sizeof(shaders::kSceneHlsl) - 1, "vs_shadow", shaders::kShadowVsGlsl,
                             sizeof(shaders::kShadowVsGlsl) - 1);
    scene_vs_ = make_shader(nrhi::ShaderStage::kVertex, shaders::kSceneHlsl,
                            sizeof(shaders::kSceneHlsl) - 1, "vs_main", shaders::kSceneVsGlsl,
                            sizeof(shaders::kSceneVsGlsl) - 1);
    scene_ps_ = make_shader(nrhi::ShaderStage::kPixel, shaders::kSceneHlsl,
                            sizeof(shaders::kSceneHlsl) - 1, "ps_main", shaders::kScenePsGlsl,
                            sizeof(shaders::kScenePsGlsl) - 1);
    comp_vs_ = make_shader(nrhi::ShaderStage::kVertex, shaders::kCompositeHlsl,
                           sizeof(shaders::kCompositeHlsl) - 1, "vs_fullscreen",
                           shaders::kCompositeVsGlsl, sizeof(shaders::kCompositeVsGlsl) - 1);
    comp_ps_ = make_shader(nrhi::ShaderStage::kPixel, shaders::kCompositeHlsl,
                           sizeof(shaders::kCompositeHlsl) - 1, "ps_composite",
                           shaders::kCompositePsGlsl, sizeof(shaders::kCompositePsGlsl) - 1);
    edge_pick_ps_ = make_shader(
        nrhi::ShaderStage::kPixel, shaders::kEdgePickHlsl,
        sizeof(shaders::kEdgePickHlsl) - 1, "ps_edge_pick", shaders::kEdgePickPsGlsl,
        sizeof(shaders::kEdgePickPsGlsl) - 1);
    gamma_ps_ = make_shader(nrhi::ShaderStage::kPixel, shaders::kGammaHlsl,
                            sizeof(shaders::kGammaHlsl) - 1, "ps_gamma",
                            shaders::kGammaPsGlsl, sizeof(shaders::kGammaPsGlsl) - 1);
    overlay_vs_ = make_shader(nrhi::ShaderStage::kVertex, shaders::kOverlay2DHlsl,
                              sizeof(shaders::kOverlay2DHlsl) - 1, "vs_overlay2d",
                              shaders::kOverlay2DVsGlsl, sizeof(shaders::kOverlay2DVsGlsl) - 1);
    overlay_ps_ = make_shader(nrhi::ShaderStage::kPixel, shaders::kOverlay2DHlsl,
                              sizeof(shaders::kOverlay2DHlsl) - 1, "ps_overlay2d",
                              shaders::kOverlay2DPsGlsl, sizeof(shaders::kOverlay2DPsGlsl) - 1);
    particle_vs_ = make_shader(nrhi::ShaderStage::kVertex, shaders::kParticleHlsl,
                               sizeof(shaders::kParticleHlsl) - 1, "vs_particle",
                               shaders::kParticleVsGlsl, sizeof(shaders::kParticleVsGlsl) - 1);
    particle_ps_ = make_shader(nrhi::ShaderStage::kPixel, shaders::kParticleHlsl,
                               sizeof(shaders::kParticleHlsl) - 1, "ps_particle",
                               shaders::kParticlePsGlsl, sizeof(shaders::kParticlePsGlsl) - 1);
    if (!shadow_vs_ || !scene_vs_ || !scene_ps_ || !comp_vs_ || !comp_ps_ || !overlay_vs_ ||
        !overlay_ps_ || !particle_vs_ || !particle_ps_ || !edge_pick_ps_ || !gamma_ps_) {
      REXGPU_ERROR("SimpsonsNativeRenderer: shader creation failed");
      Shutdown();
      return false;
    }

    // 4. Shadow depth-only pipeline + Composite pipeline
    const nrhi::VertexAttr shadow_attrs[7] = {
        {"POSITION", 0, 0, nrhi::Format::kR32G32B32_FLOAT, 0, 0},
        {"NORMAL", 0, 1, nrhi::Format::kR32G32B32_FLOAT, 0, 12},
        {"TEXCOORD", 0, 2, nrhi::Format::kR32G32_FLOAT, 0, 24},
        {"BLENDWEIGHT", 0, 3, nrhi::Format::kR32G32B32A32_FLOAT, 0, 32},
        {"BLENDINDICES", 0, 4, nrhi::Format::kR8G8B8A8_UINT, 0, 48},
        {"COLOR", 0, 5, nrhi::Format::kR8G8B8A8_UNORM, 0, 52},
        {"TEXCOORD", 1, 6, nrhi::Format::kR32G32_FLOAT, 0, 56},
    };
    nrhi::GraphicsPipelineDesc shadow_pd{};
    shadow_pd.layout = scene_layout_;
    shadow_pd.vertex_shader = shadow_vs_;
    shadow_pd.pixel_shader = nullptr;
    shadow_pd.vertex_attrs = shadow_attrs;
    shadow_pd.vertex_attr_count = 7;
    shadow_pd.vertex_strides[0] = sizeof(NativeVertex);
    shadow_pd.vertex_stride_count = 1;
    shadow_pd.cull_mode = nrhi::CullMode::kNone;
    shadow_pd.depth_stencil.depth_test = true;
    shadow_pd.depth_stencil.depth_write = true;
    shadow_pd.depth_stencil.depth_func = nrhi::CompareFunc::kGreaterEqual;  // Reversed-Z!
    shadow_pd.depth_stencil.depth_bias = -100;
    shadow_pd.depth_stencil.slope_scaled_depth_bias = -1.5f;
    shadow_pd.color_format_count = 0;
    shadow_pd.depth_format = nrhi::Format::kD32_FLOAT;
    shadow_pd.sample_count = 1;
    shadow_pipeline_ = device_->CreateGraphicsPipeline(shadow_pd);

    nrhi::TextureDesc shadow_td{};
    shadow_td.width = kShadowMapSize * 2;  // Top-down map left, sun map right.
    shadow_td.height = kShadowMapSize;
    shadow_td.format = nrhi::Format::kD32_FLOAT;
    shadow_td.usage = nrhi::kTextureUsageDepthStencil;
    shadow_td.initial_state = nrhi::ResourceState::kCommon;
    shadow_tex_ = device_->CreateTexture(shadow_td);
    if (shadow_tex_) {
      nrhi::TextureViewDesc svd{};
      svd.texture = shadow_tex_;
      svd.format = nrhi::Format::kD32_FLOAT;
      shadow_view_ = device_->CreateTextureView(svd);
    }

    nrhi::GraphicsPipelineDesc comp_pd{};
    comp_pd.layout = composite_layout_;
    comp_pd.vertex_shader = comp_vs_;
    comp_pd.pixel_shader = comp_ps_;
    comp_pd.cull_mode = nrhi::CullMode::kNone;
    comp_pd.depth_stencil.depth_test = false;
    comp_pd.depth_stencil.depth_write = false;
    comp_pd.color_formats[0] = nrhi::Format::kR10G10B10A2_UNORM;
    comp_pd.color_format_count = 1;
    composite_pipeline_ = device_->CreateGraphicsPipeline(comp_pd);
    comp_pd.layout = gamma_layout_;
    comp_pd.pixel_shader = gamma_ps_;
    gamma_pipeline_ = device_->CreateGraphicsPipeline(comp_pd);
    comp_pd.layout = edge_pick_layout_;
    comp_pd.pixel_shader = edge_pick_ps_;
    comp_pd.color_formats[0] = nrhi::Format::kR8G8B8A8_UNORM;
    edge_pick_pipeline_ = device_->CreateGraphicsPipeline(comp_pd);

    if (!shadow_pipeline_ || !shadow_tex_ || !shadow_view_ || !composite_pipeline_ ||
        !gamma_pipeline_ ||
        !GetOrCreateOverlayPipeline(OverlayBlendMode::kAlpha) ||
        !GetOrCreateScenePipeline(1, false) ||
        !GetOrCreateScenePipeline(1, true)) {
      REXGPU_ERROR("SimpsonsNativeRenderer: pipeline creation failed");
      Shutdown();
      return false;
    }

    // 5. Per-frame upload rings (CBs + GPU Bone Palettes + 2D Overlay Vertices)
    const uint64_t cb_ring_bytes =
        uint64_t(kCbStride) * kGammaCbSlot + kGammaRampBytes;
    const uint64_t bone_ring_bytes = uint64_t(kMaxBonesPerFrameUpload) * 64ull;
    const uint64_t overlay_vb_bytes =
        uint64_t(kMaxOverlayVerticesUpload) * sizeof(CapturedOverlay2DVertex);
    for (uint32_t i = 0; i < kUploadRingFrames; ++i) {
      cb_rings_[i] = device_->CreateBuffer(
          {cb_ring_bytes, nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kFull});
      bone_rings_[i] = device_->CreateBuffer(
          {bone_ring_bytes, nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kFull});
      overlay_vb_rings_[i] = device_->CreateBuffer(
          {overlay_vb_bytes, nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kVertexIndex});
      particle_vb_rings_[i] = device_->CreateBuffer(
          {uint64_t(kMaxParticleVerticesUpload) * sizeof(CapturedParticleVertex),
           nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kVertexIndex});
      if (!cb_rings_[i] || !bone_rings_[i] || !overlay_vb_rings_[i] || !particle_vb_rings_[i]) {
        Shutdown();
        return false;
      }
      cb_mapped_[i] = static_cast<uint8_t*>(device_->Map(cb_rings_[i]));
      bone_mapped_[i] = static_cast<uint8_t*>(device_->Map(bone_rings_[i]));
      overlay_vb_mapped_[i] = static_cast<uint8_t*>(device_->Map(overlay_vb_rings_[i]));
      particle_vb_mapped_[i] = static_cast<uint8_t*>(device_->Map(particle_vb_rings_[i]));
      // Seed slot 0 with identity bone matrix.
      static constexpr float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
      std::memcpy(bone_mapped_[i], kIdentity, sizeof(kIdentity));
    }

    BuildDonutMesh(test_verts_, test_indices_);
    const std::string cap_path = REXCVAR_GET(native_capture_frame_path);
    if (!cap_path.empty()) {
      pending_capture_path_ = cap_path;
      capture_requested_ = true;
    }
    REXGPU_INFO(
        "SimpsonsNativeRenderer initialized on {} backend (textures + GPU skinning + 2048px PCF "
        "shadows + alpha sort + MSAA)",
        device_->backend() == nrhi::Backend::kD3D12 ? "Direct3D 12" : "Vulkan");
    return true;
  }

  void Shutdown() override {
    if (!device_) return;
    DestroyTargets();
    texture_cache_.Shutdown();
    for (auto& [k, mesh] : mesh_cache_) {
      device_->DestroyBuffer(mesh.vb);
      device_->DestroyBuffer(mesh.ib);
    }
    mesh_cache_.clear();
    if (test_vb_) {
      device_->DestroyBuffer(test_vb_);
      test_vb_ = nullptr;
    }
    if (test_ib_) {
      device_->DestroyBuffer(test_ib_);
      test_ib_ = nullptr;
    }
    if (readback_buf_) {
      device_->DestroyBuffer(readback_buf_);
      readback_buf_ = nullptr;
      readback_bytes_ = 0;
    }
    for (auto* s : transient_uploads_) {
      device_->DestroyBuffer(s);
    }
    transient_uploads_.clear();
    for (uint32_t i = 0; i < kUploadRingFrames; ++i) {
      if (cb_rings_[i]) {
        device_->Unmap(cb_rings_[i]);
        device_->DestroyBuffer(cb_rings_[i]);
        cb_rings_[i] = nullptr;
        cb_mapped_[i] = nullptr;
      }
      if (bone_rings_[i]) {
        device_->Unmap(bone_rings_[i]);
        device_->DestroyBuffer(bone_rings_[i]);
        bone_rings_[i] = nullptr;
        bone_mapped_[i] = nullptr;
      }
      if (overlay_vb_rings_[i]) {
        device_->Unmap(overlay_vb_rings_[i]);
        device_->DestroyBuffer(overlay_vb_rings_[i]);
        overlay_vb_rings_[i] = nullptr;
        overlay_vb_mapped_[i] = nullptr;
      }
      if (particle_vb_rings_[i]) {
        device_->Unmap(particle_vb_rings_[i]);
        device_->DestroyBuffer(particle_vb_rings_[i]);
        particle_vb_rings_[i] = nullptr;
        particle_vb_mapped_[i] = nullptr;
      }
    }
    for (auto& p : scene_pipelines_) {
      if (p) {
        device_->DestroyGraphicsPipeline(p);
        p = nullptr;
      }
    }
    for (auto& p : alpha_pipelines_) {
      if (p) {
        device_->DestroyGraphicsPipeline(p);
        p = nullptr;
      }
    }
    for (auto& p : particle_pipelines_) {
      if (p) {
        device_->DestroyGraphicsPipeline(p);
        p = nullptr;
      }
    }
    if (shadow_view_) {
      device_->DestroyTextureView(shadow_view_);
      shadow_view_ = nullptr;
    }
    if (shadow_tex_) {
      device_->DestroyTexture(shadow_tex_);
      shadow_tex_ = nullptr;
    }
    shadow_initialized_ = false;
    device_->DestroyGraphicsPipeline(shadow_pipeline_);
    device_->DestroyGraphicsPipeline(composite_pipeline_);
    device_->DestroyGraphicsPipeline(edge_pick_pipeline_);
    edge_pick_pipeline_ = nullptr;
    device_->DestroyShader(edge_pick_ps_);
    edge_pick_ps_ = nullptr;
    device_->DestroyBindingLayout(edge_pick_layout_);
    edge_pick_layout_ = nullptr;
    DestroyPresentTarget();
    device_->DestroyGraphicsPipeline(gamma_pipeline_);
    gamma_pipeline_ = nullptr;
    device_->DestroyShader(gamma_ps_);
    gamma_ps_ = nullptr;
    device_->DestroyBindingLayout(gamma_layout_);
    gamma_layout_ = nullptr;
    for (auto*& p : overlay_pipelines_) {
      device_->DestroyGraphicsPipeline(p);
      p = nullptr;
    }
    device_->DestroyShader(shadow_vs_);
    device_->DestroyShader(scene_vs_);
    device_->DestroyShader(scene_ps_);
    device_->DestroyShader(comp_vs_);
    device_->DestroyShader(comp_ps_);
    device_->DestroyShader(overlay_vs_);
    device_->DestroyShader(overlay_ps_);
    device_->DestroyShader(particle_vs_);
    device_->DestroyShader(particle_ps_);
    particle_vs_ = particle_ps_ = nullptr;
    device_->DestroyBindingLayout(scene_layout_);
    device_->DestroyBindingLayout(composite_layout_);
    device_->DestroyBindingLayout(overlay_layout_);
    device_->DestroyBindingLayout(particle_layout_);
    particle_layout_ = nullptr;
    shadow_pipeline_ = nullptr;
    composite_pipeline_ = nullptr;
    shadow_vs_ = scene_vs_ = scene_ps_ = comp_vs_ = comp_ps_ = overlay_vs_ = overlay_ps_ = nullptr;
    scene_layout_ = composite_layout_ = overlay_layout_ = nullptr;
    device_ = nullptr;
  }

  void OnResize(uint32_t width, uint32_t height) override {
    EnsureTargets(width, height, width, height, SanitizeMsaa(REXCVAR_GET(native_render_msaa)),
                  REXCVAR_GET(native_render_scale));
  }

  void RequestScreenshot(const std::string& path) {
    std::lock_guard<std::mutex> lock(capture_mutex_);
    pending_capture_path_ = path;
    capture_requested_ = true;
  }

  bool RenderFrame(const rex::graphics::NativeGuestFrameInfo& frame) override {
    if (!device_ || !frame.cmd || !frame.guest_output) {
      return false;
    }

    const uint32_t desired_msaa = SanitizeMsaa(REXCVAR_GET(native_render_msaa));
    const double render_scale = std::clamp(REXCVAR_GET(native_render_scale), 0.5, 3.0);
    EnsureTargets(frame.output_width, frame.output_height, frame.display_width,
                  frame.display_height, desired_msaa, render_scale);
    if (!hdr_tex_ || !edge_tex_ || !depth_tex_) {
      return false;
    }
    nrhi::Pipeline* active_scene_pipe = GetOrCreateScenePipeline(active_msaa_, false);
    nrhi::Pipeline* alpha_pipes[4] = {};
    for (uint32_t variant = 0; variant < 4; ++variant) {
      alpha_pipes[variant] =
          GetOrCreateScenePipeline(active_msaa_, true, variant & 1u, variant & 2u);
    }
    if (!active_scene_pipe || !alpha_pipes[0] || !alpha_pipes[1] || !alpha_pipes[2] ||
        !alpha_pipes[3]) {
      return false;
    }

    // Complete any pending readback screenshot once its GPU submission finishes.
    PollScreenshotReadback();

    // Reclaim finished staging buffers.
    texture_cache_.BeginFrame();
    if (!transient_uploads_.empty()) {
      for (auto* b : transient_uploads_) {
        device_->DestroyBuffer(b);
      }
      transient_uploads_.clear();
    }

    NativeFrameScene scene;
    const bool has_game_scene = ConsumeCapturedScene(scene);
    const bool use_test_scene = !has_game_scene && REXCVAR_GET(native_render_test_scene);
    if (!has_game_scene && !use_test_scene) {
      return false;
    }

    auto* cmd = frame.cmd;
    const uint32_t ring = uint32_t(frame.frame_index % kUploadRingFrames);
    nrhi::Buffer* cb_buf = cb_rings_[ring];
    uint8_t* cb_ptr = cb_mapped_[ring];
    nrhi::Buffer* bone_buf = bone_rings_[ring];
    uint8_t* bone_ptr = bone_mapped_[ring];

    // Upload animated bone palettes for all skinned characters in this frame.
    uint64_t bone_upload_bytes = 64ull;
    if (has_game_scene && !scene.bones.empty()) {
      const size_t count = std::min<size_t>(scene.bones.size(), kMaxBonesPerFrameUpload);
      bone_upload_bytes = uint64_t(count) * 64ull;
      std::memcpy(bone_ptr, scene.bones.data(), size_t(bone_upload_bytes));
      device_->FlushForWrite(bone_buf, 0, bone_upload_bytes);
    }

    // Upload procedural test mesh on first use.
    if (use_test_scene && (!test_vb_ || !test_ib_)) {
      UploadMeshToGpu(cmd, test_verts_, test_indices_, test_vb_, test_ib_);
    }

    // Build FrameCB (reversed-Z projection + Springfield lighting).
    FrameConstants fcb{};
    float particle_proj[4] = {};  // -sx, sy, depth scale, depth bias of the scene projection
    if (has_game_scene) {
      float view[16]{};
      float proj[16]{};
      float cam_pos[3]{};
      BuildViewFromRwLtm(scene.camera.world_ltm, view, cam_pos);
      const float raster_aspect =
          scene.camera.raster_height
              ? float(scene.camera.raster_width) / float(scene.camera.raster_height)
              : (16.0f / 9.0f);
      BuildReversedZProj(scene.camera.view_window_x, scene.camera.view_window_y,
                         scene.camera.near_plane, scene.camera.far_plane, frame.aspect_ratio,
                         raster_aspect, proj);
      MulMat4(view, proj, fcb.view_proj);
      particle_proj[0] = proj[0];
      particle_proj[1] = proj[5];
      particle_proj[2] = proj[10];
      particle_proj[3] = proj[14];
      fcb.camera_pos[0] = cam_pos[0];
      fcb.camera_pos[1] = cam_pos[1];
      fcb.camera_pos[2] = cam_pos[2];
      fcb.camera_pos[3] = 1.0f;
    } else {
      const float angle = float(frame.frame_index) * 0.02f;
      const float dist = 4.6f;
      const float cx = std::sin(angle) * dist;
      const float cy = 1.8f;
      const float cz = -std::cos(angle) * dist;
      const float fx = -cx, fy = -cy, fz = -cz;
      const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
      const float ax = fx / flen, ay = fy / flen, az = fz / flen;
      float rx = -az, ry = 0.0f, rz = ax;
      const float rlen = std::sqrt(rx * rx + rz * rz);
      rx /= rlen;
      rz /= rlen;
      const float ux = az * ry - ay * rz;
      const float uy = ax * rz - az * rx;
      const float uz = ay * rx - ax * ry;
      std::array<float, 16> ltm = {rx, ry, rz, 0, ux, uy, uz, 0, ax, ay, az, 0, cx, cy, cz, 1};
      float view[16]{};
      float proj[16]{};
      float cam_pos[3]{};
      BuildViewFromRwLtm(ltm, view, cam_pos);
      const float vy = std::tan(45.0f * 0.5f * 3.14159265f / 180.0f);
      BuildReversedZProj(vy * frame.aspect_ratio, vy, 0.1f, 200.0f, frame.aspect_ratio,
                         frame.aspect_ratio, proj);
      MulMat4(view, proj, fcb.view_proj);
      fcb.camera_pos[0] = cx;
      fcb.camera_pos[1] = cy;
      fcb.camera_pos[2] = cz;
      fcb.camera_pos[3] = 1.0f;
    }
    const bool shadows_enabled =
        REXCVAR_GET(native_render_shadows) && shadow_pipeline_ && shadow_tex_ && shadow_view_;
    const CapturedLighting no_lighting{};
    const CapturedLighting& lighting = has_game_scene ? scene.lighting : no_lighting;
    FillLightingConstants(lighting, shadows_enabled, fcb);
    float sky_clear[4] = {0.63f, 0.85f, 0.98f, 1.0f};
    if (has_game_scene && scene.lighting.has_clear_color) {
      for (int c = 0; c < 3; ++c) {
        sky_clear[c] = std::clamp(scene.lighting.clear_color[c], 0.0f, 1.0f);
      }
    }
    BuildShadowMatrices(has_game_scene ? &scene.lighting : nullptr, fcb);
    std::memcpy(cb_ptr + 0, &fcb, sizeof(fcb));

    // Pre-upload any newly encountered EA textures and meshes BEFORE opening any
    // render pass so copies don't split passes mid-frame.
    struct PreparedDraw {
      size_t scene_index = 0;
      uint32_t cb_slot = 0;
      CachedGpuMesh* mesh = nullptr;
      nrhi::TextureView* tex = nullptr;
      nrhi::TextureView* detail_tex = nullptr;
      float view_depth_sq = 0.0f;
      bool transparent = false;
      bool casts_shadow = true;
      bool sun_caster = false;
      bool cull_back = false;
      bool depth_write = false;
      nrhi::TextureView* cloud_tex[2] = {};
    };
    std::vector<PreparedDraw> opaque_draws;
    std::vector<PreparedDraw> alpha_draws;
    std::vector<PreparedDraw> shadow_only_draws;
    uint32_t draw_slot = 0;
    uint32_t skinned_draws = 0;
    uint32_t textured_draws = 0;
    uint32_t total_tris = 0;
    if (has_game_scene) {
      opaque_draws.reserve(scene.draws.size());
      for (size_t i = 0; i < scene.draws.size(); ++i) {
        if (draw_slot >= kMaxDrawsPerFrameUpload) break;
        const auto& item = scene.draws[i];
        CachedGpuMesh* gpu_mesh = GetOrUploadMesh(cmd, item);
        nrhi::TextureView* tex_view = texture_cache_.GetOrUpload(cmd, item.albedo_tex);
        const bool has_detail =
            item.detail_tex.valid && (item.detail_params[2] > 0.001f || item.bump_toon);
        nrhi::TextureView* detail_view =
            has_detail ? texture_cache_.GetOrUpload(cmd, item.detail_tex)
                       : texture_cache_.white_view();
        if (!gpu_mesh || gpu_mesh->failed || !gpu_mesh->vb || !gpu_mesh->ib ||
            gpu_mesh->index_count == 0) {
          continue;
        }
        DrawConstants dcb{};
        std::memcpy(dcb.world, item.world.data(), sizeof(dcb.world));
        std::memcpy(dcb.base_color, item.base_color, sizeof(dcb.base_color));
        dcb.object_meta[0] = float(item.object_id);
        dcb.object_meta[1] = item.alpha_cutout;
        dcb.object_meta[2] = item.glass ? 1.0f : 0.0f;
        const bool apply_skin =
            item.skinned && item.bone_count > 0 && gpu_mesh->has_skin_attrs &&
            (uint64_t(item.bone_offset) + item.bone_count) <= kMaxBonesPerFrameUpload;
        dcb.object_meta[3] = apply_skin ? float(item.bone_offset) : 0.0f;
        dcb.skin_meta[0] = apply_skin ? float(item.bone_count) : 0.0f;
        if (item.morph_vertices > 0 &&
            uint64_t(item.morph_offset) + (item.morph_vertices + 3u) / 4u <=
                kMaxBonesPerFrameUpload) {
          dcb.morph_meta[0] = float(item.morph_offset);
          dcb.morph_meta[1] = float(item.morph_vertices);
        }
        if (has_detail && detail_view && detail_view != texture_cache_.white_view()) {
          const uint32_t dfmt = item.detail_tex.fetch[1] & 63u;
          const bool detail_has_alpha = (dfmt == 6u || dfmt == 19u || dfmt == 20u);
          dcb.skin_meta[1] = detail_has_alpha ? 1.0f : 0.0f;
          std::memcpy(dcb.detail_params, item.detail_params, sizeof(dcb.detail_params));
          std::memcpy(dcb.detail_contrast, item.detail_contrast,
                      sizeof(dcb.detail_contrast));
          std::memcpy(dcb.detail_bias, item.detail_bias, sizeof(dcb.detail_bias));
          if (item.bump_toon) FillBumpToonConstants(item, dcb);
        }
        if (item.character_rim) FillCharacterRimConstants(item, dcb);
        dcb.skin_meta[2] = item.is_transparent ? 1.0f : 0.0f;
        dcb.albedo_params[0] = PaletteMode(item);
        dcb.morph_meta[2] = PacksDirectColor(item) ? 1.0f : 0.0f;
        dcb.morph_meta[3] = IgnoresTexAlpha(item.pixel_shader) ? 1.0f : 0.0f;
        dcb.albedo_params[1] = item.receives_shadow ? 1.0f : 0.0f;
        dcb.albedo_params[2] = float(item.facing_band + 1);
        if (item.glass && !item.water && !item.bump_toon && !item.character_rim &&
            (item.toon_params[0] > 0.0f || item.gloss[0] > 0.0f)) {
          std::memcpy(dcb.toon_params, item.toon_params, sizeof(dcb.toon_params));
          dcb.toon_spec[0] = item.gloss[0];
          dcb.toon_spec[2] = item.gloss[1];
          dcb.toon_light[0] = item.gloss[2];
          dcb.toon_spec[3] = 6.0f;
        } else if (item.gloss[0] > 0.0f && !item.bump_toon && !item.character_rim) {
          FillGlossConstants(item, dcb);
        }
        nrhi::TextureView* cloud_views[2] = {texture_cache_.white_view(),
                                             texture_cache_.white_view()};
        if (item.sky_clouds && item.cloud_tex[0].valid && item.cloud_tex[1].valid) {
          cloud_views[0] = texture_cache_.GetOrUpload(cmd, item.cloud_tex[0]);
          cloud_views[1] = texture_cache_.GetOrUpload(cmd, item.cloud_tex[1]);
          dcb.albedo_params[3] = cloud_views[0] && cloud_views[1] ? 1.0f : 0.0f;
          std::memcpy(dcb.toon_light, item.cloud_uv, sizeof(dcb.toon_light));
        }
        if (item.sky_clouds) dcb.albedo_params[3] += 2.0f;
        if (item.water && item.cloud_tex[0].valid && item.cloud_tex[1].valid) {
          cloud_views[0] = texture_cache_.GetOrUpload(cmd, item.cloud_tex[0]);
          cloud_views[1] = texture_cache_.GetOrUpload(cmd, item.cloud_tex[1]);
          if (cloud_views[0] && cloud_views[1]) FillWaterConstants(item, dcb);
        }
        if (item.liquid_lit && item.liquid_normal_tex.valid &&
            dcb.toon_spec[3] == 4.0f) {
          detail_view = texture_cache_.GetOrUpload(cmd, item.liquid_normal_tex);
          if (detail_view) FillLiquidLightConstants(item, dcb);
        }
        const bool sun_caster = IsSunShadowCaster(item);
        dcb.skin_meta[3] = sun_caster ? 1.0f : 0.0f;
        if (apply_skin) ++skinned_draws;
        if (tex_view && tex_view != texture_cache_.white_view()) ++textured_draws;

        const uint64_t cb_off = uint64_t(kCbStride) * (2 + draw_slot);
        std::memcpy(cb_ptr + cb_off, &dcb, sizeof(dcb));

        const float dx = item.world[12] - fcb.camera_pos[0];
        const float dy = item.world[13] - fcb.camera_pos[1];
        const float dz = item.world[14] - fcb.camera_pos[2];
        PreparedDraw pd{i,
                        draw_slot,
                        gpu_mesh,
                        tex_view ? tex_view : texture_cache_.white_view(),
                        detail_view ? detail_view : texture_cache_.white_view(),
                        dx * dx + dy * dy + dz * dz,
                        item.is_transparent,
                        item.casts_shadow,
                        sun_caster,
                        item.cull_back,
                        item.depth_write};
        for (int layer = 0; layer < 2; ++layer) {
          pd.cloud_tex[layer] = cloud_views[layer];
        }
        if (item.shadow_only) {
          shadow_only_draws.push_back(pd);
        } else if (pd.transparent) {
          alpha_draws.push_back(pd);
        } else {
          opaque_draws.push_back(pd);
        }
        total_tris += gpu_mesh->index_count / 3;
        ++draw_slot;
      }
      // Sort transparent draws back-to-front by distance from camera, preserving
      // the game's submission order when meshes share an origin.
      std::stable_sort(alpha_draws.begin(), alpha_draws.end(),
                       [](const PreparedDraw& a, const PreparedDraw& b) {
                         return a.view_depth_sq > b.view_depth_sq;
                       });
    } else {
      texture_cache_.GetOrUpload(cmd, {});
      if (test_vb_ && test_ib_) {
        const float spin = float(frame.frame_index) * 0.015f;
        const float cs = std::cos(spin), sn = std::sin(spin);
        DrawConstants dcb{};
        const float world[16] = {cs, 0, sn, 0, 0, 1, 0, 0, -sn, 0, cs, 0, 0, 0, 0, 1};
        std::memcpy(dcb.world, world, sizeof(world));
        dcb.base_color[0] = 0.98f;
        dcb.base_color[1] = 0.45f;
        dcb.base_color[2] = 0.68f;
        dcb.base_color[3] = 1.0f;
        dcb.object_meta[0] = 0.5f;
        std::memcpy(cb_ptr + uint64_t(kCbStride) * 2, &dcb, sizeof(dcb));
        total_tris = uint32_t(test_indices_.size() / 3);
        draw_slot = 1;
      }
    }

    // Pre-upload 2D overlay textures & vertices BEFORE Pass 0 so copies never split render passes.
    struct PreparedOverlayBatch {
      uint32_t cb_slot = 0;
      nrhi::TextureView* tex = nullptr;
      OverlayBlendMode blend_mode = OverlayBlendMode::kAlpha;
      uint32_t first_vertex = 0;
      uint32_t vertex_count = 0;
    };
    std::vector<PreparedOverlayBatch> prepared_overlays;
    uint32_t overlay_vertex_total = 0;
    const bool draw_overlays =
        has_game_scene && REXCVAR_GET(native_render_overlay_2d) &&
        overlay_pipelines_[size_t(OverlayBlendMode::kAlpha)] &&
        !scene.overlay_batches.empty() && !scene.overlay_vertices.empty();
    if (draw_overlays) {
      overlay_vertex_total =
          uint32_t(std::min<size_t>(scene.overlay_vertices.size(), kMaxOverlayVerticesUpload));
      std::memcpy(overlay_vb_mapped_[ring], scene.overlay_vertices.data(),
                  size_t(overlay_vertex_total) * sizeof(CapturedOverlay2DVertex));
      device_->FlushForWrite(overlay_vb_rings_[ring], 0,
                             uint64_t(overlay_vertex_total) * sizeof(CapturedOverlay2DVertex));
      const float out_aspect =
          frame.output_height ? float(frame.output_width) / float(frame.output_height) : (16.0f / 9.0f);
      const size_t batch_count =
          std::min<size_t>(scene.overlay_batches.size(), kMaxOverlayBatchesUpload);
      prepared_overlays.reserve(batch_count);
      for (size_t i = 0; i < batch_count; ++i) {
        const auto& b = scene.overlay_batches[i];
        if (b.vertex_count < 3 || b.first_vertex + b.vertex_count > overlay_vertex_total) {
          continue;
        }
        nrhi::TextureView* tv = texture_cache_.GetOrUpload(cmd, b.tex);
        const float rw = std::max(64.0f, b.raster_width);
        const float rh = std::max(64.0f, b.raster_height);
        const float guest_aspect = rw / rh;
        float sx = 1.0f, sy = 1.0f, ox = 0.0f, oy = 0.0f;
        if (out_aspect > guest_aspect + 0.02f) {
          // Center 16:9 HUD cleanly inside ultrawide (21:9 / 32:9) without horizontal stretch.
          sx = guest_aspect / out_aspect;
          ox = (1.0f - sx) * 0.5f;
        }
        Overlay2DConstants ocb{};
        ocb.viewport_map[0] = 1.0f / rw;
        ocb.viewport_map[1] = 1.0f / rh;
        ocb.viewport_map[2] = sx;
        ocb.viewport_map[3] = sy;
        ocb.viewport_off[0] = ox;
        ocb.viewport_off[1] = oy;
        const uint32_t cb_slot = uint32_t(prepared_overlays.size());
        const uint64_t cb_off = uint64_t(kCbStride) * (2 + kMaxDrawsPerFrameUpload + cb_slot);
        std::memcpy(cb_ptr + cb_off, &ocb, sizeof(ocb));
        prepared_overlays.push_back({cb_slot, tv ? tv : texture_cache_.white_view(), b.blend_mode,
                                     b.first_vertex, b.vertex_count});
      }
    }

    // Particles: vertices, textures and projection, uploaded before Pass 0 like overlays.
    struct PreparedParticleBatch {
      nrhi::TextureView* tex = nullptr;
      bool additive = true;
      bool behind = false;
      uint32_t first_vertex = 0;
      uint32_t vertex_count = 0;
    };
    std::vector<PreparedParticleBatch> prepared_particles;
    uint32_t particle_vertex_total = 0;
    if (has_game_scene && !scene.particle_batches.empty()) {
      particle_vertex_total = uint32_t(
          std::min<size_t>(scene.particle_vertices.size(), kMaxParticleVerticesUpload));
      std::memcpy(particle_vb_mapped_[ring], scene.particle_vertices.data(),
                  size_t(particle_vertex_total) * sizeof(CapturedParticleVertex));
      ToParticleViewSpace(
          scene, particle_proj, particle_vertex_total,
          reinterpret_cast<CapturedParticleVertex*>(particle_vb_mapped_[ring]));
      device_->FlushForWrite(particle_vb_rings_[ring], 0,
                             uint64_t(particle_vertex_total) * sizeof(CapturedParticleVertex));
      std::memcpy(cb_ptr + uint64_t(kCbStride) * kParticleCbSlot, particle_proj,
                  sizeof(particle_proj));
      device_->FlushForWrite(cb_buf, uint64_t(kCbStride) * kParticleCbSlot,
                             sizeof(particle_proj));
      for (const auto& b : scene.particle_batches) {
        if (b.first_vertex + b.vertex_count > particle_vertex_total) continue;
        nrhi::TextureView* tv = texture_cache_.GetOrUpload(cmd, b.tex);
        prepared_particles.push_back({tv ? tv : texture_cache_.white_view(), b.additive,
                                      b.behind_geometry, b.first_vertex, b.vertex_count});
      // Flush CPU writes to the frame/draw/overlay constant buffer ring before Pass 0 reads it.
      }
    }

    const uint64_t cb_used_bytes =
        uint64_t(kCbStride) * (2 + kMaxDrawsPerFrameUpload + prepared_overlays.size());
    device_->FlushForWrite(cb_buf, 0, cb_used_bytes);

    // ---- Pass 0: Real-Time 2048x2048 Reversed-Z Directional Shadow Map ----
    if (shadow_tex_ && shadow_view_) {
      const nrhi::ResourceState prev_shadow = shadow_initialized_
                                                  ? nrhi::ResourceState::kPixelShaderResource
                                                  : nrhi::ResourceState::kCommon;
      cmd->Transition(shadow_tex_, prev_shadow, nrhi::ResourceState::kDepthWrite);
      cmd->SetRenderTargets(nullptr, 0, shadow_tex_);
      cmd->ClearDepthStencil(shadow_tex_, 0.0f);  // Reversed-Z far = 0.0
      const bool has_casters = !opaque_draws.empty() || !shadow_only_draws.empty() ||
                               (!has_game_scene && test_vb_ && test_ib_);
      if (shadows_enabled && has_casters) {
        cmd->SetBindingLayout(scene_layout_);
        cmd->SetPipeline(shadow_pipeline_);
        cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
        cmd->SetConstantBuffer(0, cb_buf, 0, sizeof(FrameConstants));
        cmd->SetBufferSrv(3, bone_buf, 0, bone_upload_bytes);
        if (has_game_scene) {
          for (int half = 0; half < 2; ++half) {
            const bool sun = half == 1;
            SetShadowAtlasHalf(cmd, half);
            DrawShadowCasters(cmd, cb_buf, opaque_draws, sun);
            if (sun) DrawShadowCasters(cmd, cb_buf, shadow_only_draws, sun);
          }
        } else if (test_vb_ && test_ib_) {
          SetShadowAtlasHalf(cmd, 0);
          cmd->SetConstantBuffer(1, cb_buf, uint64_t(kCbStride) * 2, sizeof(DrawConstants));
          cmd->SetVertexBuffer(0, test_vb_, 0, sizeof(NativeVertex),
                               uint64_t(test_verts_.size()) * sizeof(NativeVertex));
          cmd->SetIndexBuffer(test_ib_, 0, uint64_t(test_indices_.size()) * sizeof(uint32_t), true);
          cmd->DrawIndexed(uint32_t(test_indices_.size()), 0, 0);
        }
      }
      cmd->SetRenderTargets(nullptr, 0, nullptr);
      cmd->Transition(shadow_tex_, nrhi::ResourceState::kDepthWrite,
                      nrhi::ResourceState::kPixelShaderResource);
      shadow_initialized_ = true;
    }

    // ---- Pass 1: 3D Textured Cel-Shaded Reversed-Z Scene (1x or MSAA 2x/4x/8x) ----
    const bool use_msaa = active_msaa_ > 1 && hdr_msaa_tex_ && edge_msaa_tex_;
    nrhi::Texture* pass1_hdr = use_msaa ? hdr_msaa_tex_ : hdr_tex_;
    nrhi::Texture* pass1_edge = use_msaa ? edge_msaa_tex_ : edge_tex_;
    nrhi::Texture* pass1_blend = use_msaa ? blend_msaa_tex_ : blend_tex_;

    if (use_msaa) {
      const nrhi::ResourceState prev_msaa =
          targets_initialized_ ? nrhi::ResourceState::kCopySource : nrhi::ResourceState::kCommon;
      cmd->Transition(hdr_msaa_tex_, prev_msaa, nrhi::ResourceState::kRenderTarget);
      cmd->Transition(edge_msaa_tex_, prev_msaa, nrhi::ResourceState::kRenderTarget);
      cmd->Transition(blend_msaa_tex_, prev_msaa, nrhi::ResourceState::kRenderTarget);
    } else {
      const nrhi::ResourceState prev_hdr = targets_initialized_
                                               ? nrhi::ResourceState::kPixelShaderResource
                                               : nrhi::ResourceState::kCommon;
      cmd->Transition(hdr_tex_, prev_hdr, nrhi::ResourceState::kRenderTarget);
      cmd->Transition(edge_tex_, prev_hdr, nrhi::ResourceState::kRenderTarget);
      cmd->Transition(blend_tex_, prev_hdr, nrhi::ResourceState::kRenderTarget);
    }
    if (!targets_initialized_) {
      cmd->Transition(depth_tex_, nrhi::ResourceState::kCommon, nrhi::ResourceState::kDepthWrite);
    } else {
      // Explicit inter-frame depth execution/memory barrier so consecutive frames
      // cannot overlap depth clear/tests with the previous frame's depth writes.
      cmd->Transition(depth_tex_, nrhi::ResourceState::kDepthWrite,
                      nrhi::ResourceState::kDepthWrite);
    }

    nrhi::Texture* rts[2] = {pass1_hdr, pass1_edge};
    cmd->SetRenderTargets(rts, 2, depth_tex_);
    const float edge_clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    cmd->ClearRenderTarget(pass1_hdr, sky_clear);
    cmd->ClearRenderTarget(pass1_edge, edge_clear);
    if (use_msaa) {
      CenterSampleZero(cmd, true);
    }
    cmd->ClearDepthStencil(depth_tex_, 0.0f);  // Reversed-Z far plane = 0.0!

    cmd->SetViewport(0.0f, 0.0f, float(target_w_), float(target_h_), 0.0f, 1.0f);
    cmd->SetScissor(0, 0, int32_t(target_w_), int32_t(target_h_));
    cmd->SetBindingLayout(scene_layout_);
    cmd->SetPipeline(active_scene_pipe);
    cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
    cmd->SetConstantBuffer(0, cb_buf, 0, sizeof(FrameConstants));
    cmd->SetBufferSrv(3, bone_buf, 0, bone_upload_bytes);
    nrhi::TextureView* shadow_srv[1] = {shadow_view_};
    cmd->SetTextureTable(4, shadow_srv, 1);

    auto emit_draws = [&](const std::vector<PreparedDraw>& list) {
      for (const auto& pd : list) {
        if (pd.transparent) {
          cmd->SetPipeline(alpha_pipes[(pd.cull_back ? 1 : 0) + (pd.depth_write ? 2 : 0)]);
        }
        const uint64_t cb_off = uint64_t(kCbStride) * (2 + pd.cb_slot);
        cmd->SetConstantBuffer(1, cb_buf, cb_off, sizeof(DrawConstants));
        nrhi::TextureView* albedo[1] = {pd.tex};
        cmd->SetTextureTable(2, albedo, 1);
        nrhi::TextureView* detail[1] = {pd.detail_tex};
        cmd->SetTextureTable(5, detail, 1);
        nrhi::TextureView* clouds[2] = {
            pd.cloud_tex[0] ? pd.cloud_tex[0] : texture_cache_.white_view(),
            pd.cloud_tex[1] ? pd.cloud_tex[1] : texture_cache_.white_view()};
        cmd->SetTextureTable(6, clouds, 2);
        cmd->SetVertexBuffer(0, pd.mesh->vb, 0, sizeof(NativeVertex),
                             uint64_t(pd.mesh->vertex_count) * sizeof(NativeVertex));
        cmd->SetIndexBuffer(pd.mesh->ib, 0, uint64_t(pd.mesh->index_count) * sizeof(uint32_t),
                            true);
        cmd->DrawIndexed(pd.mesh->index_count, 0, 0);
      }
    };

    // The game inks before its blended draws, so they go to their own layer
    // (color over black, alpha = what still shows through) for the composite.
    auto begin_blend_layer = [&]() {
      nrhi::Texture* blend_rts[2] = {pass1_blend, pass1_edge};
      cmd->SetRenderTargets(blend_rts, 2, depth_tex_);
      const float blend_clear[4] = {0.0f, 0.0f, 0.0f, 1.0f};
      cmd->ClearRenderTarget(pass1_blend, blend_clear);
    };

    if (has_game_scene) {
      // Pass 1A: Opaque + Alpha-Cutout meshes (depth write ON)
      emit_draws(opaque_draws);
      begin_blend_layer();
      // Pass 1B: Back-to-front sorted Alpha-Blended meshes (depth write OFF)
      if (!alpha_draws.empty()) {
        emit_draws(alpha_draws);
      }
      // Pass 1C: game particles (depth test, no depth write)
      if (!prepared_particles.empty()) {
        cmd->SetBindingLayout(particle_layout_);
        cmd->SetConstantBuffer(0, cb_buf, uint64_t(kCbStride) * kParticleCbSlot,
                               sizeof(particle_proj));
        cmd->SetVertexBuffer(0, particle_vb_rings_[ring], 0, sizeof(CapturedParticleVertex),
                             uint64_t(particle_vertex_total) * sizeof(CapturedParticleVertex));
        for (const auto& pb : prepared_particles) {
          nrhi::Pipeline* pipe = GetOrCreateParticlePipeline(active_msaa_, pb.additive, pb.behind);
          if (!pipe) continue;
          cmd->SetPipeline(pipe);
          nrhi::TextureView* tex[1] = {pb.tex};
          cmd->SetTextureTable(1, tex, 1);
          cmd->Draw(pb.vertex_count, pb.first_vertex);
        }
      }
      if (!logged_first_game_frame_ && native_frames_rendered_ >= 5) {
        logged_first_game_frame_ = true;
        REXGPU_INFO(
            "SimpsonsNativeRenderer live 3D summary ({}): captured={} drawn={} (opaque={}, "
            "alpha={}, textured={}, skinned={}), tris={}, cached_tex={}, overlays={} ({}v), "
            "render={}x{} out={}x{}, cam=({:.1f},{:.1f},{:.1f})",
            device_->backend() == nrhi::Backend::kD3D12 ? "D3D12" : "Vulkan", scene.draws.size(),
            draw_slot, opaque_draws.size(), alpha_draws.size(), textured_draws, skinned_draws,
            total_tris, texture_cache_.cached_count(), prepared_overlays.size(),
            overlay_vertex_total, target_w_, target_h_, frame.output_width, frame.output_height,
            fcb.camera_pos[0], fcb.camera_pos[1], fcb.camera_pos[2]);
      }
    } else if (test_vb_ && test_ib_) {
      cmd->SetConstantBuffer(1, cb_buf, uint64_t(kCbStride) * 2, sizeof(DrawConstants));
      nrhi::TextureView* albedo[1] = {texture_cache_.white_view()};
      cmd->SetTextureTable(2, albedo, 1);
      cmd->SetTextureTable(5, albedo, 1);
      nrhi::TextureView* clouds[2] = {albedo[0], albedo[0]};
      cmd->SetTextureTable(6, clouds, 2);
      cmd->SetVertexBuffer(0, test_vb_, 0, sizeof(NativeVertex),
                           uint64_t(test_verts_.size()) * sizeof(NativeVertex));
      cmd->SetIndexBuffer(test_ib_, 0, uint64_t(test_indices_.size()) * sizeof(uint32_t), true);
      cmd->DrawIndexed(uint32_t(test_indices_.size()), 0, 0);
      begin_blend_layer();
    }

    // Resolve MSAA -> 1x HDR + Edge targets when MSAA > 1.
    cmd->SetRenderTargets(nullptr, 0, nullptr);
    if (use_msaa) {
      CenterSampleZero(cmd, false);
      const nrhi::ResourceState prev_1x = targets_initialized_
                                              ? nrhi::ResourceState::kPixelShaderResource
                                              : nrhi::ResourceState::kCommon;
      cmd->Transition(hdr_msaa_tex_, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kCopySource);
      cmd->Transition(blend_msaa_tex_, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kCopySource);
      cmd->Transition(hdr_tex_, prev_1x, nrhi::ResourceState::kCopyDest);
      cmd->Transition(edge_tex_, prev_1x, nrhi::ResourceState::kRenderTarget);
      cmd->Transition(blend_tex_, prev_1x, nrhi::ResourceState::kCopyDest);
      cmd->ResolveTexture(hdr_tex_, hdr_msaa_tex_);
      cmd->ResolveTexture(blend_tex_, blend_msaa_tex_);
      cmd->Transition(hdr_tex_, nrhi::ResourceState::kCopyDest,
                      nrhi::ResourceState::kPixelShaderResource);
      PickEdgeSamples(cmd);
      cmd->Transition(blend_tex_, nrhi::ResourceState::kCopyDest,
                      nrhi::ResourceState::kPixelShaderResource);
    } else {
      cmd->Transition(hdr_tex_, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kPixelShaderResource);
      cmd->Transition(edge_tex_, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kPixelShaderResource);
      cmd->Transition(blend_tex_, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kPixelShaderResource);
    }
    targets_initialized_ = true;

    // ---- Pass 2: Simpsons Ink-Outline & Tone-Map Composite -> Present Target ----
    if (!EnsurePresentTarget(frame.output_width, frame.output_height)) {
      return false;
    }
    cmd->Transition(present_tex_, present_state_, nrhi::ResourceState::kRenderTarget);

    CompositeConstants ccb{};
    ccb.texel_size[0] = 1.0f / float(std::max(1u, target_w_));
    ccb.texel_size[1] = 1.0f / float(std::max(1u, target_h_));
    ccb.texel_size[2] = float(REXCVAR_GET(native_render_ink_strength));
    ccb.texel_size[3] = float(REXCVAR_GET(native_render_debug_view));
    ccb.ink_color[0] = 0.0f;  // The game inks toward black (1 - edge)
    ccb.ink_color[1] = 0.0f;
    ccb.ink_color[2] = 0.0f;
    std::memcpy(cb_ptr + kCbStride, &ccb, sizeof(ccb));
    device_->FlushForWrite(cb_buf, kCbStride, sizeof(ccb));

    nrhi::Texture* out_rt[1] = {present_tex_};
    cmd->SetRenderTargets(out_rt, 1, nullptr);
    cmd->SetViewport(0.0f, 0.0f, float(frame.output_width), float(frame.output_height), 0.0f, 1.0f);
    cmd->SetScissor(0, 0, int32_t(frame.output_width), int32_t(frame.output_height));
    cmd->SetBindingLayout(composite_layout_);
    cmd->SetPipeline(composite_pipeline_);
    cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
    cmd->SetConstantBuffer(0, cb_buf, kCbStride, sizeof(CompositeConstants));
    nrhi::TextureView* views[3] = {hdr_view_, edge_view_, blend_view_};
    cmd->SetTextureTable(1, views, 3);
    cmd->Draw(3, 0);

    // ---- Pass 3: Native 2D HUD / Font / Canvas Overlay -> Guest Output ----
    if (!prepared_overlays.empty()) {
      cmd->SetBindingLayout(overlay_layout_);
      cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
      cmd->SetVertexBuffer(0, overlay_vb_rings_[ring], 0, sizeof(CapturedOverlay2DVertex),
                           uint64_t(overlay_vertex_total) * sizeof(CapturedOverlay2DVertex));
      nrhi::Pipeline* bound_overlay_pipe = nullptr;
      for (const auto& ob : prepared_overlays) {
        nrhi::Pipeline* pipe = GetOrCreateOverlayPipeline(ob.blend_mode);
        if (!pipe) continue;
        if (pipe != bound_overlay_pipe) {
          cmd->SetPipeline(pipe);
          bound_overlay_pipe = pipe;
        }
        const uint64_t cb_off = uint64_t(kCbStride) * (2 + kMaxDrawsPerFrameUpload + ob.cb_slot);
        cmd->SetConstantBuffer(0, cb_buf, cb_off, sizeof(Overlay2DConstants));
        nrhi::TextureView* tex[1] = {ob.tex};
        cmd->SetTextureTable(1, tex, 1);
        cmd->Draw(ob.vertex_count, ob.first_vertex);
      }
    }
    cmd->SetRenderTargets(nullptr, 0, nullptr);

    // ---- Pass 4: Display Gamma Ramp -> Guest Output ----
    ApplyGammaRamp(frame, cb_buf, cb_ptr);

    // Optional GPU screenshot readback (for comparisons).
    bool issued_capture = false;
    {
      std::lock_guard<std::mutex> lock(capture_mutex_);
      const uint64_t min_delay = uint64_t(std::max(1, REXCVAR_GET(native_capture_frame_delay)));
      if (capture_requested_ && !readback_in_flight_ && native_frames_rendered_ >= min_delay &&
          !pending_capture_path_.empty()) {
        const uint32_t pitch =
            (frame.output_width * 4u + (nrhi::kRowPitchAlignment - 1u)) &
            ~(nrhi::kRowPitchAlignment - 1u);
        const uint64_t needed = uint64_t(pitch) * frame.output_height;
        if (!readback_buf_ || readback_bytes_ < needed) {
          if (readback_buf_) device_->DestroyBuffer(readback_buf_);
          readback_buf_ = device_->CreateBuffer(
              {needed, nrhi::HeapKind::kReadback, nrhi::BufferBindClass::kCopySrc});
          readback_bytes_ = readback_buf_ ? needed : 0;
        }
        if (readback_buf_) {
          cmd->Transition(frame.guest_output, nrhi::ResourceState::kRenderTarget,
                          nrhi::ResourceState::kCopySource);
          cmd->CopyTextureToBuffer(readback_buf_, 0, pitch, frame.guest_output, frame.output_width,
                                   frame.output_height);
          cmd->Transition(frame.guest_output, nrhi::ResourceState::kCopySource,
                          nrhi::ResourceState::kGuestOutput);
          readback_in_flight_ = true;
          readback_submission_ = device_->GetCurrentSubmission();
          readback_w_ = frame.output_width;
          readback_h_ = frame.output_height;
          readback_pitch_ = pitch;
          in_flight_capture_path_ = pending_capture_path_;
          capture_requested_ = false;
          issued_capture = true;
        }
      }
    }
    if (!issued_capture) {
      cmd->Transition(frame.guest_output, nrhi::ResourceState::kRenderTarget,
                      nrhi::ResourceState::kGuestOutput);
    }

    ++native_frames_rendered_;
    return true;
  }

 private:
  void PollScreenshotReadback() {
    if (!readback_in_flight_ || !readback_buf_ || !device_) return;
    if (device_->GetCompletedSubmission() < readback_submission_) return;
    device_->InvalidateForRead(readback_buf_, 0, readback_bytes_);
    if (void* ptr = device_->Map(readback_buf_)) {
      const bool ok = WriteR10G10B10A2ToBmp(in_flight_capture_path_,
                                            static_cast<const uint8_t*>(ptr), readback_w_,
                                            readback_h_, readback_pitch_);
      device_->Unmap(readback_buf_);
      if (ok) {
        REXGPU_INFO("SimpsonsNativeRenderer captured native frame ({}x{}) -> {}", readback_w_,
                    readback_h_, in_flight_capture_path_);
      } else {
        REXGPU_WARN("SimpsonsNativeRenderer failed writing screenshot -> {}",
                    in_flight_capture_path_);
      }
    }
    readback_in_flight_ = false;
  }

  bool EnsurePresentTarget(uint32_t width, uint32_t height) {
    if (present_tex_ && present_tex_->width() == width && present_tex_->height() == height) {
      return true;
    }
    DestroyPresentTarget();
    nrhi::TextureDesc desc{};
    desc.width = width;
    desc.height = height;
    desc.format = nrhi::Format::kR10G10B10A2_UNORM;
    desc.usage = nrhi::kTextureUsageRenderTarget;
    desc.initial_state = nrhi::ResourceState::kCommon;
    present_tex_ = device_->CreateTexture(desc);
    if (!present_tex_) return false;
    nrhi::TextureViewDesc view{};
    view.texture = present_tex_;
    view.format = desc.format;
    present_view_ = device_->CreateTextureView(view);
    present_state_ = nrhi::ResourceState::kCommon;
    return present_view_ != nullptr;
  }

  void DestroyPresentTarget() {
    if (present_view_) device_->DestroyTextureView(present_view_);
    if (present_tex_) device_->DestroyTexture(present_tex_);
    present_view_ = nullptr;
    present_tex_ = nullptr;
  }

  // The emulated swap sends the frame (HUD included) through the game's display
  // gamma ramp; native draws into present_tex_ and applies the same ramp here.
  void ApplyGammaRamp(const rex::graphics::NativeGuestFrameInfo& frame,
                      nrhi::Buffer* cb_buf, uint8_t* cb_ptr) {
    uint32_t* ramp = reinterpret_cast<uint32_t*>(cb_ptr + uint64_t(kCbStride) * kGammaCbSlot);
    for (uint32_t i = 0; i < 1024; ++i) {
      ramp[i] = frame.gamma_ramp ? frame.gamma_ramp[i] : i | (i << 10) | (i << 20);
    }
    device_->FlushForWrite(cb_buf, uint64_t(kCbStride) * kGammaCbSlot, kGammaRampBytes);

    nrhi::Cmd* cmd = frame.cmd;
    cmd->Transition(present_tex_, nrhi::ResourceState::kRenderTarget,
                    nrhi::ResourceState::kPixelShaderResource);
    present_state_ = nrhi::ResourceState::kPixelShaderResource;
    const nrhi::ResourceState guest_entry_state =
        frame.guest_output_is_new ? nrhi::ResourceState::kCommon
                                  : nrhi::ResourceState::kGuestOutput;
    cmd->Transition(frame.guest_output, guest_entry_state, nrhi::ResourceState::kRenderTarget);
    nrhi::Texture* out_rt[1] = {frame.guest_output};
    cmd->SetRenderTargets(out_rt, 1, nullptr);
    cmd->SetViewport(0.0f, 0.0f, float(frame.output_width), float(frame.output_height), 0.0f,
                     1.0f);
    cmd->SetScissor(0, 0, int32_t(frame.output_width), int32_t(frame.output_height));
    cmd->SetBindingLayout(gamma_layout_);
    cmd->SetPipeline(gamma_pipeline_);
    cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
    cmd->SetConstantBuffer(0, cb_buf, uint64_t(kCbStride) * kGammaCbSlot, kGammaRampBytes);
    nrhi::TextureView* views[1] = {present_view_};
    cmd->SetTextureTable(1, views, 1);
    cmd->Draw(3, 0);
    cmd->SetRenderTargets(nullptr, 0, nullptr);
  }

  // The game renders 1x, so its G-buffer holds what covers each pixel centre.
  // The edge pick reads sample 0: move it from the standard pattern to the
  // centre (D3D12 only; elsewhere 1 px strips of a palette cell break into dots).
  void CenterSampleZero(nrhi::Cmd* cmd, bool centered) {
    static const int8_t k2x[4] = {0, 0, -4, -4};
    static const int8_t k4x[8] = {0, 0, 6, -2, -6, 2, 2, 6};
    static const int8_t k8x[16] = {0, 0, -1, 3, 5, 1, -3, -5,
                                   -5, 5, -7, -1, 3, 7, 7, -7};
    const int8_t* xy = active_msaa_ == 2 ? k2x : active_msaa_ == 4 ? k4x : k8x;
    if (!centered || active_msaa_ > 8) {
      cmd->SetSamplePositions(0, nullptr);
      return;
    }
    cmd->SetSamplePositions(active_msaa_, xy);
  }

  // Replaces the MSAA resolve of the edge buffer (see kEdgePickHlsl). The MSAA
  // texture ends in kCopySource, the state the next frame starts from.
  void PickEdgeSamples(nrhi::Cmd* cmd) {
    cmd->Transition(edge_msaa_tex_, nrhi::ResourceState::kRenderTarget,
                    nrhi::ResourceState::kPixelShaderResource);
    nrhi::Texture* rt[1] = {edge_tex_};
    cmd->SetRenderTargets(rt, 1, nullptr);
    cmd->SetViewport(0.0f, 0.0f, float(target_w_), float(target_h_), 0.0f, 1.0f);
    cmd->SetScissor(0, 0, int32_t(target_w_), int32_t(target_h_));
    cmd->SetBindingLayout(edge_pick_layout_);
    cmd->SetPipeline(edge_pick_pipeline_);
    cmd->SetPrimitiveTopology(nrhi::PrimitiveTopology::kTriangleList);
    nrhi::TextureView* views[1] = {edge_msaa_view_};
    cmd->SetTextureTable(0, views, 1);
    cmd->Draw(3, 0);
    cmd->SetRenderTargets(nullptr, 0, nullptr);
    cmd->Transition(edge_msaa_tex_, nrhi::ResourceState::kPixelShaderResource,
                    nrhi::ResourceState::kCopySource);
    cmd->Transition(edge_tex_, nrhi::ResourceState::kRenderTarget,
                    nrhi::ResourceState::kPixelShaderResource);
  }

  nrhi::Pipeline* GetOrCreateScenePipeline(uint32_t samples, bool alpha_blend,
                                           bool cull_back = false,
                                           bool blended_depth_write = false) {
    const uint32_t slot =
        MsaaSlot(samples) + (cull_back ? 4 : 0) + (blended_depth_write ? 8 : 0);
    nrhi::Pipeline*& slot_ref = alpha_blend ? alpha_pipelines_[slot] : scene_pipelines_[slot];
    if (slot_ref) return slot_ref;

    const nrhi::VertexAttr attrs[7] = {
        {"POSITION", 0, 0, nrhi::Format::kR32G32B32_FLOAT, 0, 0},
        {"NORMAL", 0, 1, nrhi::Format::kR32G32B32_FLOAT, 0, 12},
        {"TEXCOORD", 0, 2, nrhi::Format::kR32G32_FLOAT, 0, 24},
        {"BLENDWEIGHT", 0, 3, nrhi::Format::kR32G32B32A32_FLOAT, 0, 32},
        {"BLENDINDICES", 0, 4, nrhi::Format::kR8G8B8A8_UINT, 0, 48},
        {"COLOR", 0, 5, nrhi::Format::kR8G8B8A8_UNORM, 0, 52},
        {"TEXCOORD", 1, 6, nrhi::Format::kR32G32_FLOAT, 0, 56},
    };
    nrhi::GraphicsPipelineDesc pd{};
    pd.layout = scene_layout_;
    pd.vertex_shader = scene_vs_;
    pd.pixel_shader = scene_ps_;
    pd.vertex_attrs = attrs;
    pd.vertex_attr_count = 7;
    pd.vertex_strides[0] = sizeof(NativeVertex);
    pd.vertex_stride_count = 1;
    // The game's front faces are counter-clockwise on screen.
    pd.cull_mode = cull_back ? nrhi::CullMode::kBack : nrhi::CullMode::kNone;
    pd.front_ccw = true;
    pd.depth_stencil.depth_test = true;
    pd.depth_stencil.depth_write = !alpha_blend || blended_depth_write;
    pd.depth_stencil.depth_func = nrhi::CompareFunc::kGreaterEqual;  // Reversed-Z!
    pd.color_formats[0] = nrhi::Format::kR16G16B16A16_FLOAT;
    pd.color_formats[1] = nrhi::Format::kR8G8B8A8_UNORM;
    pd.color_format_count = 2;
    if (alpha_blend) {
      pd.blend[0].enabled = true;
      pd.blend[0].src_color = nrhi::BlendFactor::kSrcAlpha;
      pd.blend[0].dst_color = nrhi::BlendFactor::kInvSrcAlpha;
      pd.blend[0].color_op = nrhi::BlendOp::kAdd;
      // Alpha is what still shows through of the inked scene behind.
      pd.blend[0].src_alpha = nrhi::BlendFactor::kZero;
      pd.blend[0].dst_alpha = nrhi::BlendFactor::kInvSrcAlpha;
      pd.blend[0].alpha_op = nrhi::BlendOp::kAdd;
      pd.blend[0].write_mask = 0xF;
      // Preserve opaque object-ID/normal ink edges behind transparent geometry.
      pd.blend[1].enabled = false;
      pd.blend[1].write_mask = 0x0;
    }
    pd.depth_format = nrhi::Format::kD32_FLOAT;
    pd.sample_count = samples;
    slot_ref = device_->CreateGraphicsPipeline(pd);
    return slot_ref;
  }

  nrhi::Pipeline* GetOrCreateOverlayPipeline(OverlayBlendMode mode) {
    const size_t slot = size_t(mode);
    if (slot >= overlay_pipelines_.size()) return nullptr;
    if (overlay_pipelines_[slot]) return overlay_pipelines_[slot];
    const nrhi::VertexAttr attrs[3] = {
        {"POSITION", 0, 0, nrhi::Format::kR32G32_FLOAT, 0, 0},
        {"TEXCOORD", 0, 1, nrhi::Format::kR32G32_FLOAT, 0, 8},
        {"COLOR", 0, 2, nrhi::Format::kR32G32B32A32_FLOAT, 0, 16},
    };
    nrhi::GraphicsPipelineDesc pd{};
    pd.layout = particle_layout_;
    pd.vertex_shader = overlay_vs_;
    pd.pixel_shader = overlay_ps_;
    pd.vertex_attrs = attrs;
    pd.vertex_attr_count = 3;
    pd.vertex_strides[0] = sizeof(CapturedOverlay2DVertex);
    pd.vertex_stride_count = 1;
    pd.cull_mode = nrhi::CullMode::kNone;
    pd.depth_stencil.depth_test = false;
    pd.depth_stencil.depth_write = false;
    pd.color_formats[0] = nrhi::Format::kR10G10B10A2_UNORM;
    pd.color_format_count = 1;
    pd.blend[0].write_mask = 0xF;
    if (mode != OverlayBlendMode::kOpaque) {
      pd.blend[0].enabled = true;
      pd.blend[0].color_op = nrhi::BlendOp::kAdd;
      pd.blend[0].alpha_op = nrhi::BlendOp::kAdd;
      pd.blend[0].src_alpha = nrhi::BlendFactor::kOne;
      switch (mode) {
        case OverlayBlendMode::kAdditive:
          pd.blend[0].src_color = nrhi::BlendFactor::kSrcAlpha;
          pd.blend[0].dst_color = nrhi::BlendFactor::kOne;
          pd.blend[0].dst_alpha = nrhi::BlendFactor::kOne;
          break;
        case OverlayBlendMode::kAdditiveOne:
          pd.blend[0].src_color = nrhi::BlendFactor::kOne;
          pd.blend[0].dst_color = nrhi::BlendFactor::kOne;
          pd.blend[0].dst_alpha = nrhi::BlendFactor::kOne;
          break;
        case OverlayBlendMode::kPremulAlpha:
          pd.blend[0].src_color = nrhi::BlendFactor::kOne;
          pd.blend[0].dst_color = nrhi::BlendFactor::kInvSrcAlpha;
          pd.blend[0].dst_alpha = nrhi::BlendFactor::kInvSrcAlpha;
          break;
        case OverlayBlendMode::kAlpha:
        default:
          pd.blend[0].src_color = nrhi::BlendFactor::kSrcAlpha;
          pd.blend[0].dst_color = nrhi::BlendFactor::kInvSrcAlpha;
          pd.blend[0].dst_alpha = nrhi::BlendFactor::kInvSrcAlpha;
          break;
      }
    }
    overlay_pipelines_[slot] = device_->CreateGraphicsPipeline(pd);
    return overlay_pipelines_[slot];
  }

  nrhi::Pipeline* GetOrCreateParticlePipeline(uint32_t samples, bool additive, bool behind) {
    nrhi::Pipeline*& slot_ref =
        particle_pipelines_[(behind ? 8 : 0) + (additive ? 4 : 0) + MsaaSlot(samples)];
    if (slot_ref) return slot_ref;
    const nrhi::VertexAttr attrs[3] = {
        {"POSITION", 0, 0, nrhi::Format::kR32G32B32_FLOAT, 0, 0},
        {"TEXCOORD", 0, 1, nrhi::Format::kR32G32_FLOAT, 0, 12},
        {"COLOR", 0, 2, nrhi::Format::kR32G32B32A32_FLOAT, 0, 20},
    };
    nrhi::GraphicsPipelineDesc pd{};
    pd.layout = particle_layout_;
    pd.vertex_shader = particle_vs_;
    pd.pixel_shader = particle_ps_;
    pd.vertex_attrs = attrs;
    pd.vertex_attr_count = 3;
    pd.vertex_strides[0] = sizeof(CapturedParticleVertex);
    pd.vertex_stride_count = 1;
    pd.cull_mode = nrhi::CullMode::kNone;
    pd.depth_stencil.depth_test = true;
    pd.depth_stencil.depth_write = false;
    // Reversed-Z: greater is nearer, so "less" keeps only the hidden part.
    pd.depth_stencil.depth_func =
        behind ? nrhi::CompareFunc::kLess : nrhi::CompareFunc::kGreaterEqual;
    pd.color_formats[0] = nrhi::Format::kR16G16B16A16_FLOAT;
    pd.color_formats[1] = nrhi::Format::kR8G8B8A8_UNORM;
    pd.color_format_count = 2;
    pd.blend[0].enabled = true;
    pd.blend[0].src_color = nrhi::BlendFactor::kSrcAlpha;
    pd.blend[0].dst_color = additive ? nrhi::BlendFactor::kOne : nrhi::BlendFactor::kInvSrcAlpha;
    pd.blend[0].color_op = nrhi::BlendOp::kAdd;
    // Alpha is what still shows through of the inked scene behind.
    pd.blend[0].src_alpha = nrhi::BlendFactor::kZero;
    pd.blend[0].dst_alpha = additive ? nrhi::BlendFactor::kOne : nrhi::BlendFactor::kInvSrcAlpha;
    pd.blend[0].alpha_op = nrhi::BlendOp::kAdd;
    pd.blend[0].write_mask = 0xF;
    pd.blend[1].enabled = false;
    pd.blend[1].write_mask = 0x0;
    pd.depth_format = nrhi::Format::kD32_FLOAT;
    pd.sample_count = samples;
    slot_ref = device_->CreateGraphicsPipeline(pd);
    return slot_ref;
  }

  void EnsureTargets(uint32_t out_width, uint32_t out_height, uint32_t display_width,
                     uint32_t display_height, uint32_t samples, double scale) {
    if (!device_ || out_width == 0 || out_height == 0) return;
    const double clamped_scale = std::clamp(scale, 0.5, 3.0);
    // Base internal resolution on the host window's physical height (or guest display height
    // if larger/headless), capped at 2160p so Emulated Xenos resolution_scale=4 (5120x2880)
    // does not exhaust VRAM while 1440p/4K PC monitors still render at true native sharpness.
    const double out_aspect = double(out_width) / double(out_height);
    const uint32_t host_h = g_host_window_height_.load(std::memory_order_relaxed);
    const uint32_t desired_base_h =
        std::clamp(std::max(display_height, host_h), 360u, 2160u);
    const uint32_t base_h =
        (out_height > desired_base_h) ? desired_base_h : out_height;
    const uint32_t base_w =
        (base_h != out_height) ? std::max(320u, uint32_t(std::lround(double(base_h) * out_aspect)))
                               : out_width;
    const uint32_t width =
        std::clamp(uint32_t(std::lround(double(base_w) * clamped_scale)), 320u, 3840u);
    const uint32_t height =
        std::clamp(uint32_t(std::lround(double(base_h) * clamped_scale)), 180u, 2160u);
    // Guard against MSAA VRAM exhaustion on 4K+ internal targets.
    const uint64_t total_samples = uint64_t(width) * uint64_t(height) * uint64_t(samples);
    if (samples > 4 && total_samples > (3840ull * 2160ull * 4ull)) {
      samples = 4;
    }
    if (width == target_w_ && height == target_h_ && samples == active_msaa_ && hdr_tex_) return;
    DestroyTargets();

    nrhi::TextureDesc hdr_td{};
    hdr_td.width = width;
    hdr_td.height = height;
    hdr_td.format = nrhi::Format::kR16G16B16A16_FLOAT;
    hdr_td.usage = nrhi::kTextureUsageRenderTarget;
    hdr_td.initial_state = nrhi::ResourceState::kCommon;
    hdr_tex_ = device_->CreateTexture(hdr_td);

    nrhi::TextureDesc edge_td{};
    edge_td.width = width;
    edge_td.height = height;
    edge_td.format = nrhi::Format::kR8G8B8A8_UNORM;
    edge_td.usage = nrhi::kTextureUsageRenderTarget;
    edge_td.initial_state = nrhi::ResourceState::kCommon;
    edge_tex_ = device_->CreateTexture(edge_td);
    blend_tex_ = device_->CreateTexture(hdr_td);

    if (samples > 1) {
      hdr_td.sample_count = samples;
      edge_td.sample_count = samples;
      hdr_msaa_tex_ = device_->CreateTexture(hdr_td);
      edge_msaa_tex_ = device_->CreateTexture(edge_td);
      blend_msaa_tex_ = device_->CreateTexture(hdr_td);
      if (!hdr_msaa_tex_ || !edge_msaa_tex_ || !blend_msaa_tex_) {
        if (hdr_msaa_tex_) device_->DestroyTexture(hdr_msaa_tex_);
        if (edge_msaa_tex_) device_->DestroyTexture(edge_msaa_tex_);
        if (blend_msaa_tex_) device_->DestroyTexture(blend_msaa_tex_);
        hdr_msaa_tex_ = edge_msaa_tex_ = blend_msaa_tex_ = nullptr;
        samples = 1;
      }
    }

    nrhi::TextureDesc depth_td{};
    depth_td.width = width;
    depth_td.height = height;
    depth_td.sample_count = samples;
    depth_td.format = nrhi::Format::kD32_FLOAT;
    depth_td.usage = nrhi::kTextureUsageDepthStencil;
    depth_td.initial_state = nrhi::ResourceState::kCommon;
    depth_tex_ = device_->CreateTexture(depth_td);

    if (hdr_tex_ && edge_tex_ && blend_tex_ && depth_tex_) {
      nrhi::TextureViewDesc v0{};
      v0.texture = hdr_tex_;
      v0.format = nrhi::Format::kR16G16B16A16_FLOAT;
      hdr_view_ = device_->CreateTextureView(v0);

      nrhi::TextureViewDesc v1{};
      v1.texture = edge_tex_;
      v1.format = nrhi::Format::kR8G8B8A8_UNORM;
      edge_view_ = device_->CreateTextureView(v1);

      v0.texture = blend_tex_;
      blend_view_ = device_->CreateTextureView(v0);

      if (edge_msaa_tex_) {
        v1.texture = edge_msaa_tex_;
        v1.dimension = nrhi::ViewDimension::k2DMS;
        edge_msaa_view_ = device_->CreateTextureView(v1);
      }

      target_w_ = width;
      target_h_ = height;
      active_msaa_ = samples;
      targets_initialized_ = false;
    }
  }

  void DestroyTargets() {
    if (!device_) return;
    if (hdr_view_) {
      device_->DestroyTextureView(hdr_view_);
      hdr_view_ = nullptr;
    }
    if (edge_view_) {
      device_->DestroyTextureView(edge_view_);
      edge_view_ = nullptr;
    }
    if (blend_view_) {
      device_->DestroyTextureView(blend_view_);
      blend_view_ = nullptr;
    }
    if (edge_msaa_view_) {
      device_->DestroyTextureView(edge_msaa_view_);
      edge_msaa_view_ = nullptr;
    }
    if (blend_msaa_tex_) {
      device_->DestroyTexture(blend_msaa_tex_);
      blend_msaa_tex_ = nullptr;
    }
    if (blend_tex_) {
      device_->DestroyTexture(blend_tex_);
      blend_tex_ = nullptr;
    }
    if (hdr_msaa_tex_) {
      device_->DestroyTexture(hdr_msaa_tex_);
      hdr_msaa_tex_ = nullptr;
    }
    if (edge_msaa_tex_) {
      device_->DestroyTexture(edge_msaa_tex_);
      edge_msaa_tex_ = nullptr;
    }
    if (hdr_tex_) {
      device_->DestroyTexture(hdr_tex_);
      hdr_tex_ = nullptr;
    }
    if (edge_tex_) {
      device_->DestroyTexture(edge_tex_);
      edge_tex_ = nullptr;
    }
    if (depth_tex_) {
      device_->DestroyTexture(depth_tex_);
      depth_tex_ = nullptr;
    }
    target_w_ = 0;
    target_h_ = 0;
    active_msaa_ = 1;
    targets_initialized_ = false;
  }

  bool UploadMeshToGpu(nrhi::Cmd* cmd, const std::vector<NativeVertex>& verts,
                       const std::vector<uint32_t>& indices, nrhi::Buffer*& vb_out,
                       nrhi::Buffer*& ib_out) {
    const uint64_t vb_bytes = uint64_t(verts.size()) * sizeof(NativeVertex);
    const uint64_t ib_bytes = uint64_t(indices.size()) * sizeof(uint32_t);
    if (!vb_bytes || !ib_bytes) return false;

    nrhi::Buffer* vb_dev = device_->CreateBuffer(
        {vb_bytes, nrhi::HeapKind::kDefault, nrhi::BufferBindClass::kVertexIndex});
    nrhi::Buffer* ib_dev = device_->CreateBuffer(
        {ib_bytes, nrhi::HeapKind::kDefault, nrhi::BufferBindClass::kVertexIndex});
    nrhi::Buffer* stage = device_->CreateBuffer(
        {vb_bytes + ib_bytes, nrhi::HeapKind::kUpload, nrhi::BufferBindClass::kCopySrc});
    if (!vb_dev || !ib_dev || !stage) {
      device_->DestroyBuffer(vb_dev);
      device_->DestroyBuffer(ib_dev);
      device_->DestroyBuffer(stage);
      return false;
    }
    if (void* p = device_->Map(stage)) {
      std::memcpy(p, verts.data(), size_t(vb_bytes));
      std::memcpy(static_cast<uint8_t*>(p) + vb_bytes, indices.data(), size_t(ib_bytes));
      device_->Unmap(stage);
    }
    cmd->CopyBufferRegion(vb_dev, 0, stage, 0, vb_bytes);
    cmd->CopyBufferRegion(ib_dev, 0, stage, vb_bytes, ib_bytes);
    transient_uploads_.push_back(stage);
    vb_out = vb_dev;
    ib_out = ib_dev;
    return true;
  }

  void SetShadowAtlasHalf(nrhi::Cmd* cmd, int half) {
    const int32_t left = half * int32_t(kShadowMapSize);
    const float size = float(kShadowMapSize);
    cmd->SetViewport(float(left), 0.0f, size, size, 0.0f, 1.0f);
    cmd->SetScissor(left, 0, left + int32_t(kShadowMapSize), int32_t(kShadowMapSize));
  }

  template <typename DrawList>
  void DrawShadowCasters(nrhi::Cmd* cmd, nrhi::Buffer* cb_buf, const DrawList& draws,
                         bool sun) {
    for (const auto& pd : draws) {
      if (!pd.casts_shadow || pd.sun_caster != sun) continue;
      const uint64_t cb_off = uint64_t(kCbStride) * (2 + pd.cb_slot);
      cmd->SetConstantBuffer(1, cb_buf, cb_off, sizeof(DrawConstants));
      cmd->SetVertexBuffer(0, pd.mesh->vb, 0, sizeof(NativeVertex),
                           uint64_t(pd.mesh->vertex_count) * sizeof(NativeVertex));
      const uint64_t ib_bytes = uint64_t(pd.mesh->index_count) * sizeof(uint32_t);
      cmd->SetIndexBuffer(pd.mesh->ib, 0, ib_bytes, true);
      cmd->DrawIndexed(pd.mesh->index_count, 0, 0);
    }
  }

  CachedGpuMesh* GetOrUploadMesh(nrhi::Cmd* cmd, const CapturedDrawItem& item) {
    MeshKey key{item.mesh.alloc_addr, item.mesh.vertex_bytes_addr, item.mesh.index_bytes_addr,
                item.prim_type,       item.start_index,            item.prim_count,
                item.base_vertex};
    auto it = mesh_cache_.find(key);
    if (it != mesh_cache_.end()) {
      return &it->second;
    }
    if (mesh_cache_.size() >= 4096) {
      for (auto& [k, m] : mesh_cache_) {
        device_->DestroyBuffer(m.vb);
        device_->DestroyBuffer(m.ib);
      }
      mesh_cache_.clear();
    }
    CachedGpuMesh entry{};
    std::vector<NativeVertex> verts;
    std::vector<uint32_t> indices;
    if (!DecodeEaMesh(item, verts, indices, entry.has_skin_attrs) ||
        !UploadMeshToGpu(cmd, verts, indices, entry.vb, entry.ib)) {
      entry.failed = true;
    } else {
      entry.vertex_count = uint32_t(verts.size());
      entry.index_count = uint32_t(indices.size());
    }
    auto [inserted, _] = mesh_cache_.emplace(key, entry);
    return &inserted->second;
  }

 private:
  nrhi::Device* device_ = nullptr;
  NativeTextureCache texture_cache_;
  nrhi::BindingLayout* scene_layout_ = nullptr;
  nrhi::BindingLayout* composite_layout_ = nullptr;
  nrhi::BindingLayout* overlay_layout_ = nullptr;
  nrhi::BindingLayout* particle_layout_ = nullptr;
  nrhi::Shader* shadow_vs_ = nullptr;
  nrhi::Shader* scene_vs_ = nullptr;
  nrhi::Shader* scene_ps_ = nullptr;
  nrhi::Shader* comp_vs_ = nullptr;
  nrhi::Shader* comp_ps_ = nullptr;
  nrhi::Shader* overlay_vs_ = nullptr;
  nrhi::Shader* overlay_ps_ = nullptr;
  nrhi::Pipeline* shadow_pipeline_ = nullptr;
  // Indexed by MSAA slot (1x, 2x, 4x, 8x), +4 culled, +8 blended with depth write.
  nrhi::Pipeline* scene_pipelines_[16]{};
  nrhi::Pipeline* alpha_pipelines_[16]{};
  nrhi::Shader* particle_vs_ = nullptr;
  nrhi::Shader* particle_ps_ = nullptr;
  nrhi::Pipeline* particle_pipelines_[16]{};  // [behind * 8 + additive * 4 + MSAA slot]
  nrhi::Pipeline* composite_pipeline_ = nullptr;
  nrhi::Pipeline* edge_pick_pipeline_ = nullptr;
  nrhi::Shader* edge_pick_ps_ = nullptr;
  nrhi::BindingLayout* edge_pick_layout_ = nullptr;
  // The frame before the display gamma ramp, at output size.
  nrhi::BindingLayout* gamma_layout_ = nullptr;
  nrhi::Shader* gamma_ps_ = nullptr;
  nrhi::Pipeline* gamma_pipeline_ = nullptr;
  nrhi::Texture* present_tex_ = nullptr;
  nrhi::TextureView* present_view_ = nullptr;
  nrhi::ResourceState present_state_ = nrhi::ResourceState::kCommon;
  std::array<nrhi::Pipeline*, 5> overlay_pipelines_{};

  nrhi::Texture* shadow_tex_ = nullptr;
  nrhi::TextureView* shadow_view_ = nullptr;
  bool shadow_initialized_ = false;
  bool logged_first_game_frame_ = false;

  nrhi::Texture* hdr_tex_ = nullptr;
  nrhi::Texture* edge_tex_ = nullptr;
  nrhi::Texture* hdr_msaa_tex_ = nullptr;
  nrhi::Texture* edge_msaa_tex_ = nullptr;
  nrhi::Texture* blend_tex_ = nullptr;
  nrhi::Texture* blend_msaa_tex_ = nullptr;
  nrhi::Texture* depth_tex_ = nullptr;
  nrhi::TextureView* hdr_view_ = nullptr;
  nrhi::TextureView* edge_view_ = nullptr;
  nrhi::TextureView* blend_view_ = nullptr;
  nrhi::TextureView* edge_msaa_view_ = nullptr;
  uint32_t target_w_ = 0;
  uint32_t target_h_ = 0;
  uint32_t active_msaa_ = 1;
  bool targets_initialized_ = false;

  nrhi::Buffer* cb_rings_[kUploadRingFrames]{};
  uint8_t* cb_mapped_[kUploadRingFrames]{};
  nrhi::Buffer* bone_rings_[kUploadRingFrames]{};
  uint8_t* bone_mapped_[kUploadRingFrames]{};
  nrhi::Buffer* overlay_vb_rings_[kUploadRingFrames]{};
  uint8_t* overlay_vb_mapped_[kUploadRingFrames]{};
  nrhi::Buffer* particle_vb_rings_[kUploadRingFrames]{};
  uint8_t* particle_vb_mapped_[kUploadRingFrames]{};
  std::vector<nrhi::Buffer*> transient_uploads_;
  std::unordered_map<MeshKey, CachedGpuMesh, MeshKeyHash> mesh_cache_;

  std::vector<NativeVertex> test_verts_;
  std::vector<uint32_t> test_indices_;
  nrhi::Buffer* test_vb_ = nullptr;
  nrhi::Buffer* test_ib_ = nullptr;

  // Screenshot readback state
  std::mutex capture_mutex_;
  bool capture_requested_ = false;
  std::string pending_capture_path_;
  bool readback_in_flight_ = false;
  uint64_t readback_submission_ = 0;
  uint32_t readback_w_ = 0;
  uint32_t readback_h_ = 0;
  uint32_t readback_pitch_ = 0;
  std::string in_flight_capture_path_;
  nrhi::Buffer* readback_buf_ = nullptr;
  uint64_t readback_bytes_ = 0;

  uint64_t native_frames_rendered_ = 0;
};

std::unique_ptr<SimpsonsNativeRenderer> g_renderer;

class NativeWindowSizeTracker final : public rex::ui::WindowListener {
 public:
  explicit NativeWindowSizeTracker(rex::ui::Window* window) : window_(window) {
    if (window_) {
      g_host_window_height_.store(window_->GetActualPhysicalHeight(), std::memory_order_relaxed);
      window_->AddListener(this);
    }
  }
  ~NativeWindowSizeTracker() override { Detach(); }
  void Detach() {
    if (window_) {
      window_->RemoveListener(this);
      window_ = nullptr;
    }
  }
  void OnResize(rex::ui::UISetupEvent&) override {
    if (window_) {
      g_host_window_height_.store(window_->GetActualPhysicalHeight(), std::memory_order_relaxed);
    }
  }
  void OnClosing(rex::ui::UIEvent&) override { Detach(); }

 private:
  rex::ui::Window* window_ = nullptr;
};

std::unique_ptr<NativeWindowSizeTracker> g_window_tracker;

}  // namespace

void Init(rex::Runtime* runtime, rex::ui::Window* window) {
  if (REXCVAR_GET(render_target_path_vulkan) != "experimental") {
    return;
  }
  if (window) {
    g_window_tracker = std::make_unique<NativeWindowSizeTracker>(window);
  }
  InitSceneCapture(runtime);
  g_renderer = std::make_unique<SimpsonsNativeRenderer>();
  rex::graphics::RegisterNativeGuestRenderer(g_renderer.get());
}

void Shutdown() {
  if (!g_renderer) {
    return;
  }
  ShutdownSceneCapture();
  rex::graphics::RegisterNativeGuestRenderer(nullptr);
  g_renderer.reset();
  g_window_tracker.reset();
}

}  // namespace simpsons::native
