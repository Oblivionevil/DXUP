#pragma once

// How DXUP draws an application's SDR picture into the real buffers at Present
// (D3D12BackendContext::convertImage, d3d12_hdr_output.h); the test program
// checks it against its own reference (hdr_encoding).

namespace dxup::d3d12 {

  // dxgi.sdrGamma: Windows shows an SDR picture on an HDR monitor through
  // the piecewise sRGB curve; an SDR monitor (and what games are made on)
  // follows a pure power curve, darker near black. The value v' whose sRGB
  // decoding is v to the power gamma shows v as that monitor would.
  // dxgi.hdr (paperWhite, peak in nits): the picture as HDR10. Up to half
  // of its white (in linear light, 74 % of the value) nothing changes but
  // the encoding; above, highlights rise ever faster to the peak, judged by
  // luminance and the brightest channel together, so that a saturated red
  // does not glare as white does. The channels keep their proportions. A
  // step of noise hides the edges of 8-bit shades.
  inline constexpr char kOutputShader[] =
    "Texture2D<float4> src : register(t0);\n"
    "cbuffer Constants : register(b0) { float gamma; float paperWhite; float peak; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target {\n"
    "  float4 c = src.Load(int3(int2(pos.xy), 0));\n"
    "  if (paperWhite > 0.0f) {\n"
    "    const float3 v = saturate(c.rgb);\n"
    "    float3 l = gamma > 0.0f ? pow(v, gamma) : v <= 0.04045f ? v / 12.92f : pow((v + 0.055f) / 1.055f, 2.4f);\n"
    "    const float m = 0.5f * (dot(l, float3(0.2126f, 0.7152f, 0.0722f)) + max(l.r, max(l.g, l.b)));\n"
    "    const float t = saturate(m * 2.0f - 1.0f), t2 = t * t;\n"
    "    l *= paperWhite + (m > 0.0f ? (peak - paperWhite) * t2 * t2 / m : 0.0f);\n"
    "    l = mul(float3x3(0.627403896f, 0.329283038f, 0.043313066f, 0.069097289f, 0.919540395f, 0.011362316f,\n"
    "                     0.016391439f, 0.088013308f, 0.895595253f), l);\n"
    "    const float3 p = pow(saturate(l / 10000.0f), 0.1593017578125f);\n"
    "    const float3 pq = pow((0.8359375f + 18.8515625f * p) / (1.0f + 18.6875f * p), 78.84375f);\n"
    "    const float noise = frac(52.9829189f * frac(dot(floor(pos.xy), float2(0.06711056f, 0.00583715f)))) - 0.5f;\n"
    "    return float4(any(v > 0.0f) ? saturate(pq + noise * 0.98f / 1023.0f) : 0.0f, c.a);\n"
    "  }\n"
    "  if (gamma > 0.0f) {\n"
    "    const float3 l = pow(saturate(c.rgb), gamma);\n"
    "    c.rgb = l <= 0.0031308f ? l * 12.92f : 1.055f * pow(l, 1.0f / 2.4f) - 0.055f;\n"
    "  }\n"
    "  return c;\n"
    "}\n";

}
