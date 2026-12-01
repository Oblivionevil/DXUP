#pragma once

#include <cmath>

// AMD FidelityFX RCAS, robust contrast-adaptive sharpening (FSR 1's second
// pass, ffx_fsr1.h FsrRcasF with FSR_RCAS_DENOISE; MIT license, Copyright
// (c) 2021 Advanced Micro Devices, Inc., notice in LICENSE): a negative cross lobe as strong as the
// four neighbours allow without the result leaving their range, weaker on
// noise (where the centre stands out from all four). Used at Present by
// dxgi.sharpen and after dxgi.upscale; the test program checks it against
// its own reference (rcas_reference).
//
// The constant is RCAS's "con" (rcasConstant): 2 to the power of minus the
// sharpness in stops, 0 stops the sharpest. A float in b0 (DXUP's internal
// passes pass it as a root constant).

namespace dxup::d3d12 {

  inline constexpr char kRcasShader[] =
    "Texture2D<float4> src : register(t0);\n"
    "cbuffer Constants : register(b0) { float con; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  uint width, height;\n"
    "  src.GetDimensions(width, height);\n"
    "  const int2 last = int2(width, height) - 1;\n"
    "  const int2 p = int2(pos.xy);\n"
    //    b
    //  d e f
    //    h
    "  const float3 b = src.Load(int3(clamp(p + int2(0, -1), 0, last), 0)).rgb;\n"
    "  const float3 d = src.Load(int3(clamp(p + int2(-1, 0), 0, last), 0)).rgb;\n"
    "  const float4 centre = src.Load(int3(p, 0));\n"
    "  const float3 e = centre.rgb;\n"
    "  const float3 f = src.Load(int3(clamp(p + int2(1, 0), 0, last), 0)).rgb;\n"
    "  const float3 h = src.Load(int3(clamp(p + int2(0, 1), 0, last), 0)).rgb;\n"
    // Luma times 2, for the noise detection.
    "  const float bL = b.b * 0.5f + (b.r * 0.5f + b.g);\n"
    "  const float dL = d.b * 0.5f + (d.r * 0.5f + d.g);\n"
    "  const float eL = e.b * 0.5f + (e.r * 0.5f + e.g);\n"
    "  const float fL = f.b * 0.5f + (f.r * 0.5f + f.g);\n"
    "  const float hL = h.b * 0.5f + (h.r * 0.5f + h.g);\n"
    "  const float range = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
    "  float nz = saturate(abs(0.25f * (bL + dL + fL + hL) - eL) / max(range, 1.0f / 65536.0f));\n"
    "  nz = -0.5f * nz + 1.0f;\n"
    // The strongest lobe that keeps the result within [0, 1] per channel.
    "  const float3 mn4 = min(min(b, d), min(f, h));\n"
    "  const float3 mx4 = max(max(b, d), max(f, h));\n"
    "  const float3 hitMin = min(mn4, e) / max(4.0f * mx4, 1.0f / 65536.0f);\n"
    "  const float3 hitMax = (1.0f - max(mx4, e)) / min(4.0f * mn4 - 4.0f, -1.0f / 65536.0f);\n"
    "  const float3 lobeRgb = max(-hitMin, hitMax);\n"
    // FSR_RCAS_LIMIT: 0.25 - 1/16.
    "  const float lobe = max(-0.1875f, min(max(max(lobeRgb.r, lobeRgb.g), lobeRgb.b), 0.0f)) * con * nz;\n"
    "  return float4(saturate((lobe * (b + d + f + h) + e) / (4.0f * lobe + 1.0f)), centre.a);\n"
    "}\n";

  // DXUP's sharpness (0-1, 1 the sharpest) as RCAS's constant: 0-2 stops as
  // in FidelityFX's FSR 2/3 API (2 - 2 x sharpness).
  inline float rcasConstant(float sharpness) {
    const float s = sharpness < 0.0f ? 0.0f : sharpness > 1.0f ? 1.0f : sharpness;
    return std::exp2(-(2.0f - 2.0f * s));
  }

}
