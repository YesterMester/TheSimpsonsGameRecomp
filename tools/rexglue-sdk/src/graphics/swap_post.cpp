// The swap's post-processing for the Direct3D renderers (swap_post.h): HLSL
// versions of the Vulkan swap passes in vulkan/command_processor.cpp
// (FXAA, colour grading), vulkan/swap_smaa.cpp (SMAA) and
// vulkan/screen_filter.cpp (photo mode filters). A change to one of those
// belongs here too, or the renderers stop matching.

#include <rex/graphics/swap_post.h>

#include <algorithm>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/graphics/smaa_source.h>

// Colour grading of the final image, after gamma (and anti-aliasing): applied
// by the pass writing the output, or a pass of its own without anti-aliasing.
// Defaults leave it off.
REXCVAR_DEFINE_DOUBLE(color_saturation, 1.0, "GPU",
                      "Colour saturation of the final image (1 = original, 0 = greyscale)")
    .range(0.0, 2.0)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_DOUBLE(color_vibrance, 0.0, "GPU",
                      "Extra saturation for muted colours, leaving vivid ones almost as they are "
                      "(0 = off)")
    .range(-1.0, 1.0)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_DOUBLE(color_contrast, 1.0, "GPU",
                      "Contrast of the final image around mid-grey (1 = original)")
    .range(0.5, 1.5)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_DOUBLE(color_brightness, 0.0, "GPU",
                      "Brightness added to the final image (0 = original)")
    .range(-0.25, 0.25)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::graphics::swap_post {

namespace {

constexpr const char* kPrelude = R"(
cbuffer XeSwapPostConstants : register(b0) {
  uint2 xe_size;
  float2 xe_size_inv;
  uint xe_filter;
  uint3 xe_reserved;
};
SamplerState xe_sampler_linear : register(s0);
SamplerState xe_sampler_point : register(s1);
)";

// The photo mode filters (vulkan/screen_filter.cpp), on the gamma-encoded
// output colour.
constexpr const char* kFilter = R"(
float XeLuma709(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// Film grain: a hash of the pixel, in cells about one 720p pixel wide.
float XeGrain(uint2 p) {
  uint2 q = uint2(float2(p) * (720.0 / float(xe_size.y)));
  uint h = q.x * 0x8DA6B343u ^ q.y * 0xD8163841u ^ 0x2E1B2138u;
  h = (h ^ (h >> 15u)) * 0x2C1B3C6Du;
  h = (h ^ (h >> 12u)) * 0x297A2D39u;
  h ^= h >> 15u;
  return float(h >> 8u) * (1.0 / 16777216.0) - 0.5;
}

// Darkening towards the corners: 1 in the middle, 1 - strength at a corner.
float XeVignette(float2 p, float strength) {
  float2 d = (p - 0.5 * float2(xe_size)) / (0.5 * length(float2(xe_size)));
  return 1.0 - strength * smoothstep(0.45, 1.0, length(d));
}

float3 XeSaturate(float3 c, float amount) { return lerp(XeLuma709(c).xxx, c, amount); }

float3 XeFilter(float3 c, uint2 pixel) {
  [branch] if (xe_filter == 0u) {
    return c;
  }
  float2 p = float2(pixel) + 0.5;
  float y = XeLuma709(c);
  if (xe_filter == 1u) {
    // Black and white, with a little more contrast in the middle.
    c = lerp(y, smoothstep(0.0, 1.0, y), 0.3).xxx;
  } else if (xe_filter == 2u) {
    // Sepia: the brightness between dark brown and cream.
    c = lerp(float3(0.16, 0.09, 0.04), float3(1.0, 0.93, 0.76), y);
  } else if (xe_filter == 3u) {
    // Vintage: faded and warm, darker corners, grain.
    c = XeSaturate(c, 0.6) * float3(1.07, 1.0, 0.85);
    c = 0.07 + 0.86 * c;
    c *= XeVignette(p, 0.35);
    c += 0.035 * XeGrain(pixel);
  } else if (xe_filter == 4u) {
    // Noir: hard black and white, dark corners, grain.
    c = smoothstep(0.08, 0.85, y).xxx * XeVignette(p, 0.55);
    c += 0.05 * XeGrain(pixel);
  } else if (xe_filter == 5u) {
    // Vivid: more saturation and contrast.
    c = (XeSaturate(c, 1.4) - 0.5) * 1.1 + 0.5;
  } else if (xe_filter == 6u) {
    // Comic: printed colours in a few levels, with halftone dots in the
    // darker tones on a grid turned 45 degrees (cells 6 pixels at 720p).
    c = floor(XeSaturate(c, 1.3) * 5.0 + 0.5) / 5.0;
    float cell = 6.0 * float(xe_size.y) / 720.0;
    float2 rotated = float2(0.7071 * p.x - 0.7071 * p.y, 0.7071 * p.x + 0.7071 * p.y) / cell;
    float distance_to_dot = length(frac(rotated) - 0.5);
    float radius = 0.5 * sqrt(clamp(1.0 - y * 1.15, 0.0, 1.0));
    float edge = 0.5 / cell;
    float in_dot = (1.0 - smoothstep(radius - edge, radius + edge, distance_to_dot)) *
                   smoothstep(0.0, edge, radius);
    c *= 1.0 - 0.3 * in_dot;
  }
  return saturate(c);
}

// The colour of an output pixel: graded, then filtered. The Vulkan filter
// pass reads the 10-bit output image, so the filter here gets the colour
// rounded to 10 bits too (the comic levels would differ otherwise).
float4 XeFinish(float3 c, uint2 pixel) {
  c = saturate(XeGrade(c));
  [branch] if (xe_filter != 0u) {
    c = XeFilter(round(c * 1023.0) * (1.0 / 1023.0), pixel);
  }
  return float4(c, 1.0);
}
)";

// XeGrade with the grading settings, or nothing (WithSwapColorGrade in
// vulkan/command_processor.cpp).
std::string GradeSource() {
  if (!IsColorGradeEnabled()) {
    return "float3 XeGrade(float3 color) { return color; }\n";
  }
  std::string grade = fmt::format(
      "static const float xe_grade_saturation = {:.6f};\n"
      "static const float xe_grade_vibrance = {:.6f};\n"
      "static const float xe_grade_contrast = {:.6f};\n"
      "static const float xe_grade_brightness = {:.6f};\n",
      REXCVAR_GET(color_saturation), REXCVAR_GET(color_vibrance), REXCVAR_GET(color_contrast),
      REXCVAR_GET(color_brightness));
  grade += R"(float3 XeGrade(float3 color) {
  color = (color - 0.5) * xe_grade_contrast + 0.5 + xe_grade_brightness;
  // Vibrance raises the saturation of muted colours more than of vivid ones,
  // which keeps skin and the cel-shaded fills from clipping.
  float luma = dot(color, float3(0.2126, 0.7152, 0.0722));
  float chroma = clamp(max(color.r, max(color.g, color.b)) - min(color.r, min(color.g, color.b)),
                       0.0, 1.0);
  float saturation = xe_grade_saturation * (1.0 + xe_grade_vibrance * (1.0 - chroma));
  return clamp(lerp(luma.xxx, color, saturation), 0.0, 1.0);
}
)";
  return grade;
}

// The Vulkan FXAA pass (GetSwapFxaaComputeSource).
std::string FxaaBody(bool extreme_quality) {
  std::string source = fmt::format(
      "static const float kEdgeThreshold = {};\n"
      "static const float kEdgeThresholdMin = {};\n"
      "static const float kSpanMax = {};\n",
      extreme_quality ? "0.063" : "0.166", extreme_quality ? "0.0312" : "0.0833",
      extreme_quality ? "12.0" : "8.0");
  source += R"(
Texture2D<float4> xe_fxaa_source : register(t0);
RWTexture2D<unorm float4> xe_fxaa_dest : register(u0);

static const float3 kLumaWeights = float3(0.299, 0.587, 0.114);
static const float kDirReduceMul = 0.125;
static const float kDirReduceMin = 1.0 / 128.0;

float4 XeSampleSource(float2 uv) { return xe_fxaa_source.SampleLevel(xe_sampler_linear, uv, 0.0); }
float SampleLuma(float2 uv) { return XeSampleSource(uv).a; }

[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_size)) {
    return;
  }

  float2 uv = (float2(pixel) + 0.5) * xe_size_inv;
  float2 texel = xe_size_inv;
  float4 rgbm = XeSampleSource(uv);

  float lumaM = rgbm.a;
  float lumaNW = SampleLuma(uv + float2(-texel.x, -texel.y));
  float lumaNE = SampleLuma(uv + float2( texel.x, -texel.y));
  float lumaSW = SampleLuma(uv + float2(-texel.x,  texel.y));
  float lumaSE = SampleLuma(uv + float2( texel.x,  texel.y));

  float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
  float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));
  float lumaRange = lumaMax - lumaMin;

  float3 result = rgbm.rgb;
  [branch] if (lumaRange >= max(kEdgeThresholdMin, lumaMax * kEdgeThreshold)) {
    float2 dir;
    dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
    dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

    float dirReduce = max(
        (lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * kDirReduceMul),
        kDirReduceMin);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, float2(-kSpanMax, -kSpanMax), float2(kSpanMax, kSpanMax)) * texel;

    float3 rgbA =
        0.5 *
        (XeSampleSource(uv + dir * (1.0 / 3.0 - 0.5)).rgb +
         XeSampleSource(uv + dir * (2.0 / 3.0 - 0.5)).rgb);
    float3 rgbB =
        rgbA * 0.5 +
        0.25 *
            (XeSampleSource(uv + dir * -0.5).rgb +
             XeSampleSource(uv + dir * 0.5).rgb);
    float lumaB = dot(rgbB, kLumaWeights);
    result = (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;
  }

  xe_fxaa_dest[pixel] = XeFinish(result, pixel);
}
)";
  return source;
}

// The Vulkan grading pass (GetSwapColorGradeComputeSource).
constexpr const char* kColorGradeBody = R"(
Texture2D<float4> xe_source : register(t0);
RWTexture2D<unorm float4> xe_dest : register(u0);

[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_size)) {
    return;
  }
  xe_dest[pixel] = XeFinish(xe_source.Load(int3(pixel, 0)).rgb, pixel);
}
)";

// SMAA in HLSL, sampling like the Vulkan passes (vulkan/swap_smaa.cpp), whose
// GLSL combined image samplers decide the filter per texture: each texture
// travels with its sampler, so a function receiving `edgesTex` samples it
// with `edgesTexSampler`. Compute shaders have no implicit derivatives, so
// every sample is at level 0, as GLSL's texture() is outside fragment shaders.
constexpr const char* kSmaaPorting = R"(
#define SMAA_RT_METRICS float4(xe_size_inv, float2(xe_size))
#define SMAA_CUSTOM_SL 1
#define SMAA_PRESET_HIGH 1
#define SMAATexture2D(tex) Texture2D tex, SamplerState tex##Sampler
#define SMAATexturePass2D(tex) tex, tex##Sampler
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(tex##Sampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(tex##Sampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(tex##Sampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.SampleLevel(tex##Sampler, coord, 0)
#define SMAASamplePoint(tex, coord) tex.SampleLevel(tex##Sampler, coord, 0)
#define SMAASampleOffset(tex, coord, offset) tex.SampleLevel(tex##Sampler, coord, 0, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex
#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)
#define SMAAGather(tex, coord) tex.Gather(tex##Sampler, coord, 0)
)";

constexpr const char* kSmaaEdgesBody = R"(
Texture2D<float4> xe_smaa_color : register(t0);
RWTexture2D<unorm float4> xe_smaa_dest : register(u0);

[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_size)) {
    return;
  }
  float2 texcoord = (float2(pixel) + 0.5) * xe_size_inv;
  float4 offset[3];
  SMAAEdgeDetectionVS(texcoord, offset);
  float2 edges = SMAALumaEdgeDetectionPS(texcoord, offset, xe_smaa_color, xe_sampler_linear);
  xe_smaa_dest[pixel] = float4(edges, 0.0, 0.0);
}
)";

constexpr const char* kSmaaWeightsBody = R"(
Texture2D<float4> xe_smaa_edges : register(t0);
Texture2D<float4> xe_smaa_area : register(t1);
Texture2D<float4> xe_smaa_search : register(t2);
RWTexture2D<unorm float4> xe_smaa_dest : register(u0);

[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_size)) {
    return;
  }
  float2 texcoord = (float2(pixel) + 0.5) * xe_size_inv;
  float2 pixcoord;
  float4 offset[3];
  SMAABlendingWeightCalculationVS(texcoord, pixcoord, offset);
  xe_smaa_dest[pixel] = SMAABlendingWeightCalculationPS(
      texcoord, pixcoord, offset, xe_smaa_edges, xe_sampler_linear, xe_smaa_area,
      xe_sampler_linear, xe_smaa_search, xe_sampler_point, float4(0.0, 0.0, 0.0, 0.0));
}
)";

constexpr const char* kSmaaBlendBody = R"(
Texture2D<float4> xe_smaa_color : register(t0);
Texture2D<float4> xe_smaa_blend : register(t1);
RWTexture2D<unorm float4> xe_smaa_dest : register(u0);

[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_size)) {
    return;
  }
  float2 texcoord = (float2(pixel) + 0.5) * xe_size_inv;
  float4 offset;
  SMAANeighborhoodBlendingVS(texcoord, offset);
  float4 color = SMAANeighborhoodBlendingPS(texcoord, offset, xe_smaa_color, xe_sampler_linear,
                                            xe_smaa_blend, xe_sampler_linear);
  xe_smaa_dest[pixel] = XeFinish(color.rgb, pixel);
}
)";

}  // namespace

bool IsColorGradeEnabled() {
  return REXCVAR_GET(color_saturation) != 1.0 || REXCVAR_GET(color_vibrance) != 0.0 ||
         REXCVAR_GET(color_contrast) != 1.0 || REXCVAR_GET(color_brightness) != 0.0;
}

std::string SmaaLibrarySource() {
  std::string text(reinterpret_cast<const char*>(kSmaaSource), sizeof(kSmaaSource));
  // Only comments have bytes outside ASCII.
  text.erase(std::remove_if(text.begin(), text.end(),
                            [](char c) { return static_cast<unsigned char>(c) > 127; }),
             text.end());
  // Compute shaders can't discard: where the reference edge detection
  // discards a pixel without edges (leaving the cleared target's zero), store
  // zero edges, which is the same.
  constexpr std::string_view kDiscard = "discard;";
  constexpr std::string_view kNoEdges = "return float2(0.0, 0.0);";
  for (size_t at = text.find(kDiscard); at != std::string::npos;
       at = text.find(kDiscard, at + kNoEdges.size())) {
    text.replace(at, kDiscard.size(), kNoEdges);
  }
  return text;
}

std::string HlslSource(Shader shader) {
  std::string source = kPrelude;
  source += GradeSource();
  source += kFilter;
  switch (shader) {
    case Shader::kFxaa:
      source += FxaaBody(false);
      break;
    case Shader::kFxaaExtreme:
      source += FxaaBody(true);
      break;
    case Shader::kColorGrade:
      source += kColorGradeBody;
      break;
    case Shader::kSmaaEdges:
    case Shader::kSmaaWeights:
    case Shader::kSmaaBlend:
      source += kSmaaPorting;
      source += SmaaLibrarySource();
      source += "\n";
      source += shader == Shader::kSmaaEdges     ? kSmaaEdgesBody
                : shader == Shader::kSmaaWeights ? kSmaaWeightsBody
                                                 : kSmaaBlendBody;
      break;
    default:
      break;
  }
  return source;
}

const char* ShaderName(Shader shader) {
  switch (shader) {
    case Shader::kFxaa:
      return "FXAA";
    case Shader::kFxaaExtreme:
      return "FXAA extreme";
    case Shader::kColorGrade:
      return "colour grading";
    case Shader::kSmaaEdges:
      return "SMAA edge detection";
    case Shader::kSmaaWeights:
      return "SMAA blending weights";
    case Shader::kSmaaBlend:
      return "SMAA blending";
    default:
      return "unknown";
  }
}

}  // namespace rex::graphics::swap_post
