#pragma once
/**
 * @file        native/shaders/native_shaders.h
 * @brief       Clean-room HLSL (D3D12) and GLSL 450 (Vulkan) shaders for the
 *              Simpsons Game data-driven native scene renderer (textured cel,
 *              GPU character skinning, reversed-Z directional shadow maps,
 *              alpha-blended transparency, and ink-outline composite)
 *
 * By matas234 (TheSimpsonsGameRecomp fork).
 */

namespace simpsons::native::shaders {

// ============================================================================
// Scene & Shadow Passes (Reversed-Z Textured Cel + GPU Skinning + 4-Tap PCF)
// ============================================================================

inline constexpr char kSceneHlsl[] = R"HLSL(
cbuffer FrameCB : register(b0) {
  row_major float4x4 g_view_proj;
  row_major float4x4 g_light_view_proj;
  float4 g_camera_pos;
  float4 g_sun_dir;       // xyz = direction to the light, w = shadow_strength (0=off)
  float4 g_cel_params;    // x = N.L threshold, y = shadowed, z = facing away
  float4 g_shadow_params; // x = shadow fade, y = ink fade, w = 1/shadow_dim
  row_major float4x4 g_sun_view_proj;  // Sun map (props), right half of the atlas
};

cbuffer DrawCB : register(b1) {
  row_major float4x4 g_world;
  float4 g_base_color;
  float4 g_object_meta;   // x = ink id, y = alpha_cutout, z = unlit, w = bone_offset
  float4 g_skin_meta;     // x = bone_count, y = detail_has_alpha, z = alpha blended
  float4 g_detail_params;   // xy = uv scale (c47), z = intensity (c49.w, >0 = active)
  float4 g_detail_contrast; // rgb = contrast (c46), w = world projection flag
  float4 g_detail_bias;     // rgb = bias (c45)
  float4 g_toon_light;      // bump toon c44
  float4 g_toon_bands;      // bump toon c45
  float4 g_toon_params;     // bump toon c46
  float4 g_toon_spec;       // x = c47.x, y = c47.y, z = c50.x, w = 1 toon, 2 character
  float4 g_albedo_params;   // x = PaletteMode, y = receives shadow, z = N.L band
  float4 g_morph_meta;      // x = first bones entry of the morph offsets, y = vertices,
                            // z = 1: the shader packs direct color (PackDirectColor)
};

struct BoneMat {
  float4 r0;
  float4 r1;
  float4 r2;
  float4 r3;
};

Texture2D<float4> g_albedo : register(t0);
StructuredBuffer<BoneMat> g_bones : register(t1);
Texture2D<float> g_shadow_map : register(t2);
Texture2D<float4> g_detail : register(t3);
Texture2D<float4> g_clouds[2] : register(t4);
SamplerState g_albedo_sampler : register(s0);
SamplerComparisonState g_shadow_sampler : register(s1);

struct VsInput {
  float3 pos : POSITION;
  float3 normal : NORMAL;
  float2 uv : TEXCOORD0;
  float4 weights : BLENDWEIGHT;
  uint4 indices : BLENDINDICES;
  float4 color : COLOR0;
  float2 uv1 : TEXCOORD1;
  uint vertex_id : SV_VertexID;
};

struct VsOutput {
  float4 clip_pos : SV_POSITION;
  float3 world_pos : TEXCOORD0;
  float3 world_normal : TEXCOORD1;
  float2 uv : TEXCOORD2;
  float4 vtx_flags : TEXCOORD3;
  float4 shadow_clip : TEXCOORD4;
  float2 uv1 : TEXCOORD5;
};

struct PsOutput {
  float4 hdr_color : SV_Target0;
  float4 edge_data : SV_Target1;
};

float3 MulBonePos(BoneMat m, float3 p) {
  return p.x * m.r0.xyz + p.y * m.r1.xyz + p.z * m.r2.xyz + m.r3.xyz;
}

float3 MulBoneDir(BoneMat m, float3 n) {
  return n.x * m.r0.xyz + n.y * m.r1.xyz + n.z * m.r2.xyz;
}

void ApplySkinning(VsInput input, out float3 out_pos, out float3 out_nrm) {
  out_pos = input.pos;
  out_nrm = input.normal;
  uint bone_count = uint(g_skin_meta.x + 0.5f);
  if (bone_count > 0u) {
    uint base_bone = uint(g_object_meta.w + 0.5f);
    float4 w = input.weights;
    float wsum = w.x + w.y + w.z + w.w;
    if (wsum > 1e-4f) {
      w /= wsum;
      uint4 idx = min(input.indices, uint4(bone_count - 1u, bone_count - 1u,
                                           bone_count - 1u, bone_count - 1u));
      BoneMat m0 = g_bones[base_bone + idx.x];
      BoneMat m1 = g_bones[base_bone + idx.y];
      BoneMat m2 = g_bones[base_bone + idx.z];
      BoneMat m3 = g_bones[base_bone + idx.w];
      out_pos = MulBonePos(m0, input.pos) * w.x + MulBonePos(m1, input.pos) * w.y +
                MulBonePos(m2, input.pos) * w.z + MulBonePos(m3, input.pos) * w.w;
      out_nrm = MulBoneDir(m0, input.normal) * w.x + MulBoneDir(m1, input.normal) * w.y +
                MulBoneDir(m2, input.normal) * w.z + MulBoneDir(m3, input.normal) * w.w;
    }
  }
}

float4 vs_shadow(VsInput input) : SV_POSITION {
  float3 local_pos, local_nrm;
  ApplySkinning(input, local_pos, local_nrm);
  float4 wp = mul(float4(local_pos, 1.0f), g_world);
  if (g_skin_meta.w > 0.5f) {
    return mul(wp, g_sun_view_proj);
  }
  return mul(wp, g_light_view_proj);
}

// Character faces: the game's blended morph offsets, packed four per bones entry.
float3 MorphOffset(uint vertex_id) {
  if (vertex_id >= uint(g_morph_meta.y + 0.5f)) {
    return float3(0.0f, 0.0f, 0.0f);
  }
  BoneMat m = g_bones[uint(g_morph_meta.x + 0.5f) + vertex_id / 4u];
  float4 rows[4] = {m.r0, m.r1, m.r2, m.r3};
  return rows[vertex_id % 4u].xyz;
}

VsOutput vs_main(VsInput input) {
  VsOutput o;
  float3 local_pos, local_nrm;
  input.pos += MorphOffset(input.vertex_id);
  ApplySkinning(input, local_pos, local_nrm);

  float4 wp = mul(float4(local_pos, 1.0f), g_world);
  o.world_pos = wp.xyz;
  o.clip_pos = mul(wp, g_view_proj);
  // The sky (49EB, VS FC18) sits on the far plane, so it fills only what nothing
  // else drew: the far backdrop behind it stays visible.
  if (g_albedo_params.w > 1.5f) {
    o.clip_pos.z = 0.0f;
  }
  float3 wn = mul(float4(local_nrm, 0.0f), g_world).xyz;
  float len = length(wn);
  o.world_normal = len > 1e-5f ? (wn / len) : float3(0.0f, 0.0f, 0.0f);
  o.uv = input.uv;
  o.uv1 = input.uv1;
  o.vtx_flags = input.color;
  // Normal-offset shadow coordinates to eliminate self-shadow acne.
  float4 swp = float4(wp.xyz + o.world_normal * 0.04f, 1.0f);
  o.shadow_clip = mul(swp, g_light_view_proj);
  return o;
}

// Detail layer coordinates as the game's world vertex shader makes them: uv0, or
// world position projected along the dominant normal axis (z first, then y).
float2 DetailUv(float3 n, float3 world_pos, float2 uv) {
  if (g_detail_contrast.w <= 0.5f) {
    return uv * g_detail_params.xy;
  }
  float3 an = abs(n);
  float2 projected = (an.z > max(an.x, an.y)) ? world_pos.xy
                   : (an.y > an.x)            ? world_pos.xz
                                              : world_pos.yz;
  return projected * g_detail_params.xy;
}

// The game's detail blend: scale by 1 + sign(d) * saturate(|d| * contrast) with
// d = detail - bias, then by the intensity.
float3 ApplyDetail(float3 base_rgb, float3 detail) {
  float3 d = detail - g_detail_bias.rgb;
  float3 factor = 1.0f + sign(d) * saturate(abs(d) * g_detail_contrast.rgb);
  return saturate(base_rgb * factor * g_detail_params.z);
}

float ShadowTap(float2 uv, float cmp_z) {
  return g_shadow_map.SampleCmpLevelZero(g_shadow_sampler, uv, cmp_z);
}

// The shadow texture is an atlas: half 0 = top-down characters, 1 = sun props.
float SampleShadowPcf(float4 shadow_clip, float half_index) {
  if (g_sun_dir.w <= 0.001f || abs(shadow_clip.w) < 1e-5f) {
    return 1.0f;
  }
  float3 ndc = shadow_clip.xyz / shadow_clip.w;
  float2 suv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
  if (suv.x <= 0.01f || suv.x >= 0.99f || suv.y <= 0.01f || suv.y >= 0.99f ||
      ndc.z <= 0.001f || ndc.z >= 0.999f) {
    return 1.0f;
  }
  suv.x = (suv.x + half_index) * 0.5f;
  // The game's 3x3 compare grid blended by frac(uv * size) equals four
  // bilinear compare taps half a texel from the center.
  float2 t = float2(0.25f, 0.5f) * g_shadow_params.w;
  float cmp_z = ndc.z + 0.0004f;  // Reversed-Z: closer to light = larger Z
  float vis = 0.0f;
  vis += ShadowTap(suv + t * float2(-1.0f, -1.0f), cmp_z);
  vis += ShadowTap(suv + t * float2( 1.0f, -1.0f), cmp_z);
  vis += ShadowTap(suv + t * float2(-1.0f,  1.0f), cmp_z);
  vis += ShadowTap(suv + t * float2( 1.0f,  1.0f), cmp_z);
  return lerp(1.0f, vis * 0.25f, saturate(g_sun_dir.w));
}

// Direction of increasing u on the surface, from screen-space derivatives.
float3 SurfaceTangent(float3 N, float3 world_pos, float2 uv) {
  float3 dp1 = ddx(world_pos);
  float3 dp2 = ddy(world_pos);
  float2 duv1 = ddx(uv);
  float2 duv2 = ddy(uv);
  float3 t = cross(dp2, N) * duv1.x + cross(N, dp1) * duv2.x;
  t *= sign(dot(N, cross(dp1, dp2)));
  t -= N * dot(N, t);
  float len = length(t);
  return len > 1e-8f ? t / len : float3(1.0f, 0.0f, 0.0f);
}

// Direct-color shaders (E170, E902, D477, E1C2, FB2D, 0E75) store red, green as
// 5-bit fields in one 10-bit channel and the composite reads them back; this
// reproduces what it gets (bands, green's field leaking into red, and both red
// and green snapping to 1.0 above 0.95 as in 346B23B40037EB24).
float3 PackDirectColor(float3 color) {
  float2 q = floor(min(color.rg, 0.96f) * 32.0f);
  float red = (32.0f * q.x + q.y) / 1023.0f;
  color.r = red >= 0.95f ? 1.0f : red;
  float green = q.y / 32.0f + 1.0f / 64.0f;
  color.g = green >= 0.95f ? 1.0f : green;
  return color;
}

// The game's bump toon shader (E1C255A88844EA9B): banded N.L against its own
// light vector plus a cut-off toon specular, written as a direct color.
float3 ShadeBumpToon(VsOutput input, float3 base_rgb, float base_alpha) {
  float3 N = normalize(input.world_normal);
  float3 light = g_toon_light.w > 0.5f ? g_sun_dir.xyz : -N;
  light = length(g_toon_light.xyz) > 0.1f ? g_toon_light.xyz : light;
  float3 T = SurfaceTangent(N, input.world_pos, input.uv);
  float3 tn = g_detail.Sample(g_albedo_sampler, input.uv).rgb * 2.0f - 1.0f;
  float3 n = normalize(tn.x * T + tn.y * cross(N, T) + g_toon_params.x * tn.z * N);
  float facing = saturate(dot(n, light));
  float3 above = float3(facing > g_toon_bands.x, facing > g_toon_bands.y,
                        facing > g_toon_bands.z);
  float band = g_toon_bands.w * (1.0f + above.x + above.y + above.z) * g_toon_params.y;
  float3 l = normalize(light);
  float3 r = normalize(2.0f * abs(dot(n, l)) * n - l);
  float3 v = normalize(g_camera_pos.xyz - input.world_pos);
  float spec = pow(abs(dot(r, v)), g_toon_spec.z) * base_alpha * g_toon_spec.x;
  spec = spec < g_toon_params.z ? 0.0f : spec;
  float3 color = PackDirectColor(saturate(band * base_rgb + spec * g_toon_params.w));
  bool shadowed =
      g_toon_spec.y > 0.5f && SampleShadowPcf(input.shadow_clip, 0.0f) < 0.5f;
  return shadowed ? color * 0.75f : color;
}

// The composite darkens a pixel by c27 when it is in cast shadow and by c25 when
// its material asks for N.L shading and N.L is at most c253.w. Detail materials
// ask through c47.w; native applies N.L to every other material, which matches
// the game better than leaving them flat.
// The character shader (4BF67242D1BAAD3B) writes flat palette colors and flags
// rim bands where the view term below is low: on the side facing its key light
// c32 the composite adds c26 (0.1), on the other side it multiplies by 0.55.
// The lit band uses c33 (offset, bias, threshold), the dark one c40.z, c40.y and
// 0.125. Off when c39.w is set, c47.x <= 0 or vertex red is above 0.9.
float RimBand(float3 N, float3 v, float offset, float bias) {
  float facing = saturate(dot(N, v + float3(offset, 0.0f, 0.0f)));
  float band = (0.2f * facing + bias) / (1.0f + bias);
  return band * band;
}

// x multiplies the color, y is added to it.
float2 CharacterRim(float3 N, float3 world_pos, float4 vtx_flags) {
  if (abs(g_toon_spec.w - 2.0f) > 0.5f || g_toon_params.w >= 0.5f ||
      g_toon_spec.x <= 0.0f || vtx_flags.r > 0.9f) {
    return float2(1.0f, 0.0f);
  }
  float3 v = normalize(g_camera_pos.xyz - world_pos);
  if (dot(N, normalize(g_toon_light.xyz)) > 0.0f) {
    bool lit_rim = RimBand(N, v, g_toon_bands.x, g_toon_bands.y) <= g_toon_bands.z;
    return float2(1.0f, lit_rim ? 0.1f : 0.0f);
  }
  bool dark_rim = RimBand(N, v, g_toon_params.y, g_toon_params.x) <= 0.125f;
  return float2(dark_rim ? g_cel_params.z : 1.0f, 0.0f);
}

// The top-down character map lands only on upward-facing surfaces, the sun map
// only on surfaces facing the sun.
float ShadowVisibility(float3 N, float3 L, float4 shadow_clip, float3 world_pos) {
  float top_down = N.y > 0.0f ? SampleShadowPcf(shadow_clip, 0.0f) : 1.0f;
  float4 sun_clip = mul(float4(world_pos, 1.0f), g_sun_view_proj);
  float sun = dot(N, L) > 0.0f ? SampleShadowPcf(sun_clip, 1.0f) : 1.0f;
  return min(top_down, sun);
}

// The game's GPU keeps a zero normal at zero (0 * inf = 0), so N.L is 0 and the
// band fires; the hub's brick decals have zero normals.
float3 NormalizeOrZero(float3 v) {
  float length_squared = dot(v, v);
  return length_squared > 0.0f ? v * rsqrt(length_squared) : float3(0.0f, 0.0f, 0.0f);
}

float CelFactor(float3 N, float3 L, float4 shadow_clip, float3 world_pos, float depth) {
  if (g_skin_meta.x > 0.5f) {
    return 1.0f;  // Characters get no N.L or cast shadow (see CharacterRim).
  }
  // The G-buffer stores cast shadow as an on/off flag, so the game thresholds
  // the filtered visibility.
  float in_light = step(0.5f, ShadowVisibility(N, L, shadow_clip, world_pos));
  float shadow = (1.0f - in_light) * saturate(g_shadow_params.x * depth) *
                 g_albedo_params.y;
  float factor = lerp(1.0f, g_cel_params.y, shadow);
  // The band switch comes from the draw's constants when its shader is known.
  bool uses_facing = g_albedo_params.z > 0.5f
                         ? g_albedo_params.z > 1.5f
                         : g_detail_params.z <= 0.001f || g_detail_params.w > 0.5f;
  if (uses_facing && dot(N, L) <= g_cel_params.x) {
    factor *= g_cel_params.z;
  }
  return factor;
}

// The sky shader (49EB) lays two scrolling cloud layers over the base by alpha.
float3 AddClouds(float3 sky, float2 uv) {
  float4 near_layer = g_clouds[0].Sample(g_albedo_sampler, uv + g_toon_light.xy);
  float4 far_layer = g_clouds[1].Sample(g_albedo_sampler, uv + g_toon_light.zw);
  sky = lerp(sky, near_layer.rgb, near_layer.a);
  return lerp(sky, far_layer.rgb, far_layer.a);
}

// 4 = water, 5 = liquid chocolate (the water's layers, lit).
bool IsWater() { return g_toon_spec.w > 3.5f && g_toon_spec.w < 5.5f; }

// The water shader (D7A9826BB002FEE6): layers t0, t1 at uv * toon_bands +
// toon_light; toon_params is its c42 (x mode, y and z layer alpha scales, w gain).
float3 WaterMix(float2 uv) {
  float2 uv0 = uv * g_toon_bands.xy + g_toon_light.xy;
  float2 uv1 = uv * g_toon_bands.zw + g_toon_light.zw;
  float4 t0 = g_clouds[0].Sample(g_albedo_sampler, uv0);
  float4 t1 = g_clouds[1].Sample(g_albedo_sampler, uv1);
  float a0 = t0.a * g_toon_params.y;
  float a1 = t1.a * g_toon_params.z;
  float3 color = t0.rgb;
  if (g_toon_params.x < 0.5f) {
    color = a0 * t0.rgb + (1.0f - a0) * a1 * t1.rgb;
  } else if (g_toon_params.x < 1.5f) {
    color = a0 * t0.rgb + a1 * t1.rgb;
  } else if (g_toon_params.x < 2.5f) {
    // Foam: layer 0 at both UV sets, plus layer 1's alpha at twice each.
    float3 t0_second = g_clouds[0].Sample(g_albedo_sampler, uv1).rgb;
    float foam = g_clouds[1].Sample(g_albedo_sampler, 2.0f * uv0).a +
                 g_clouds[1].Sample(g_albedo_sampler, 2.0f * uv1).a;
    color = a0 * t0.rgb * t0_second + max(g_toon_params.z * foam - 1.0f, 0.0f);
  }
  return color;
}

// The liquid chocolate (75925DEDE5E2E472) lights the mix through a normal map
// at uv0 * c43.y: c43.z |N.V| mix + c43.w |R.V|^c50.x. detail_bias holds its
// c42 (light, w = use the sun), detail_contrast its c43, toon_spec.x its c50.x.
float3 LightLiquid(VsOutput input, float3 mix) {
  float3 N = normalize(input.world_normal);
  float3 light = g_detail_bias.w > 0.5f ? g_sun_dir.xyz : -N;
  light = length(g_detail_bias.xyz) > 0.1f ? g_detail_bias.xyz : light;
  float2 uv0 = input.uv * g_toon_bands.xy + g_toon_light.xy;
  float4 tn = g_detail.Sample(g_albedo_sampler, uv0 * g_detail_contrast.y) * 2.0f - 1.0f;
  tn *= rsqrt(max(dot(tn, tn), 1e-8f));  // The game normalizes all four channels.
  float3 T = SurfaceTangent(N, input.world_pos, input.uv);
  float3 n = normalize(tn.x * T + tn.y * cross(N, T) + g_detail_contrast.x * tn.z * N);
  float3 l = normalize(light);
  float3 r = normalize(2.0f * abs(dot(n, l)) * n - l);
  float3 v = normalize(g_camera_pos.xyz - input.world_pos);
  float spec = g_detail_contrast.w * pow(abs(dot(r, v)), g_toon_spec.x);
  return g_detail_contrast.z * abs(dot(v, n)) * mix + spec;
}

float3 WaterColor(VsOutput input) {
  float3 color = WaterMix(input.uv);
  if (g_toon_spec.w > 4.5f) {
    color = LightLiquid(input, color);
  }
  return saturate(color * g_toon_params.w);
}


// D477's highlight: V offset by c40.z along world x, reflected about N, against V.
float Gloss(float3 N, float3 world_pos) {
  float3 v = normalize(g_camera_pos.xyz - world_pos);
  float3 l = normalize(v + float3(g_toon_light.x, 0.0f, 0.0f));
  float3 r = normalize(2.0f * dot(N, l) * N - l);
  return g_toon_spec.x * pow(max(dot(r, v), 0.0f), g_toon_spec.z);
}

// Palette cell of a UV pair, as the game's shaders pack it.
float PaletteCell(float2 uv) {
  return floor(32.0f * frac(2.0f * uv.y)) * 32.0f + floor(64.0f * frac(uv.x));
}

// The edge search also counts the palette half (frac(v) >= 0.5, 0.25 in the
// G-buffer .z; 4694 adds 0.125 for the N.L band, below the 0.21 it tests), so a
// fold between the halves inks.
float InkCell(float2 uv) {
  return PaletteCell(uv) + (frac(uv.y) >= 0.5f ? 1056.0f : 0.0f);
}

// The G-buffer fields the game's edge search reads: r = no-ink flag (vertex
// color blue >= 0.9), g = palette mode, b = palette cell (from uv0), a = id
// (c40.x, or c49.z when set). Direct-color shaders write (id + cell of the second
// UV set) / 2046 to a 10-bit channel, so they match a palette mesh of the same
// id when that cell is near the id. The cell reads as zero on meshes without one.
// Mode 3 (FB2DC319A4D877C5) is direct but writes the plain id.
float4 EdgeData(float2 uv0, float2 uv1, float4 vtx_flags) {
  bool palette = g_albedo_params.x > 0.5f && g_albedo_params.x < 1.5f;
  bool plain_id = palette || g_albedo_params.x > 2.5f;
  float id = 0.5f * g_object_meta.x;  // object_meta.x is the id in 1/2046 steps
  float key = floor((plain_id ? id : 0.5f * (id + PaletteCell(uv1))) + 0.5f);
  float cell = palette ? (fmod(InkCell(uv0), 251.0f) + 1.0f) / 255.0f : 0.0f;
  return float4(vtx_flags.b >= 0.9f ? 1.0f : 0.0f, palette ? 1.0f : 0.0f, cell,
                (fmod(key, 251.0f) + 1.0f) / 255.0f);
}

PsOutput ps_main(VsOutput input) {
  float4 texel = g_albedo.Sample(g_albedo_sampler, input.uv);
  // The game reads its palette unfiltered (the composite's point lookup), so
  // blending neighbouring cells would mix unrelated colors.
  if (g_albedo_params.x > 0.5f && g_albedo_params.x < 2.5f) {
    uint tw, th;
    g_albedo.GetDimensions(tw, th);
    int2 texel_pos = int2(frac(input.uv) * float2(tw, th));
    texel = g_albedo.Load(int3(texel_pos, 0));
  }
  float tex_alpha = g_morph_meta.w > 0.5f ? 1.0f : texel.a;
  float alpha = tex_alpha * g_base_color.a;
  if (g_object_meta.y > 0.001f && alpha < g_object_meta.y) {
    discard;
  }

  float3 N = NormalizeOrZero(input.world_normal);
  float3 L = normalize(g_sun_dir.xyz);

  float3 base_srgb = texel.rgb;
  if (g_detail_params.z > 0.001f) {
    float2 det_uv = DetailUv(input.world_normal, input.world_pos, input.uv);
    float3 detail = g_detail.Sample(g_albedo_sampler, det_uv).rgb;
    base_srgb = ApplyDetail(base_srgb, detail);
  }
  if (abs(g_toon_spec.w - 3.0f) < 0.5f) {
    base_srgb = saturate(base_srgb + Gloss(N, input.world_pos) * texel.a);
  }
  if (fmod(g_albedo_params.w, 2.0f) > 0.5f) {
    base_srgb = AddClouds(base_srgb, input.uv);
  }
  // Shaded in gamma space, as the game does.
  float3 albedo = base_srgb * g_base_color.rgb;
  if (g_morph_meta.z > 0.5f) {
    albedo = PackDirectColor(albedo);
  }
  float depth = input.clip_pos.z;  // Reversed-Z, as the game's depth buffer.
  float2 rim = CharacterRim(N, input.world_pos, input.vtx_flags);
  float3 shaded =
      albedo * CelFactor(N, L, input.shadow_clip, input.world_pos, depth) * rim.x + rim.y;
  float3 final_rgb = lerp(shaded, albedo, saturate(g_object_meta.z));
  if (g_toon_spec.w > 0.5f && g_toon_spec.w < 1.5f) {
    final_rgb = ShadeBumpToon(input, texel.rgb, texel.a);
  }

  PsOutput o;
  float ink_fade = saturate(g_shadow_params.y * depth);
  // Blended world shaders take their opacity from vertex alpha too (D8B18E49).
  float blend_alpha = alpha * input.vtx_flags.a;
  if (IsWater()) {
    final_rgb = WaterColor(input);
    blend_alpha = saturate(input.vtx_flags.a);
  } else if (g_toon_spec.w > 5.5f) {
    // Unlit transparent glass/Fresnel shaders (1A99, D8B1, 77D3, C3E3, CB56, etc.).
    float3 to_cam = g_camera_pos.xyz - input.world_pos;
    float3 V = NormalizeOrZero(to_cam);
    float ndotv = saturate(abs(dot(N, V)));
    if (g_toon_spec.x > 0.0f) {
      float3 l = NormalizeOrZero(to_cam + float3(g_toon_light.x, 0.0f, 0.0f));
      float3 r = NormalizeOrZero(2.0f * dot(N, l) * N - l);
      float rdotv = max(dot(r, V), 0.0f);
      float spec = rdotv > 0.0f ? g_toon_spec.x * pow(rdotv, g_toon_spec.z) * texel.a : 0.0f;
      final_rgb = saturate(final_rgb + spec);
      blend_alpha = saturate(tex_alpha + spec) * g_base_color.a * input.vtx_flags.a;
    }
    float rim_thresh = g_toon_params.x;
    if (g_toon_params.z > 0.0f && g_toon_params.w > 0.0f) {
      float dist_fade = saturate(1.0f - length(to_cam * g_toon_params.w));
      rim_thresh *= dist_fade > 0.0f ? pow(dist_fade, g_toon_params.z) : 0.0f;
    }
    if (rim_thresh > 0.0f && ndotv <= rim_thresh) {
      final_rgb = saturate((1.0f - ndotv) * g_toon_params.y).xxx;
      blend_alpha = 1.0f;
    }
  }
  o.hdr_color = float4(final_rgb, g_skin_meta.z > 0.5f ? blend_alpha : ink_fade);
  // The game draws its sky after the ink passes, so its G-buffer stays cleared there.
  o.edge_data = g_albedo_params.w > 1.5f ? 0.0f : EdgeData(input.uv, input.uv1,
                                                          input.vtx_flags);
  return o;
}
)HLSL";

inline constexpr char kShadowVsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform FrameCB {
  mat4 g_view_proj;
  mat4 g_light_view_proj;
  vec4 g_camera_pos;
  vec4 g_sun_dir;
  vec4 g_cel_params;
  vec4 g_shadow_params;
  mat4 g_sun_view_proj;
};

layout(set = 0, binding = 1, std140) uniform DrawCB {
  mat4 g_world;
  vec4 g_base_color;
  vec4 g_object_meta;
  vec4 g_skin_meta;
  vec4 g_detail_params;
  vec4 g_detail_contrast;
  vec4 g_detail_bias;
};

struct BoneMat {
  vec4 r0;
  vec4 r1;
  vec4 r2;
  vec4 r3;
};

layout(set = 0, binding = 17, std430) readonly buffer BonePalette {
  BoneMat g_bones[];
};

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec3 in_normal;
layout(location = 2) in vec2 in_uv;
layout(location = 3) in vec4 in_weights;
layout(location = 4) in uvec4 in_indices;
layout(location = 5) in vec4 in_color;
layout(location = 6) in vec2 in_uv1;

vec3 MulBonePos(BoneMat m, vec3 p) {
  return p.x * m.r0.xyz + p.y * m.r1.xyz + p.z * m.r2.xyz + m.r3.xyz;
}

void main() {
  vec3 local_pos = in_pos;
  uint bone_count = uint(g_skin_meta.x + 0.5);
  if (bone_count > 0u) {
    uint base_bone = uint(g_object_meta.w + 0.5);
    vec4 w = in_weights;
    float wsum = w.x + w.y + w.z + w.w;
    if (wsum > 1e-4) {
      w /= wsum;
      uvec4 idx = min(in_indices, uvec4(bone_count - 1u));
      BoneMat m0 = g_bones[base_bone + idx.x];
      BoneMat m1 = g_bones[base_bone + idx.y];
      BoneMat m2 = g_bones[base_bone + idx.z];
      BoneMat m3 = g_bones[base_bone + idx.w];
      local_pos = MulBonePos(m0, in_pos) * w.x + MulBonePos(m1, in_pos) * w.y +
                  MulBonePos(m2, in_pos) * w.z + MulBonePos(m3, in_pos) * w.w;
    }
  }
  vec4 wp = g_world * vec4(local_pos, 1.0);
  gl_Position = (g_skin_meta.w > 0.5 ? g_sun_view_proj : g_light_view_proj) * wp;
}
)GLSL";

inline constexpr char kSceneVsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform FrameCB {
  mat4 g_view_proj;
  mat4 g_light_view_proj;
  vec4 g_camera_pos;
  vec4 g_sun_dir;
  vec4 g_cel_params;
  vec4 g_shadow_params;
  mat4 g_sun_view_proj;
};

layout(set = 0, binding = 1, std140) uniform DrawCB {
  mat4 g_world;
  vec4 g_base_color;
  vec4 g_object_meta;
  vec4 g_skin_meta;
  vec4 g_detail_params;
  vec4 g_detail_contrast;
  vec4 g_detail_bias;
  vec4 g_toon_light;
  vec4 g_toon_bands;
  vec4 g_toon_params;
  vec4 g_toon_spec;
  vec4 g_albedo_params;
  vec4 g_morph_meta;
};

struct BoneMat {
  vec4 r0;
  vec4 r1;
  vec4 r2;
  vec4 r3;
};

layout(set = 0, binding = 17, std430) readonly buffer BonePalette {
  BoneMat g_bones[];
};

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec3 in_normal;
layout(location = 2) in vec2 in_uv;
layout(location = 3) in vec4 in_weights;
layout(location = 4) in uvec4 in_indices;
layout(location = 5) in vec4 in_color;
layout(location = 6) in vec2 in_uv1;

layout(location = 0) out vec3 out_world_pos;
layout(location = 1) out vec3 out_world_normal;
layout(location = 2) out vec2 out_uv;
layout(location = 3) out vec4 out_vtx_flags;
layout(location = 4) out vec4 out_shadow_clip;
layout(location = 5) out vec2 out_uv1;

vec3 MulBonePos(BoneMat m, vec3 p) {
  return p.x * m.r0.xyz + p.y * m.r1.xyz + p.z * m.r2.xyz + m.r3.xyz;
}

vec3 MulBoneDir(BoneMat m, vec3 n) {
  return n.x * m.r0.xyz + n.y * m.r1.xyz + n.z * m.r2.xyz;
}

vec3 MorphOffset(uint vertex_id) {
  if (vertex_id >= uint(g_morph_meta.y + 0.5)) {
    return vec3(0.0);
  }
  BoneMat m = g_bones[uint(g_morph_meta.x + 0.5) + vertex_id / 4u];
  vec4 rows[4] = vec4[4](m.r0, m.r1, m.r2, m.r3);
  return rows[vertex_id % 4u].xyz;
}

void main() {
  vec3 morphed_pos = in_pos + MorphOffset(uint(gl_VertexIndex));
  vec3 local_pos = morphed_pos;
  vec3 local_nrm = in_normal;

  uint bone_count = uint(g_skin_meta.x + 0.5);
  if (bone_count > 0u) {
    uint base_bone = uint(g_object_meta.w + 0.5);
    vec4 w = in_weights;
    float wsum = w.x + w.y + w.z + w.w;
    if (wsum > 1e-4) {
      w /= wsum;
      uvec4 idx = min(in_indices, uvec4(bone_count - 1u));
      BoneMat m0 = g_bones[base_bone + idx.x];
      BoneMat m1 = g_bones[base_bone + idx.y];
      BoneMat m2 = g_bones[base_bone + idx.z];
      BoneMat m3 = g_bones[base_bone + idx.w];
      local_pos = MulBonePos(m0, morphed_pos) * w.x + MulBonePos(m1, morphed_pos) * w.y +
                  MulBonePos(m2, morphed_pos) * w.z + MulBonePos(m3, morphed_pos) * w.w;
      local_nrm = MulBoneDir(m0, in_normal) * w.x + MulBoneDir(m1, in_normal) * w.y +
                  MulBoneDir(m2, in_normal) * w.z + MulBoneDir(m3, in_normal) * w.w;
    }
  }

  vec4 wp = g_world * vec4(local_pos, 1.0);
  out_world_pos = wp.xyz;
  gl_Position = g_view_proj * wp;
  if (g_albedo_params.w > 1.5) {
    gl_Position.z = 0.0;
  }
  vec3 wn = (g_world * vec4(local_nrm, 0.0)).xyz;
  float len = length(wn);
  out_world_normal = len > 1e-5 ? (wn / len) : vec3(0.0);
  out_uv = in_uv;
  out_uv1 = in_uv1;
  out_vtx_flags = in_color;
  vec4 swp = vec4(wp.xyz + out_world_normal * 0.04, 1.0);
  out_shadow_clip = g_light_view_proj * swp;
}
)GLSL";

inline constexpr char kScenePsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform FrameCB {
  mat4 g_view_proj;
  mat4 g_light_view_proj;
  vec4 g_camera_pos;
  vec4 g_sun_dir;
  vec4 g_cel_params;
  vec4 g_shadow_params;
  mat4 g_sun_view_proj;
};

layout(set = 0, binding = 1, std140) uniform DrawCB {
  mat4 g_world;
  vec4 g_base_color;
  vec4 g_object_meta;
  vec4 g_skin_meta;
  vec4 g_detail_params;
  vec4 g_detail_contrast;
  vec4 g_detail_bias;
  vec4 g_toon_light;
  vec4 g_toon_bands;
  vec4 g_toon_params;
  vec4 g_toon_spec;
  vec4 g_albedo_params;
  vec4 g_morph_meta;
};

layout(set = 0, binding = 16) uniform texture2D g_albedo;
layout(set = 0, binding = 18) uniform texture2D g_shadow_map;
layout(set = 0, binding = 19) uniform texture2D g_detail;
layout(set = 0, binding = 20) uniform texture2D g_clouds[2];
layout(set = 1, binding = 0) uniform sampler g_albedo_sampler;
layout(set = 1, binding = 1) uniform samplerShadow g_shadow_sampler;

layout(location = 0) in vec3 in_world_pos;
layout(location = 1) in vec3 in_world_normal;
layout(location = 2) in vec2 in_uv;
layout(location = 3) in vec4 in_vtx_flags;
layout(location = 4) in vec4 in_shadow_clip;
layout(location = 5) in vec2 in_uv1;

layout(location = 0) out vec4 out_hdr_color;
layout(location = 1) out vec4 out_edge_data;

vec2 DetailUv(vec3 n, vec3 world_pos, vec2 uv) {
  if (g_detail_contrast.w <= 0.5) {
    return uv * g_detail_params.xy;
  }
  vec3 an = abs(n);
  vec2 projected = (an.z > max(an.x, an.y)) ? world_pos.xy
                 : (an.y > an.x)            ? world_pos.xz
                                            : world_pos.yz;
  return projected * g_detail_params.xy;
}

vec3 ApplyDetail(vec3 base_rgb, vec3 detail) {
  vec3 d = detail - g_detail_bias.rgb;
  vec3 factor = 1.0 + sign(d) * clamp(abs(d) * g_detail_contrast.rgb, 0.0, 1.0);
  return clamp(base_rgb * factor * g_detail_params.z, 0.0, 1.0);
}

float ShadowTap(vec2 uv, float cmp_z) {
  return texture(sampler2DShadow(g_shadow_map, g_shadow_sampler), vec3(uv, cmp_z));
}

float SampleShadowPcf(vec4 shadow_clip, float half_index) {
  if (g_sun_dir.w <= 0.001 || abs(shadow_clip.w) < 1e-5) {
    return 1.0;
  }
  vec3 ndc = shadow_clip.xyz / shadow_clip.w;
  vec2 suv = vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
  if (suv.x <= 0.01 || suv.x >= 0.99 || suv.y <= 0.01 || suv.y >= 0.99 ||
      ndc.z <= 0.001 || ndc.z >= 0.999) {
    return 1.0;
  }
  suv.x = (suv.x + half_index) * 0.5;
  // The game's 3x3 compare grid blended by frac(uv * size) equals four
  // bilinear compare taps half a texel from the center.
  vec2 t = vec2(0.25, 0.5) * g_shadow_params.w;
  float cmp_z = ndc.z + 0.0004;
  float vis = 0.0;
  vis += ShadowTap(suv + t * vec2(-1.0, -1.0), cmp_z);
  vis += ShadowTap(suv + t * vec2( 1.0, -1.0), cmp_z);
  vis += ShadowTap(suv + t * vec2(-1.0,  1.0), cmp_z);
  vis += ShadowTap(suv + t * vec2( 1.0,  1.0), cmp_z);
  return mix(1.0, vis * 0.25, clamp(g_sun_dir.w, 0.0, 1.0));
}

vec3 AddClouds(vec3 sky, vec2 uv) {
  vec4 near_layer =
      texture(sampler2D(g_clouds[0], g_albedo_sampler), uv + g_toon_light.xy);
  vec4 far_layer =
      texture(sampler2D(g_clouds[1], g_albedo_sampler), uv + g_toon_light.zw);
  sky = mix(sky, near_layer.rgb, near_layer.a);
  return mix(sky, far_layer.rgb, far_layer.a);
}

bool IsWater() { return g_toon_spec.w > 3.5 && g_toon_spec.w < 5.5; }

vec4 WaterLayer0(vec2 uv) { return texture(sampler2D(g_clouds[0], g_albedo_sampler), uv); }

vec4 WaterLayer1(vec2 uv) { return texture(sampler2D(g_clouds[1], g_albedo_sampler), uv); }

vec3 WaterMix(vec2 uv) {
  vec2 uv0 = uv * g_toon_bands.xy + g_toon_light.xy;
  vec2 uv1 = uv * g_toon_bands.zw + g_toon_light.zw;
  vec4 t0 = WaterLayer0(uv0);
  vec4 t1 = WaterLayer1(uv1);
  float a0 = t0.a * g_toon_params.y;
  float a1 = t1.a * g_toon_params.z;
  vec3 color = t0.rgb;
  if (g_toon_params.x < 0.5) {
    color = a0 * t0.rgb + (1.0 - a0) * a1 * t1.rgb;
  } else if (g_toon_params.x < 1.5) {
    color = a0 * t0.rgb + a1 * t1.rgb;
  } else if (g_toon_params.x < 2.5) {
    vec3 t0_second = WaterLayer0(uv1).rgb;
    float foam = WaterLayer1(2.0 * uv0).a + WaterLayer1(2.0 * uv1).a;
    color = a0 * t0.rgb * t0_second + max(g_toon_params.z * foam - 1.0, 0.0);
  }
  return color;
}


float Gloss(vec3 N, vec3 world_pos) {
  vec3 v = normalize(g_camera_pos.xyz - world_pos);
  vec3 l = normalize(v + vec3(g_toon_light.x, 0.0, 0.0));
  vec3 r = normalize(2.0 * dot(N, l) * N - l);
  return g_toon_spec.x * pow(max(dot(r, v), 0.0), g_toon_spec.z);
}

float PaletteCell(vec2 uv) {
  return floor(32.0 * fract(2.0 * uv.y)) * 32.0 + floor(64.0 * fract(uv.x));
}

float InkCell(vec2 uv) {
  return PaletteCell(uv) + (fract(uv.y) >= 0.5 ? 1056.0 : 0.0);
}

vec4 EdgeData(vec2 uv0, vec2 uv1, vec4 vtx_flags) {
  bool palette = g_albedo_params.x > 0.5 && g_albedo_params.x < 1.5;
  bool plain_id = palette || g_albedo_params.x > 2.5;
  float id = 0.5 * g_object_meta.x;
  float key = floor((plain_id ? id : 0.5 * (id + PaletteCell(uv1))) + 0.5);
  float cell = palette ? (mod(InkCell(uv0), 251.0) + 1.0) / 255.0 : 0.0;
  return vec4(vtx_flags.b >= 0.9 ? 1.0 : 0.0, palette ? 1.0 : 0.0, cell,
              (mod(key, 251.0) + 1.0) / 255.0);
}

float RimBand(vec3 N, vec3 v, float offset, float bias) {
  float facing = clamp(dot(N, v + vec3(offset, 0.0, 0.0)), 0.0, 1.0);
  float band = (0.2 * facing + bias) / (1.0 + bias);
  return band * band;
}

vec2 CharacterRim(vec3 N, vec3 world_pos, vec4 vtx_flags) {
  if (abs(g_toon_spec.w - 2.0) > 0.5 || g_toon_params.w >= 0.5 ||
      g_toon_spec.x <= 0.0 || vtx_flags.r > 0.9) {
    return vec2(1.0, 0.0);
  }
  vec3 v = normalize(g_camera_pos.xyz - world_pos);
  if (dot(N, normalize(g_toon_light.xyz)) > 0.0) {
    bool lit_rim = RimBand(N, v, g_toon_bands.x, g_toon_bands.y) <= g_toon_bands.z;
    return vec2(1.0, lit_rim ? 0.1 : 0.0);
  }
  bool dark_rim = RimBand(N, v, g_toon_params.y, g_toon_params.x) <= 0.125;
  return vec2(dark_rim ? g_cel_params.z : 1.0, 0.0);
}

float ShadowVisibility(vec3 N, vec3 L, vec4 shadow_clip, vec3 world_pos) {
  float top_down = N.y > 0.0 ? SampleShadowPcf(shadow_clip, 0.0) : 1.0;
  vec4 sun_clip = g_sun_view_proj * vec4(world_pos, 1.0);
  float sun = dot(N, L) > 0.0 ? SampleShadowPcf(sun_clip, 1.0) : 1.0;
  return min(top_down, sun);
}

vec3 NormalizeOrZero(vec3 v) {
  float length_squared = dot(v, v);
  return length_squared > 0.0 ? v * inversesqrt(length_squared) : vec3(0.0);
}

float CelFactor(vec3 N, vec3 L, vec4 shadow_clip, vec3 world_pos, float depth) {
  if (g_skin_meta.x > 0.5) {
    return 1.0;
  }
  float in_light = step(0.5, ShadowVisibility(N, L, shadow_clip, world_pos));
  float shadow = (1.0 - in_light) * clamp(g_shadow_params.x * depth, 0.0, 1.0) *
                 g_albedo_params.y;
  float factor = mix(1.0, g_cel_params.y, shadow);
  bool uses_facing = g_albedo_params.z > 0.5
                         ? g_albedo_params.z > 1.5
                         : g_detail_params.z <= 0.001 || g_detail_params.w > 0.5;
  if (uses_facing && dot(N, L) <= g_cel_params.x) {
    factor *= g_cel_params.z;
  }
  return factor;
}

vec3 SurfaceTangent(vec3 N, vec3 world_pos, vec2 uv) {
  vec3 dp1 = dFdx(world_pos);
  vec3 dp2 = dFdy(world_pos);
  vec2 duv1 = dFdx(uv);
  vec2 duv2 = dFdy(uv);
  vec3 t = cross(dp2, N) * duv1.x + cross(N, dp1) * duv2.x;
  t *= sign(dot(N, cross(dp1, dp2)));
  t -= N * dot(N, t);
  float len = length(t);
  return len > 1e-8 ? t / len : vec3(1.0, 0.0, 0.0);
}

vec3 LightLiquid(vec3 mix_rgb) {
  vec3 N = normalize(in_world_normal);
  vec3 light = g_detail_bias.w > 0.5 ? g_sun_dir.xyz : -N;
  light = length(g_detail_bias.xyz) > 0.1 ? g_detail_bias.xyz : light;
  vec2 uv0 = in_uv * g_toon_bands.xy + g_toon_light.xy;
  vec4 tn = texture(sampler2D(g_detail, g_albedo_sampler), uv0 * g_detail_contrast.y) *
                2.0 - 1.0;
  tn *= inversesqrt(max(dot(tn, tn), 1e-8));
  vec3 T = SurfaceTangent(N, in_world_pos, in_uv);
  vec3 n = normalize(tn.x * T + tn.y * cross(N, T) + g_detail_contrast.x * tn.z * N);
  vec3 l = normalize(light);
  vec3 r = normalize(2.0 * abs(dot(n, l)) * n - l);
  vec3 v = normalize(g_camera_pos.xyz - in_world_pos);
  float spec = g_detail_contrast.w * pow(abs(dot(r, v)), g_toon_spec.x);
  return g_detail_contrast.z * abs(dot(v, n)) * mix_rgb + spec;
}

vec3 WaterColor() {
  vec3 color = WaterMix(in_uv);
  if (g_toon_spec.w > 4.5) {
    color = LightLiquid(color);
  }
  return clamp(color * g_toon_params.w, 0.0, 1.0);
}

vec3 PackDirectColor(vec3 color) {
  vec2 q = floor(min(color.rg, vec2(0.96)) * 32.0);
  float red = (32.0 * q.x + q.y) / 1023.0;
  color.r = red >= 0.95 ? 1.0 : red;
  float green = q.y / 32.0 + 1.0 / 64.0;
  color.g = green >= 0.95 ? 1.0 : green;
  return color;
}

vec3 ShadeBumpToon(vec3 base_rgb, float base_alpha) {
  vec3 N = normalize(in_world_normal);
  vec3 light = g_toon_light.w > 0.5 ? g_sun_dir.xyz : -N;
  light = length(g_toon_light.xyz) > 0.1 ? g_toon_light.xyz : light;
  vec3 T = SurfaceTangent(N, in_world_pos, in_uv);
  vec3 tn = texture(sampler2D(g_detail, g_albedo_sampler), in_uv).rgb * 2.0 - 1.0;
  vec3 n = normalize(tn.x * T + tn.y * cross(N, T) + g_toon_params.x * tn.z * N);
  float facing = clamp(dot(n, light), 0.0, 1.0);
  vec3 above = vec3(greaterThan(vec3(facing), g_toon_bands.xyz));
  float band = g_toon_bands.w * (1.0 + above.x + above.y + above.z) * g_toon_params.y;
  vec3 l = normalize(light);
  vec3 r = normalize(2.0 * abs(dot(n, l)) * n - l);
  vec3 v = normalize(g_camera_pos.xyz - in_world_pos);
  float spec = pow(abs(dot(r, v)), g_toon_spec.z) * base_alpha * g_toon_spec.x;
  spec = spec < g_toon_params.z ? 0.0 : spec;
  vec3 lit_rgb = clamp(band * base_rgb + spec * g_toon_params.w, 0.0, 1.0);
  vec3 color = PackDirectColor(lit_rgb);
  bool shadowed = g_toon_spec.y > 0.5 && SampleShadowPcf(in_shadow_clip, 0.0) < 0.5;
  return shadowed ? color * 0.75 : color;
}

void main() {
  vec4 texel = texture(sampler2D(g_albedo, g_albedo_sampler), in_uv);
  if (g_albedo_params.x > 0.5 && g_albedo_params.x < 2.5) {
    ivec2 size = textureSize(sampler2D(g_albedo, g_albedo_sampler), 0);
    ivec2 texel_pos = ivec2(fract(in_uv) * vec2(size));
    texel = texelFetch(sampler2D(g_albedo, g_albedo_sampler), texel_pos, 0);
  }
  float tex_alpha = g_morph_meta.w > 0.5 ? 1.0 : texel.a;
  float alpha = tex_alpha * g_base_color.a;
  if (g_object_meta.y > 0.001 && alpha < g_object_meta.y) {
    discard;
  }

  vec3 N = NormalizeOrZero(in_world_normal);
  vec3 L = normalize(g_sun_dir.xyz);

  vec3 base_srgb = texel.rgb;
  if (g_detail_params.z > 0.001) {
    vec2 det_uv = DetailUv(in_world_normal, in_world_pos, in_uv);
    vec3 detail = texture(sampler2D(g_detail, g_albedo_sampler), det_uv).rgb;
    base_srgb = ApplyDetail(base_srgb, detail);
  }
  if (abs(g_toon_spec.w - 3.0) < 0.5) {
    base_srgb = clamp(base_srgb + Gloss(N, in_world_pos) * texel.a, 0.0, 1.0);
  }
  if (mod(g_albedo_params.w, 2.0) > 0.5) {
    base_srgb = AddClouds(base_srgb, in_uv);
  }
  vec3 albedo = base_srgb * g_base_color.rgb;
  if (g_morph_meta.z > 0.5) {
    albedo = PackDirectColor(albedo);
  }
  float depth = gl_FragCoord.z;
  vec2 rim = CharacterRim(N, in_world_pos, in_vtx_flags);
  vec3 shaded =
      albedo * CelFactor(N, L, in_shadow_clip, in_world_pos, depth) * rim.x + rim.y;
  vec3 final_rgb = mix(shaded, albedo, clamp(g_object_meta.z, 0.0, 1.0));
  if (g_toon_spec.w > 0.5 && g_toon_spec.w < 1.5) {
    final_rgb = ShadeBumpToon(texel.rgb, texel.a);
  }

  float ink_fade = clamp(g_shadow_params.y * depth, 0.0, 1.0);
  // Blended world shaders take their opacity from vertex alpha too (D8B18E49).
  float blend_alpha = alpha * in_vtx_flags.a;
  if (IsWater()) {
    final_rgb = WaterColor();
    blend_alpha = clamp(in_vtx_flags.a, 0.0, 1.0);
  } else if (g_toon_spec.w > 5.5) {
    vec3 to_cam = g_camera_pos.xyz - in_world_pos;
    vec3 V = NormalizeOrZero(to_cam);
    float ndotv = clamp(abs(dot(N, V)), 0.0, 1.0);
    if (g_toon_spec.x > 0.0) {
      vec3 l = NormalizeOrZero(to_cam + vec3(g_toon_light.x, 0.0, 0.0));
      vec3 r = NormalizeOrZero(2.0 * dot(N, l) * N - l);
      float rdotv = max(dot(r, V), 0.0);
      float spec = rdotv > 0.0 ? g_toon_spec.x * pow(rdotv, g_toon_spec.z) * texel.a : 0.0;
      final_rgb = clamp(final_rgb + vec3(spec), 0.0, 1.0);
      blend_alpha = clamp(tex_alpha + spec, 0.0, 1.0) * g_base_color.a * in_vtx_flags.a;
    }
    float rim_thresh = g_toon_params.x;
    if (g_toon_params.z > 0.0 && g_toon_params.w > 0.0) {
      float dist_fade = clamp(1.0 - length(to_cam * g_toon_params.w), 0.0, 1.0);
      rim_thresh *= dist_fade > 0.0 ? pow(dist_fade, g_toon_params.z) : 0.0;
    }
    if (rim_thresh > 0.0 && ndotv <= rim_thresh) {
      final_rgb = vec3(clamp((1.0 - ndotv) * g_toon_params.y, 0.0, 1.0));
      blend_alpha = 1.0;
    }
  }
  out_hdr_color = vec4(final_rgb, g_skin_meta.z > 0.5 ? blend_alpha : ink_fade);
  // The game draws its sky after the ink passes, so its G-buffer stays cleared there.
  out_edge_data = g_albedo_params.w > 1.5 ? vec4(0.0)
                                          : EdgeData(in_uv, in_uv1, in_vtx_flags);
}
)GLSL";

// ============================================================================
// Ink-Outline Composite Pass -> Guest Output (R10G10B10A2)
// ============================================================================

inline constexpr char kCompositeHlsl[] = R"HLSL(
cbuffer CompositeCB : register(b0) {
  float4 g_texel_size;  // xy = 1/width, 1/height; z = ink_strength; w = debug_view
  float4 g_ink_color;   // rgb = ink color
};

Texture2D<float4> g_hdr : register(t0);
Texture2D<float4> g_edge : register(t1);
Texture2D<float4> g_blended : register(t2);
SamplerState g_linear_clamp : register(s0);

struct VsOut {
  float4 pos : SV_POSITION;
  float2 uv : TEXCOORD0;
};

VsOut vs_fullscreen(uint id : SV_VertexID) {
  VsOut o;
  float2 uv = float2((id << 1) & 2, id & 2);
  o.uv = uv;
  o.pos = float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, 0.0f, 1.0f);
  return o;
}

// The fields are 8-bit: one step (1/255) apart already counts as different.
float Differs(float a, float b) {
  return smoothstep(0.001f, 0.003f, abs(a - b));
}

// Edge search 6116B6CC7219148B for one neighbour. Two palette pixels with the
// same id ink where their palette cell differs; otherwise ink needs different
// ids. The no-ink flag on either pixel blocks it, unless this pixel is palette.
// Id 0 is the cleared background, which the game clears to palette mode. A flag
// sample anywhere in the pixel counts: the resolve averages it, and thin flagged
// lines (Homer's hair) cover part.
bool IsPalette(float4 e) {
  return e.g > 0.5f || e.a < 0.002f;
}

float PairInk(float4 c, float4 n) {
  float no_flag = (1.0f - step(0.04f, c.r)) * (1.0f - step(0.04f, n.r));
  bool c_palette = IsPalette(c);
  float id_diff = Differs(c.a, n.a);
  if (c_palette && IsPalette(n) && id_diff < 0.5f) {
    return no_flag * Differs(c.b, n.b);
  }
  return id_diff * (c_palette ? 1.0f : no_flag);
}

float4 EdgeTexel(float2 uv) {
  return g_edge.Sample(g_linear_clamp, uv);
}

float PairInkAlong(float2 uv, float2 step) {
  return PairInk(EdgeTexel(uv), EdgeTexel(uv + step));
}

// The game's taps at +-0.5 px land on this pixel and on the right and lower
// neighbours, so its lines are one pixel wide on one side of a boundary.
float EdgeAt(float2 uv, float2 t) {
  return max(PairInkAlong(uv, float2(t.x, 0.0f)), PairInkAlong(uv, float2(0.0f, t.y)));
}

// The game's blur of the edge buffer: the pixel and its 1 px cross, averaged.
float EdgeCross(float2 uv, float2 t, float center) {
  float sum = center + EdgeAt(uv + float2(t.x, 0.0f), t) +
              EdgeAt(uv - float2(t.x, 0.0f), t) + EdgeAt(uv + float2(0.0f, t.y), t) +
              EdgeAt(uv - float2(0.0f, t.y), t);
  return sum * 0.2f;
}

// Ten bilinear taps from -4.5 to +4.5 px along `step`: the end pixels count half.
float EdgeRun(float2 uv, float2 t, float2 step) {
  float sum = 0.5f * (EdgeAt(uv - 5.0f * step, t) + EdgeAt(uv + 5.0f * step, t));
  [loop] for (int i = -4; i <= 4; ++i) {
    sum += EdgeAt(uv + float(i) * step, t);
  }
  return sum;
}

// Scene alpha holds saturate(140 depth); the game takes the nearest depth over
// a 1 px cross.
float InkFade(float center, float2 uv, float2 t) {
  float fade = center;
  fade = max(fade, g_hdr.Sample(g_linear_clamp, uv + float2(t.x, 0.0f)).a);
  fade = max(fade, g_hdr.Sample(g_linear_clamp, uv - float2(t.x, 0.0f)).a);
  fade = max(fade, g_hdr.Sample(g_linear_clamp, uv + float2(0.0f, t.y)).a);
  fade = max(fade, g_hdr.Sample(g_linear_clamp, uv - float2(0.0f, t.y)).a);
  return fade;
}

// Composite 346B23B40037EB24: an edge pixel goes black by the fade; its
// neighbours darken by 0.75 x fade x the average of a 10 px row and column;
// at fade <= 0.1 (c22) only by 0.75 x fade x the blur.
float InkAmount(float2 uv, float2 t, float fade) {
  float edge = EdgeAt(uv, t);
  float blur = EdgeCross(uv, t, edge);
  if (blur <= 0.05f) {
    return 0.0f;
  }
  if (fade <= 0.1f) {
    return 0.75f * fade * blur;
  }
  if (edge >= 0.5f) {
    return fade;
  }
  float spread = EdgeRun(uv, t, float2(t.x, 0.0f)) + EdgeRun(uv, t, float2(0.0f, t.y));
  return 0.075f * fade * spread;
}

// The game draws its sky after the composite and skips the edge search's pixels
// (49EB reads that buffer on tf3), so on the background a line is solid black at
// any distance and has no shoulder.
float SceneInk(float2 uv, float2 t, float center_fade) {
  if (EdgeTexel(uv).a < 0.002f) {
    return step(0.5f, EdgeAt(uv, t));
  }
  return InkAmount(uv, t, InkFade(center_fade, uv, t));
}

// The neighbour in the 1 px cross with the least flag coverage.
float2 LeastFlaggedNeighbour(float2 uv, float2 t) {
  float2 offsets[4] = {float2(t.x, 0.0f), float2(-t.x, 0.0f), float2(0.0f, t.y),
                       float2(0.0f, -t.y)};
  float2 best = uv;
  float best_flag = 2.0f;
  [unroll] for (int i = 0; i < 4; ++i) {
    float flag = g_edge.Sample(g_linear_clamp, uv + offsets[i]).r;
    if (flag < best_flag) {
      best_flag = flag;
      best = uv + offsets[i];
    }
  }
  return best;
}

// The game's G-buffer has one sample, so a thin flagged line (Homer's hair) is
// there or not; the resolve mixes it with what lies behind. kEdgePick encodes
// whether pixel-center sample 0 is flagged (>= 0.5) plus MSAA coverage, so we
// only unmix pixels whose center lies on the flagged mesh (keeping thin hair
// solid without dilating off-center MSAA edges on flagged sign text).
float3 UnmixFlagged(float2 uv, float2 t, float3 color) {
  float encoded = g_edge.Sample(g_linear_clamp, uv).r;
  if (encoded < 0.5f || encoded > 0.95f) {
    return color;
  }
  float flag = (encoded - 0.5f) * 2.0f;
  if (flag < 0.1f || flag > 0.9f) {
    return color;
  }
  float2 under_uv = LeastFlaggedNeighbour(uv, t);
  if (g_edge.Sample(g_linear_clamp, under_uv).r >= 0.04f) {
    return color;
  }
  float3 under = g_hdr.Sample(g_linear_clamp, under_uv).rgb;
  return (color - (1.0f - flag) * under) / flag;
}

float4 ps_composite(VsOut input) : SV_Target0 {
  float2 uv = input.uv;
  float2 t = g_texel_size.xy;
  float4 hdr_px = g_hdr.Sample(g_linear_clamp, uv);
  if (g_texel_size.w > 0.5f && g_texel_size.w < 1.5f) {
    return float4(g_edge.Sample(g_linear_clamp, uv).rgb, 1.0f);
  }
  float ink = saturate(SceneInk(uv, t, hdr_px.a) * g_texel_size.z);
  if (g_texel_size.w >= 1.5f) {
    return float4(ink.xxx, 1.0f);
  }
  float3 color = saturate(UnmixFlagged(uv, t, hdr_px.rgb));
  float4 blended = g_blended.Sample(g_linear_clamp, uv);
  float3 inked = lerp(color, g_ink_color.rgb, ink);
  return float4(saturate(inked * blended.a + blended.rgb), 1.0f);
}
)HLSL";

inline constexpr char kCompositeVsGlsl[] = R"GLSL(
#version 450

layout(location = 0) out vec2 out_uv;

void main() {
  vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
  out_uv = uv;
  gl_Position = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
}
)GLSL";

inline constexpr char kCompositePsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform CompositeCB {
  vec4 g_texel_size;
  vec4 g_ink_color;
};

layout(set = 0, binding = 16) uniform texture2D g_tex[3];
layout(set = 1, binding = 0) uniform sampler g_linear_clamp;

layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 out_color;

float HdrAlpha(vec2 uv) {
  return texture(sampler2D(g_tex[0], g_linear_clamp), uv).a;
}

vec4 EdgeTexel(vec2 uv) {
  return texture(sampler2D(g_tex[1], g_linear_clamp), uv);
}

float Differs(float a, float b) {
  return smoothstep(0.001, 0.003, abs(a - b));
}

bool IsPalette(vec4 e) {
  return e.g > 0.5 || e.a < 0.002;
}

float PairInk(vec4 c, vec4 n) {
  float no_flag = (1.0 - step(0.04, c.r)) * (1.0 - step(0.04, n.r));
  bool c_palette = IsPalette(c);
  float id_diff = Differs(c.a, n.a);
  if (c_palette && IsPalette(n) && id_diff < 0.5) {
    return no_flag * Differs(c.b, n.b);
  }
  return id_diff * (c_palette ? 1.0 : no_flag);
}

float PairInkAlong(vec2 uv, vec2 step) {
  return PairInk(EdgeTexel(uv), EdgeTexel(uv + step));
}

float EdgeAt(vec2 uv, vec2 t) {
  return max(PairInkAlong(uv, vec2(t.x, 0.0)), PairInkAlong(uv, vec2(0.0, t.y)));
}

float EdgeCross(vec2 uv, vec2 t, float center) {
  float sum = center + EdgeAt(uv + vec2(t.x, 0.0), t) + EdgeAt(uv - vec2(t.x, 0.0), t) +
              EdgeAt(uv + vec2(0.0, t.y), t) + EdgeAt(uv - vec2(0.0, t.y), t);
  return sum * 0.2;
}

float EdgeRun(vec2 uv, vec2 t, vec2 step) {
  float sum = 0.5 * (EdgeAt(uv - 5.0 * step, t) + EdgeAt(uv + 5.0 * step, t));
  for (int i = -4; i <= 4; ++i) {
    sum += EdgeAt(uv + float(i) * step, t);
  }
  return sum;
}

float InkFade(float center, vec2 uv, vec2 t) {
  float fade = center;
  fade = max(fade, HdrAlpha(uv + vec2(t.x, 0.0)));
  fade = max(fade, HdrAlpha(uv - vec2(t.x, 0.0)));
  fade = max(fade, HdrAlpha(uv + vec2(0.0, t.y)));
  fade = max(fade, HdrAlpha(uv - vec2(0.0, t.y)));
  return fade;
}

float InkAmount(vec2 uv, vec2 t, float fade) {
  float edge = EdgeAt(uv, t);
  float blur = EdgeCross(uv, t, edge);
  if (blur <= 0.05) {
    return 0.0;
  }
  if (fade <= 0.1) {
    return 0.75 * fade * blur;
  }
  if (edge >= 0.5) {
    return fade;
  }
  float spread = EdgeRun(uv, t, vec2(t.x, 0.0)) + EdgeRun(uv, t, vec2(0.0, t.y));
  return 0.075 * fade * spread;
}

float SceneInk(vec2 uv, vec2 t, float center_fade) {
  if (EdgeTexel(uv).a < 0.002) {
    return step(0.5, EdgeAt(uv, t));
  }
  return InkAmount(uv, t, InkFade(center_fade, uv, t));
}

float EdgeFlag(vec2 uv) {
  return texture(sampler2D(g_tex[1], g_linear_clamp), uv).r;
}

vec2 LeastFlaggedNeighbour(vec2 uv, vec2 t) {
  vec2 offsets[4] = vec2[4](vec2(t.x, 0.0), vec2(-t.x, 0.0), vec2(0.0, t.y),
                            vec2(0.0, -t.y));
  vec2 best = uv;
  float best_flag = 2.0;
  for (int i = 0; i < 4; ++i) {
    float flag = EdgeFlag(uv + offsets[i]);
    if (flag < best_flag) {
      best_flag = flag;
      best = uv + offsets[i];
    }
  }
  return best;
}

vec3 UnmixFlagged(vec2 uv, vec2 t, vec3 color) {
  float encoded = EdgeFlag(uv);
  if (encoded < 0.5 || encoded > 0.95) {
    return color;
  }
  float flag = (encoded - 0.5) * 2.0;
  if (flag < 0.1 || flag > 0.9) {
    return color;
  }
  vec2 under_uv = LeastFlaggedNeighbour(uv, t);
  if (EdgeFlag(under_uv) >= 0.04) {
    return color;
  }
  vec3 under = texture(sampler2D(g_tex[0], g_linear_clamp), under_uv).rgb;
  return (color - (1.0 - flag) * under) / flag;
}

void main() {
  vec2 uv = in_uv;
  vec2 t = g_texel_size.xy;
  vec4 hdr_px = texture(sampler2D(g_tex[0], g_linear_clamp), uv);
  if (g_texel_size.w > 0.5 && g_texel_size.w < 1.5) {
    out_color = vec4(texture(sampler2D(g_tex[1], g_linear_clamp), uv).rgb, 1.0);
    return;
  }
  float ink = clamp(SceneInk(uv, t, hdr_px.a) * g_texel_size.z, 0.0, 1.0);
  if (g_texel_size.w >= 1.5) {
    out_color = vec4(vec3(ink), 1.0);
    return;
  }
  vec3 color = clamp(UnmixFlagged(uv, t, hdr_px.rgb), 0.0, 1.0);
  vec4 blended = texture(sampler2D(g_tex[2], g_linear_clamp), uv);
  vec3 inked = mix(color, g_ink_color.rgb, ink);
  out_color = vec4(clamp(inked * blended.a + blended.rgb, 0.0, 1.0), 1.0);
}
)GLSL";

// The game's G-buffer has one sample per pixel, so the edge fields come from one
// MSAA sample instead of an average; only the no-ink flag keeps its coverage.
inline constexpr char kEdgePickHlsl[] = R"HLSL(
Texture2DMS<float4> g_edge_ms : register(t0);

float4 ps_edge_pick(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target0 {
  int2 p = int2(pos.xy);
  uint w, h, samples;
  g_edge_ms.GetDimensions(w, h, samples);
  float flag = 0.0f;
  for (uint i = 0; i < samples; ++i) {
    flag += g_edge_ms.Load(p, i).r;
  }
  float4 s0 = g_edge_ms.Load(p, 0);
  float avg = flag / float(samples);
  float encoded = s0.r >= 0.5f ? (0.5f + 0.5f * avg) : (0.4f * avg);
  return float4(encoded, s0.gba);
}
)HLSL";

inline constexpr char kEdgePickPsGlsl[] = R"GLSL(
#version 450
#extension GL_ARB_shader_texture_image_samples : require

layout(set = 0, binding = 16) uniform texture2DMS g_edge_ms;
layout(set = 1, binding = 0) uniform sampler g_point;

layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 out_color;

void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  int samples = textureSamples(sampler2DMS(g_edge_ms, g_point));
  float flag = 0.0;
  for (int i = 0; i < samples; ++i) {
    flag += texelFetch(sampler2DMS(g_edge_ms, g_point), p, i).r;
  }
  vec4 s0 = texelFetch(sampler2DMS(g_edge_ms, g_point), p, 0);
  float avg = flag / float(samples);
  float encoded = s0.r >= 0.5 ? (0.5 + 0.5 * avg) : (0.4 * avg);
  out_color = vec4(encoded, s0.gba);
}
)GLSL";

// The emulated swap passes the frame through the game's display gamma ramp
// (darker shadows, brighter midtones). The ramp holds, per 10-bit input, the
// 10-bit outputs packed as red | green << 10 | blue << 20.
inline constexpr char kGammaHlsl[] = R"HLSL(
cbuffer GammaCB : register(b0) {
  uint4 g_ramp[256];
};

Texture2D<float4> g_frame : register(t0);

uint RampChannel(uint input, uint shift) {
  return (g_ramp[input >> 2][input & 3] >> shift) & 1023u;
}

float4 ps_gamma(float4 pos : SV_POSITION, float2 uv : TEXCOORD0) : SV_Target0 {
  float4 color = g_frame.Load(int3(pos.xy, 0));
  uint3 x = uint3(saturate(color.rgb) * 1023.0f + 0.5f);
  uint3 y = uint3(RampChannel(x.r, 0), RampChannel(x.g, 10), RampChannel(x.b, 20));
  return float4(float3(y) / 1023.0f, color.a);
}
)HLSL";

inline constexpr char kGammaPsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform GammaCB {
  uvec4 g_ramp[256];
};
layout(set = 0, binding = 16) uniform texture2D g_frame;
layout(set = 1, binding = 0) uniform sampler g_point;

layout(location = 0) in vec2 in_uv;
layout(location = 0) out vec4 out_color;

uint RampChannel(uint x, uint shift) {
  return (g_ramp[x >> 2][x & 3u] >> shift) & 1023u;
}

void main() {
  vec4 color = texelFetch(sampler2D(g_frame, g_point), ivec2(gl_FragCoord.xy), 0);
  uvec3 x = uvec3(clamp(color.rgb, 0.0, 1.0) * 1023.0 + 0.5);
  uvec3 y = uvec3(RampChannel(x.r, 0u), RampChannel(x.g, 10u), RampChannel(x.b, 20u));
  out_color = vec4(vec3(y) / 1023.0, color.a);
}
)GLSL";

// ============================================================================
// Pass 3: Native 2D HUD / Font / Canvas Overlay -> Guest Output (R10G10B10A2)
// Renders crisp display-space 2D quads after Pass 2 (no ink/tone-map) with
// automatic 16:9 safe-zone centering on ultrawide displays.
// ============================================================================

inline constexpr char kOverlay2DHlsl[] = R"HLSL(
cbuffer Overlay2DCB : register(b0) {
  float4 g_viewport_map;  // xy = 1/raster_w, 1/raster_h; zw = scale_x, scale_y
  float4 g_viewport_off;  // xy = offset_x, offset_y; zw = reserved
};

Texture2D<float4> g_overlay_tex : register(t0);
SamplerState g_overlay_sampler : register(s0);

struct VsIn {
  float2 pos : POSITION;
  float2 uv : TEXCOORD0;
  float4 color : COLOR0;
};

struct VsOut {
  float4 pos : SV_POSITION;
  float2 uv : TEXCOORD0;
  float4 color : COLOR0;
};

VsOut vs_overlay2d(VsIn input) {
  VsOut o;
  float2 norm = input.pos * g_viewport_map.xy;
  float2 mapped = norm * g_viewport_map.zw + g_viewport_off.xy;
  o.pos = float4(mapped.x * 2.0f - 1.0f, 1.0f - mapped.y * 2.0f, 0.0f, 1.0f);
  o.uv = input.uv;
  o.color = input.color;
  return o;
}

float4 ps_overlay2d(VsOut input) : SV_Target0 {
  float4 texel = g_overlay_tex.Sample(g_overlay_sampler, input.uv);
  float4 out_c = texel * input.color;
  if (out_c.a <= 0.002f) {
    discard;
  }
  return out_c;
}
)HLSL";

inline constexpr char kOverlay2DVsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform Overlay2DCB {
  vec4 g_viewport_map;
  vec4 g_viewport_off;
};

layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_color;

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_color;

void main() {
  vec2 norm = in_pos * g_viewport_map.xy;
  vec2 mapped = norm * g_viewport_map.zw + g_viewport_off.xy;
  gl_Position = vec4(mapped.x * 2.0 - 1.0, 1.0 - mapped.y * 2.0, 0.0, 1.0);
  out_uv = in_uv;
  out_color = in_color;
}
)GLSL";

inline constexpr char kOverlay2DPsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 16) uniform texture2D g_overlay_tex;
layout(set = 1, binding = 0) uniform sampler g_overlay_sampler;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_color;

layout(location = 0) out vec4 out_color;

void main() {
  vec4 texel = texture(sampler2D(g_overlay_tex, g_overlay_sampler), in_uv);
  vec4 out_c = texel * in_color;
  if (out_c.a <= 0.002) {
    discard;
  }
  out_color = out_c;
}
)GLSL";

// ============================================================================
// Pass 1C: game particles (VS 6F79F4AB2FC4F35E, evaluated on the CPU into view
// space) over the scene, depth-tested but not depth-written. The game's pixel
// shader outputs 2 * texture * colour.
// ============================================================================

inline constexpr char kParticleHlsl[] = R"HLSL(
cbuffer ParticleCB : register(b0) {
  float4 g_proj;  // native projection: x = -sx, y = sy, z = depth scale, w = depth bias
};

Texture2D<float4> g_particle_tex : register(t0);
SamplerState g_particle_sampler : register(s0);

struct VsIn {
  float3 view : POSITION;
  float2 uv : TEXCOORD0;
  float4 color : COLOR0;
};

struct VsOut {
  float4 pos : SV_POSITION;
  float2 uv : TEXCOORD0;
  float4 color : COLOR0;
};

VsOut vs_particle(VsIn input) {
  VsOut o;
  o.pos = float4(input.view.x * g_proj.x, input.view.y * g_proj.y,
                 input.view.z * g_proj.z + g_proj.w, input.view.z);
  o.uv = input.uv;
  o.color = input.color;
  return o;
}

float4 ps_particle(VsOut input) : SV_Target0 {
  float4 out_c = 2.0f * g_particle_tex.Sample(g_particle_sampler, input.uv) * input.color;
  // The game's 8-bit UNORM target clamps all channels before blending; the float
  // HDR target would otherwise preserve >1.0 colour channels (e.g. c4.r = 2.0).
  out_c = saturate(out_c);
  if (out_c.a <= 0.0f) {
    discard;
  }
  return out_c;
}
)HLSL";

inline constexpr char kParticleVsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 0, std140) uniform ParticleCB {
  vec4 g_proj;
};

layout(location = 0) in vec3 in_view;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_color;

layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_color;

void main() {
  gl_Position = vec4(in_view.x * g_proj.x, in_view.y * g_proj.y,
                     in_view.z * g_proj.z + g_proj.w, in_view.z);
  out_uv = in_uv;
  out_color = in_color;
}
)GLSL";

inline constexpr char kParticlePsGlsl[] = R"GLSL(
#version 450

layout(set = 0, binding = 16) uniform texture2D g_particle_tex;
layout(set = 1, binding = 0) uniform sampler g_particle_sampler;

layout(location = 0) in vec2 in_uv;
layout(location = 1) in vec4 in_color;

layout(location = 0) out vec4 out_color;

void main() {
  vec4 out_c = 2.0 * texture(sampler2D(g_particle_tex, g_particle_sampler), in_uv) * in_color;
  out_c = clamp(out_c, 0.0, 1.0);
  if (out_c.a <= 0.0) {
    discard;
  }
  out_color = out_c;
}
)GLSL";

}  // namespace simpsons::native::shaders
