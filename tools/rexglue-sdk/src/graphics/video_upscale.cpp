// Story video upscaling, shared by the renderers (video_upscale.h): the
// settings, the FSR 1 constants and the Direct3D passes in HLSL. The Vulkan
// passes (vulkan/video_upscale.cpp) are GLSL with the same EASU functions.

#include <rex/graphics/video_upscale.h>

#include <algorithm>
#include <cstring>
#include <string>

#include <rex/cvar.h>
#include <rex/graphics/fsr1_a_source.h>
#include <rex/graphics/fsr1_source.h>

REXCVAR_DEFINE_BOOL(video_upscaling, false, "GPU",
                    "Upscale the story videos with FSR 1 (edge-adaptive upscaling and "
                    "sharpening) when they are drawn larger than their 1280x720");
REXCVAR_DEFINE_DOUBLE(video_upscaling_sharpness, 0.5, "GPU",
                      "Sharpening of upscaled story videos (0 = none, 1 = the most)")
    .range(0.0, 1.0);
REXCVAR_DEFINE_INT32(video_upscaling_debug, 0, "GPU/Debug",
                     "Story video upscaling development: 1 = a bilinear copy of the luma plane "
                     "instead of FSR, 2 = a one-pixel grid as luma, 3 = log the video draws");

namespace rex::graphics::video_upscale {

namespace {

uint32_t FloatBits(float value) {
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

std::string EmbeddedText(const unsigned char* data, size_t size) {
  return std::string(reinterpret_cast<const char*>(data), size);
}

// The one-channel EASU functions, the same text as the GLSL passes use.
constexpr const char* kEasuLumaFunctions = R"(void XeEasuTap(inout AF1 aC, inout AF1 aW, AF2 off, AF2 dir, AF2 len, AF1 lob, AF1 clp,
               AF1 c) {
  AF2 v;
  v.x = (off.x * (dir.x)) + (off.y * dir.y);
  v.y = (off.x * (-dir.y)) + (off.y * dir.x);
  v *= len;
  AF1 d2 = v.x * v.x + v.y * v.y;
  d2 = min(d2, clp);
  AF1 wB = AF1_(2.0 / 5.0) * d2 + AF1_(-1.0);
  AF1 wA = lob * d2 + AF1_(-1.0);
  wB *= wB;
  wA *= wA;
  wB = AF1_(25.0 / 16.0) * wB + AF1_(-(25.0 / 16.0 - 1.0));
  AF1 w = wB * wA;
  aC += c * w;
  aW += w;
}
AF1 XeEasuLuma(AU2 ip, AU4 con0, AU4 con1, AU4 con2, AU4 con3) {
  AF2 pp = AF2(ip) * AF2_AU2(con0.xy) + AF2_AU2(con0.zw);
  AF2 fp = floor(pp);
  pp -= fp;
  AF2 p0 = fp * AF2_AU2(con1.xy) + AF2_AU2(con1.zw);
  AF2 p1 = p0 + AF2_AU2(con2.xy);
  AF2 p2 = p0 + AF2_AU2(con2.zw);
  AF2 p3 = p0 + AF2_AU2(con3.xy);
  AF4 bczz = FsrEasuRF(p0);
  AF4 ijfe = FsrEasuRF(p1);
  AF4 klhg = FsrEasuRF(p2);
  AF4 zzon = FsrEasuRF(p3);
  AF4 bczzL = bczz * AF4_(2.0);
  AF4 ijfeL = ijfe * AF4_(2.0);
  AF4 klhgL = klhg * AF4_(2.0);
  AF4 zzonL = zzon * AF4_(2.0);
  AF1 bL = bczzL.x;
  AF1 cL = bczzL.y;
  AF1 iL = ijfeL.x;
  AF1 jL = ijfeL.y;
  AF1 fL = ijfeL.z;
  AF1 eL = ijfeL.w;
  AF1 kL = klhgL.x;
  AF1 lL = klhgL.y;
  AF1 hL = klhgL.z;
  AF1 gL = klhgL.w;
  AF1 oL = zzonL.z;
  AF1 nL = zzonL.w;
  AF2 dir = AF2_(0.0);
  AF1 len = AF1_(0.0);
  FsrEasuSetF(dir, len, pp, true, false, false, false, bL, eL, fL, gL, jL);
  FsrEasuSetF(dir, len, pp, false, true, false, false, cL, fL, gL, hL, kL);
  FsrEasuSetF(dir, len, pp, false, false, true, false, fL, iL, jL, kL, nL);
  FsrEasuSetF(dir, len, pp, false, false, false, true, gL, jL, kL, lL, oL);
  AF2 dir2 = dir * dir;
  AF1 dirR = dir2.x + dir2.y;
  AP1 zro = dirR < AF1_(1.0 / 32768.0);
  dirR = APrxLoRsqF1(dirR);
  dirR = zro ? AF1_(1.0) : dirR;
  dir.x = zro ? AF1_(1.0) : dir.x;
  dir *= AF2_(dirR);
  len = len * AF1_(0.5);
  len *= len;
  AF1 stretch = (dir.x * dir.x + dir.y * dir.y) * APrxLoRcpF1(max(abs(dir.x), abs(dir.y)));
  AF2 len2 = AF2(AF1_(1.0) + (stretch - AF1_(1.0)) * len, AF1_(1.0) + AF1_(-0.5) * len);
  AF1 lob = AF1_(0.5) + AF1_((1.0 / 4.0 - 0.04) - 0.5) * len;
  AF1 clp = APrxLoRcpF1(lob);
  AF1 min4 = min(AMin3F1(ijfe.z, klhg.w, ijfe.y), klhg.x);
  AF1 max4 = max(AMax3F1(ijfe.z, klhg.w, ijfe.y), klhg.x);
  AF1 aC = AF1_(0.0);
  AF1 aW = AF1_(0.0);
  XeEasuTap(aC, aW, AF2(0.0, -1.0) - pp, dir, len2, lob, clp, bczz.x);
  XeEasuTap(aC, aW, AF2(1.0, -1.0) - pp, dir, len2, lob, clp, bczz.y);
  XeEasuTap(aC, aW, AF2(-1.0, 1.0) - pp, dir, len2, lob, clp, ijfe.x);
  XeEasuTap(aC, aW, AF2(0.0, 1.0) - pp, dir, len2, lob, clp, ijfe.y);
  XeEasuTap(aC, aW, AF2(0.0, 0.0) - pp, dir, len2, lob, clp, ijfe.z);
  XeEasuTap(aC, aW, AF2(-1.0, 0.0) - pp, dir, len2, lob, clp, ijfe.w);
  XeEasuTap(aC, aW, AF2(1.0, 1.0) - pp, dir, len2, lob, clp, klhg.x);
  XeEasuTap(aC, aW, AF2(2.0, 1.0) - pp, dir, len2, lob, clp, klhg.y);
  XeEasuTap(aC, aW, AF2(2.0, 0.0) - pp, dir, len2, lob, clp, klhg.z);
  XeEasuTap(aC, aW, AF2(1.0, 0.0) - pp, dir, len2, lob, clp, klhg.w);
  XeEasuTap(aC, aW, AF2(1.0, 2.0) - pp, dir, len2, lob, clp, zzon.z);
  XeEasuTap(aC, aW, AF2(0.0, 2.0) - pp, dir, len2, lob, clp, zzon.w);
  // Normalise and dering.
  return min(max4, max(min4, aC * ARcpF1(aW)));
}
)";

constexpr const char* kHlslPrefix = R"(
cbuffer XeVideoUpscaleConstants : register(b0) {
  uint4 xe_easu_con0;
  uint4 xe_easu_con1;
  uint4 xe_easu_con2;
  uint4 xe_easu_con3;
  uint4 xe_video_params;
};
SamplerState xe_sampler_linear : register(s0);
)";

constexpr const char* kHlslEasu = R"(
Texture2DArray<float4> xe_plane : register(t0);
RWTexture2D<float4> xe_dest : register(u0);
AF4 FsrEasuRF(AF2 p) { return xe_plane.GatherRed(xe_sampler_linear, float3(p, 0.0)); }
// Only for the header's colour entry point, which is not used.
AF4 FsrEasuGF(AF2 p) { return FsrEasuRF(p); }
AF4 FsrEasuBF(AF2 p) { return FsrEasuRF(p); }
#define FSR_EASU_F 1
)";

constexpr const char* kHlslEasuMain = R"(
[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_video_params.xy)) {
    return;
  }
  AF1 luma = XeEasuLuma(pixel, xe_easu_con0, xe_easu_con1, xe_easu_con2, xe_easu_con3);
  xe_dest[pixel] = float4(luma, 0.0, 0.0, 1.0);
}
)";

// FsrRcasF with FSR_RCAS_DENOISE on one channel (vulkan/video_upscale.cpp).
constexpr const char* kHlslRcasMain = R"(
Texture2D<float4> xe_upscaled : register(t0);
RWTexture2D<unorm float4> xe_dest : register(u0);
AF1 XeRcasLoad(ASU2 p) {
  return xe_upscaled.Load(int3(clamp(p, int2(0, 0), int2(xe_video_params.xy) - int2(1, 1)), 0)).r;
}
[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_video_params.xy)) {
    return;
  }
  ASU2 sp = ASU2(pixel);
  AF1 b = XeRcasLoad(sp + ASU2(0, -1));
  AF1 d = XeRcasLoad(sp + ASU2(-1, 0));
  AF1 e = XeRcasLoad(sp);
  AF1 f = XeRcasLoad(sp + ASU2(1, 0));
  AF1 h = XeRcasLoad(sp + ASU2(0, 1));
  // Noise detection, on the luma estimate (twice the value).
  AF1 bL = b * AF1_(2.0);
  AF1 dL = d * AF1_(2.0);
  AF1 eL = e * AF1_(2.0);
  AF1 fL = f * AF1_(2.0);
  AF1 hL = h * AF1_(2.0);
  AF1 nz = AF1_(0.25) * bL + AF1_(0.25) * dL + AF1_(0.25) * fL + AF1_(0.25) * hL - eL;
  nz = ASatF1(abs(nz) * APrxMedRcpF1(AMax3F1(AMax3F1(bL, dL, eL), fL, hL) -
                                     AMin3F1(AMin3F1(bL, dL, eL), fL, hL)));
  nz = AF1_(-0.5) * nz + AF1_(1.0);
  AF1 mn4 = min(AMin3F1(b, d, f), h);
  AF1 mx4 = max(AMax3F1(b, d, f), h);
  AF2 peakC = AF2(1.0, -1.0 * 4.0);
  AF1 hitMin = min(mn4, e) * ARcpF1(AF1_(4.0) * mx4);
  AF1 hitMax = (peakC.x - max(mx4, e)) * ARcpF1(AF1_(4.0) * mn4 + peakC.y);
  AF1 lobe = max(-hitMin, hitMax);
  lobe = max(AF1_(-FSR_RCAS_LIMIT), min(lobe, AF1_(0.0))) * asfloat(xe_video_params.z);
  lobe *= nz;
  AF1 rcpL = APrxMedRcpF1(AF1_(4.0) * lobe + AF1_(1.0));
  AF1 luma = (lobe * b + lobe * d + lobe * h + lobe * f + e) * rcpL;
  xe_dest[pixel] = float4(luma, 0.0, 0.0, 1.0);
}
)";

constexpr const char* kHlslCopy = R"(
Texture2DArray<float4> xe_plane : register(t0);
RWTexture2D<unorm float4> xe_dest : register(u0);
[numthreads(16, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
  [branch] if (any(pixel >= xe_video_params.xy)) {
    return;
  }
  float luma;
  if (xe_video_params.w == 2u) {
    luma = float((pixel.x ^ pixel.y) & 1u);
  } else {
    luma = xe_plane.SampleLevel(
        xe_sampler_linear, float3((float2(pixel) + 0.5) / float2(xe_video_params.xy), 0.0),
        0.0).r;
  }
  xe_dest[pixel] = float4(luma, 0.0, 0.0, 1.0);
}
)";

}  // namespace

bool Enabled() { return REXCVAR_GET(video_upscaling); }

float Sharpness() { return float(REXCVAR_GET(video_upscaling_sharpness)); }

int32_t DebugMode() { return REXCVAR_GET(video_upscaling_debug); }

// FsrEasuCon (ffx_fsr1.h) on the CPU, for a whole input image.
void FillConstants(uint32_t input_width, uint32_t input_height, uint32_t output_width,
                   uint32_t output_height, Constants& constants) {
  uint32_t* con = constants.easu;
  const float in_w = float(input_width), in_h = float(input_height);
  const float out_w = float(output_width), out_h = float(output_height);
  con[0] = FloatBits(in_w / out_w);
  con[1] = FloatBits(in_h / out_h);
  con[2] = FloatBits(0.5f * in_w / out_w - 0.5f);
  con[3] = FloatBits(0.5f * in_h / out_h - 0.5f);
  con[4] = FloatBits(1.0f / in_w);
  con[5] = FloatBits(1.0f / in_h);
  con[6] = FloatBits(1.0f / in_w);
  con[7] = FloatBits(-1.0f / in_h);
  con[8] = FloatBits(-1.0f / in_w);
  con[9] = FloatBits(2.0f / in_h);
  con[10] = FloatBits(1.0f / in_w);
  con[11] = FloatBits(2.0f / in_h);
  con[12] = FloatBits(0.0f);
  con[13] = FloatBits(4.0f / in_h);
  con[14] = 0;
  con[15] = 0;
  constants.output_width = output_width;
  constants.output_height = output_height;
  constants.rcas = FloatBits(Sharpness());
  constants.debug_mode = uint32_t(std::max(DebugMode(), int32_t(0)));
}

const char* EasuLumaFunctions() { return kEasuLumaFunctions; }

std::string HlslSource(Pass pass) {
  std::string source = kHlslPrefix;
  if (pass == Pass::kCopy) {
    source += kHlslCopy;
    return source;
  }
  source += "#define A_GPU 1\n#define A_HLSL 1\n";
  source += EmbeddedText(kFsr1ASource, sizeof(kFsr1ASource));
  source += "\n";
  if (pass == Pass::kEasu) {
    source += kHlslEasu;
  }
  source += EmbeddedText(kFsr1Source, sizeof(kFsr1Source));
  source += "\n";
  if (pass == Pass::kEasu) {
    source += kEasuLumaFunctions;
    source += kHlslEasuMain;
  } else {
    source += kHlslRcasMain;
  }
  return source;
}

const char* PassName(Pass pass) {
  switch (pass) {
    case Pass::kEasu:
      return "EASU";
    case Pass::kRcas:
      return "RCAS";
    case Pass::kCopy:
      return "copy";
    default:
      return "unknown";
  }
}

}  // namespace rex::graphics::video_upscale
