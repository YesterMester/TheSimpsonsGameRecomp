#pragma once
/**
 * @file        native/scene_capture.h
 * @brief       RenderWare 3.7 scene capture above PM4 for The Simpsons Game
 *
 * Captures RenderWare camera state, EA 0x3C43A23D mesh submissions, EA 0xEA2F
 * texture headers, and live animated skinning bone palettes (sub_826FE7C8) on
 * the game thread into a double-buffered NativeFrameScene consumed by the
 * render thread's nrhi pipeline.
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include "texture_cache.h"

namespace rex {
class Runtime;
}

namespace simpsons::native {

struct CapturedCamera {
  bool valid = false;
  std::array<float, 16> world_ltm{};  // Row-major RwMatrix LTM of the RwCamera's RwFrame
  float view_window_x = 0.5f;
  float view_window_y = 0.28125f;
  float near_plane = 0.1f;
  float far_plane = 2000.0f;
  uint32_t raster_width = 1280;
  uint32_t raster_height = 720;
};

struct CapturedMeshAlloc {
  uint32_t alloc_addr = 0;
  uint32_t vertex_bytes_addr = 0;
  uint32_t vertex_byte_size = 0;
  uint32_t vertex_stride = 0;
  uint32_t decl_addr = 0;
  uint32_t decl_count = 0;
  uint32_t index_bytes_addr = 0;
  uint32_t index_byte_size = 0;
  uint32_t index_format = 0;
};

struct CapturedDrawItem {
  CapturedMeshAlloc mesh;
  CapturedTextureInfo albedo_tex;
  CapturedTextureInfo detail_tex;
  // The detail layer's pixel shader constants: c47, c49.w, c46 and c45.
  float detail_params[4] = {0.0f, 0.0f, 0.0f, 0.0f};    // xy=uv scale, z=intensity
  float detail_contrast[4] = {2.0f, 2.0f, 2.0f, 0.0f};  // rgb=contrast, w=projection
  float detail_bias[4] = {0.5f, 0.5f, 0.5f, 0.0f};      // rgb=bias
  // Bump-mapped toon materials (the ground shader): pixel shader c44-c47 and the
  // specular power c50.x. detail_tex holds the normal map for these.
  bool bump_toon = false;
  // Characters (4BF67242D1BAAD3B) reuse the toon arrays for their rim shading:
  // toon_light = c32 (key light), toon_bands = c33, toon_params = (c40.y,
  // c40.z, unused, c39.w), toon_spec = c47.
  bool character_rim = false;
  float toon_light[4] = {};   // c44: xyz light vector, w > 0.5 = use the sun
  float toon_bands[4] = {};   // c45: xyz band thresholds, w = band step
  float toon_params[4] = {};  // c46: y = band scale, z = specular cut, w = spec scale
  float toon_spec[4] = {};    // c47.x = specular mask, c47.y = shadowed, z = c50.x
  std::array<float, 16> world{};  // Row-major 4x4 affine world matrix
  float base_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  float alpha_cutout = 0.0f;
  uint32_t object_id = 0;  // Ink id: the game's c40.x or c49.z, doubled
  uint32_t prim_type = 4;  // 4 = triangle list, 5 = triangle fan, 6 = triangle strip
  int32_t base_vertex = 0;
  uint32_t start_index = 0;
  uint32_t prim_count = 0;
  uint32_t bone_offset = 0;  // Index into NativeFrameScene::bones
  uint32_t bone_count = 0;   // 0 = static mesh, 1..64 = GPU-skinned
  // Blended morph target offsets (faces), four vertices per bones entry.
  uint32_t morph_offset = 0;
  uint32_t morph_vertices = 0;
  bool skinned = false;
  bool is_transparent = false;
  // Shop glass (pixel shader 1A994434D48A5E92): texture colour without lighting.
  bool glass = false;
  bool cull_back = false;  // The game's back-face culling for this draw
  bool depth_write = false;  // RB_DEPTHCONTROL z write, honoured for blended draws
  bool ink_id_at_replay = false;  // Recorded draw whose c40 id is set before replay
  bool casts_shadow = true;
  // Drawn only into the sun shadow map (the game's sub_82706378 caster pass).
  bool shadow_only = false;
  uint64_t pixel_shader = 0;  // XXH3 of the game's pixel shader microcode
  bool receives_shadow = true;
  int32_t facing_band = -1;  // The N.L band: 1 on, 0 off, -1 unknown
  float gloss[4] = {};  // D477 specular: x = scale c47.x, y = power c50.x, z = c40.z
  bool sky_clouds = false;  // 49EB sky: two scrolling cloud layers over the base
  CapturedTextureInfo cloud_tex[2];  // Sky cloud layers, or the water's tf0 and tf1
  // D7A9 water: two scrolling layers. Per layer pair xy = layer 0, zw = layer 1.
  bool water = false;
  float water_params[4] = {};       // PS c42: mode, layer alpha scales, gain
  float water_scale[4] = {};        // VS c46: uv0 scale
  float water_scroll[4] = {};       // VS c47: UV scroll per clock unit
  float water_wobble[4] = {};       // VS c45: wobble amplitude
  float water_wobble_rate[4] = {};  // VS c43: wobble cycles per clock unit
  float water_uv[4] = {};           // UV offsets at this frame
  // 7592 liquid chocolate: the water's layers (its PS c44 in water_params), lit
  // through a normal map on tf2.
  bool liquid_lit = false;
  CapturedTextureInfo liquid_normal_tex;
  float liquid_light[4] = {};    // PS c42: light vector, w > 0.5 = use the sun
  float liquid_shading[4] = {};  // PS c43: normal z scale, normal uv scale, N.V gain, spec
  float liquid_spec_power = 0.0f;  // PS c50.x
  float cloud_speed[4] = {};  // UV scroll per clock unit (VS c46): xy near, zw far
  float cloud_uv[4] = {};     // UV offsets of the cloud layers at this frame
};

struct CapturedLighting {
  bool has_clear_color = false;
  float clear_color[4] = {0.36f, 0.69f, 0.96f, 1.0f};
  // World-space direction to the light, from the world pixel shaders' c36.
  bool has_light_dir = false;
  float light_dir[3] = {0.0f, 1.0f, 0.0f};
  // The game's shadow map projections (caster VS c0-c3, rows dotted with the
  // world position): the top-down character map and the sun map for props.
  bool has_topdown_shadow = false;
  float topdown_shadow[16] = {};
  bool has_sun_shadow = false;
  float sun_shadow[16] = {};
};

struct CapturedOverlay2DVertex {
  float x = 0.0f;
  float y = 0.0f;
  float u = 0.0f;
  float v = 0.0f;
  float r = 1.0f;
  float g = 1.0f;
  float b = 1.0f;
  float a = 1.0f;
};
static_assert(sizeof(CapturedOverlay2DVertex) == 32);

enum class OverlayBlendMode : uint8_t {
  kAlpha = 0,        // SrcAlpha / InvSrcAlpha
  kAdditive = 1,     // SrcAlpha / One
  kAdditiveOne = 2,  // One / One
  kPremulAlpha = 3,  // One / InvSrcAlpha
  kOpaque = 4,       // Blend disabled (One / Zero)
};

struct CapturedOverlay2DBatch {
  CapturedTextureInfo tex;
  OverlayBlendMode blend_mode = OverlayBlendMode::kAlpha;
  float raster_width = 1280.0f;
  float raster_height = 720.0f;
  uint32_t first_vertex = 0;
  uint32_t vertex_count = 0;
};

// One corner of a game particle, in RenderWare view space (before projection).
struct CapturedParticleVertex {
  float view[3] = {};
  float u = 0.0f;
  float v = 0.0f;
  float r = 1.0f;
  float g = 1.0f;
  float b = 1.0f;
  float a = 1.0f;
  float pad = 0.0f;
};
static_assert(sizeof(CapturedParticleVertex) == 40);

struct CapturedParticleBatch {
  CapturedTextureInfo tex;
  bool additive = true;  // RB_BLENDCONTROL dest = one; otherwise inverse source alpha
  // Draw only where the particle is behind scene depth (soft-occlusion emitters).
  bool behind_geometry = false;
  // view holds the game's clip x, y and w; the renderer divides x and y by its
  // projection scale, so the strip lands where the game draws it.
  bool clip_space = false;
  uint32_t first_vertex = 0;
  uint32_t vertex_count = 0;
};

struct NativeFrameScene {
  uint64_t sequence = 0;
  CapturedCamera camera;
  CapturedLighting lighting;
  std::vector<CapturedDrawItem> draws;
  std::vector<std::array<float, 16>> bones;  // Flat array of row-major 4x4 bone matrices
  std::vector<CapturedOverlay2DBatch> overlay_batches;
  std::vector<CapturedOverlay2DVertex> overlay_vertices;
  std::vector<CapturedParticleBatch> particle_batches;
  std::vector<CapturedParticleVertex> particle_vertices;
};

// Set once before the game starts, if the experimental renderer is chosen.
// Otherwise every hook below goes straight to the game's own function.
inline std::atomic<bool> g_scene_capture_enabled{false};
inline bool SceneCaptureEnabled() {
  return g_scene_capture_enabled.load(std::memory_order_relaxed);
}

void InitSceneCapture(rex::Runtime* runtime);
void ShutdownSceneCapture();

// Invoked from D3DDevice_SetTexture (sub_824408E0), D3DDevice_DrawIndexedVertices
// (sub_8244D360), and D3DDevice_Clear (sub_824529C0) so each RenderWare submesh
// captures its exact bound Xenos texture, material render state, and episode sky clear.
void RecordBoundTexture(const uint8_t* base, uint32_t sampler, uint32_t d3d_tex_addr);
void RecordIndexedDrawInActiveScope(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                                    uint32_t prim_type, int32_t base_vertex, uint32_t start_index,
                                    uint32_t prim_count);
void RecordNonIndexedDraw(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                          uint32_t prim_type, uint32_t start_vertex, uint32_t vertex_count);
void RecordBeginVertices(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                         uint32_t prim_type, uint32_t vertex_count, uint32_t stride);
void RecordClearColor(const uint8_t* base, uint32_t rect_count, uint32_t color_ptr);
// Reads the light direction from a pixel shader constant upload (sub_8245EC68
// arguments: dirty group mask, first register, constant shadow address).
void RecordPixelShaderConstants(const uint8_t* base, uint64_t dirty_groups,
                                uint32_t first_register, uint32_t shadow);

// Publishes the completed scene at D3DDevice_Swap, on the thread that records
// the frame's draws, so the GPU thread never reads a partial frame.
void PublishCapturedScene();

// Static command buffers: draws captured between Begin and End belong to `cmdbuf`
// and are appended to the frame each time the game replays that buffer.
void BeginCommandBufferCapture(uint32_t cmdbuf);
void EndCommandBufferCapture();
void ReplayCommandBufferCapture(const uint8_t* base, uint32_t device, uint32_t cmdbuf);

// Copies the most recently published complete scene into `out`. Returns true if
// a non-empty valid scene is available.
bool ConsumeCapturedScene(NativeFrameScene& out);

// Returns the guest memory base pointers registered by InitSceneCapture.
const uint8_t* GetGuestMemBase();
const uint8_t* GetPhysicalMemBase();
bool IsGuestRangeReadable(uint32_t addr, uint32_t size);

}  // namespace simpsons::native
