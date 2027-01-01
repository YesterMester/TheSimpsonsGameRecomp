/**
 * @file        native/scene_capture.cpp
 * @brief       RenderWare 3.7 scene capture above PM4 for The Simpsons Game
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

#include "scene_capture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <rex/graphics/native_guest_renderer.h>
#include <rex/hash.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "particle_shader.h"

// EA Xbox 360 mesh draw & skinning palette entry points:
//  - sub_82701220: primary static/material/alpha mesh draw
//  - sub_82700318: skinned character mesh draw
//  - sub_82701448: secondary/variant mesh draw
//  - sub_82701638: special/effect mesh draw
//  - sub_826FE7C8: skinning bone matrix palette builder (returns ptr to 64-byte matrices)
REX_EXTERN(__imp__sub_826FF4C8);
REX_EXTERN(sub_826FF4C8);
REX_EXTERN(__imp__sub_82701220);
REX_EXTERN(__imp__sub_82706378);
REX_EXTERN(sub_82706378);
REX_EXTERN(sub_82701220);
REX_EXTERN(__imp__sub_82700318);
REX_EXTERN(sub_82700318);
REX_EXTERN(__imp__sub_82701448);
REX_EXTERN(sub_82701448);
REX_EXTERN(__imp__sub_82701638);
REX_EXTERN(sub_82701638);
REX_EXTERN(__imp__sub_826FE7C8);
REX_EXTERN(sub_826FE7C8);
REX_EXTERN(__imp__sub_824544F0);
REX_EXTERN(sub_824544F0);
REX_EXTERN(__imp__sub_826F4D08);
REX_EXTERN(sub_826F4D08);
REX_EXTERN(__imp__sub_826F4F58);
REX_EXTERN(sub_826F4F58);
REX_EXTERN(__imp__sub_8245C7A0);
REX_EXTERN(sub_8245C7A0);

// freecam.cpp: the photo mode pauses the level with the game's own pause.
bool FreecamWorldFrozen();

namespace simpsons::native {

namespace {

// RenderWare 3.7.0.2 core & D3D9 driver globals and struct offsets
// (verified against rwsrc-v3.7.0.2 and the recompiled game):
constexpr uint32_t kCameraManagerAddr = 0x82D08B10;
constexpr uint32_t kMgrCamera0Offset = 20;
constexpr uint32_t kMgrViewportCountOffset = 300;
[[maybe_unused]] constexpr uint32_t kRwCurCameraAddr = 0x82E3DD60;          // dgGGlobals.curCamera
[[maybe_unused]] constexpr uint32_t kRwD3D9ViewTransformAddr = 0x82D0CA70;  // _RwD3D9D3D9ViewTransform
[[maybe_unused]] constexpr uint32_t kRwD3D9ProjTransformAddr = 0x82CD1AB0;  // _RwD3D9D3D9ProjTransform
// RwCamera (core/src/bacamera.h):
constexpr uint32_t kCameraFrameOffset = 4;                  // object.object.parent (RwFrame*)
constexpr uint32_t kCameraRasterOffset = 96;                // frameBuffer (RwRaster*)
constexpr uint32_t kCameraViewWinXOffset = 104;             // viewWindow.x
constexpr uint32_t kCameraViewWinYOffset = 108;             // viewWindow.y
constexpr uint32_t kCameraNearPlaneOffset = 128;            // nearPlane
constexpr uint32_t kCameraFarPlaneOffset = 132;             // farPlane
// RwRaster (core/src/baraster.h):
constexpr uint32_t kRasterWidthOffset = 12;                 // width
constexpr uint32_t kRasterHeightOffset = 16;                // height
// RwFrame (core/src/baframe.h):
constexpr uint32_t kFrameModellingOffset = 16;              // modelling (RwMatrix)
constexpr uint32_t kFrameLtmOffset = 80;                    // ltm (RwMatrix)
// RpAtomic / RpGeometry / RpMaterial (world/baclump.h, bageomet.h, bamateri.h):
constexpr uint32_t kAtomicFrameOffset = 4;                  // object.object.parent (RwFrame*)
constexpr uint32_t kAtomicGeometryOffset = 24;              // geometry (RpGeometry*)
constexpr uint32_t kGeometryMaterialsOffset = 36;           // matList.materials (+36 on Xbox 360)
constexpr uint32_t kMaterialTextureOffset = 0;              // texture (RwTexture*)

// EA RenderWare material plugin offset global (lis r20,-32041 + lwz -10220(r20)).
constexpr uint32_t kEaMaterialPluginOffsetAddr = 0x82D6D814;
// Clock/pause menu active flag (1 while pause/frontend menu is open over gameplay).
constexpr uint32_t kClockPausedAddr = 0x82D572DC;
// EA shader parameter holding the bump toon light vector (pixel shader c44).
constexpr uint32_t kToonLightParam = 0xF98BC5D7;

constexpr size_t kMaxCapturedDrawsPerFrame = 4096;
constexpr size_t kMaxCapturedBonesPerFrame = 16384;
constexpr size_t kMaxOverlayVerticesPerFrame = 32768;
constexpr size_t kMaxOverlayBatchesPerFrame = 512;
constexpr uint32_t kMaxSamplers = 16;
// _RwD3D9StateCache (RenderWare 3.7.0.2 d3d9rendst.c:90-132):
// stage[0].curTexRaster is at +72 (used by rxD3D9Im2DRenderFlush sub_82408CC0).
constexpr uint32_t kRwD3D9StateCacheAddr = 0x82D0E3B0;
constexpr uint32_t kRwStateStage0RasterOffset = 72;
// Return addresses inside RwD3D9DrawPrimitive (sub_823F4B60) and
// RwD3D9DrawIndexedPrimitive (sub_823F49D0) where they call DrawVertices / DrawIndexedVertices.
constexpr uint32_t kIm2DDrawCaller = 0x823F4C00;
constexpr uint32_t kIm2DIndexedDrawCaller = 0x823F4A78;
// sub_82772CA8 draws particles from here, before it fills their records.
constexpr uint32_t kParticleDrawCaller = 0x82773394;
constexpr size_t kMaxParticleVerticesPerFrame = 32768;
constexpr uint32_t kParticleRecordBytes = 64;
// sub_82751E38 hands out vertex memory and draws from here before the game fills it.
constexpr uint32_t kStripDrawCaller = 0x82751E7C;
// Glow strips, such as the light beam over a collectible (VS 458F2C9A0EEB7567).
constexpr uint64_t kGlowStripShader = 0x1E3D21E625E808ADull;
constexpr uint32_t kStripVertexBytes = 32;

struct LastSkinPalette {
  uint32_t atomic = 0;
  uint32_t bone_count = 0;
  uint32_t palette_addr = 0;
};

struct ActiveMeshScope {
  bool active = false;
  bool skinned = false;
  bool force_transparent = false;
  uint32_t mesh_section = 0;
  uint32_t atomic = 0;
  uint32_t total_submeshes = 0;
  uint32_t submesh_array = 0;
  uint32_t section_bone_count = 0;
  uint32_t mat_list = 0;
  CapturedMeshAlloc alloc{};
  std::array<float, 16> world{};
  uint32_t shared_bone_offset = 0;
  uint32_t shared_bone_count = 0;
  bool shared_bones_uploaded = false;
  uint32_t recorded_draws = 0;
  bool shadow_caster = false;
};

thread_local LastSkinPalette t_last_skin_palette{};
thread_local std::array<CapturedTextureInfo, kMaxSamplers> t_bound_textures{};
thread_local ActiveMeshScope t_active_scope{};
// Command buffer the game is recording on this thread (0 when not recording).
thread_local uint32_t t_recording_cmdbuf = 0;

rex::Runtime* g_runtime = nullptr;
std::atomic<bool> g_capture_ready{false};
std::mutex g_scene_mutex;
NativeFrameScene g_accumulating;
NativeFrameScene g_published;
uint64_t g_sequence = 0;
uint32_t g_empty_publish_streak = 0;
// Last valid light direction. The game uploads it only when it changes.
bool g_has_light_dir = false;
std::array<float, 3> g_light_dir{};

struct PendingParticleDraw {
  uint32_t records_phys = 0;
  uint32_t particle_count = 0;
  ParticleShaderConstants constants;
  CapturedTextureInfo tex;
  bool additive = true;
};
// Particle draws of the frame being built; their records are read at publish.
std::vector<PendingParticleDraw> g_pending_particles;

struct PendingStripDraw {
  uint32_t vertices_phys = 0;
  uint32_t vertex_count = 0;
  float color[4] = {};  // VS c4: colour, and the scale of each vertex's alpha
  float to_clip[4][4] = {};  // VS c0-c3: clip = x c0 + y c1 + z c2 + c3
  CapturedTextureInfo tex;
  bool additive = true;
};
// Glow strip draws of the frame being built; their vertices are read at publish.
std::vector<PendingStripDraw> g_pending_strips;
// Draws recorded into static command buffers at load time, keyed by buffer handle.
// The game replays these every frame (sky, distant scenery) without re-drawing.
std::unordered_map<uint32_t, std::vector<CapturedDrawItem>> g_cmdbuf_draws;
std::unordered_set<uint32_t> g_cmdbufs_replayed_this_frame;

bool IsFinite(float v) {
  return std::isfinite(v) && std::fabs(v) < 1e7f;
}

bool LoadRwMatrix(const uint8_t* base, uint32_t addr, std::array<float, 16>& out) {
  if (!IsGuestRangeReadable(addr, 64)) {
    return false;
  }
  const float rx = LoadGuestFloat(base, addr + 0);
  const float ry = LoadGuestFloat(base, addr + 4);
  const float rz = LoadGuestFloat(base, addr + 8);
  const float ux = LoadGuestFloat(base, addr + 16);
  const float uy = LoadGuestFloat(base, addr + 20);
  const float uz = LoadGuestFloat(base, addr + 24);
  const float ax = LoadGuestFloat(base, addr + 32);
  const float ay = LoadGuestFloat(base, addr + 36);
  const float az = LoadGuestFloat(base, addr + 40);
  const float px = LoadGuestFloat(base, addr + 48);
  const float py = LoadGuestFloat(base, addr + 52);
  const float pz = LoadGuestFloat(base, addr + 56);
  if (!IsFinite(rx) || !IsFinite(ry) || !IsFinite(rz) || !IsFinite(ux) || !IsFinite(uy) ||
      !IsFinite(uz) || !IsFinite(ax) || !IsFinite(ay) || !IsFinite(az) || !IsFinite(px) ||
      !IsFinite(py) || !IsFinite(pz)) {
    return false;
  }
  const float basis_len_sq = rx * rx + ry * ry + rz * rz + uy * uy + az * az;
  if (basis_len_sq < 1e-6f) {
    return false;
  }
  out = {rx, ry, rz, 0.0f, ux, uy, uz, 0.0f, ax, ay, az, 0.0f, px, py, pz, 1.0f};
  return true;
}

bool LoadBoneMatrix4x4(const uint8_t* base, uint32_t addr, std::array<float, 16>& out) {
  if (!IsGuestRangeReadable(addr, 64)) {
    return false;
  }
  for (uint32_t i = 0; i < 16; ++i) {
    const float v = LoadGuestFloat(base, addr + i * 4);
    if (!IsFinite(v)) {
      return false;
    }
    out[i] = v;
  }
  return true;
}

bool CaptureTextureFromFetchDwords(const std::array<uint32_t, 6>& raw_fetch, uint32_t tag_addr,
                                   uint32_t known_alloc, bool already_physical,
                                   CapturedTextureInfo& tex_out) {
  std::array<uint32_t, 6> fetch = raw_fetch;
  if (!already_physical) {
    auto to_physical = [](uint32_t word) -> uint32_t {
      return (word & 0x1FFFFFFFu) + (((word >> 20) + 512u) & 0x1000u);
    };
    fetch[1] = (to_physical(fetch[1]) & ~4095u) | (fetch[1] & 4095u);
    fetch[5] = (to_physical(fetch[5]) & ~4095u) | (fetch[5] & 4095u);
  }

  const uint32_t dim = (fetch[5] >> 9) & 3u;
  if (dim != 1u) {
    return false;
  }
  const uint32_t w = (fetch[2] & 8191u) + 1u;
  const uint32_t h = ((fetch[2] >> 13) & 8191u) + 1u;
  const uint32_t phys = fetch[1] & ~4095u;
  if (w == 0 || w > 4096 || h == 0 || h > 4096 || phys == 0 || phys >= 0x20000000u) {
    return false;
  }

  uint32_t alloc = known_alloc;
  if (alloc == 0) {
    const uint64_t aw = (uint64_t(w) + 127ull) & ~127ull;
    const uint64_t ah = (uint64_t(h) + 127ull) & ~127ull;
    alloc = uint32_t(std::min<uint64_t>(aw * ah * 8ull, 32ull << 20));
  }

  tex_out.valid = true;
  tex_out.is_physical = true;
  tex_out.raster_addr = tag_addr;
  tex_out.pixels_addr = phys;
  tex_out.allocation_bytes = alloc;
  tex_out.width = w;
  tex_out.height = h;
  tex_out.fetch = fetch;
  return true;
}

bool CaptureTextureFromDeviceSlot(const uint8_t* base, uint32_t device_addr, uint32_t slot,
                                  CapturedTextureInfo& tex_out) {
  if (!device_addr || slot >= 32) {
    return false;
  }
  // Matches native_gpu_state::PlanStateAt (register 0x4800):
  // device + 1152 + slot * 24 holds the live 6-dword physical Xenos fetch constant
  // directly (even when EA's shader binder bypasses device + 12536 + slot * 4).
  const uint32_t fetch_addr = device_addr + 1152u + slot * 24u;
  if (!IsGuestRangeReadable(fetch_addr, 24)) {
    return false;
  }
  std::array<uint32_t, 6> fetch{};
  for (uint32_t i = 0; i < 6; ++i) {
    fetch[i] = LoadGuestU32(base, fetch_addr + i * 4);
  }
  // Xenos fetch constant type (bits 0..1 of dword 0): 2 = kTexture.
  if ((fetch[0] & 3u) != 2u) {
    return false;
  }
  return CaptureTextureFromFetchDwords(fetch, fetch_addr, 0, true, tex_out);
}

bool CaptureTextureFromD3DBase(const uint8_t* base, uint32_t d3d_tex_addr,
                               CapturedTextureInfo& tex_out) {
  if (!d3d_tex_addr || !IsGuestRangeReadable(d3d_tex_addr, 52)) {
    return false;
  }
  std::array<uint32_t, 6> fetch{};
  for (uint32_t i = 0; i < 6; ++i) {
    fetch[i] = LoadGuestU32(base, d3d_tex_addr + 28 + i * 4);
  }
  uint32_t alloc = 0;
  const uint32_t w = (fetch[2] & 8191u) + 1u;
  const uint32_t h = ((fetch[2] >> 13) & 8191u) + 1u;
  if (d3d_tex_addr >= 84 && IsGuestRangeReadable(d3d_tex_addr - 84, 84)) {
    const uint32_t rw_w = LoadGuestU32(base, d3d_tex_addr - 84 + 12);
    const uint32_t rw_h = LoadGuestU32(base, d3d_tex_addr - 84 + 16);
    const uint32_t rw_alloc = LoadGuestU32(base, d3d_tex_addr - 84 + 68);
    if (rw_w == w && rw_h == h && rw_alloc > 0 && rw_alloc <= (32u << 20)) {
      alloc = rw_alloc;
    }
  }
  return CaptureTextureFromFetchDwords(fetch, d3d_tex_addr, alloc, false, tex_out);
}

bool CaptureEaShaderBlockMaterial(const uint8_t* base, uint32_t mesh_section, uint32_t shader_idx,
                                  CapturedDrawItem& item) {
  if (!mesh_section || !IsGuestRangeReadable(mesh_section, 56)) {
    return false;
  }
  const uint32_t param_table = LoadGuestU32(base, mesh_section + 52);
  if (!param_table || !IsGuestRangeReadable(param_table, 16)) {
    return false;
  }
  const uint32_t table_count = LoadGuestU32(base, param_table + 0);
  if (shader_idx >= table_count || table_count > 1024) {
    return false;
  }
  const uint32_t slot_addr = param_table + (shader_idx + 3u) * 4u;
  if (!IsGuestRangeReadable(slot_addr, 4)) {
    return false;
  }
  const uint32_t shader_blk = LoadGuestU32(base, slot_addr);
  if (!shader_blk || !IsGuestRangeReadable(shader_blk, 24)) {
    return false;
  }
  const uint32_t flags = LoadGuestU32(base, shader_blk + 12);
  const uint32_t params_arr = LoadGuestU32(base, shader_blk + 20);
  if (!params_arr) {
    return false;
  }

  auto try_param_index = [&](uint32_t p_idx, CapturedTextureInfo& out_tex) -> bool {
    const uint32_t entry = params_arr + p_idx * 12u;
    if (!IsGuestRangeReadable(entry, 12)) {
      return false;
    }
    // sub_82831A38: low byte == 1 identifies a texture parameter; *(entry[8] + 4) is D3DBaseTexture*.
    if ((LoadGuestU32(base, entry + 0) & 0xFFu) != 1u) {
      return false;
    }
    const uint32_t holder = LoadGuestU32(base, entry + 8);
    if (!holder || !IsGuestRangeReadable(holder, 8)) {
      return false;
    }
    const uint32_t tex_ptr = LoadGuestU32(base, holder + 4);
    if (!tex_ptr) {
      return false;
    }
    CapturedTextureInfo cand{};
    if (CaptureTextureFromD3DBase(base, tex_ptr, cand) ||
        CaptureTextureFromD3DBase(base, tex_ptr + 84u, cand)) {
      if (cand.width >= 16 && cand.height >= 16 && !(cand.width == 64 && cand.height == 8)) {
        const uint32_t fmt = cand.fetch[1] & 63u;
        if (fmt != 54u && fmt != 55u) {
          out_tex = cand;
          return true;
        }
      }
    }
    return false;
  };

  // Primary diffuse texture parameter index from sub_82706130 / sub_827017A8: (flags >> 5) & 0x1F.
  const uint32_t diffuse_idx = (flags >> 5) & 0x1Fu;
  const uint32_t param_count = (flags >> 10) & 0x1Fu;

  bool found_albedo = false;
  uint32_t albedo_param_idx = 0xFFFFFFFFu;
  if (diffuse_idx < 31u && try_param_index(diffuse_idx, item.albedo_tex)) {
    found_albedo = true;
    albedo_param_idx = diffuse_idx;
  } else {
    for (uint32_t i = 0; i < param_count; ++i) {
      if (i == diffuse_idx) continue;
      if (try_param_index(i, item.albedo_tex)) {
        found_albedo = true;
        albedo_param_idx = i;
        break;
      }
    }
  }

  // EA shader blocks append D3D render-state pairs at indices [param_count .. total_count-1]
  // (applied in sub_82700B40). Transparent-pass glass shaders (e.g. Ye Olde Chocolate Shoppe)
  // carry rs[6]==0, rs[9]==1, rs[10]==0.
  const uint32_t total_entries = LoadGuestU32(base, shader_blk + 4);
  if (t_active_scope.force_transparent && total_entries > param_count && total_entries <= 32u) {
    uint32_t rs6 = 0xFFFFFFFFu, rs9 = 0xFFFFFFFFu, rs10 = 0xFFFFFFFFu;
    for (uint32_t k = param_count; k < total_entries; ++k) {
      const uint32_t entry = params_arr + k * 12u;
      if (!IsGuestRangeReadable(entry, 12)) continue;
      const uint32_t w2 = LoadGuestU32(base, entry + 8);
      if (!w2 || !IsGuestRangeReadable(w2, 8)) continue;
      const uint32_t rs_id = LoadGuestU32(base, w2 + 0);
      const uint32_t rs_val = LoadGuestU32(base, w2 + 4);
      if (rs_id == 6u) rs6 = rs_val;
      if (rs_id == 9u) rs9 = rs_val;
      if (rs_id == 10u) rs10 = rs_val;
    }
    if (!item.glass) {
      item.glass = rs6 == 0u && rs9 == 1u && rs10 == 0u;
    }
  }

  // EA detail layer parameters, verified against the GPU constants of the
  // detail pixel shader (E170B95B0BC27F3C):
  //   0xC0852CFE = c47: [uv_scale_u, uv_scale_v, 1, 0]
  //   0x72EAB412 = c46: [contrast_r, contrast_g, contrast_b, world_projection]
  //   0x73EAB412 = c45: [bias_r, bias_g, bias_b, 0]
  //   Texture at slot 23 (paired with toon ramp LUT at slot 22 and base albedo at slot 21).
  bool has_detail_params = false;
  bool has_toon_light = false;
  CapturedTextureInfo detail_slot23{};
  CapturedTextureInfo detail_fallback{};
  for (uint32_t i = 0; i < param_count && i < 24u; ++i) {
    const uint32_t entry = params_arr + i * 12u;
    if (!IsGuestRangeReadable(entry, 12)) continue;
    const uint32_t w0 = LoadGuestU32(base, entry + 0);
    const uint32_t w1 = LoadGuestU32(base, entry + 4);
    const uint32_t w2 = LoadGuestU32(base, entry + 8);
    const uint32_t ptype = w0 & 0xFFu;
    const uint32_t pslot = (w0 >> 16) & 0x3Fu;
    if (ptype == 1u && (pslot == 25u || pslot == 26u)) {
      try_param_index(i, item.cloud_tex[pslot - 25u]);
    } else if (ptype == 1u && i != albedo_param_idx) {
      CapturedTextureInfo cand{};
      if (try_param_index(i, cand)) {
        if (pslot == 23u) {
          detail_slot23 = cand;
        } else if (!detail_fallback.valid && pslot != 22u && (cand.width > 64 || cand.height > 64)) {
          detail_fallback = cand;
        }
      }
    } else if (ptype == 5u && w1 == kToonLightParam) {
      has_toon_light = true;
    } else if (ptype == 5u && w2 && IsGuestRangeReadable(w2, 16)) {
      if (w1 == 0xC0852CFEu) {
        const float f0 = LoadGuestFloat(base, w2 + 0);
        const float f1 = LoadGuestFloat(base, w2 + 4);
        const float f3 = LoadGuestFloat(base, w2 + 12);
        // c47.z is E170's cast-shadow switch, not the detail strength (c49.w,
        // read at draw time), so a zero there still has a detail layer.
        if (IsFinite(f0) && IsFinite(f1) && IsFinite(f3) && std::fabs(f0) > 1e-4f &&
            std::fabs(f1) > 1e-4f) {
          item.detail_params[0] = f0;
          item.detail_params[1] = f1;
          item.detail_params[2] = 1.0f;
          item.detail_params[3] = f3;
          has_detail_params = true;
        }
      } else if (w1 == 0x72EAB412u) {
        for (int c = 0; c < 4; ++c) {
          const float v = LoadGuestFloat(base, w2 + uint32_t(c * 4));
          if (IsFinite(v)) item.detail_contrast[c] = v;
        }
      } else if (w1 == 0x73EAB412u) {
        for (int c = 0; c < 4; ++c) {
          const float v = LoadGuestFloat(base, w2 + uint32_t(c * 4));
          if (IsFinite(v)) item.detail_bias[c] = v;
        }
      }
    }
  }
  if (has_detail_params) {
    if (detail_slot23.valid) {
      item.detail_tex = detail_slot23;
    } else if (detail_fallback.valid) {
      item.detail_tex = detail_fallback;
    } else {
      item.detail_params[2] = 0.0f;
    }
  } else if (has_toon_light && detail_slot23.valid && !item.skinned) {
    item.bump_toon = true;
    item.detail_tex = detail_slot23;
  }

  return found_albedo;
}

// The detail intensity (pixel shader c49.w) is not in the EA parameter block,
// so read it from the device's pixel constant shadow, which holds this draw's.
void CaptureDetailIntensity(const uint8_t* base, uint32_t device,
                            CapturedDrawItem& item) {
  constexpr uint32_t kPixelConstantShadowOffset = 0x1780;
  constexpr uint32_t kDetailIntensityConstant = 49;
  if (item.detail_params[2] <= 0.0f) {
    return;
  }
  const uint32_t addr =
      device + kPixelConstantShadowOffset + kDetailIntensityConstant * 16;
  if (!IsGuestRangeReadable(addr, 16)) {
    item.detail_params[2] = 0.0f;
    return;
  }
  const float intensity = LoadGuestFloat(base, addr + 12);
  item.detail_params[2] = IsFinite(intensity) && intensity > 0.0f ? intensity : 0.0f;
}

bool LoadPixelConstant(const uint8_t* base, uint32_t device, uint32_t reg,
                       float out[4]) {
  constexpr uint32_t kPixelConstantShadowOffset = 0x1780;
  const uint32_t addr = device + kPixelConstantShadowOffset + reg * 16;
  if (!IsGuestRangeReadable(addr, 16)) {
    return false;
  }
  for (uint32_t c = 0; c < 4; ++c) {
    out[c] = LoadGuestFloat(base, addr + c * 4);
    if (!IsFinite(out[c])) return false;
  }
  return true;
}

// The glass pixel shader's opacity is c40.w * texture alpha * vertex alpha.
void CaptureGlassOpacity(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  constexpr uint32_t kGlassOpacityConstant = 40;
  float opacity[4] = {};
  if (!item.glass || !LoadPixelConstant(base, device, kGlassOpacityConstant, opacity)) {
    return;
  }
  if (IsFinite(opacity[3]) && opacity[3] > 0.0f) {
    item.base_color[3] = std::min(opacity[3], 1.0f);
  }
}

// c49.z can be a half (22.5), so the id is stored doubled.
bool InkIdFromConstant(float id, uint32_t& out) {
  if (!(id >= 0.0f && id < 65536.0f)) {
    return false;
  }
  out = uint32_t(id * 2.0f + 0.5f);
  return true;
}

// The game's G-buffer id, which its edge search compares: c49.z when set, else
// c40.x. Many meshes share one id, so the game draws no ink between them.
// Static command buffers do not record c40: the game sets it before each run,
// so a recorded draw without an id takes it at replay (ink_id_at_replay).
void CaptureInkId(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  float object[4] = {};
  float group[4] = {};
  if (!LoadPixelConstant(base, device, 40, object) ||
      !LoadPixelConstant(base, device, 49, group)) {
    return;
  }
  const float id = group[2] != 0.0f ? group[2] : object[0];
  InkIdFromConstant(id, item.object_id);
  item.ink_id_at_replay = t_recording_cmdbuf != 0 && id == 0.0f;
}

// XXH3 of the bound pixel shader's microcode, the hash the runtime names shaders
// by. The shader object (device + 12684) holds its data blob at +24 and the
// 0x102A1100 container header at +40; the header's program descriptor (offset at
// header + 24) gives the code's offset in the blob and its size.
uint64_t PixelShaderHash(const uint8_t* base, uint32_t device) {
  constexpr uint32_t kPixelShaderOffset = 12684;
  constexpr uint32_t kMaxCodeBytes = 0x10000;
  const uint32_t shader = LoadGuestU32(base, device + kPixelShaderOffset);
  if (!shader || !IsGuestRangeReadable(shader, 48)) {
    return 0;
  }
  thread_local std::unordered_map<uint32_t, std::pair<uint32_t, uint64_t>> cache;
  const uint32_t blob = LoadGuestU32(base, shader + 24);
  const auto cached = cache.find(shader);
  if (cached != cache.end() && cached->second.first == blob) {
    return cached->second.second;
  }
  const uint32_t header = shader + 40;
  const uint32_t program = LoadGuestU32(base, header + 24);
  if (program < 36 || program > 4096 || !IsGuestRangeReadable(header + program, 8)) {
    return 0;
  }
  const uint32_t code_offset = LoadGuestU32(base, header + program);
  const uint32_t code_size = LoadGuestU32(base, header + program + 4);
  if (!code_size || code_size > kMaxCodeBytes ||
      !IsGuestRangeReadable(blob + code_offset, code_size)) {
    return 0;
  }
  const uint64_t hash = XXH3_64bits(GuestToHost(base, blob + code_offset), code_size);
  cache[shader] = {blob, hash};
  return hash;
}

bool LoadVertexConstant(const uint8_t* base, uint32_t device, uint32_t reg,
                        float out[4]) {
  constexpr uint32_t kVertexConstantShadowOffset = 0x780;
  const uint32_t addr = device + kVertexConstantShadowOffset + reg * 16;
  if (!IsGuestRangeReadable(addr, 16)) {
    return false;
  }
  for (uint32_t c = 0; c < 4; ++c) {
    out[c] = LoadGuestFloat(base, addr + c * 4);
    if (!IsFinite(out[c])) return false;
  }
  return true;
}

// The sky's vertex shader (FC18) scrolls the cloud layers' UVs by c46 * c22.x,
// with c22.x the game's clock. The sky sits in a static command buffer, so the
// offsets are refreshed from the live clock on every replay.
void ScrollSkyClouds(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  float clock[4] = {};
  if (!LoadVertexConstant(base, device, 22, clock)) {
    return;
  }
  for (int i = 0; i < 4; ++i) {
    item.cloud_uv[i] = std::fmod(item.cloud_speed[i] * clock[0], 1.0f);
  }
}

void CaptureSkyClouds(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  if (!LoadVertexConstant(base, device, 46, item.cloud_speed)) {
    return;
  }
  item.sky_clouds = true;
  ScrollSkyClouds(base, device, item);
}

// The water's vertex shader (622A) offsets uv0 * c46 by c47 * c22.x plus a wobble
// c45 * sin(2 pi c43 c22.x) in x and z, cos in y and w. Refreshed on replay too.
void ScrollWater(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  float clock[4] = {};
  if (!LoadVertexConstant(base, device, 22, clock)) {
    return;
  }
  constexpr float kTwoPi = 6.28318531f;
  for (int i = 0; i < 4; ++i) {
    const float phase = std::fmod(item.water_wobble_rate[i] * clock[0], 1.0f) * kTwoPi;
    const float wobble = i % 2 == 0 ? std::sin(phase) : std::cos(phase);
    item.water_uv[i] =
        std::fmod(item.water_scroll[i] * clock[0], 1.0f) + item.water_wobble[i] * wobble;
  }
}

void CaptureWater(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  if (!LoadVertexConstant(base, device, 43, item.water_wobble_rate) ||
      !LoadVertexConstant(base, device, 45, item.water_wobble) ||
      !LoadVertexConstant(base, device, 46, item.water_scale) ||
      !LoadVertexConstant(base, device, 47, item.water_scroll) ||
      !LoadPixelConstant(base, device, 42, item.water_params) ||
      !CaptureTextureFromDeviceSlot(base, device, 0, item.cloud_tex[0]) ||
      !CaptureTextureFromDeviceSlot(base, device, 1, item.cloud_tex[1])) {
    return;
  }
  item.water = true;
  ScrollWater(base, device, item);
}

// The liquid chocolate's vertex shader (1D27) scrolls the same way with no wobble;
// its pixel shader mixes the layers like the water and lights them (see CLAUDE.md).
void CaptureLiquidChocolate(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  float c50[4] = {};
  if (!LoadVertexConstant(base, device, 46, item.water_scale) ||
      !LoadVertexConstant(base, device, 47, item.water_scroll) ||
      !LoadPixelConstant(base, device, 42, item.liquid_light) ||
      !LoadPixelConstant(base, device, 43, item.liquid_shading) ||
      !LoadPixelConstant(base, device, 44, item.water_params) ||
      !LoadPixelConstant(base, device, 50, c50) ||
      !CaptureTextureFromDeviceSlot(base, device, 0, item.cloud_tex[0]) ||
      !CaptureTextureFromDeviceSlot(base, device, 1, item.cloud_tex[1]) ||
      !CaptureTextureFromDeviceSlot(base, device, 2, item.liquid_normal_tex)) {
    return;
  }
  item.liquid_spec_power = c50[0];
  item.liquid_lit = true;
  item.water = true;
  ScrollWater(base, device, item);
}

// Unlit transparent / Fresnel glass shaders (Xenos microcode verified).
bool IsUnlitGlassShader(uint64_t ps) {
  constexpr uint64_t kGlassShaders[] = {
      0xD8B18E4920409946ull,  // world unlit blended (no tex.a) + Fresnel rim
      0xF552B01444911D8Dull,  // dynamic unlit blended (no tex.a) + Fresnel rim
      0x1A994434D48A5E92ull,  // shop/car glass (alpha-kill) + Fresnel rim
      0x77D389CD2F0B8F6Eull,  // world glass (alpha-kill) + Fresnel rim
      0xC3E3B35A48B95AFCull,  // world glass + Fresnel rim
      0x2581DE0CAD19F908ull,  // glass (alpha-kill) + Fresnel rim
      0x4EE53FB79EF00DAFull,  // dynamic glass + Fresnel rim
      0x5396FC548B9F3FDCull,  // dynamic glass (alpha-kill) + Fresnel rim
      0x7DE9EB08AB62311Cull,  // glass + Fresnel rim
      0xCB56E79BD54A4705ull,  // specular + distance-scaled Fresnel glass
  };
  return std::find(std::begin(kGlassShaders), std::end(kGlassShaders), ps) !=
         std::end(kGlassShaders);
}

// The world shaders switch cast shadow and the N.L band per draw from their
// constants; D477 also adds a specular highlight (see CLAUDE.md).
void CaptureShaderSwitches(const uint8_t* base, uint32_t device,
                           CapturedDrawItem& item) {
  constexpr uint64_t kPaletteWorld = 0x4694B841BD086307ull;
  constexpr uint64_t kCandyWall = 0xE902670C54F23E05ull;
  constexpr uint64_t kChocolate = 0xD47763174A0A2B92ull;
  constexpr uint64_t kDetailWorld = 0xE170B95B0BC27F3Cull;
  constexpr uint64_t kSky = 0x49EB9A9859CF0D20ull;
  constexpr uint64_t kWater = 0xD7A9826BB002FEE6ull;
  constexpr uint64_t kLiquidChocolate = 0x75925DEDE5E2E472ull;
  constexpr uint64_t kSpecularGlass = 0xCB56E79BD54A4705ull;
  item.pixel_shader = PixelShaderHash(base, device);
  if (item.pixel_shader == kSky) {
    CaptureSkyClouds(base, device, item);
    return;
  }
  if (item.pixel_shader == kWater) {
    CaptureWater(base, device, item);
    return;
  }
  if (item.pixel_shader == kLiquidChocolate) {
    CaptureLiquidChocolate(base, device, item);
    return;
  }
  if (IsUnlitGlassShader(item.pixel_shader)) {
    item.glass = true;
    item.is_transparent = true;
    float c49[4] = {};
    if (LoadPixelConstant(base, device, 49, c49)) {
      item.toon_params[0] = c49[0];
      item.toon_params[1] = c49[1];
      if (item.pixel_shader == kSpecularGlass) {
        item.toon_params[2] = c49[2];
        item.toon_params[3] = c49[3];
        float c40[4] = {}, c47[4] = {}, c50[4] = {};
        if (LoadPixelConstant(base, device, 40, c40) &&
            LoadPixelConstant(base, device, 47, c47) &&
            LoadPixelConstant(base, device, 50, c50)) {
          item.gloss[0] = c47[0];
          item.gloss[1] = c50[0];
          item.gloss[2] = c40[2];
        }
      }
    }
    return;
  }
  float c40[4] = {}, c45[4] = {}, c46[4] = {}, c47[4] = {}, c50[4] = {};
  if (!LoadPixelConstant(base, device, 40, c40) ||
      !LoadPixelConstant(base, device, 45, c45) ||
      !LoadPixelConstant(base, device, 46, c46) ||
      !LoadPixelConstant(base, device, 47, c47) ||
      !LoadPixelConstant(base, device, 50, c50)) {
    return;
  }
  if (item.pixel_shader == kPaletteWorld || item.pixel_shader == kCandyWall) {
    item.receives_shadow = c47[0] != 0.0f;
    item.facing_band = c46[0] != 0.0f ? 1 : 0;
  } else if (item.pixel_shader == kChocolate) {
    item.receives_shadow = c46[0] != 0.0f;
    item.facing_band = c45[0] != 0.0f ? 1 : 0;
    item.gloss[0] = c47[0];
    item.gloss[1] = c50[0];
    item.gloss[2] = c40[2];
  } else if (item.pixel_shader == kDetailWorld) {
    item.receives_shadow = c47[2] > 0.5f;
  }
}

// RB_COLOR_MASK (0x2104, device + 10460) with no RT0 channel enabled.
bool ColorWritesOff(const uint8_t* base, uint32_t device) {
  constexpr uint32_t kColorMaskOffset = 10460;
  return IsGuestRangeReadable(device + kColorMaskOffset, 4) &&
         (LoadGuestU32(base, device + kColorMaskOffset) & 0xFu) == 0u;
}

// Raster state from the device's register shadow: PA_SU_SC_MODE_CNTL (0x2205)
// bit 1 culls back faces (CCW is front); RB_DEPTHCONTROL (0x2200) bit 2 writes z.
void CaptureRasterState(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  constexpr uint32_t kDepthControlOffset = 10548;
  constexpr uint32_t kSuScModeControlOffset = 10568;
  if (!IsGuestRangeReadable(device + kDepthControlOffset, 24)) {
    return;
  }
  item.cull_back = (LoadGuestU32(base, device + kSuScModeControlOffset) & 2u) != 0;
  item.depth_write = (LoadGuestU32(base, device + kDepthControlOffset) & 4u) != 0;
}

// The bump toon shader's constants are uploaded per draw, so read them from the
// pixel constant shadow like the detail intensity.
void CaptureBumpToonConstants(const uint8_t* base, uint32_t device,
                              CapturedDrawItem& item) {
  if (!item.bump_toon) {
    return;
  }
  float spec[4] = {};
  float power[4] = {};
  item.bump_toon = LoadPixelConstant(base, device, 44, item.toon_light) &&
                   LoadPixelConstant(base, device, 45, item.toon_bands) &&
                   LoadPixelConstant(base, device, 46, item.toon_params) &&
                   LoadPixelConstant(base, device, 47, spec) &&
                   LoadPixelConstant(base, device, 50, power);
  item.toon_spec[0] = spec[0];
  item.toon_spec[1] = spec[1];
  item.toon_spec[2] = power[0];
}

// The character pixel shader flags rim bands from per-draw constants. Other
// skinned meshes (Land of Chocolate's marshmallows) use other shaders, whose
// constants would put dark bands on them.
void CaptureCharacterRimConstants(const uint8_t* base, uint32_t device,
                                  CapturedDrawItem& item) {
  constexpr uint64_t kCharacter = 0x4BF67242D1BAAD3Bull;
  if (!item.skinned || item.pixel_shader != kCharacter) {
    return;
  }
  float shadow_band[4];
  item.character_rim = LoadPixelConstant(base, device, 32, item.toon_light) &&
                       LoadPixelConstant(base, device, 33, item.toon_bands) &&
                       LoadPixelConstant(base, device, 39, item.toon_params) &&
                       LoadPixelConstant(base, device, 40, shadow_band) &&
                       LoadPixelConstant(base, device, 47, item.toon_spec);
  item.toon_params[0] = shadow_band[1];
  item.toon_params[1] = shadow_band[2];
}

void CaptureMaterialTexture(const uint8_t* base, uint32_t mat_ptr, CapturedTextureInfo& tex_out) {
  if (!mat_ptr || !IsGuestRangeReadable(mat_ptr, 12)) {
    return;
  }
  const uint32_t rw_tex = LoadGuestU32(base, mat_ptr + kMaterialTextureOffset);
  if (!rw_tex || !IsGuestRangeReadable(rw_tex, 16)) {
    return;
  }
  const uint32_t rw_raster = LoadGuestU32(base, rw_tex + 0);
  if (!rw_raster || !IsGuestRangeReadable(rw_raster, 136)) {
    return;
  }
  CaptureTextureFromD3DBase(base, rw_raster + 84, tex_out);
}

void CaptureCameraLocked(const uint8_t* base, CapturedCamera& cam) {
  if (!IsGuestRangeReadable(kCameraManagerAddr, 4)) {
    return;
  }
  const uint32_t mgr = LoadGuestU32(base, kCameraManagerAddr);
  if (!mgr || !IsGuestRangeReadable(mgr, 312)) {
    return;
  }
  const uint32_t vp_count = LoadGuestU32(base, mgr + kMgrViewportCountOffset);
  if (vp_count == 0 || vp_count > 4) {
    return;
  }
  const uint32_t rw_cam = LoadGuestU32(base, mgr + kMgrCamera0Offset);
  if (!rw_cam || !IsGuestRangeReadable(rw_cam, 144)) {
    return;
  }
  const uint32_t frame = LoadGuestU32(base, rw_cam + kCameraFrameOffset);
  if (!frame) {
    return;
  }
  std::array<float, 16> ltm{};
  if (!LoadRwMatrix(base, frame + kFrameLtmOffset, ltm) &&
      !LoadRwMatrix(base, frame + kFrameModellingOffset, ltm)) {
    return;
  }
  const float vx = LoadGuestFloat(base, rw_cam + kCameraViewWinXOffset);
  const float vy = LoadGuestFloat(base, rw_cam + kCameraViewWinYOffset);
  if (!IsFinite(vx) || !IsFinite(vy) || vx <= 1e-4f || vy <= 1e-4f) {
    return;
  }
  float near_p = LoadGuestFloat(base, rw_cam + kCameraNearPlaneOffset);
  float far_p = LoadGuestFloat(base, rw_cam + kCameraFarPlaneOffset);
  if (!IsFinite(near_p) || near_p <= 1e-4f || near_p > 100.0f) {
    near_p = 0.1f;
  }
  if (!IsFinite(far_p) || far_p <= near_p + 1.0f) {
    far_p = 2500.0f;
  }

  cam.valid = true;
  cam.world_ltm = ltm;
  cam.view_window_x = vx;
  cam.view_window_y = vy;
  cam.near_plane = near_p;
  cam.far_plane = far_p;

  const uint32_t raster = LoadGuestU32(base, rw_cam + kCameraRasterOffset);
  if (raster && IsGuestRangeReadable(raster, 24)) {
    const uint32_t rw = LoadGuestU32(base, raster + kRasterWidthOffset);
    const uint32_t rh = LoadGuestU32(base, raster + kRasterHeightOffset);
    if (rw >= 64 && rw <= 4096 && rh >= 64 && rh <= 4096) {
      cam.raster_width = rw;
      cam.raster_height = rh;
    }
  }
}

void RecordSkinPaletteResult(uint32_t atomic, uint32_t bone_count, uint32_t palette_addr) {
  t_last_skin_palette = {atomic, bone_count, palette_addr};
}

void ReadMaterialFlags(const uint8_t* base, uint32_t mat_ptr, bool& is_transparent) {
  is_transparent = false;
  if (!mat_ptr || !IsGuestRangeReadable(kEaMaterialPluginOffsetAddr, 4)) {
    return;
  }
  const uint32_t plugin_off = LoadGuestU32(base, kEaMaterialPluginOffsetAddr);
  if (!plugin_off || plugin_off > 4096) {
    return;
  }
  const uint32_t ea_mat = mat_ptr + plugin_off;
  if (!IsGuestRangeReadable(ea_mat, 8)) {
    return;
  }
  const uint8_t* p = GuestToHost(base, ea_mat);
  const uint16_t flags = uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
  // Matches sub_82700B40:
  //  - 0x0900 (2304): alpha-blend enable (SRCBLEND / DESTBLEND)
  //  - 0x0008: Z-write disable (transparent/decal)
  // Bit 0x0004 controls D3DDevice_SetPredication (0x2AAAAAAA) around the draw
  // in sub_82701220 / sub_82701448, not alpha test.
  is_transparent = ((flags & 0x0900u) != 0) || ((flags & 0x0008u) != 0);
}

bool BeginActiveMeshScope(const uint8_t* base, uint32_t mesh_section, uint32_t atomic,
                          bool skinned, bool force_transparent, ActiveMeshScope& prev_out) {
  prev_out = t_active_scope;
  t_active_scope = {};
  const bool active = rex::graphics::IsNativeRenderActive();
  if (!g_capture_ready.load(std::memory_order_acquire) || !SceneCaptureEnabled() || !active) {
    return false;
  }
  if (!mesh_section || !atomic || !IsGuestRangeReadable(mesh_section, 44) ||
      !IsGuestRangeReadable(atomic, 32)) {
    return false;
  }
  const uint32_t alloc_addr = LoadGuestU32(base, mesh_section + 12);
  const uint32_t total_submeshes = LoadGuestU32(base, mesh_section + 16);
  const uint32_t submesh_array = LoadGuestU32(base, mesh_section + 20);
  const uint32_t section_bone_count = LoadGuestU32(base, mesh_section + 36);
  if (!alloc_addr || !total_submeshes || total_submeshes > 512 || !submesh_array ||
      !IsGuestRangeReadable(alloc_addr, 48)) {
    return false;
  }

  CapturedMeshAlloc alloc{};
  alloc.alloc_addr = alloc_addr;
  alloc.vertex_byte_size = LoadGuestU32(base, alloc_addr + 0);
  alloc.vertex_stride = LoadGuestU32(base, alloc_addr + 4);
  alloc.decl_count = LoadGuestU32(base, alloc_addr + 8);
  alloc.decl_addr = LoadGuestU32(base, alloc_addr + 12);
  alloc.vertex_bytes_addr = LoadGuestU32(base, alloc_addr + 16);
  alloc.index_byte_size = LoadGuestU32(base, alloc_addr + 20);
  alloc.index_format = LoadGuestU32(base, alloc_addr + 24);
  alloc.index_bytes_addr = LoadGuestU32(base, alloc_addr + 28);
  if (alloc.vertex_stride < 12 || alloc.vertex_stride > 256 || alloc.vertex_byte_size < 12 ||
      alloc.vertex_byte_size > (16u << 20) || alloc.decl_count == 0 || alloc.decl_count > 32 ||
      !alloc.decl_addr || !alloc.vertex_bytes_addr || alloc.index_byte_size < 6 ||
      alloc.index_byte_size > (16u << 20) || !alloc.index_bytes_addr) {
    return false;
  }

  std::array<float, 16> world = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  const uint32_t frame = LoadGuestU32(base, atomic + kAtomicFrameOffset);
  if (frame) {
    if (!LoadRwMatrix(base, frame + kFrameLtmOffset, world)) {
      LoadRwMatrix(base, frame + kFrameModellingOffset, world);
    }
  }

  const uint32_t geom = LoadGuestU32(base, atomic + kAtomicGeometryOffset);
  uint32_t mat_list = 0;
  if (geom && IsGuestRangeReadable(geom, 44)) {
    mat_list = LoadGuestU32(base, geom + kGeometryMaterialsOffset);
  }

  t_active_scope.active = true;
  t_active_scope.skinned = skinned || (section_bone_count > 0 && section_bone_count <= 256);
  t_active_scope.force_transparent = force_transparent;
  t_active_scope.mesh_section = mesh_section;
  t_active_scope.atomic = atomic;
  t_active_scope.total_submeshes = total_submeshes;
  t_active_scope.submesh_array = submesh_array;
  t_active_scope.section_bone_count = section_bone_count;
  t_active_scope.mat_list = mat_list;
  t_active_scope.alloc = alloc;
  t_active_scope.world = world;
  return true;
}

void MarkActiveScopeShadowCaster() {
  t_active_scope.shadow_caster = true;
}

void EndActiveMeshScope(const ActiveMeshScope& prev) {
  t_active_scope = prev;
}

}  // namespace

void InitSceneCapture(rex::Runtime* runtime) {
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_runtime = runtime;
  g_accumulating = {};
  g_published = {};
  g_cmdbuf_draws.clear();
  g_cmdbufs_replayed_this_frame.clear();
  g_has_light_dir = false;
  g_sequence = 0;
  g_capture_ready.store(runtime != nullptr, std::memory_order_release);
  g_scene_capture_enabled.store(runtime != nullptr, std::memory_order_relaxed);
}

void ShutdownSceneCapture() {
  g_scene_capture_enabled.store(false, std::memory_order_relaxed);
  g_capture_ready.store(false, std::memory_order_release);
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_runtime = nullptr;
  g_cmdbuf_draws.clear();
  g_cmdbufs_replayed_this_frame.clear();
  g_accumulating.draws.clear();
  g_accumulating.bones.clear();
  g_accumulating.overlay_batches.clear();
  g_accumulating.overlay_vertices.clear();
  g_published.draws.clear();
  g_published.bones.clear();
  g_published.overlay_batches.clear();
  g_published.overlay_vertices.clear();
}

void RecordClearColor(const uint8_t* base, uint32_t rect_count, uint32_t color_ptr) {
  if (!g_capture_ready.load(std::memory_order_acquire) || !base || !rect_count || !color_ptr ||
      !SceneCaptureEnabled() || !rex::graphics::IsNativeRenderActive()) {
    return;
  }
  if (!IsGuestRangeReadable(color_ptr, 16)) {
    return;
  }
  const float r = LoadGuestFloat(base, color_ptr + 0);
  const float g = LoadGuestFloat(base, color_ptr + 4);
  const float b = LoadGuestFloat(base, color_ptr + 8);
  const float a = LoadGuestFloat(base, color_ptr + 12);
  if (!IsFinite(r) || !IsFinite(g) || !IsFinite(b) || !IsFinite(a)) {
    return;
  }
  if (r < 0.0f || g < 0.0f || b < 0.0f || r > 2.0f || g > 2.0f || b > 2.0f) {
    return;
  }
  // Ignore pure-black utility/shadow/depth clears so we keep the episode's sky clear.
  if (r + g + b < 0.03f) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  if (!g_accumulating.lighting.has_clear_color) {
    g_accumulating.lighting.has_clear_color = true;
    g_accumulating.lighting.clear_color[0] = std::min(r, 1.0f);
    g_accumulating.lighting.clear_color[1] = std::min(g, 1.0f);
    g_accumulating.lighting.clear_color[2] = std::min(b, 1.0f);
    g_accumulating.lighting.clear_color[3] = 1.0f;
  }
}

void RecordPixelShaderConstants(const uint8_t* base, uint64_t dirty_groups,
                                uint32_t first_register, uint32_t shadow) {
  constexpr uint32_t kPixelConstantsRegister = 0x4400;
  constexpr uint32_t kLightDirConstant = 36;
  // Each dirty bit covers four constants, most significant bit first.
  constexpr uint64_t kLightDirGroupBit = 1ull << (63 - kLightDirConstant / 4);
  if (!base || first_register != kPixelConstantsRegister ||
      !(dirty_groups & kLightDirGroupBit) || !SceneCaptureEnabled()) {
    return;
  }
  const uint32_t addr = shadow + kLightDirConstant * 16;
  if (!IsGuestRangeReadable(addr, 16)) {
    return;
  }
  const float x = LoadGuestFloat(base, addr + 0);
  const float y = LoadGuestFloat(base, addr + 4);
  const float z = LoadGuestFloat(base, addr + 8);
  const float w = LoadGuestFloat(base, addr + 12);
  // Other shaders may use c36 for something else; only accept a unit direction.
  const float length_squared = x * x + y * y + z * z;
  const bool unit = IsFinite(length_squared) && std::fabs(length_squared - 1.0f) <= 0.01f;
  if (!unit || w != 0.0f) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_has_light_dir = true;
  g_light_dir = {x, y, z};
}

void RecordBoundTexture(const uint8_t* base, uint32_t sampler, uint32_t d3d_tex_addr) {
  if (!g_capture_ready.load(std::memory_order_acquire) || sampler >= kMaxSamplers ||
      !SceneCaptureEnabled() || !rex::graphics::IsNativeRenderActive()) {
    return;
  }
  if (!d3d_tex_addr) {
    t_bound_textures[sampler] = {};
    return;
  }
  CapturedTextureInfo info{};
  if (CaptureTextureFromD3DBase(base, d3d_tex_addr, info)) {
    t_bound_textures[sampler] = info;
  } else {
    t_bound_textures[sampler] = {};
  }
}

void RecordBeginVertices(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                         uint32_t prim_type, uint32_t vertex_count, uint32_t stride) {
  (void)base;
  (void)device_addr;
  (void)caller_lr;
  (void)prim_type;
  (void)vertex_count;
  (void)stride;
}

namespace {

bool LoadParticleConstants(const uint8_t* base, uint32_t device,
                           ParticleShaderConstants& out) {
  constexpr uint32_t kVertexConstantShadowOffset = 0x780;
  const uint32_t addr = device + kVertexConstantShadowOffset;
  if (!IsGuestRangeReadable(addr, uint32_t(out.c.size()) * 16u)) {
    return false;
  }
  for (uint32_t reg = 0; reg < out.c.size(); ++reg) {
    for (uint32_t i = 0; i < 4; ++i) {
      out.c[reg][i] = LoadGuestFloat(base, addr + reg * 16u + i * 4u);
      if (!IsFinite(out.c[reg][i])) return false;
    }
  }
  return ParticleConstantsSupported(out);
}

// RB_BLENDCONTROL0 colour factors: source alpha onto either one (additive
// glow) or inverse source alpha. Other modes are not drawn.
bool ReadParticleBlend(const uint8_t* base, uint32_t device, bool& additive) {
  constexpr uint32_t kBlendControlOffset = 10552;
  constexpr uint32_t kSrcAlpha = 6, kOne = 1, kInvSrcAlpha = 7;
  const uint32_t blend = LoadGuestU32(base, device + kBlendControlOffset);
  const uint32_t src = blend & 0x1Fu;
  const uint32_t dst = (blend >> 8) & 0x1Fu;
  additive = dst == kOne;
  return src == kSrcAlpha && (dst == kOne || dst == kInvSrcAlpha);
}

void RecordParticleDraw(const uint8_t* base, uint32_t device, uint32_t prim_type,
                        uint32_t start_vertex, uint32_t vertex_count) {
  constexpr uint32_t kQuadList = 13;
  if (prim_type != kQuadList || vertex_count < 4u || t_recording_cmdbuf ||
      !IsGuestRangeReadable(device + 1912u, 8) ||
      !IsGuestRangeReadable(device + 12520u, 1) ||
      uint32_t(*GuestToHost(base, device + 12520u)) * 4u != kParticleRecordBytes) {
    return;
  }
  PendingParticleDraw draw;
  if (!LoadParticleConstants(base, device, draw.constants) ||
      !ReadParticleBlend(base, device, draw.additive)) {
    return;
  }
  const uint32_t fetch = LoadGuestU32(base, device + 1912u);
  draw.records_phys = (fetch & 0x1FFFFFFCu) + (start_vertex / 4u) * kParticleRecordBytes;
  draw.particle_count = vertex_count / 4u;
  CaptureTextureFromDeviceSlot(base, device, 0, draw.tex);
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_pending_particles.push_back(draw);
}

// A strip vertex: world position, alpha, then uv (float4, xy used); big-endian.
void RecordGlowStripDraw(const uint8_t* base, uint32_t device, uint32_t prim_type,
                         uint32_t start_vertex, uint32_t vertex_count) {
  constexpr uint32_t kTriangleStrip = 6;
  constexpr uint64_t kSoftGlowStripShader = 0xE6258AA835F85791ull;
  if (prim_type != kTriangleStrip || vertex_count < 3u || t_recording_cmdbuf ||
      !IsGuestRangeReadable(device + 1912u, 8) ||
      !IsGuestRangeReadable(device + 12520u, 1) ||
      uint32_t(*GuestToHost(base, device + 12520u)) * 4u != kStripVertexBytes) {
    return;
  }
  const uint64_t ps = PixelShaderHash(base, device);
  if (ps != kGlowStripShader && ps != kSoftGlowStripShader) {
    return;
  }
  PendingStripDraw draw;
  if (!ReadParticleBlend(base, device, draw.additive) ||
      !LoadVertexConstant(base, device, 4, draw.color)) {
    return;
  }
  for (uint32_t row = 0; row < 4; ++row) {
    if (!LoadVertexConstant(base, device, row, draw.to_clip[row])) return;
  }
  const uint32_t fetch = LoadGuestU32(base, device + 1912u);
  draw.vertices_phys = (fetch & 0x1FFFFFFCu) + start_vertex * kStripVertexBytes;
  draw.vertex_count = vertex_count;
  CaptureTextureFromDeviceSlot(base, device, 0, draw.tex);
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_pending_strips.push_back(draw);
}

std::array<uint32_t, 16> LoadParticleRecord(const uint8_t* record) {
  std::array<uint32_t, 16> words{};
  for (uint32_t i = 0; i < words.size(); ++i) {
    const uint8_t* q = record + i * 4u;
    words[i] = (uint32_t(q[0]) << 24) | (uint32_t(q[1]) << 16) | (uint32_t(q[2]) << 8) | q[3];
  }
  return words;
}

CapturedParticleVertex ToParticleVertex(const ParticleCorner& corner, float u_shift,
                                        float v_shift) {
  CapturedParticleVertex out;
  std::copy(corner.view, corner.view + 3, out.view);
  out.u = corner.uv[0] + u_shift;
  out.v = corner.uv[1] + v_shift;
  out.r = corner.color[0];
  out.g = corner.color[1];
  out.b = corner.color[2];
  out.a = corner.color[3];
  return out;
}

// Appends one particle as two triangles. The game samples with wrap, and
// mirrored quads run u or v from -1 to 0; shifting by one keeps them in 0..1.
void AppendParticleQuad(const PendingParticleDraw& draw, const std::array<uint32_t, 16>& record,
                        std::vector<CapturedParticleVertex>& out) {
  std::array<ParticleCorner, 4> corners;
  float min_u = 0.0f, min_v = 0.0f, max_a = 0.0f;
  for (uint32_t i = 0; i < 4; ++i) {
    corners[i] = EvaluateParticleCorner(draw.constants, record, i);
    min_u = std::min(min_u, corners[i].uv[0]);
    min_v = std::min(min_v, corners[i].uv[1]);
    max_a = std::max(max_a, corners[i].color[3]);
  }
  if (max_a <= 0.0f) {
    return;
  }
  const float u_shift = min_u < -0.5f ? 1.0f : 0.0f;
  const float v_shift = min_v < -0.5f ? 1.0f : 0.0f;
  for (uint32_t i : {0u, 1u, 2u, 0u, 2u, 3u}) {
    out.push_back(ToParticleVertex(corners[i], u_shift, v_shift));
  }
}

// Soft-occlusion emitters stay visible behind geometry with dimmed colour (alpha
// unchanged), so they get a second batch drawn only where they are hidden.
void AppendOccludedParticleBatch(const PendingParticleDraw& draw,
                                 const CapturedParticleBatch& visible, NativeFrameScene& scene) {
  const float scale = ParticleOccludedColorScale(draw.constants);
  if (scale < 0.0f || visible.vertex_count == 0 ||
      scene.particle_vertices.size() + visible.vertex_count > kMaxParticleVerticesPerFrame) {
    return;
  }
  CapturedParticleBatch hidden = visible;
  hidden.behind_geometry = true;
  hidden.first_vertex = uint32_t(scene.particle_vertices.size());
  for (uint32_t i = 0; i < visible.vertex_count; ++i) {
    CapturedParticleVertex v = scene.particle_vertices[visible.first_vertex + i];
    v.r *= scale;
    v.g *= scale;
    v.b *= scale;
    scene.particle_vertices.push_back(v);
  }
  scene.particle_batches.push_back(hidden);
}

// Called under g_scene_mutex at publish, after the game has filled the records.
void BuildParticleBatches(NativeFrameScene& scene) {
  const uint8_t* phys = GetPhysicalMemBase();
  for (const PendingParticleDraw& draw : g_pending_particles) {
    const uint64_t end = uint64_t(draw.records_phys) +
                         uint64_t(draw.particle_count) * kParticleRecordBytes;
    if (!phys || draw.records_phys == 0 || end > 0x20000000ull) continue;
    CapturedParticleBatch batch;
    batch.tex = draw.tex;
    batch.additive = draw.additive;
    batch.first_vertex = uint32_t(scene.particle_vertices.size());
    for (uint32_t p = 0; p < draw.particle_count; ++p) {
      if (scene.particle_vertices.size() + 6u > kMaxParticleVerticesPerFrame) break;
      const uint8_t* record = phys + draw.records_phys + p * kParticleRecordBytes;
      const auto words = LoadParticleRecord(record);
      AppendParticleQuad(draw, words, scene.particle_vertices);
    }
    batch.vertex_count = uint32_t(scene.particle_vertices.size()) - batch.first_vertex;
    AppendOccludedParticleBatch(draw, batch, scene);
    if (batch.vertex_count > 0) scene.particle_batches.push_back(batch);
  }
  g_pending_particles.clear();
}

float LoadBigEndianFloat(const uint8_t* p) {
  uint32_t value;
  std::memcpy(&value, p, sizeof(value));
  return std::bit_cast<float>(std::byteswap(value));
}

// Strip positions are in object space; the vertex keeps the game's clip x, y and
// w (see CapturedParticleBatch::clip_space). The particle pass doubles colour
// (its shader is 2 * texture * colour); the strip shader is texture * colour.
CapturedParticleVertex ToStripVertex(const PendingStripDraw& draw, const uint8_t* v) {
  const float x = LoadBigEndianFloat(v), y = LoadBigEndianFloat(v + 4);
  const float z = LoadBigEndianFloat(v + 8);
  float clip[4];
  for (int k = 0; k < 4; ++k) {
    clip[k] = x * draw.to_clip[0][k] + y * draw.to_clip[1][k] + z * draw.to_clip[2][k] +
              draw.to_clip[3][k];
  }
  CapturedParticleVertex out;
  out.view[0] = clip[0];
  out.view[1] = clip[1];
  out.view[2] = clip[3];
  out.u = LoadBigEndianFloat(v + 16);
  out.v = LoadBigEndianFloat(v + 20);
  out.r = 0.5f * draw.color[0];
  out.g = 0.5f * draw.color[1];
  out.b = 0.5f * draw.color[2];
  out.a = 0.5f * draw.color[3] * LoadBigEndianFloat(v + 12);
  return out;
}

void AppendStripBatch(const PendingStripDraw& draw, const uint8_t* phys,
                      NativeFrameScene& scene) {
  const uint32_t triangles = draw.vertex_count - 2u;
  if (scene.particle_vertices.size() + triangles * 3u > kMaxParticleVerticesPerFrame)
    return;
  CapturedParticleBatch batch;
  batch.tex = draw.tex;
  batch.additive = draw.additive;
  batch.clip_space = true;
  batch.first_vertex = uint32_t(scene.particle_vertices.size());
  const uint8_t* vertices = phys + draw.vertices_phys;
  for (uint32_t t = 0; t < triangles; ++t) {
    for (uint32_t corner = t; corner < t + 3u; ++corner) {
      const uint8_t* v = vertices + corner * kStripVertexBytes;
      scene.particle_vertices.push_back(ToStripVertex(draw, v));
    }
  }
  batch.vertex_count = triangles * 3u;
  scene.particle_batches.push_back(batch);
}

// Called under g_scene_mutex at publish, after the game has written the vertices.
void BuildGlowStripBatches(NativeFrameScene& scene) {
  const uint8_t* phys = GetPhysicalMemBase();
  for (const PendingStripDraw& draw : g_pending_strips) {
    const uint64_t end = uint64_t(draw.vertices_phys) +
                         uint64_t(draw.vertex_count) * kStripVertexBytes;
    if (!phys || draw.vertices_phys == 0 || end > 0x20000000ull)
      continue;
    AppendStripBatch(draw, phys, scene);
  }
  g_pending_strips.clear();
}

// Reads RB_BLENDCONTROL0 (device + 10552) for 2D overlay draws.
OverlayBlendMode ReadOverlayBlendMode(const uint8_t* base, uint32_t device) {
  constexpr uint32_t kBlendControlOffset = 10552;
  constexpr uint32_t kZero = 0, kOne = 1, kSrcAlpha = 6, kInvSrcAlpha = 7;
  if (!IsGuestRangeReadable(device + kBlendControlOffset, 4)) {
    return OverlayBlendMode::kAlpha;
  }
  const uint32_t blend = LoadGuestU32(base, device + kBlendControlOffset);
  const uint32_t src = blend & 0x1Fu;
  const uint32_t dst = (blend >> 8) & 0x1Fu;
  if (src == kOne && dst == kZero) {
    return OverlayBlendMode::kOpaque;
  }
  if (src == kSrcAlpha && dst == kOne) {
    return OverlayBlendMode::kAdditive;
  }
  if (src == kOne && dst == kOne) {
    return OverlayBlendMode::kAdditiveOne;
  }
  if (src == kOne && dst == kInvSrcAlpha) {
    return OverlayBlendMode::kPremulAlpha;
  }
  return OverlayBlendMode::kAlpha;
}

// rxD3D9Im2DRenderFlush (sub_82408CC0) switches between diffuse-only and
// texture * diffuse based on _RwD3D9StateCache.stage[0].curTexRaster != NULL.
void CaptureOverlayTexture(const uint8_t* base, uint32_t device,
                           CapturedTextureInfo& tex_out) {
  const uint32_t stage0_addr = kRwD3D9StateCacheAddr + kRwStateStage0RasterOffset;
  if (IsGuestRangeReadable(stage0_addr, 4) && LoadGuestU32(base, stage0_addr) == 0u) {
    return;
  }
  CaptureTextureFromDeviceSlot(base, device, 0, tex_out);
}

bool DecodeIm2DVertex(const uint8_t* vp, CapturedOverlay2DVertex& ov) {
  auto rd_be_f = [](const uint8_t* p) -> float {
    uint32_t u = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    float f;
    std::memcpy(&f, &u, 4);
    return f;
  };
  auto rd_be_u = [](const uint8_t* p) -> uint32_t {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  };
  const float x = rd_be_f(vp + 0);
  const float y = rd_be_f(vp + 4);
  const uint32_t argb = rd_be_u(vp + 16);
  const float u = rd_be_f(vp + 20);
  const float v = rd_be_f(vp + 24);
  if (!IsFinite(x) || !IsFinite(y) || !IsFinite(u) || !IsFinite(v) || std::fabs(x) > 8192.0f ||
      std::fabs(y) > 8192.0f) {
    return false;
  }
  ov.x = x;
  ov.y = y;
  ov.u = u;
  ov.v = v;
  ov.a = float((argb >> 24) & 0xFFu) / 255.0f;
  ov.r = float((argb >> 16) & 0xFFu) / 255.0f;
  ov.g = float((argb >> 8) & 0xFFu) / 255.0f;
  ov.b = float((argb >> 0) & 0xFFu) / 255.0f;
  return true;
}

void SubmitOverlayBatch(const uint8_t* base, uint32_t device_addr, uint32_t prim_type,
                        const std::vector<CapturedOverlay2DVertex>& raw) {
  if (raw.size() < 3u) {
    return;
  }
  const OverlayBlendMode blend_mode = ReadOverlayBlendMode(base, device_addr);
  float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f, max_a = 0.0f;
  for (const auto& ov : raw) {
    min_x = std::min(min_x, ov.x);
    max_x = std::max(max_x, ov.x);
    min_y = std::min(min_y, ov.y);
    max_y = std::max(max_y, ov.y);
    max_a = std::max(max_a, ov.a);
  }
  // Skip completely transparent (when alpha-blended) or collapsed/zero-area hidden APT elements.
  const bool uses_src_alpha =
      blend_mode != OverlayBlendMode::kOpaque && blend_mode != OverlayBlendMode::kAdditiveOne;
  if ((uses_src_alpha && max_a < 0.004f) || (max_x - min_x) < 0.5f || (max_y - min_y) < 0.5f) {
    return;
  }

  const uint32_t vertex_count = uint32_t(raw.size());
  std::vector<CapturedOverlay2DVertex> tris;
  if (prim_type == 4u) {
    const uint32_t tri_v = vertex_count - (vertex_count % 3u);
    if (tri_v < 3u) return;
    tris.assign(raw.begin(), raw.begin() + tri_v);
  } else if (prim_type == 5u) {
    // Xbox 360 Xenos PrimitiveType::kTriangleFan = 5.
    tris.reserve((vertex_count - 2u) * 3u);
    for (uint32_t i = 1u; i + 1u < vertex_count; ++i) {
      tris.push_back(raw[0]);
      tris.push_back(raw[i]);
      tris.push_back(raw[i + 1u]);
    }
  } else if (prim_type == 6u) {
    // Xbox 360 Xenos PrimitiveType::kTriangleStrip = 6.
    tris.reserve((vertex_count - 2u) * 3u);
    for (uint32_t i = 0; i + 2u < vertex_count; ++i) {
      tris.push_back(raw[i]);
      tris.push_back(raw[i + 1u]);
      tris.push_back(raw[i + 2u]);
    }
  } else if (prim_type == 13u) {
    const uint32_t quads = vertex_count / 4u;
    tris.reserve(quads * 6u);
    for (uint32_t q = 0; q < quads; ++q) {
      tris.push_back(raw[q * 4u + 0u]);
      tris.push_back(raw[q * 4u + 1u]);
      tris.push_back(raw[q * 4u + 2u]);
      tris.push_back(raw[q * 4u + 0u]);
      tris.push_back(raw[q * 4u + 2u]);
      tris.push_back(raw[q * 4u + 3u]);
    }
  }
  if (tris.size() < 3u) {
    return;
  }

  CapturedTextureInfo tex_info{};
  CaptureOverlayTexture(base, device_addr, tex_info);

  std::lock_guard<std::mutex> lock(g_scene_mutex);
  if (g_accumulating.overlay_batches.size() >= kMaxOverlayBatchesPerFrame ||
      g_accumulating.overlay_vertices.size() + tris.size() > kMaxOverlayVerticesPerFrame) {
    return;
  }
  const float rw = g_accumulating.camera.valid ? float(g_accumulating.camera.raster_width) : 1280.0f;
  const float rh = g_accumulating.camera.valid ? float(g_accumulating.camera.raster_height) : 720.0f;
  const uint32_t first_v = uint32_t(g_accumulating.overlay_vertices.size());
  g_accumulating.overlay_vertices.insert(g_accumulating.overlay_vertices.end(), tris.begin(),
                                         tris.end());
  CapturedOverlay2DBatch batch{};
  batch.tex = tex_info;
  batch.blend_mode = blend_mode;
  batch.raster_width = rw;
  batch.raster_height = rh;
  batch.first_vertex = first_v;
  batch.vertex_count = uint32_t(tris.size());
  g_accumulating.overlay_batches.push_back(batch);
}

// Captures indexed 28-byte RwIm2DVertex draws from _rwD3D9Im2DRenderIndexedPrimitive
// (sub_82409570 -> RwD3D9DrawIndexedPrimitive sub_823F49D0, lr=0x823F4A78).
void RecordIndexedOverlayDraw(const uint8_t* base, uint32_t device_addr, uint32_t prim_type,
                              int32_t base_vertex, uint32_t start_index, uint32_t index_count) {
  if (!g_capture_ready.load(std::memory_order_acquire) || !base || !SceneCaptureEnabled() ||
      !rex::graphics::IsNativeRenderActive()) {
    return;
  }
  if (index_count < 3u || index_count > 32768u ||
      (prim_type != 4u && prim_type != 5u && prim_type != 6u && prim_type != 13u)) {
    return;
  }
  if (ColorWritesOff(base, device_addr)) {
    return;
  }
  constexpr uint32_t kBoundIndexBufferOffset = 12428;
  if (!IsGuestRangeReadable(device_addr + 12520u, 1) ||
      !IsGuestRangeReadable(device_addr + 1912u, 8) ||
      !IsGuestRangeReadable(device_addr + kBoundIndexBufferOffset, 4)) {
    return;
  }
  const uint32_t stride_b = uint32_t(*GuestToHost(base, device_addr + 12520u)) * 4u;
  if (stride_b != 28u) {
    return;
  }
  const uint32_t vb_w0 = LoadGuestU32(base, device_addr + 1912u);
  const uint32_t vb_w1 = LoadGuestU32(base, device_addr + 1916u);
  const uint32_t vb_phys = vb_w0 & 0x1FFFFFFCu;
  const uint32_t vb_bytes = ((vb_w1 >> 2) & 0xFFFFFFu) * 4u;
  const uint8_t* phys_base = GetPhysicalMemBase();
  if (!phys_base || vb_phys == 0 || vb_bytes < 28u ||
      uint64_t(vb_phys) + vb_bytes > 0x20000000ull) {
    return;
  }
  const uint32_t max_verts = vb_bytes / 28u;

  const uint32_t ib_ptr = LoadGuestU32(base, device_addr + kBoundIndexBufferOffset);
  if (!ib_ptr || !IsGuestRangeReadable(ib_ptr, 28)) {
    return;
  }
  const bool index32 = (LoadGuestU32(base, ib_ptr + 0) & 0x80000000u) != 0;
  const uint32_t ib_addr = LoadGuestU32(base, ib_ptr + 24);
  const uint32_t idx_stride = index32 ? 4u : 2u;
  const uint64_t ib_read_addr = uint64_t(ib_addr) + uint64_t(start_index) * idx_stride;
  const uint64_t ib_read_bytes = uint64_t(index_count) * idx_stride;
  if (!ib_addr || ib_read_addr + ib_read_bytes > 0x100000000ull ||
      !IsGuestRangeReadable(uint32_t(ib_read_addr), uint32_t(ib_read_bytes))) {
    return;
  }

  std::vector<CapturedOverlay2DVertex> raw;
  raw.reserve(index_count);
  for (uint32_t k = 0; k < index_count; ++k) {
    const uint32_t idx_addr = uint32_t(ib_read_addr + uint64_t(k) * idx_stride);
    const uint32_t idx = index32 ? LoadGuestU32(base, idx_addr) : LoadGuestU16(base, idx_addr);
    const int64_t v_idx = int64_t(idx) + int64_t(base_vertex);
    if (v_idx < 0 || v_idx >= int64_t(max_verts)) {
      return;
    }
    CapturedOverlay2DVertex ov{};
    const uint8_t* vp = phys_base + vb_phys + uint64_t(v_idx) * 28ull;
    if (!DecodeIm2DVertex(vp, ov)) {
      return;
    }
    raw.push_back(ov);
  }
  SubmitOverlayBatch(base, device_addr, prim_type, raw);
}

}  // namespace

void RecordNonIndexedDraw(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                          uint32_t prim_type, uint32_t start_vertex, uint32_t vertex_count) {
  if (!g_capture_ready.load(std::memory_order_acquire) || !base || !SceneCaptureEnabled() ||
      !rex::graphics::IsNativeRenderActive()) {
    return;
  }
  if (caller_lr == kParticleDrawCaller) {
    RecordParticleDraw(base, device_addr, prim_type, start_vertex, vertex_count);
    return;
  }
  if (caller_lr == kStripDrawCaller) {
    RecordGlowStripDraw(base, device_addr, prim_type, start_vertex, vertex_count);
    return;
  }
  // APT/Flash 2D HUD & RenderWare RwIm2D text/prompts submit 28-byte RwIm2DVertex
  // draws (x, y, z, rhw, ARGB, u, v in 1280x720 screen space) via RwD3D9DrawPrimitive
  // (sub_823F4B60, lr=0x823F4C00).
  if (caller_lr != kIm2DDrawCaller) {
    return;
  }
  if (vertex_count < 3u || vertex_count > 16384u) {
    return;
  }
  if (prim_type != 4u && prim_type != 5u && prim_type != 6u && prim_type != 13u) {
    return;
  }
  // Skip stencil-mask-only draws.
  if (ColorWritesOff(base, device_addr)) {
    return;
  }
  if (!IsGuestRangeReadable(device_addr + 12520u, 1) ||
      !IsGuestRangeReadable(device_addr + 1912u, 8)) {
    return;
  }
  const uint32_t stride_b = uint32_t(*GuestToHost(base, device_addr + 12520u)) * 4u;
  if (stride_b != 28u) {
    return;
  }
  const uint32_t vb_w0 = LoadGuestU32(base, device_addr + 1912u);
  const uint32_t vb_phys = vb_w0 & 0x1FFFFFFCu;
  const uint8_t* phys_base = GetPhysicalMemBase();
  const uint64_t end_off = uint64_t(vb_phys) + uint64_t(start_vertex + vertex_count) * 28ull;
  if (!phys_base || vb_phys == 0 || end_off > 0x20000000ull) {
    return;
  }

  std::vector<CapturedOverlay2DVertex> raw(vertex_count);
  for (uint32_t i = 0; i < vertex_count; ++i) {
    const uint8_t* vp = phys_base + vb_phys + uint64_t(start_vertex + i) * 28ull;
    if (!DecodeIm2DVertex(vp, raw[i])) {
      return;
    }
  }
  SubmitOverlayBatch(base, device_addr, prim_type, raw);
}

// Reads the caster pass's projection (VS c0-c3). Returns false if unreadable.
bool LoadShadowProjection(const uint8_t* base, uint32_t device, float out[16]) {
  constexpr uint32_t kVertexConstantShadowOffset = 0x780;
  const uint32_t addr = device + kVertexConstantShadowOffset;
  if (!IsGuestRangeReadable(addr, 64)) {
    return false;
  }
  for (uint32_t i = 0; i < 16; ++i) {
    out[i] = LoadGuestFloat(base, addr + i * 4);
    if (!IsFinite(out[i])) return false;
  }
  return true;
}

// The top-down character map measures depth along world y only.
bool IsTopDownProjection(const float m[16]) {
  return std::fabs(m[8]) < 1e-4f && std::fabs(m[10]) < 1e-4f && std::fabs(m[9]) > 1e-4f;
}

void StoreShadowProjection(const float m[16], bool top_down) {
  CapturedLighting& lighting = g_accumulating.lighting;
  bool& has = top_down ? lighting.has_topdown_shadow : lighting.has_sun_shadow;
  float* dst = top_down ? lighting.topdown_shadow : lighting.sun_shadow;
  has = true;
  std::copy(m, m + 16, dst);
}

// The game's sub_82706378 draws shadow casters. Characters go to the top-down
// map (native draws them from their skinned scene items); static props go to the
// sun map, which native only learns about here.
void RecordShadowCasterDraw(const uint8_t* base, uint32_t device_addr,
                            uint32_t prim_type, int32_t base_vertex,
                            uint32_t start_index, uint32_t prim_count) {
  float projection[16];
  if (!LoadShadowProjection(base, device_addr, projection)) {
    return;
  }
  const bool top_down = IsTopDownProjection(projection);
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  if (!t_recording_cmdbuf) {
    StoreShadowProjection(projection, top_down);
  }
  if (top_down || t_active_scope.skinned) {
    return;
  }
  CapturedDrawItem item{};
  item.mesh = t_active_scope.alloc;
  item.world = t_active_scope.world;
  item.prim_type = prim_type;
  item.base_vertex = base_vertex;
  item.start_index = start_index;
  item.prim_count = prim_count;
  item.shadow_only = true;
  item.casts_shadow = true;
  if (t_recording_cmdbuf) {
    g_cmdbuf_draws[t_recording_cmdbuf].push_back(item);
    return;
  }
  if (g_accumulating.draws.size() < kMaxCapturedDrawsPerFrame) {
    g_accumulating.draws.push_back(item);
  }
}

// The character vertex shader (5DB96C8D02C3ABAF) adds up to six morph targets
// (mouth and face shapes) to the position before skinning when VS c39.w is set.
// Weights are c38.xyzw and c39.xy; each target is a big-endian float3 offset per
// vertex in vertex streams 1-6, which sit in fetch constants 94 down to 89.
struct MorphTarget {
  const uint8_t* data = nullptr;
  uint32_t vertices = 0;
  float weight = 0.0f;
};

uint32_t LoadMorphTargets(const uint8_t* base, uint32_t device, MorphTarget targets[6]) {
  constexpr uint32_t kFetchConstantOffset = 1152;
  float weights[8];
  const uint8_t* phys = GetPhysicalMemBase();
  if (!phys || !LoadVertexConstant(base, device, 38, weights) ||
      !LoadVertexConstant(base, device, 39, weights + 4) || weights[7] <= 0.5f) {
    return 0;
  }
  uint32_t count = 0;
  for (uint32_t i = 0; i < 6; ++i) {
    const uint32_t fetch_addr = device + kFetchConstantOffset + (94u - i) * 8u;
    const uint32_t word0 = LoadGuestU32(base, fetch_addr);
    const uint32_t address = word0 & 0x1FFFFFFCu;
    const uint32_t bytes = ((LoadGuestU32(base, fetch_addr + 4) >> 2) & 0xFFFFFFu) * 4u;
    if (std::abs(weights[i]) < 1e-4f || (word0 & 3u) != 3u || address == 0 ||
        uint64_t(address) + bytes > 0x20000000ull) {
      continue;
    }
    targets[count++] = {phys + address, bytes / 12u, weights[i]};
  }
  return count;
}

// Blends the draw's morph targets on the CPU and stores the offsets in the bone
// buffer, four float4 offsets per entry, for the scene vertex shader.
void AppendMorphOffsets(const uint8_t* base, uint32_t device, CapturedDrawItem& item) {
  constexpr uint32_t kMaxMorphVertices = 65536;
  MorphTarget targets[6];
  const uint32_t count = LoadMorphTargets(base, device, targets);
  if (count == 0) {
    return;
  }
  uint32_t vertices = kMaxMorphVertices;
  for (uint32_t t = 0; t < count; ++t) {
    vertices = std::min(vertices, targets[t].vertices);
  }
  const size_t first = g_accumulating.bones.size();
  const size_t entries = (size_t(vertices) + 3u) / 4u;
  if (vertices == 0 || first + entries > kMaxCapturedBonesPerFrame) {
    return;
  }
  g_accumulating.bones.resize(first + entries);
  float* out = g_accumulating.bones[first].data();
  for (uint32_t t = 0; t < count; ++t) {
    for (uint32_t v = 0; v < vertices * 3u; ++v) {
      out[(v / 3u) * 4u + v % 3u] += targets[t].weight *
                                     LoadBigEndianFloat(targets[t].data + v * 4u);
    }
  }
  item.morph_offset = uint32_t(first);
  item.morph_vertices = vertices;
}

void RecordIndexedDrawInActiveScope(const uint8_t* base, uint32_t device_addr, uint32_t caller_lr,
                                    uint32_t prim_type, int32_t base_vertex, uint32_t start_index,
                                    uint32_t prim_count) {
  if (!t_active_scope.active) {
    if (caller_lr == kIm2DIndexedDrawCaller) {
      RecordIndexedOverlayDraw(base, device_addr, prim_type, base_vertex, start_index, prim_count);
    }
    return;
  }
  if (prim_count == 0 || prim_count > 500000) {
    return;
  }
  if (t_active_scope.shadow_caster) {
    RecordShadowCasterDraw(base, device_addr, prim_type, base_vertex, start_index,
                           prim_count);
    return;
  }
  // The game's depth pre-pass (return address 0x826FF588) draws the world with color
  // writes off; drawn in color, it z-fights the real draw with a stale ink id.
  if (ColorWritesOff(base, device_addr)) {
    return;
  }

  // Locate matching submesh descriptor in the active EA mesh section.
  uint32_t mat_index = 0;
  uint32_t shader_index = 0;
  uint32_t matched_sub_addr = 0;
  for (uint32_t i = 0; i < t_active_scope.total_submeshes; ++i) {
    const uint32_t sub_addr = t_active_scope.submesh_array + i * 36;
    if (!IsGuestRangeReadable(sub_addr, 36)) {
      continue;
    }
    if (LoadGuestU32(base, sub_addr + 12) == prim_type &&
        int32_t(LoadGuestU32(base, sub_addr + 16)) == base_vertex &&
        LoadGuestU32(base, sub_addr + 20) == start_index &&
        LoadGuestU32(base, sub_addr + 24) == prim_count) {
      mat_index = LoadGuestU32(base, sub_addr + 0);
      shader_index = LoadGuestU32(base, sub_addr + 4);
      matched_sub_addr = sub_addr;
      break;
    }
  }

  CapturedDrawItem item{};
  item.mesh = t_active_scope.alloc;
  item.world = t_active_scope.world;
  item.object_id = (t_active_scope.atomic ^ (mat_index * 2654435761u)) & 0xFFFFu;
  item.prim_type = prim_type;
  item.base_vertex = base_vertex;
  item.start_index = start_index;
  item.prim_count = prim_count;
  item.skinned = t_active_scope.skinned;
  CaptureInkId(base, device_addr, item);
  CaptureShaderSwitches(base, device_addr, item);

  // 1. Primary clean-room lookup: read this submesh's exact diffuse albedo
  //    texture directly from its EA shader parameter block (sub_82831C18 / sub_82831A38).
  if (matched_sub_addr) {
    CaptureEaShaderBlockMaterial(base, t_active_scope.mesh_section, shader_index, item);
    CaptureDetailIntensity(base, device_addr, item);
    CaptureGlassOpacity(base, device_addr, item);
    CaptureRasterState(base, device_addr, item);
    CaptureBumpToonConstants(base, device_addr, item);
    CaptureCharacterRimConstants(base, device_addr, item);
  }
  // 2. Fallback: RpMaterial -> RwTexture -> RwRaster (for legacy/water materials),
  //    or live D3DDevice sampler 0 when not a screen/LUT target.
  if (t_active_scope.mat_list && mat_index < 256 &&
      IsGuestRangeReadable(t_active_scope.mat_list + mat_index * 4, 4)) {
    const uint32_t mat_ptr = LoadGuestU32(base, t_active_scope.mat_list + mat_index * 4);
    if (mat_ptr && IsGuestRangeReadable(mat_ptr, 12)) {
      if (!item.albedo_tex.valid) {
        CaptureMaterialTexture(base, mat_ptr, item.albedo_tex);
      }
      ReadMaterialFlags(base, mat_ptr, item.is_transparent);
      // RenderWare RpMaterial stores RwRGBA diffuse color at offset +4 (r,g,b,a bytes).
      const uint8_t* rgba = GuestToHost(base, mat_ptr + 4);
      if (rgba[3] > 0 && rgba[3] < 250) {
        item.is_transparent = true;
        item.base_color[3] = float(rgba[3]) / 255.0f;
      }
    }
  }
  if (IsUnlitGlassShader(item.pixel_shader)) {
    item.glass = true;
    item.is_transparent = true;
    CaptureGlassOpacity(base, device_addr, item);
  }
  if (t_active_scope.force_transparent) {
    item.is_transparent = true;
    // If a submesh is submitted in the transparent pass (sub_82701220) with a texture format
    // that carries no smooth alpha channel (e.g. DXT1/B5G6R5 or XRGB8 swizzle=kOne shop glass)
    // and RpMaterial alpha is 255, apply a subtle glass translucency so interiors remain visible.
    if (!item.glass && (item.base_color[3] <= 0.0f || item.base_color[3] >= 0.99f)) {
      const uint32_t xfmt = item.albedo_tex.valid ? (item.albedo_tex.fetch[1] & 63u) : 0u;
      const uint32_t alpha_swiz =
          item.albedo_tex.valid ? ((item.albedo_tex.fetch[3] >> 10) & 7u) : 5u;
      const bool no_smooth_alpha = !item.albedo_tex.valid || xfmt == 4u || xfmt == 18u ||
                                   xfmt == 51u || alpha_swiz == 5u;
      if (no_smooth_alpha) {
        item.base_color[3] = 0.16f;
      }
    }
  }
  if (!item.albedo_tex.valid) {
    CapturedTextureInfo dev0{};
    if (CaptureTextureFromDeviceSlot(base, device_addr, 0, dev0) &&
        !(dev0.width == 1280 && dev0.height == 720) && !(dev0.width == 64 && dev0.height == 8)) {
      item.albedo_tex = dev0;
    }
  }

  // The game's shadow map holds only characters; the static world casts nothing.
  item.casts_shadow = item.skinned && !item.is_transparent;
  if (item.albedo_tex.valid) {
    item.base_color[0] = item.base_color[1] = item.base_color[2] = 1.0f;
    if (item.base_color[3] <= 0.0f) item.base_color[3] = 1.0f;
  } else {
    const uint32_t h = (t_active_scope.alloc.alloc_addr >> 4) ^ (mat_index * 0x9E3779B9u);
    item.base_color[0] = 0.55f + 0.35f * float((h >> 0) & 0xFF) / 255.0f;
    item.base_color[1] = 0.55f + 0.35f * float((h >> 8) & 0xFF) / 255.0f;
    item.base_color[2] = 0.50f + 0.35f * float((h >> 16) & 0xFF) / 255.0f;
    if (item.base_color[3] <= 0.0f) item.base_color[3] = 1.0f;
  }
  if (item.water) {  // Opacity is vertex alpha alone; the layers carry the color.
    item.is_transparent = true;
    item.alpha_cutout = 0.0f;
    item.base_color[0] = item.base_color[1] = item.base_color[2] = item.base_color[3] = 1.0f;
  }

  const bool has_skin_palette = t_active_scope.skinned &&
                                t_last_skin_palette.atomic == t_active_scope.atomic &&
                                t_last_skin_palette.palette_addr != 0 &&
                                t_active_scope.section_bone_count > 0 &&
                                t_active_scope.section_bone_count <= 256;

  std::lock_guard<std::mutex> lock(g_scene_mutex);
  if (t_recording_cmdbuf) {
    g_cmdbuf_draws[t_recording_cmdbuf].push_back(item);
    return;
  }
  if (!g_accumulating.camera.valid) {
    CaptureCameraLocked(base, g_accumulating.camera);
  }
  if (g_accumulating.draws.size() >= kMaxCapturedDrawsPerFrame) {
    return;
  }

  // Upload whole-skeleton bone palette once per scope if <= 64 bones.
  if (has_skin_palette && t_active_scope.section_bone_count <= 64) {
    if (!t_active_scope.shared_bones_uploaded &&
        g_accumulating.bones.size() + t_active_scope.section_bone_count <=
            kMaxCapturedBonesPerFrame) {
      const uint32_t base_off = uint32_t(g_accumulating.bones.size());
      bool ok = true;
      for (uint32_t b = 0; b < t_active_scope.section_bone_count; ++b) {
        std::array<float, 16> m{};
        if (!LoadBoneMatrix4x4(base, t_last_skin_palette.palette_addr + b * 64, m)) {
          ok = false;
          break;
        }
        g_accumulating.bones.push_back(m);
      }
      if (ok) {
        t_active_scope.shared_bone_offset = base_off;
        t_active_scope.shared_bone_count = t_active_scope.section_bone_count;
      } else {
        g_accumulating.bones.resize(base_off);
      }
      t_active_scope.shared_bones_uploaded = true;
    }
    if (t_active_scope.shared_bone_count > 0) {
      item.bone_offset = t_active_scope.shared_bone_offset;
      item.bone_count = t_active_scope.shared_bone_count;
    }
  } else if (has_skin_palette && t_active_scope.section_bone_count > 64 && matched_sub_addr) {
    // Per-submesh bone-run remap matching sub_826FE710(run_count, run_table, palette).
    const uint32_t run_count = LoadGuestU32(base, matched_sub_addr + 28);
    const uint32_t run_table = LoadGuestU32(base, matched_sub_addr + 32);
    if (run_count > 0 && run_count <= 64 && run_table &&
        IsGuestRangeReadable(run_table, run_count * 2)) {
      const uint32_t base_off = uint32_t(g_accumulating.bones.size());
      const uint8_t* runs = GuestToHost(base, run_table);
      uint32_t copied = 0;
      bool ok = true;
      for (uint32_t r = 0; r < run_count && ok; ++r) {
        const uint32_t first_bone = runs[r * 2 + 0];
        const uint32_t count = runs[r * 2 + 1];
        for (uint32_t k = 0; k < count; ++k) {
          if (copied >= 64 || g_accumulating.bones.size() >= kMaxCapturedBonesPerFrame) {
            ok = false;
            break;
          }
          std::array<float, 16> m{};
          if (!LoadBoneMatrix4x4(base, t_last_skin_palette.palette_addr + (first_bone + k) * 64,
                                 m)) {
            ok = false;
            break;
          }
          g_accumulating.bones.push_back(m);
          ++copied;
        }
      }
      if (ok && copied > 0) {
        item.bone_offset = base_off;
        item.bone_count = copied;
      } else {
        g_accumulating.bones.resize(base_off);
      }
    }
  }
  if (item.skinned) {
    AppendMorphOffsets(base, device_addr, item);
  }

  g_accumulating.draws.push_back(item);
  ++t_active_scope.recorded_draws;
}

const uint8_t* GetGuestMemBase() {
  if (!g_runtime || !g_runtime->memory()) {
    return nullptr;
  }
  return g_runtime->memory()->virtual_membase();
}

const uint8_t* GetPhysicalMemBase() {
  if (!g_runtime || !g_runtime->memory()) {
    return nullptr;
  }
  return g_runtime->memory()->physical_membase();
}

bool IsGuestRangeReadable(uint32_t addr, uint32_t size) {
  if (!g_runtime || !g_runtime->memory() || !addr || !size) {
    return false;
  }
  if (uint64_t(addr) + size > 0x100000000ull) {
    return false;
  }
  auto* heap = g_runtime->memory()->LookupHeap(addr);
  if (!heap) {
    return false;
  }
  rex::memory::HeapAllocationInfo info{};
  if (!heap->QueryRegionInfo(addr, &info)) {
    return false;
  }
  if (!(info.state & rex::memory::kMemoryAllocationCommit) ||
      !(info.protect & rex::memory::kMemoryProtectRead)) {
    return false;
  }
  const uint32_t offset = addr & (heap->page_size() - 1);
  return info.region_size >= uint64_t(offset) + size;
}

void PublishCapturedScene() {
  if (!g_capture_ready.load(std::memory_order_acquire)) {
    return;
  }
  const uint8_t* base = GetGuestMemBase();
  // The photo mode pauses the clock too, but the level stays on screen.
  const bool paused_menu = base && IsGuestRangeReadable(kClockPausedAddr, 4) &&
                           LoadGuestU32(base, kClockPausedAddr) == 1u &&
                           !FreecamWorldFrozen();
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  BuildParticleBatches(g_accumulating);
  BuildGlowStripBatches(g_accumulating);
  if (!paused_menu && !g_accumulating.draws.empty() && g_accumulating.camera.valid) {
    g_empty_publish_streak = 0;
    g_published.sequence = ++g_sequence;
    g_published.camera = g_accumulating.camera;
    g_published.lighting = g_accumulating.lighting;
    g_published.lighting.has_light_dir = g_has_light_dir;
    std::copy(g_light_dir.begin(), g_light_dir.end(), g_published.lighting.light_dir);
    g_published.draws.swap(g_accumulating.draws);
    g_published.bones.swap(g_accumulating.bones);
    g_published.overlay_batches.swap(g_accumulating.overlay_batches);
    g_published.overlay_vertices.swap(g_accumulating.overlay_vertices);
    g_published.particle_batches.swap(g_accumulating.particle_batches);
    g_published.particle_vertices.swap(g_accumulating.particle_vertices);
  } else if (paused_menu || ++g_empty_publish_streak >= 3) {
    // Pause menu is open or 3+ consecutive frames had no 3D gameplay meshes (FMV/2D menu):
    // clear published scene so the native renderer yields cleanly to emulated UI without
    // single-frame flashing on transient frames.
    g_published.camera = {};
    g_published.lighting = {};
    g_published.draws.clear();
    g_published.bones.clear();
    g_published.overlay_batches.clear();
    g_published.overlay_vertices.clear();
    g_published.particle_batches.clear();
    g_published.particle_vertices.clear();
  }
  g_accumulating.draws.clear();
  g_accumulating.bones.clear();
  g_accumulating.overlay_batches.clear();
  g_accumulating.overlay_vertices.clear();
  g_accumulating.particle_batches.clear();
  g_accumulating.particle_vertices.clear();
  g_accumulating.camera = {};
  g_accumulating.lighting = {};
  g_cmdbufs_replayed_this_frame.clear();
}

void BeginCommandBufferCapture(uint32_t cmdbuf) {
  t_recording_cmdbuf = cmdbuf;
  if (!cmdbuf) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  g_cmdbuf_draws[cmdbuf].clear();
}

void EndCommandBufferCapture() {
  t_recording_cmdbuf = 0;
}

void ReplayCommandBufferCapture(const uint8_t* base, uint32_t device, uint32_t cmdbuf) {
  if (!g_capture_ready.load(std::memory_order_acquire) || !SceneCaptureEnabled() ||
      !rex::graphics::IsNativeRenderActive()) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  const auto it = g_cmdbuf_draws.find(cmdbuf);
  if (it == g_cmdbuf_draws.end() || !g_cmdbufs_replayed_this_frame.insert(cmdbuf).second) {
    return;
  }
  float object[4] = {};
  uint32_t ink_id = 0;
  const bool has_ink_id = LoadPixelConstant(base, device, 40, object) &&
                          InkIdFromConstant(object[0], ink_id);
  // The game uploads the live world matrix (including spinning props and
  // collectibles) into VS c12..c14 (column-major) before each replay. Sky dome
  // (49EB/FC18) and shadow casters do not use c12..c14.
  float c12[4] = {}, c13[4] = {}, c14[4] = {};
  bool has_live_world = LoadVertexConstant(base, device, 12, c12) &&
                        LoadVertexConstant(base, device, 13, c13) &&
                        LoadVertexConstant(base, device, 14, c14);
  if (has_live_world) {
    const float r0 = c12[0] * c12[0] + c13[0] * c13[0] + c14[0] * c14[0];
    const float r1 = c12[1] * c12[1] + c13[1] * c13[1] + c14[1] * c14[1];
    const float r2 = c12[2] * c12[2] + c13[2] * c13[2] + c14[2] * c14[2];
    has_live_world = r0 > 1e-6f && r1 > 1e-6f && r2 > 1e-6f;
  }
  for (const CapturedDrawItem& item : it->second) {
    if (g_accumulating.draws.size() >= kMaxCapturedDrawsPerFrame) {
      return;
    }
    g_accumulating.draws.push_back(item);
    CapturedDrawItem& dst = g_accumulating.draws.back();
    if (has_live_world && !dst.sky_clouds && !dst.shadow_only) {
      dst.world[0] = c12[0];
      dst.world[4] = c12[1];
      dst.world[8] = c12[2];
      dst.world[12] = c12[3];
      dst.world[1] = c13[0];
      dst.world[5] = c13[1];
      dst.world[9] = c13[2];
      dst.world[13] = c13[3];
      dst.world[2] = c14[0];
      dst.world[6] = c14[1];
      dst.world[10] = c14[2];
      dst.world[14] = c14[3];
      dst.world[3] = 0.0f;
      dst.world[7] = 0.0f;
      dst.world[11] = 0.0f;
      dst.world[15] = 1.0f;
    }
    if (dst.sky_clouds) {
      ScrollSkyClouds(base, device, dst);
    }
    if (dst.water) {
      ScrollWater(base, device, dst);
    }
    if (dst.ink_id_at_replay && has_ink_id) {
      dst.object_id = ink_id;
    }
    if (dst.glass) {
      CaptureGlassOpacity(base, device, dst);
    }
  }
}

bool ConsumeCapturedScene(NativeFrameScene& out) {
  std::lock_guard<std::mutex> lock(g_scene_mutex);
  out = g_published;
  return out.camera.valid && !out.draws.empty();
}

}  // namespace simpsons::native

REX_FUNC(sub_826FE7C8) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_826FE7C8(ctx, base);
    return;
  }
  const uint32_t atomic = ctx.r3.u32;
  const uint32_t bone_count = ctx.r4.u32;
  __imp__sub_826FE7C8(ctx, base);
  if (rex::graphics::IsNativeRenderActive()) {
    simpsons::native::RecordSkinPaletteResult(atomic, bone_count, ctx.r3.u32);
  }
}

REX_FUNC(sub_826FF4C8) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_826FF4C8(ctx, base);
    return;
  }
  // sub_82740680 checks bit 6 (0x40) of 0x82D6CC98 for depth/shadow prepass vs main color pass.
  const bool is_color_pass =
      !simpsons::native::IsGuestRangeReadable(0x82D6CC98, 4) ||
      ((simpsons::LoadGuestU32(base, 0x82D6CC98) & 0x40u) == 0);
  simpsons::native::ActiveMeshScope prev{};
  if (is_color_pass) {
    simpsons::native::BeginActiveMeshScope(base, ctx.r3.u32, ctx.r4.u32, false, false, prev);
  }
  __imp__sub_826FF4C8(ctx, base);
  if (is_color_pass) {
    simpsons::native::EndActiveMeshScope(prev);
  }
}

// Shadow caster pass: (pipeline, atomic, mesh section, ...).
REX_FUNC(sub_82706378) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_82706378(ctx, base);
    return;
  }
  simpsons::native::ActiveMeshScope prev{};
  if (simpsons::native::BeginActiveMeshScope(base, ctx.r5.u32, ctx.r4.u32, false, false,
                                             prev)) {
    simpsons::native::MarkActiveScopeShadowCaster();
  }
  __imp__sub_82706378(ctx, base);
  simpsons::native::EndActiveMeshScope(prev);
}

REX_FUNC(sub_82701220) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_82701220(ctx, base);
    return;
  }
  simpsons::native::ActiveMeshScope prev{};
  simpsons::native::BeginActiveMeshScope(base, ctx.r3.u32, ctx.r4.u32, false, true, prev);
  __imp__sub_82701220(ctx, base);
  simpsons::native::EndActiveMeshScope(prev);
}

REX_FUNC(sub_82700318) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_82700318(ctx, base);
    return;
  }
  simpsons::native::ActiveMeshScope prev{};
  simpsons::native::BeginActiveMeshScope(base, ctx.r3.u32, ctx.r4.u32, true, false, prev);
  __imp__sub_82700318(ctx, base);
  simpsons::native::EndActiveMeshScope(prev);
}

REX_FUNC(sub_82701448) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_82701448(ctx, base);
    return;
  }
  simpsons::native::ActiveMeshScope prev{};
  simpsons::native::BeginActiveMeshScope(base, ctx.r3.u32, ctx.r4.u32, false, false, prev);
  __imp__sub_82701448(ctx, base);
  simpsons::native::EndActiveMeshScope(prev);
}

REX_FUNC(sub_82701638) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_82701638(ctx, base);
    return;
  }
  simpsons::native::ActiveMeshScope prev{};
  simpsons::native::BeginActiveMeshScope(base, ctx.r3.u32, ctx.r4.u32, false, false, prev);
  __imp__sub_82701638(ctx, base);
  simpsons::native::EndActiveMeshScope(prev);
}

// D3DDevice_Swap runs on the thread that issues the frame's draws, so publishing
// here never splits a frame. The swap callback (sub_82453EB0) runs on another
// thread and cut frames mid-recording.
REX_FUNC(sub_824544F0) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_824544F0(ctx, base);
    return;
  }
  simpsons::native::PublishCapturedScene();
  __imp__sub_824544F0(ctx, base);
}

// Begins recording a static command buffer for one RW atomic; returns its handle.
REX_FUNC(sub_826F4D08) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_826F4D08(ctx, base);
    return;
  }
  __imp__sub_826F4D08(ctx, base);
  simpsons::native::BeginCommandBufferCapture(ctx.r3.u32);
}

// Ends the recording started by sub_826F4D08.
REX_FUNC(sub_826F4F58) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_826F4F58(ctx, base);
    return;
  }
  simpsons::native::EndCommandBufferCapture();
  __imp__sub_826F4F58(ctx, base);
}

// D3DDevice_RunCommandBuffer(device, cmdbuf, predication).
REX_FUNC(sub_8245C7A0) {
  if (!simpsons::native::SceneCaptureEnabled()) {
    __imp__sub_8245C7A0(ctx, base);
    return;
  }
  simpsons::native::ReplayCommandBufferCapture(base, ctx.r3.u32, ctx.r4.u32);
  __imp__sub_8245C7A0(ctx, base);
}
