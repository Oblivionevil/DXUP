// Temporal upscaling in place of a game's anti-aliasing pass: DXUP's own
// pass turns the game's depth and velocity into what DLSS, FSR and XeSS
// take (depth as R32_FLOAT, motion in render pixels for every pixel), then
// the upscaler records its work on the context's command list.

#include "d3d12_backend_context.h"
#include "d3d12_dxbc_scale.h"
#include "../util/util_live.h"
#include "../util/util_paths.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <d3dcompiler.h>
#endif

namespace dxup::d3d12 {

  namespace {

    UpscalerFactory g_upscalerFactory = nullptr;

#ifdef _WIN32
    // The motion vector pass. Unreal Engine 4 writes velocity only for
    // moving objects (x = 0 elsewhere, encoded as 0.499 * 0.5 * v + 0.5);
    // the camera's motion comes from the depth and ClipToPrevClip, as in its
    // TAA. Motion points from this frame's pixel to the previous frame's,
    // in render pixels.
    const char kMotionShader[] =
      "Texture2D<float> depthTex : register(t0);\n"
      "Texture2D<float4> velocityTex : register(t1);\n"
      "RWTexture2D<float2> motionOut : register(u0);\n"
      "RWTexture2D<float> depthOut : register(u1);\n"
      "cbuffer Constants : register(b0) {\n"
      "  float4 row0, row1, row2, row3;\n"
      "  float2 viewSize, invViewSize;\n"
      "  float2 velocityScale;\n"
      "  float velocityMode, shortEdges;\n"
      "};\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID) {\n"
      "  if (any(float2(id) >= viewSize))\n"
      "    return;\n"
      // (UpscaleRequest::shortEdges)
      "  const uint edges = uint(shortEdges);\n"
      "  const uint2 first = uint2((edges >> 2) & 1, edges >> 3), last = uint2(viewSize) - 1 - uint2(edges & 1, (edges >> 1) & 1);\n"
      "  const float depth = depthTex.Load(int3(clamp(id, first, last), 0));\n"
      "  depthOut[id] = depth;\n"
      "  const float4 velocity = velocityTex.Load(int3(id, 0));\n"
      "  if (velocityMode > 0.5 && velocityMode < 1.5) {\n"
      "    motionOut[id] = velocity.xy * velocityScale;\n"
      "    return;\n"
      "  }\n"
      "  float2 screenMotion;\n"
      "  if (velocityMode < 0.5 && velocity.x > 0.0) {\n"
      "    screenMotion = velocity.xy * (1.0 / (0.499 * 0.5)) - (32767.0 / 65535.0) / (0.499 * 0.5);\n"
      "  } else {\n"
      "    const float2 uv = (float2(id) + 0.5) * invViewSize;\n"
      "    const float2 screen = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);\n"
      "    const float4 previous = screen.x * row0 + screen.y * row1 + depth * row2 + row3;\n"
      "    screenMotion = screen - previous.xy / previous.w;\n"
      "  }\n"
      "  motionOut[id] = float2(-screenMotion.x, screenMotion.y) * 0.5 * viewSize;\n"
      "}\n";

    // The frame with its interface from the frame without, upscaled: where
    // the application's frame differs from its picture without the
    // interface (the interface), the frame itself scaled up (bilinear);
    // elsewhere the upscaled picture. No ghosting of the interface, which
    // the upscaler would have reprojected with the scene's motion.
    const char kHudComposeShader[] =
      "Texture2D<float4> upscaled : register(t0);\n"
      "Texture2D<float4> frame : register(t1);\n"
      "Texture2D<float4> hudless : register(t2);\n"
      "RWTexture2D<float4> output : register(u0);\n"
      "SamplerState linearClamp : register(s0);\n"
      "cbuffer Constants : register(b0) { float2 outSize, invOutSize; };\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID) {\n"
      "  if (any(float2(id) >= outSize))\n"
      "    return;\n"
      "  const float2 uv = (float2(id) + 0.5) * invOutSize;\n"
      "  const float4 f = frame.SampleLevel(linearClamp, uv, 0);\n"
      "  const float4 h = hudless.SampleLevel(linearClamp, uv, 0);\n"
      "  const float3 d = abs(f.rgb - h.rgb);\n"
      "  const float w = saturate((max(d.r, max(d.g, d.b)) - 2.0 / 255.0) * 24.0);\n"
      "  const float4 u = upscaled.Load(int3(id, 0));\n"
      "  output[id] = float4(lerp(u.rgb, f.rgb, w), u.a);\n"
      "}\n";

    // Transparencies: where the frame differs from its opaque part (the
    // scene color before its first transparent draw, captureOpaqueScene),
    // the upscaler leans on the current frame. The tonemapped colors' largest
    // difference: nothing below 0.05, 0.9 from 0.275 on (FSR's own mask
    // generator sets 0.9 above 0.2). Zeros without an opaque copy.
    const char kReactiveShader[] =
      "Texture2D<float4> frameColor : register(t0);\n"
      "Texture2D<float4> opaque : register(t1);\n"
      "RWTexture2D<float> reactive : register(u0);\n"
      "cbuffer Constants : register(b0) { uint2 size; uint flags; uint edges; };\n"
      "float3 tonemap(float3 c) {\n"
      "  c = max(c, 0.0f);\n"
      "  return (flags & 2) ? c / (1.0f + max(c.r, max(c.g, c.b))) : saturate(c);\n"
      "}\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID) {\n"
      "  if (any(id >= size))\n"
      "    return;\n"
      "  float value = 0.0f;\n"
      "  if (flags & 1) {\n"
      // (Edges the scene leaves out: as the motion shader above.)
      "    const int3 at = int3(clamp(id, uint2((edges >> 2) & 1, edges >> 3), size - 1 - uint2(edges & 1, (edges >> 1) & 1)), 0);\n"
      "    const float3 f = frameColor.Load(at).rgb, o = opaque.Load(at).rgb;\n"
      "    const float3 d = abs(tonemap(f) - tonemap(o));\n"
      "    const float m = max(d.r, max(d.g, d.b));\n"
      "    value = all(isfinite(f)) && all(isfinite(o)) && m >= 0.05f ? min(0.9f, (m - 0.05f) * 4.0f) : 0.0f;\n"
      "  }\n"
      "  reactive[id] = value;\n"
      "}\n";

    struct MotionConstants {
      float rows[16];
      float viewSize[2];
      float invViewSize[2];
      float velocityScale[2];
      float velocityMode;
      float shortEdges;
    };

    // Velocity calibration: on a sparse grid of moving pixels, the color
    // difference to the previous frame without motion and with each of the
    // six candidate readings of the velocity (relative to the brightness, at
    // most 4 per pixel), summed as fixed point.
    const char kVelocityCalShader[] =
      "Texture2D<float4> current : register(t0);\n"
      "Texture2D<float4> previous : register(t1);\n"
      "Texture2D<float4> velocityTex : register(t2);\n"
      "RWByteAddressBuffer result : register(u0);\n"
      "cbuffer Constants : register(b0) {\n"
      "  float2 viewSize; uint slot, pad;\n"
      "  float4 scales[3];\n"
      "};\n"
      "float difference(float3 a, float3 b) {\n"
      "  const float level = max(dot(a + b, 1.0f / 6.0f), 1e-3f);\n"
      "  return min(dot(abs(a - b), 1.0f) / level, 4.0f);\n"
      "}\n"
      "float3 bilinear(float2 q, float2 size) {\n"
      "  const float2 p = q - 0.5f;\n"
      "  const int2 i = int2(floor(p));\n"
      "  const float2 f = p - floor(p);\n"
      "  const int2 last = int2(size) - 1;\n"
      "  const float3 a = previous.Load(int3(clamp(i, 0, last), 0)).rgb;\n"
      "  const float3 b = previous.Load(int3(clamp(i + int2(1, 0), 0, last), 0)).rgb;\n"
      "  const float3 c = previous.Load(int3(clamp(i + int2(0, 1), 0, last), 0)).rgb;\n"
      "  const float3 d = previous.Load(int3(clamp(i + int2(1, 1), 0, last), 0)).rgb;\n"
      "  return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);\n"
      "}\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID) {\n"
      "  const uint2 p = id * 4 + 2;\n"
      "  if (any(float2(p) >= viewSize))\n"
      "    return;\n"
      "  const float2 v = velocityTex.Load(int3(p, 0)).xy;\n"
      "  if (all(abs(v) < 1e-6f))\n"
      "    return;\n"
      "  const float3 c = current.Load(int3(p, 0)).rgb;\n"
      "  const uint base = slot * 128;\n"
      "  uint ignored;\n"
      "  const float still = difference(c, previous.Load(int3(p, 0)).rgb);\n"
      "  result.InterlockedAdd(base + 100, 1, ignored);\n"
      "  result.InterlockedAdd(base + 96, uint(still * 1024.0f), ignored);\n"
      "  [unroll] for (uint k = 0; k < 6; k++) {\n"
      "    const float2 scale = (k & 1) ? scales[k >> 1].zw : scales[k >> 1].xy;\n"
      "    const float2 q = float2(p) + 0.5f + v * scale;\n"
      "    float e = still;\n"
      "    if (all(q >= 0.0f) && all(q < viewSize))\n"
      "      e = difference(c, bilinear(q, viewSize));\n"
      "    result.InterlockedAdd(base + k * 4, uint(e * 1024.0f), ignored);\n"
      "  }\n"
      "}\n";

    struct VelocityCalConstants {
      float    viewSize[2];
      uint32_t slot, pad;
      float    scales[12];
    };

    // Camera calibration: on a sparse grid, the color difference to the
    // previous frame without motion and after reprojecting with each of
    // three ClipToPrevClip candidates (rows as the motion pass uses them).
    const char kCameraCalShader[] =
      "Texture2D<float4> current : register(t0);\n"
      "Texture2D<float4> previous : register(t1);\n"
      "Texture2D<float> depthTex : register(t2);\n"
      "StructuredBuffer<float4> rows : register(t3);\n"
      "RWByteAddressBuffer result : register(u0);\n"
      "cbuffer Constants : register(b0) {\n"
      "  float2 viewSize; uint slot, count;\n"
      "};\n"
      "groupshared uint sums[26];\n"
      "float difference(float3 a, float3 b) {\n"
      "  const float level = max(dot(a + b, 1.0f / 6.0f), 1e-3f);\n"
      "  return min(dot(abs(a - b), 1.0f) / level, 4.0f);\n"
      "}\n"
      "float3 bilinear(float2 q, float2 size) {\n"
      "  const float2 p = q - 0.5f;\n"
      "  const int2 i = int2(floor(p));\n"
      "  const float2 f = p - floor(p);\n"
      "  const int2 last = int2(size) - 1;\n"
      "  const float3 a = previous.Load(int3(clamp(i, 0, last), 0)).rgb;\n"
      "  const float3 b = previous.Load(int3(clamp(i + int2(1, 0), 0, last), 0)).rgb;\n"
      "  const float3 c = previous.Load(int3(clamp(i + int2(0, 1), 0, last), 0)).rgb;\n"
      "  const float3 d = previous.Load(int3(clamp(i + int2(1, 1), 0, last), 0)).rgb;\n"
      "  return lerp(lerp(a, b, f.x), lerp(c, d, f.x), f.y);\n"
      "}\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {\n"
      "  if (index < 26)\n"
      "    sums[index] = 0;\n"
      "  GroupMemoryBarrierWithGroupSync();\n"
      "  const uint2 p = id * 4 + 2;\n"
      "  if (all(float2(p) < viewSize)) {\n"
      "    const float3 c = current.Load(int3(p, 0)).rgb;\n"
      "    const float depth = depthTex.Load(int3(p, 0));\n"
      "    const float still = difference(c, previous.Load(int3(p, 0)).rgb);\n"
      "    InterlockedAdd(sums[25], 1);\n"
      "    InterlockedAdd(sums[24], uint(still * 1024.0f));\n"
      "    const float2 uv = (float2(p) + 0.5f) / viewSize;\n"
      "    const float2 screen = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);\n"
      "    for (uint k = 0; k < count; k++) {\n"
      "      const float4 prev = screen.x * rows[k * 4] + screen.y * rows[k * 4 + 1] + depth * rows[k * 4 + 2]\n"
      "        + rows[k * 4 + 3];\n"
      "      float e = 4.0f;\n"
      "      if (prev.w > 1e-6f) {\n"
      "        const float2 s = prev.xy / prev.w;\n"
      "        const float2 q = float2(s.x * 0.5f + 0.5f, 0.5f - s.y * 0.5f) * viewSize;\n"
      "        e = (all(q >= 0.0f) && all(q < viewSize)) ? difference(c, bilinear(q, viewSize)) : still;\n"
      "      }\n"
      "      InterlockedAdd(sums[k], uint(e * 1024.0f));\n"
      "    }\n"
      "  }\n"
      "  GroupMemoryBarrierWithGroupSync();\n"
      "  uint ignored;\n"
      "  if (index < 26 && sums[index])\n"
      "    result.InterlockedAdd(slot * 128 + index * 4, sums[index], ignored);\n"
      "}\n";

    // The camera measured against the motion vector replay
    // (d3d12_backend_motion.cpp): on a sparse grid of pixels the replay drew
    // and found moving, whether each candidate's reprojection of the pixel's
    // depth lands within half a pixel of the replay's motion (0) or not (4).
    // Things moving on their own miss for every candidate; the camera's
    // static world hits for the right one only. No motion misses everywhere.
    // Same slots and scale as kCameraCalShader.
    const char kCameraMotionCalShader[] =
      "Texture2D<float2> motionTex : register(t0);\n"
      "Texture2D<float> depthTex : register(t1);\n"
      "StructuredBuffer<float4> rows : register(t3);\n"
      "RWByteAddressBuffer result : register(u0);\n"
      "cbuffer Constants : register(b0) {\n"
      "  float2 viewSize; uint slot, count;\n"
      "};\n"
      "groupshared uint sums[26];\n"
      "[numthreads(8, 8, 1)]\n"
      "void main(uint2 id : SV_DispatchThreadID, uint index : SV_GroupIndex) {\n"
      "  if (index < 26)\n"
      "    sums[index] = 0;\n"
      "  GroupMemoryBarrierWithGroupSync();\n"
      "  const uint2 p = id * 4 + 2;\n"
      "  if (all(float2(p) < viewSize)) {\n"
      "    const float2 mv = motionTex.Load(int3(p, 0));\n"
      "    if (all(isfinite(mv)) && dot(mv, mv) >= 0.0025f) {\n"
      "      const float depth = depthTex.Load(int3(p, 0));\n"
      "      InterlockedAdd(sums[25], 1);\n"
      "      InterlockedAdd(sums[24], 4096);\n"
      "      const float2 centre = float2(p) + 0.5f;\n"
      "      const float2 uv = centre / viewSize;\n"
      "      const float2 screen = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);\n"
      "      for (uint k = 0; k < count; k++) {\n"
      "        const float4 prev = screen.x * rows[k * 4] + screen.y * rows[k * 4 + 1] + depth * rows[k * 4 + 2]\n"
      "          + rows[k * 4 + 3];\n"
      "        float e = 4.0f;\n"
      "        if (prev.w > 1e-6f) {\n"
      "          const float2 s = prev.xy / prev.w;\n"
      "          const float2 q = float2(s.x * 0.5f + 0.5f, 0.5f - s.y * 0.5f) * viewSize;\n"
      "          e = length((q - centre) - mv) < 0.5f ? 0.0f : 4.0f;\n"
      "        }\n"
      "        InterlockedAdd(sums[k], uint(e * 1024.0f));\n"
      "      }\n"
      "    }\n"
      "  }\n"
      "  GroupMemoryBarrierWithGroupSync();\n"
      "  uint ignored;\n"
      "  if (index < 26 && sums[index])\n"
      "    result.InterlockedAdd(slot * 128 + index * 4, sums[index], ignored);\n"
      "}\n";

    struct CameraCalConstants {
      float    viewSize[2];
      uint32_t slot, count;
    };

    // A result slot (16 of them, one per frame in flight): an error sum per
    // candidate, then the error of no motion and the number of samples, all
    // in 1/1024.
    constexpr uint32_t kCalSlotBytes = 128;
    constexpr uint32_t kCalStill = kCameraCandidates;
    constexpr uint32_t kCalCount = kCameraCandidates + 1;
    static_assert(kCalCount < kCalSlotBytes / 4, "calibration slot too small");

    // A typed format UAVs can write (sRGB stored as its UNORM bits).
    DXGI_FORMAT typedUnorm(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:                                return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:                                 return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:                                                               return format;
      }
    }

    // A depth format's depth-stencil view format.
    DXGI_FORMAT depthViewFormat(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R24G8_TYPELESS:    return DXGI_FORMAT_D24_UNORM_S8_UINT;
        case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case DXGI_FORMAT_R32_TYPELESS:      return DXGI_FORMAT_D32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:      return DXGI_FORMAT_D16_UNORM;
        default:                            return format;
      }
    }

    bool isSrgbFormat(DXGI_FORMAT format) {
      return format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
          || format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
    }

    bool isEightBitFamily(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
          return true;
        default:
          return false;
      }
    }

    // The depth plane of a depth format as a shader reads it.
    DXGI_FORMAT depthReadFormat(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:     return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:  return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:             return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:             return DXGI_FORMAT_R16_UNORM;
        default:                                return format;
      }
    }
#endif

  }

  void setUpscalerFactory(UpscalerFactory factory) {
    g_upscalerFactory = factory;
  }

  UpscalerFactory upscalerFactory() {
    return g_upscalerFactory;
  }

#ifdef _WIN32

  bool D3D12BackendContext::createUpscaleMotionPass() {
    if (m_upscaleMotionPso)
      return true;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 2;
    ranges[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = sizeof(MotionConstants) / 4;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 2;
    desc.pParameters = params;

    auto* device = m_device->getDevice();
    ComPtr<ID3DBlob> serialized, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
      serialized.GetAddressOf(), errors.GetAddressOf());
    if (SUCCEEDED(hr))
      hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
        IID_PPV_ARGS(&m_upscaleMotionRootSignature));
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscaler: motion root signature failed: 0x%08x", static_cast<unsigned>(hr));
      return false;
    }

    ComPtr<ID3DBlob> bytecode;
    hr = D3DCompile(kMotionShader, sizeof(kMotionShader) - 1, "upscale_motion", nullptr, nullptr, "main", "cs_5_0",
      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscaler: motion shader failed: 0x%08x %s", static_cast<unsigned>(hr),
        errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      return false;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
    pso.pRootSignature = m_upscaleMotionRootSignature.Get();
    pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
    hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_upscaleMotionPso));
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscaler: motion pipeline failed: 0x%08x", static_cast<unsigned>(hr));
      return false;
    }
    return true;
  }

  bool D3D12BackendContext::createReactivePass() {
    if (m_reactivePso)
      return true;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 2;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 2;
    desc.pParameters = params;
    auto* device = m_device->getDevice();
    ComPtr<ID3DBlob> serialized, errors, bytecode;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), errors.GetAddressOf()))
     || FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
          IID_PPV_ARGS(&m_reactiveRootSignature)))
     || FAILED(D3DCompile(kReactiveShader, sizeof(kReactiveShader) - 1, "upscale_reactive", nullptr, nullptr, "main", "cs_5_0",
          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.ReleaseAndGetAddressOf()))) {
      logMessage(LogLevel::Error, "upscaler: the reactive mask pass could not be made");
      return false;
    }
    pso.pRootSignature = m_reactiveRootSignature.Get();
    pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
    if (FAILED(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_reactivePso)))) {
      logMessage(LogLevel::Error, "upscaler: the reactive mask pipeline could not be made");
      return false;
    }
    return true;
  }

  bool D3D12BackendContext::createVelocityCalibration(D3D12BackendImage* color, bool& created) {
    auto* device = m_device->getDevice();
    const D3D12_RESOURCE_DESC colorDesc = color->getResource()->GetDesc();
    created = false;
    if (m_velocityCalPrevious) {
      const D3D12_RESOURCE_DESC have = m_velocityCalPrevious->GetDesc();
      if (have.Width == colorDesc.Width && have.Height == colorDesc.Height && have.Format == colorDesc.Format)
        return true;
      // Calibrations recorded before may still read the old one.
      retireResource(m_velocityCalPrevious);
    }
    if (!m_velocityCalPso) {
      D3D12_DESCRIPTOR_RANGE ranges[2] = {};
      ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      ranges[0].NumDescriptors = 3;
      ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      ranges[1].NumDescriptors = 1;
      ranges[1].OffsetInDescriptorsFromTableStart = 3;
      D3D12_ROOT_PARAMETER params[2] = {};
      params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[0].DescriptorTable.NumDescriptorRanges = 2;
      params[0].DescriptorTable.pDescriptorRanges = ranges;
      params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      params[1].Constants.Num32BitValues = sizeof(VelocityCalConstants) / 4;
      D3D12_ROOT_SIGNATURE_DESC desc = {};
      desc.NumParameters = 2;
      desc.pParameters = params;
      ComPtr<ID3DBlob> serialized, errors, bytecode;
      HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(),
        errors.GetAddressOf());
      if (SUCCEEDED(hr))
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
          IID_PPV_ARGS(&m_velocityCalRootSignature));
      if (SUCCEEDED(hr))
        hr = D3DCompile(kVelocityCalShader, sizeof(kVelocityCalShader) - 1, "velocity_calibration", nullptr, nullptr,
          "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.ReleaseAndGetAddressOf());
      if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = m_velocityCalRootSignature.Get();
        pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_velocityCalPso));
      }
      if (FAILED(hr)) {
        logMessage(LogLevel::Error, "upscalerAuto: velocity calibration pass failed: 0x%08x %s", static_cast<unsigned>(hr),
          errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return false;
      }
      // 16 result slots, zeros to clear one, readback memory.
      D3D12_HEAP_PROPERTIES heap = {};
      D3D12_RESOURCE_DESC buffer = {};
      buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      buffer.Width = 16 * kCalSlotBytes;
      buffer.Height = 1;
      buffer.DepthOrArraySize = 1;
      buffer.MipLevels = 1;
      buffer.SampleDesc.Count = 1;
      buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
      heap.Type = D3D12_HEAP_TYPE_DEFAULT;
      hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&m_velocityCalResults));
      buffer.Flags = D3D12_RESOURCE_FLAG_NONE;
      heap.Type = D3D12_HEAP_TYPE_READBACK;
      if (SUCCEEDED(hr))
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
          nullptr, IID_PPV_ARGS(&m_velocityCalReadback));
      buffer.Width = kCalSlotBytes;
      heap.Type = D3D12_HEAP_TYPE_UPLOAD;
      if (SUCCEEDED(hr))
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
          nullptr, IID_PPV_ARGS(&m_velocityCalZeros));
      void* zeros = nullptr;
      if (SUCCEEDED(hr) && SUCCEEDED(m_velocityCalZeros->Map(0, nullptr, &zeros))) {
        std::memset(zeros, 0, kCalSlotBytes);
        m_velocityCalZeros->Unmap(0, nullptr);
      }
      if (FAILED(hr)) {
        logMessage(LogLevel::Error, "upscalerAuto: velocity calibration buffers failed: 0x%08x", static_cast<unsigned>(hr));
        m_velocityCalPso.Reset();
        return false;
      }
    }
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = colorDesc;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    desc.Alignment = 0;
    desc.MipLevels = 1;
    desc.DepthOrArraySize = 1;
    const HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_velocityCalPrevious));
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscalerAuto: velocity calibration color copy failed: 0x%08x", static_cast<unsigned>(hr));
      return false;
    }
    created = true;
    return true;
  }

  void D3D12BackendContext::calibrateVelocity(D3D12BackendImage* color, DXGI_FORMAT colorFormat, D3D12BackendImage* velocity,
                                              DXGI_FORMAT velocityFormat, float viewWidth, float viewHeight,
                                              const std::shared_ptr<VelocityCalibration>& calibration) {
    ContextLock ctxLock(*this);
    if (m_deviceRemoved || !color || !velocity || !calibration || color->getDesc().sampleCount > 1
     || color->getDesc().mipLevels > 1 || color->getDesc().arraySize > 1)
      return;
    // Earlier frames' results that the GPU has finished.
    const uint64_t completed = m_fence->GetCompletedValue();
    void* mapped = nullptr;
    for (uint32_t slot = 0; slot < 16; slot++) {
      if (!m_velocityCalFence[slot] || m_velocityCalFence[slot] > completed || !m_velocityCalReadback)
        continue;
      if (!mapped && FAILED(m_velocityCalReadback->Map(0, nullptr, &mapped)))
        break;
      const auto* values = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped) + slot * kCalSlotBytes);
      if (values[kCalCount] >= 64) {
        std::lock_guard<std::mutex> lock(calibration->mutex);
        for (uint32_t k = 0; k < 6; k++)
          calibration->error[k] += double(values[k]) / (1024.0 * values[kCalCount]);
        calibration->still += double(values[kCalStill]) / (1024.0 * values[kCalCount]);
        calibration->frames++;
      }
      m_velocityCalFence[slot] = 0;
    }
    if (mapped) {
      const D3D12_RANGE none = { 0, 0 };
      m_velocityCalReadback->Unmap(0, &none);
    }

    // A new previous color (the first, or after a size change) holds no
    // frame to compare with yet.
    bool first = false;
    if (!createVelocityCalibration(color, first))
      return;
    ensureDescriptorHeapSpace();
    // DXUP's own measurement, whatever the application's predicate says
    // (restoreAfterForeignCommands applies it again).
    pausePredication();
    holdBatchResource(color->getResource());
    holdBatchResource(velocity->getResource());
    const uint32_t slot = m_velocityCalSlot;
    const bool measure = !first && !m_velocityCalFence[slot];
    if (measure) {
      transitionResource(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      transitionResource(velocity, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      flushBarriers();
      // Previous color readable, the slot cleared.
      D3D12_RESOURCE_BARRIER barrier = {};
      barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition.pResource = m_velocityCalPrevious.Get();
      barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      m_cmdList->ResourceBarrier(1, &barrier);
      m_cmdList->CopyBufferRegion(m_velocityCalResults.Get(), slot * kCalSlotBytes, m_velocityCalZeros.Get(), 0,
        kCalSlotBytes);
      barrier.Transition.pResource = m_velocityCalResults.Get();
      barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      m_cmdList->ResourceBarrier(1, &barrier);

      auto* device = m_device->getDevice();
      const D3D12_CPU_DESCRIPTOR_HANDLE firstHandle = allocateShaderVisibleCbvSrvUav();
      const uint32_t firstIndex = m_cbvSrvUavHeapOffset - 1;
      for (uint32_t i = 1; i < 4; i++)
        allocateShaderVisibleCbvSrvUav();
      auto handle = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = firstHandle;
        h.ptr += SIZE_T(i) * m_cbvSrvUavDescSize;
        return h;
      };
      D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Texture2D.MipLevels = 1;
      srv.Format = colorFormat;
      device->CreateShaderResourceView(color->getResource(), &srv, handle(0));
      device->CreateShaderResourceView(m_velocityCalPrevious.Get(), &srv, handle(1));
      srv.Format = velocityFormat;
      device->CreateShaderResourceView(velocity->getResource(), &srv, handle(2));
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
      uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uav.Format = DXGI_FORMAT_R32_TYPELESS;
      uav.Buffer.NumElements = 16 * kCalSlotBytes / 4;
      uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
      device->CreateUnorderedAccessView(m_velocityCalResults.Get(), nullptr, &uav, handle(3));
      D3D12_GPU_DESCRIPTOR_HANDLE table = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
      table.ptr += uint64_t(firstIndex) * m_cbvSrvUavDescSize;

      VelocityCalConstants constants = {};
      constants.viewSize[0] = viewWidth;
      constants.viewSize[1] = viewHeight;
      constants.slot = slot;
      for (uint32_t k = 0; k < 6; k++)
        velocityCandidateScale(k, viewWidth, viewHeight, constants.scales + k * 2);
      ID3D12DescriptorHeap* heaps[] = { m_shaderVisibleCbvSrvUavHeap.Get(), m_shaderVisibleSamplerHeap.Get() };
      m_cmdList->SetDescriptorHeaps(2, heaps);
      m_cmdList->SetComputeRootSignature(m_velocityCalRootSignature.Get());
      m_cmdList->SetPipelineState(m_velocityCalPso.Get());
      m_cmdList->SetComputeRootDescriptorTable(0, table);
      m_cmdList->SetComputeRoot32BitConstants(1, sizeof(constants) / 4, &constants, 0);
      const uint32_t width = uint32_t(viewWidth), height = uint32_t(viewHeight);
      m_cmdList->Dispatch((width / 4 + 7) / 8, (height / 4 + 7) / 8, 1);

      // The slot to readback memory; the previous color back to copy.
      D3D12_RESOURCE_BARRIER after[2] = {};
      after[0] = barrier;
      after[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      after[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      after[1] = after[0];
      after[1].Transition.pResource = m_velocityCalPrevious.Get();
      after[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      after[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      m_cmdList->ResourceBarrier(2, after);
      m_cmdList->CopyBufferRegion(m_velocityCalReadback.Get(), slot * kCalSlotBytes, m_velocityCalResults.Get(),
        slot * kCalSlotBytes, kCalSlotBytes);
      after[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      after[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      m_cmdList->ResourceBarrier(1, after);
      // Results arrive with the submission the open list becomes.
      m_velocityCalFence[slot] = m_fenceValue + 1;
      m_velocityCalSlot = (slot + 1) % 16;
    }
    // This frame's color for the next frame.
    transitionResource(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
    flushBarriers();
    m_cmdList->CopyResource(m_velocityCalPrevious.Get(), color->getResource());
    restoreAfterForeignCommands();
  }

  D3D12BackendImage* D3D12BackendContext::shaderReadableDepth(D3D12BackendImage* depth) {
    // A multisampled scene: sample 0 of every pixel, in an image of DXUP's
    // that shaders read.
    m_injectDepthMultisampled = depth->getDesc().sampleCount > 1;
    if (depth->getDesc().sampleCount > 1) {
      const DXGI_FORMAT imageFormat = depth->getDesc().format;
      const DXGI_FORMAT viewFormat = depthViewFormat(imageFormat);
      const ImageDesc& depthDesc = depth->getDesc();
      const ImageDesc* have = m_injectDepthResolved ? &m_injectDepthResolved->getDesc() : nullptr;
      if (!have || have->width != depthDesc.width || have->height != depthDesc.height || have->format != viewFormat) {
        if (m_injectDepthResolved)
          synchronize();
        ImageDesc desc = {};
        desc.type = ImageType::Tex2D;
        desc.width = depthDesc.width;
        desc.height = depthDesc.height;
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.arraySize = 1;
        desc.format = viewFormat;
        desc.sampleCount = 1;
        desc.bindFlags = BindFlags::DepthStencil | BindFlags::ShaderResource;
        m_injectDepthResolved = m_device->createImage(desc);
      }
      if (!m_injectDepthResolved)
        return nullptr;
      auto* resolved = static_cast<D3D12BackendImage*>(m_injectDepthResolved.get());
      const bool paused = pausePredication();
      resolveSampleZero(resolved, depth, viewFormat, depthReadFormat(imageFormat));
      resumePredication(paused);
      return resolved;
    }
    const DXGI_FORMAT format = depth->getResource()->GetDesc().Format;
    const bool typed = format == DXGI_FORMAT_D24_UNORM_S8_UINT || format == DXGI_FORMAT_D32_FLOAT
      || format == DXGI_FORMAT_D16_UNORM || format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    if (!typed)
      return depth;
    const ImageDesc& depthDesc = depth->getDesc();
    const ImageDesc* have = m_injectDepth ? &m_injectDepth->getDesc() : nullptr;
    if (!have || have->width != depthDesc.width || have->height != depthDesc.height || have->format != format) {
      if (m_injectDepth)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = depthDesc.width;
      desc.height = depthDesc.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = format;
      desc.sampleCount = 1;
      // Depth and shader reads: created in the typeless format.
      desc.bindFlags = BindFlags::DepthStencil | BindFlags::ShaderResource;
      m_injectDepth = m_device->createImage(desc);
    }
    if (!m_injectDepth)
      return nullptr;
    auto* copy = static_cast<D3D12BackendImage*>(m_injectDepth.get());
    // DXUP's own copy: whatever the application's predicate.
    const bool paused = pausePredication();
    copyImage(copy, ImageSubresource{}, depth, ImageSubresource{});
    resumePredication(paused);
    return copy;
  }

  void D3D12BackendContext::calibrateCamera(D3D12BackendImage* color, DXGI_FORMAT colorFormat, D3D12BackendImage* depth,
                                            DXGI_FORMAT depthFormat, uint32_t count, const float (*clipRows)[16],
                                            const std::shared_ptr<VelocityCalibration>& calibration, uint32_t generation) {
    ContextLock ctxLock(*this);
    if (m_deviceRemoved || !color || !depth || !calibration || color->getDesc().mipLevels > 1 || count > kCameraCandidates)
      return;
    if (color->getDesc().sampleCount > 1) {
      // A multisampled scene: measured on its resolved color.
      const ImageDesc& sceneDesc = color->getDesc();
      const DXGI_FORMAT typed = typedUnorm(sceneDesc.format);
      const ImageDesc* have = m_injectCalibrationColor ? &m_injectCalibrationColor->getDesc() : nullptr;
      if (!have || have->width != sceneDesc.width || have->height != sceneDesc.height || have->format != typed) {
        if (m_injectCalibrationColor)
          synchronize();
        ImageDesc desc = {};
        desc.type = ImageType::Tex2D;
        desc.width = sceneDesc.width;
        desc.height = sceneDesc.height;
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.arraySize = 1;
        desc.format = typed;
        desc.sampleCount = 1;
        desc.bindFlags = BindFlags::ShaderResource;
        if (isEightBitFamily(typed))
          desc.miscFlags = kResourceMiscCastable;
        m_injectCalibrationColor = m_device->createImage(desc);
      }
      if (!m_injectCalibrationColor)
        return;
      const DXGI_FORMAT resourceFormat = color->getResource()->GetDesc().Format;
      auto* resolved = static_cast<D3D12BackendImage*>(m_injectCalibrationColor.get());
      resolveSubresource(resolved, 0, color, 0, isSrgbFormat(resourceFormat) ? resourceFormat : typed);
      color = resolved;
      colorFormat = typed;
    }
    depth = shaderReadableDepth(depth);
    if (!depth)
      return;
    // The velocity calibration's slots, previous color and readback serve
    // this one too (only one of them runs).
    const uint64_t completed = m_fence->GetCompletedValue();
    void* mapped = nullptr;
    for (uint32_t slot = 0; slot < 16; slot++) {
      if (!m_velocityCalFence[slot] || m_velocityCalFence[slot] > completed || !m_velocityCalReadback)
        continue;
      if (!mapped && FAILED(m_velocityCalReadback->Map(0, nullptr, &mapped)))
        break;
      const auto* values = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped) + slot * kCalSlotBytes);
      // Frames in which the image hardly changed tell nothing about the
      // camera (resampling the previous one only blurs it).
      if (values[kCalCount] >= 64 && double(values[kCalStill]) / (1024.0 * values[kCalCount]) >= 0.005) {
        std::lock_guard<std::mutex> lock(calibration->mutex);
        // Once measured against the replay, only those results count.
        const bool motionGeneration = m_cameraCalMotionGeneration == calibration->generation && m_cameraCalMotionUsed;
        if (m_cameraCalGeneration[slot] == calibration->generation && m_cameraCalSlotMotion[slot] == motionGeneration) {
          for (uint32_t k = 0; k < kCameraCandidates; k++)
            calibration->error[k] += double(values[k]) / (1024.0 * values[kCalCount]);
          calibration->still += double(values[kCalStill]) / (1024.0 * values[kCalCount]);
          calibration->frames++;
        }
      }
      m_velocityCalFence[slot] = 0;
    }
    if (mapped) {
      const D3D12_RANGE none = { 0, 0 };
      m_velocityCalReadback->Unmap(0, &none);
    }
    bool first = false;
    if (!createVelocityCalibration(color, first))
      return;
    auto* device = m_device->getDevice();
    if (!m_cameraCalPso) {
      D3D12_DESCRIPTOR_RANGE ranges[2] = {};
      ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      ranges[0].NumDescriptors = 3;
      ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      ranges[1].NumDescriptors = 1;
      ranges[1].OffsetInDescriptorsFromTableStart = 3;
      D3D12_ROOT_PARAMETER params[3] = {};
      params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[0].DescriptorTable.NumDescriptorRanges = 2;
      params[0].DescriptorTable.pDescriptorRanges = ranges;
      params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      params[1].Constants.Num32BitValues = sizeof(CameraCalConstants) / 4;
      params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
      params[2].Descriptor.ShaderRegister = 3;
      D3D12_ROOT_SIGNATURE_DESC desc = {};
      desc.NumParameters = 3;
      desc.pParameters = params;
      ComPtr<ID3DBlob> serialized, errors, bytecode;
      HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(),
        errors.GetAddressOf());
      if (SUCCEEDED(hr))
        hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
          IID_PPV_ARGS(&m_cameraCalRootSignature));
      if (SUCCEEDED(hr))
        hr = D3DCompile(kCameraCalShader, sizeof(kCameraCalShader) - 1, "camera_calibration", nullptr, nullptr,
          "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.ReleaseAndGetAddressOf());
      if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = m_cameraCalRootSignature.Get();
        pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_cameraCalPso));
      }
      if (SUCCEEDED(hr))
        hr = D3DCompile(kCameraMotionCalShader, sizeof(kCameraMotionCalShader) - 1, "camera_motion_calibration", nullptr,
          nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.ReleaseAndGetAddressOf(),
          errors.ReleaseAndGetAddressOf());
      if (SUCCEEDED(hr)) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = m_cameraCalRootSignature.Get();
        pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
        hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_cameraMotionCalPso));
      }
      // The candidates' rows, a set per result slot (rewritten only once the
      // slot's results are back).
      if (SUCCEEDED(hr)) {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer = {};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = 16 * kCameraCandidates * 64;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ,
          nullptr, IID_PPV_ARGS(&m_cameraCalRows));
        void* data = nullptr;
        if (SUCCEEDED(hr))
          hr = m_cameraCalRows->Map(0, nullptr, &data);
        m_cameraCalRowsData = static_cast<float*>(data);
      }
      if (FAILED(hr)) {
        m_cameraCalPso.Reset();
        logMessage(LogLevel::Error, "upscalerInject: camera calibration pass failed: 0x%08x %s", static_cast<unsigned>(hr),
          errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
        return;
      }
    }
    ensureDescriptorHeapSpace();
    pausePredication();
    holdBatchResource(color->getResource());
    holdBatchResource(depth->getResource());
    const uint32_t slot = m_velocityCalSlot;
    if (!first && !m_velocityCalFence[slot]) {
      constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
        | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      transitionResource(color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      transitionResource(depth, kRead);
      flushBarriers();
      D3D12_RESOURCE_BARRIER barrier = {};
      barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barrier.Transition.pResource = m_velocityCalPrevious.Get();
      barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      m_cmdList->ResourceBarrier(1, &barrier);
      m_cmdList->CopyBufferRegion(m_velocityCalResults.Get(), slot * kCalSlotBytes, m_velocityCalZeros.Get(), 0,
        kCalSlotBytes);
      barrier.Transition.pResource = m_velocityCalResults.Get();
      barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      m_cmdList->ResourceBarrier(1, &barrier);

      const uint32_t width = color->getDesc().width, height = color->getDesc().height;
      // Against the motion vector replay when there is one: the scene's draws
      // from the frame before found again (camera motion none, so only what
      // the replay drew moves).
      const DXGI_FORMAT readFormat = depthReadFormat(depthFormat != DXGI_FORMAT_UNKNOWN ? depthFormat : depth->getDesc().format);
      const bool motionMode = !m_motionDraws[0].empty() && !m_motionDraws[1].empty() && createUpscaleMotionPass()
        && ensureUpscaleTextures(width, height) && prepareMotionReplay() > 0;
      const D3D12_CPU_DESCRIPTOR_HANDLE firstHandle = allocateShaderVisibleCbvSrvUav();
      const uint32_t firstIndex = m_cbvSrvUavHeapOffset - 1;
      for (uint32_t i = 1; i < 9; i++)
        allocateShaderVisibleCbvSrvUav();
      auto handle = [&](uint32_t i) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = firstHandle;
        h.ptr += SIZE_T(i) * m_cbvSrvUavDescSize;
        return h;
      };
      auto gpuHandle = [&](uint32_t i) {
        D3D12_GPU_DESCRIPTOR_HANDLE h = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += uint64_t(firstIndex + i) * m_cbvSrvUavDescSize;
        return h;
      };
      D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.Texture2D.MipLevels = 1;
      if (motionMode) {
        // 4-8: the motion pass's depth, velocity (the depth), motion and depth
        // copy; then the copy for the replay. 0-2: the measurement's motion
        // and depth copy (twice).
        srv.Format = readFormat;
        device->CreateShaderResourceView(depth->getResource(), &srv, handle(4));
        device->CreateShaderResourceView(depth->getResource(), &srv, handle(5));
        D3D12_UNORDERED_ACCESS_VIEW_DESC motionUav = {};
        motionUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        motionUav.Format = DXGI_FORMAT_R16G16_FLOAT;
        device->CreateUnorderedAccessView(m_upscaleMotion.Get(), nullptr, &motionUav, handle(6));
        motionUav.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateUnorderedAccessView(m_upscaleDepth.Get(), nullptr, &motionUav, handle(7));
        srv.Format = DXGI_FORMAT_R32_FLOAT;
        device->CreateShaderResourceView(m_upscaleDepth.Get(), &srv, handle(8));
        device->CreateShaderResourceView(m_upscaleDepth.Get(), &srv, handle(1));
        device->CreateShaderResourceView(m_upscaleDepth.Get(), &srv, handle(2));
        srv.Format = DXGI_FORMAT_R16G16_FLOAT;
        device->CreateShaderResourceView(m_upscaleMotion.Get(), &srv, handle(0));
        MotionConstants motion = {};
        motion.rows[0] = motion.rows[5] = motion.rows[10] = motion.rows[15] = 1.0f;
        motion.viewSize[0] = float(width);
        motion.viewSize[1] = float(height);
        motion.invViewSize[0] = 1.0f / float(width);
        motion.invViewSize[1] = 1.0f / float(height);
        motion.velocityMode = 2.0f;
        ID3D12DescriptorHeap* motionHeaps[] = { m_shaderVisibleCbvSrvUavHeap.Get(), m_shaderVisibleSamplerHeap.Get() };
        m_cmdList->SetDescriptorHeaps(2, motionHeaps);
        m_cmdList->SetComputeRootSignature(m_upscaleMotionRootSignature.Get());
        m_cmdList->SetPipelineState(m_upscaleMotionPso.Get());
        m_cmdList->SetComputeRootDescriptorTable(0, gpuHandle(4));
        m_cmdList->SetComputeRoot32BitConstants(1, sizeof(motion) / 4, &motion, 0);
        m_cmdList->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
        D3D12_RESOURCE_BARRIER images[2] = {};
        for (uint32_t i = 0; i < 2; i++) {
          images[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          images[i].Transition.pResource = i ? m_upscaleDepth.Get() : m_upscaleMotion.Get();
          images[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
          images[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
          images[i].Transition.StateAfter = i ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET;
        }
        m_cmdList->ResourceBarrier(2, images);
        recordMotionReplay(gpuHandle(8), readFormat);
        for (uint32_t i = 0; i < 2; i++) {
          images[i].Transition.StateBefore = images[i].Transition.StateAfter;
          images[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
        m_cmdList->ResourceBarrier(2, images);
        // From now on in this calibration only measurements against the
        // replay count (those against the colours so far are dropped).
        std::lock_guard<std::mutex> lock(calibration->mutex);
        if (m_cameraCalMotionGeneration != generation || !m_cameraCalMotionUsed) {
          m_cameraCalMotionGeneration = generation;
          m_cameraCalMotionUsed = true;
          if (calibration->generation == generation) {
            std::fill(std::begin(calibration->error), std::end(calibration->error), 0.0);
            calibration->still = 0.0;
            calibration->frames = 0;
          }
        }
      } else {
        srv.Format = colorFormat;
        device->CreateShaderResourceView(color->getResource(), &srv, handle(0));
        device->CreateShaderResourceView(m_velocityCalPrevious.Get(), &srv, handle(1));
        srv.Format = readFormat;
        device->CreateShaderResourceView(depth->getResource(), &srv, handle(2));
      }
      m_cameraCalSlotMotion[slot] = motionMode;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
      uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uav.Format = DXGI_FORMAT_R32_TYPELESS;
      uav.Buffer.NumElements = 16 * kCalSlotBytes / 4;
      uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
      device->CreateUnorderedAccessView(m_velocityCalResults.Get(), nullptr, &uav, handle(3));
      D3D12_GPU_DESCRIPTOR_HANDLE table = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
      table.ptr += uint64_t(firstIndex) * m_cbvSrvUavDescSize;

      CameraCalConstants constants = {};
      constants.viewSize[0] = float(color->getDesc().width);
      constants.viewSize[1] = float(color->getDesc().height);
      constants.slot = slot;
      constants.count = count;
      if (count)
        std::memcpy(m_cameraCalRowsData + size_t(slot) * kCameraCandidates * 16, clipRows, sizeof(float) * 16 * count);
      m_cameraCalGeneration[slot] = generation;
      ID3D12DescriptorHeap* heaps[] = { m_shaderVisibleCbvSrvUavHeap.Get(), m_shaderVisibleSamplerHeap.Get() };
      m_cmdList->SetDescriptorHeaps(2, heaps);
      m_cmdList->SetComputeRootSignature(m_cameraCalRootSignature.Get());
      m_cmdList->SetPipelineState(motionMode ? m_cameraMotionCalPso.Get() : m_cameraCalPso.Get());
      m_cmdList->SetComputeRootDescriptorTable(0, table);
      m_cmdList->SetComputeRoot32BitConstants(1, sizeof(constants) / 4, &constants, 0);
      m_cmdList->SetComputeRootShaderResourceView(2,
        m_cameraCalRows->GetGPUVirtualAddress() + uint64_t(slot) * kCameraCandidates * 64);
      m_cmdList->Dispatch((width / 4 + 7) / 8, (height / 4 + 7) / 8, 1);
      if (motionMode) {
        // The motion textures back to unordered access (as runUpscaler leaves them).
        D3D12_RESOURCE_BARRIER images[2] = {};
        for (uint32_t i = 0; i < 2; i++) {
          images[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          images[i].Transition.pResource = i ? m_upscaleDepth.Get() : m_upscaleMotion.Get();
          images[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
          images[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
          images[i].Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        m_cmdList->ResourceBarrier(2, images);
      }

      D3D12_RESOURCE_BARRIER after[2] = {};
      after[0] = barrier;
      after[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      after[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
      after[1] = after[0];
      after[1].Transition.pResource = m_velocityCalPrevious.Get();
      after[1].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      after[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      m_cmdList->ResourceBarrier(2, after);
      m_cmdList->CopyBufferRegion(m_velocityCalReadback.Get(), slot * kCalSlotBytes, m_velocityCalResults.Get(),
        slot * kCalSlotBytes, kCalSlotBytes);
      after[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
      after[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
      m_cmdList->ResourceBarrier(1, after);
      m_velocityCalFence[slot] = m_fenceValue + 1;
      m_velocityCalSlot = (slot + 1) % 16;
    }
    transitionResource(color, D3D12_RESOURCE_STATE_COPY_SOURCE);
    flushBarriers();
    m_cmdList->CopyResource(m_velocityCalPrevious.Get(), color->getResource());
    restoreAfterForeignCommands();
  }


  bool D3D12BackendContext::createHudComposePass() {
    if (m_hudComposePso)
      return true;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 3;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 3;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 4;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 2;
    desc.pParameters = params;
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &sampler;
    auto* device = m_device->getDevice();
    ComPtr<ID3DBlob> serialized, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.GetAddressOf(), errors.GetAddressOf());
    if (SUCCEEDED(hr))
      hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
        IID_PPV_ARGS(&m_hudComposeRootSignature));
    ComPtr<ID3DBlob> bytecode;
    if (SUCCEEDED(hr))
      hr = D3DCompile(kHudComposeShader, sizeof(kHudComposeShader) - 1, "hud_compose", nullptr, nullptr, "main", "cs_5_0",
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, bytecode.GetAddressOf(), errors.ReleaseAndGetAddressOf());
    if (SUCCEEDED(hr)) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
      pso.pRootSignature = m_hudComposeRootSignature.Get();
      pso.CS = { bytecode->GetBufferPointer(), bytecode->GetBufferSize() };
      hr = device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&m_hudComposePso));
    }
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscaler: interface composition pass failed: 0x%08x %s", static_cast<unsigned>(hr),
        errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      return false;
    }
    return true;
  }

  void D3D12BackendContext::captureHudless(IBackendImage* backBufferImage) {
    ContextLock ctxLock(*this);
    auto* backBuffer = static_cast<D3D12BackendImage*>(backBufferImage);
    if (m_deviceRemoved || !backBuffer || backBuffer->getDesc().sampleCount > 1)
      return;
    const ImageDesc& src = backBuffer->getDesc();
    const DXGI_FORMAT format = typedUnorm(src.format);
    const ImageDesc* have = m_hudless ? &m_hudless->getDesc() : nullptr;
    if (!have || have->width != src.width || have->height != src.height || have->format != format) {
      if (m_hudless)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = src.width;
      desc.height = src.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = format;
      desc.sampleCount = 1;
      desc.bindFlags = BindFlags::ShaderResource;
      m_hudless = m_device->createImage(desc);
      if (!m_hudless)
        return;
    }
    copyImage(m_hudless.get(), ImageSubresource{}, backBuffer, ImageSubresource{});
    m_hudlessValid = true;
  }

  void D3D12BackendContext::captureOpaqueScene(IBackendImage* colorImage) {
    ContextLock ctxLock(*this);
    auto* color = static_cast<D3D12BackendImage*>(colorImage);
    if (m_deviceRemoved || !color)
      return;
    const ImageDesc& src = color->getDesc();
    if (src.mipLevels > 1 || src.arraySize > 1)
      return;
    const DXGI_FORMAT format = typedUnorm(src.format);
    const ImageDesc* have = m_opaqueScene ? &m_opaqueScene->getDesc() : nullptr;
    if (!have || have->width != src.width || have->height != src.height || have->format != format) {
      if (m_opaqueScene)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = src.width;
      desc.height = src.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = format;
      desc.sampleCount = 1;
      desc.bindFlags = BindFlags::ShaderResource;
      if (isEightBitFamily(format))
        desc.miscFlags = kResourceMiscCastable;
      m_opaqueScene = m_device->createImage(desc);
      if (!m_opaqueScene)
        return;
    }
    // A multisampled scene resolved (as the upscaler sees it).
    if (src.sampleCount > 1) {
      const DXGI_FORMAT resourceFormat = color->getResource()->GetDesc().Format;
      resolveSubresource(m_opaqueScene.get(), 0, color, 0, isSrgbFormat(resourceFormat) ? resourceFormat : format);
    } else {
      copyImage(m_opaqueScene.get(), ImageSubresource{}, color, ImageSubresource{});
    }
    m_opaqueSceneValid = true;
  }

  void D3D12BackendContext::dropOpaqueScene() {
    ContextLock ctxLock(*this);
    m_opaqueSceneValid = false;
  }

  ID3D12Resource* D3D12BackendContext::takeFrameGenerationHudless(IBackendImage* presentImage, const OutputEncoding& encoding) {
    ContextLock ctxLock(*this);
    // The upscaled one from presentInjectedUpscale this frame, or the game's.
    const bool upscaled = m_frameGenHudless != nullptr;
    D3D12BackendImage* picture = upscaled ? m_frameGenHudless : m_hudlessValid ? static_cast<D3D12BackendImage*>(m_hudless.get()) : nullptr;
    m_frameGenHudless = nullptr;
    m_hudlessValid = false;
    auto* present = static_cast<D3D12BackendImage*>(presentImage);
    if (!picture || !present || m_deviceRemoved)
      return nullptr;
    const ImageDesc& dst = present->getDesc();
    const ImageDesc& src = picture->getDesc();
    if (src.width != dst.width || src.height != dst.height)
      return nullptr;
    // dxgi.sdrGamma and dxgi.hdr: in the buffer's format and encoding.
    const DXGI_FORMAT format = typedUnorm(dst.format);
    const bool encoded = encoding.gamma > 0.0f || encoding.hdr() || typedUnorm(src.format) != format;
    if (upscaled && !encoded)
      return picture->getResource();
    // A copy of its own: frame generation reads it while the next frame's
    // picture is taken.
    Rc<IBackendImage>& out = encoded ? m_hudlessEncoded[m_hudlessEncodedIndex] : m_hudlessOutputs[m_hudlessOutputIndex];
    (encoded ? m_hudlessEncodedIndex : m_hudlessOutputIndex) ^= 1;
    const ImageDesc* have = out ? &out->getDesc() : nullptr;
    if (!have || have->width != dst.width || have->height != dst.height || have->format != format) {
      if (out)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = dst.width;
      desc.height = dst.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = format;
      desc.sampleCount = 1;
      desc.bindFlags = BindFlags::ShaderResource | (encoded ? BindFlags::RenderTarget : BindFlags::UnorderedAccess);
      out = m_device->createImage(desc);
      if (!out)
        return nullptr;
    }
    auto* image = static_cast<D3D12BackendImage*>(out.get());
    if (!encoded)
      copyImage(image, ImageSubresource{}, picture, ImageSubresource{});
    else if (!convertImage(image, picture, encoding))
      return nullptr;
    transitionResource(image, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    flushBarriers();
    return image->getResource();
  }

  bool D3D12BackendContext::deferInjectedUpscale(UpscaleRequest request, std::shared_ptr<std::atomic<bool>> ready) {
    ContextLock ctxLock(*this);
    m_presentReady = std::move(ready);
    if (m_deviceRemoved || !request.depth || request.prepareOnly)
      return false;
    D3D12BackendImage* depth = shaderReadableDepth(request.depth);
    if (!depth)
      return false;
    // The depth as it is now: what the game draws until Present (its
    // interface) may write it.
    const ImageDesc& depthDesc = depth->getDesc();
    const ImageDesc* have = m_presentDepth ? &m_presentDepth->getDesc() : nullptr;
    if (!have || have->width != depthDesc.width || have->height != depthDesc.height || have->format != depthDesc.format) {
      if (m_presentDepth)
        synchronize();
      ImageDesc desc = depthDesc;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.sampleCount = 1;
      desc.miscFlags = 0;
      m_presentDepth = m_device->createImage(desc);
      if (!m_presentDepth)
        return false;
    }
    copyImage(m_presentDepth.get(), ImageSubresource{}, depth, ImageSubresource{});
    request.depth = static_cast<D3D12BackendImage*>(m_presentDepth.get());
    m_presentRequest = request;
    m_presentPending = true;
    return true;
  }

  bool D3D12BackendContext::presentInjectedUpscale(IBackendImage* dstImage, IBackendImage* colorImage) {
    ContextLock ctxLock(*this);
    auto* dst = static_cast<D3D12BackendImage*>(dstImage);
    auto* color = static_cast<D3D12BackendImage*>(colorImage);
    const bool pending = m_presentPending;
    m_presentPending = false;
    auto tell = [&](bool ran) {
      if (m_presentReady)
        m_presentReady->store(ran, std::memory_order_relaxed);
      return ran;
    };
    if (!pending || !dst || !color || m_deviceRemoved || color->getDesc().sampleCount > 1)
      return tell(false);
    UpscaleRequest request = m_presentRequest;
    const ImageDesc& colorDesc = color->getDesc();
    const ImageDesc& dstDesc = dst->getDesc();
    // The scene was drawn at the application's size: its depth too.
    if (request.depth->getDesc().width < colorDesc.width || request.depth->getDesc().height < colorDesc.height)
      return tell(false);
    auto ensure = [&](Rc<IBackendImage>& image, uint32_t width, uint32_t height, DXGI_FORMAT format, bool uav) {
      const ImageDesc* have = image ? &image->getDesc() : nullptr;
      if (have && have->width == width && have->height == height && have->format == format)
        return true;
      if (image)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = width;
      desc.height = height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = format;
      desc.sampleCount = 1;
      // (Inputs allow render targets too: OptiScaler's FSR 4 path moves the
      // color input to RENDER_TARGET, invalid for a resource without the
      // flag - the whole command list failed to close.)
      desc.bindFlags = BindFlags::ShaderResource | (uav ? BindFlags::UnorderedAccess : BindFlags::RenderTarget);
      image = m_device->createImage(desc);
      return image != nullptr;
    };
    // The color in a typed format (the back buffer may be typeless).
    D3D12BackendImage* input = color;
    const DXGI_FORMAT colorTyped = typedUnorm(colorDesc.format);
    if (colorTyped != colorDesc.format || (colorDesc.bindFlags & BindFlags::ShaderResource) == BindFlags::None) {
      if (!ensure(m_presentInput, colorDesc.width, colorDesc.height, colorTyped, false))
        return tell(false);
      input = static_cast<D3D12BackendImage*>(m_presentInput.get());
      copyImage(input, ImageSubresource{}, color, ImageSubresource{});
    }
    const DXGI_FORMAT outputFormat = typedUnorm(dstDesc.format);
    // The frame without its interface (captureHudless) is what the upscaler
    // takes; the interface goes on top afterwards (kHudComposeShader).
    const bool hudless = m_hudlessValid && m_hudless && m_hudless->getDesc().width == colorDesc.width
      && m_hudless->getDesc().height == colorDesc.height && createHudComposePass();
    m_hudlessValid = false;
    Rc<IBackendImage>& upscaledImage = hudless ? m_hudlessOutputs[m_hudlessOutputIndex] : m_presentOutput;
    if (!ensure(upscaledImage, dstDesc.width, dstDesc.height, outputFormat, true)
     || (hudless && !ensure(m_presentComposed, dstDesc.width, dstDesc.height, outputFormat, true)))
      return tell(false);
    if (hudless)
      m_hudlessOutputIndex ^= 1;
    request.color = hudless ? static_cast<D3D12BackendImage*>(m_hudless.get()) : input;
    request.output = static_cast<D3D12BackendImage*>(upscaledImage.get());
    request.viewSize = {};
    request.hdr = outputFormat == DXGI_FORMAT_R16G16B16A16_FLOAT && colorTyped == DXGI_FORMAT_R16G16B16A16_FLOAT;
    if (!request.velocity) {
      request.velocity = request.depth;
      request.velocityFormat = depthReadFormat(request.depthFormat != DXGI_FORMAT_UNKNOWN
        ? request.depthFormat : request.depth->getDesc().format);
    }
    fillSceneEdges(request, request.color, nullptr);
    if (!runUpscaler(request)) {
      m_frameGenHudless = nullptr;
      return tell(false);
    }
    if (!hudless) {
      copyImage(dst, ImageSubresource{}, m_presentOutput.get(), ImageSubresource{});
      transitionResource(dst, D3D12_RESOURCE_STATE_COPY_DEST);
      return tell(true);
    }
    // The interface from the application's frame on top of the upscaled
    // picture without it.
    static bool logged = false;
    if (!logged)
      logMessage(LogLevel::Warn, "upscaler: the interface (%ux%u) is kept out of the upscaler and laid on top", colorDesc.width, colorDesc.height);
    logged = true;
    auto* upscaled = static_cast<D3D12BackendImage*>(upscaledImage.get());
    auto* composed = static_cast<D3D12BackendImage*>(m_presentComposed.get());
    auto* hudlessImage = static_cast<D3D12BackendImage*>(m_hudless.get());
    holdBatchResource(upscaled->getResource());
    holdBatchResource(composed->getResource());
    holdBatchResource(input->getResource());
    holdBatchResource(hudlessImage->getResource());
    transitionResource(upscaled, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionResource(input, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionResource(hudlessImage, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionResource(composed, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ensureDescriptorHeapSpace();
    flushBarriers();
    auto* device = m_device->getDevice();
    const D3D12_CPU_DESCRIPTOR_HANDLE first = allocateShaderVisibleCbvSrvUav();
    const uint32_t firstIndex = m_cbvSrvUavHeapOffset - 1;
    for (uint32_t i = 1; i < 4; i++)
      allocateShaderVisibleCbvSrvUav();
    auto handle = [&](uint32_t i) {
      D3D12_CPU_DESCRIPTOR_HANDLE h = first;
      h.ptr += SIZE_T(i) * m_cbvSrvUavDescSize;
      return h;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = outputFormat;
    device->CreateShaderResourceView(upscaled->getResource(), &srv, handle(0));
    srv.Format = typedUnorm(input->getDesc().format);
    device->CreateShaderResourceView(input->getResource(), &srv, handle(1));
    srv.Format = hudlessImage->getDesc().format;
    device->CreateShaderResourceView(hudlessImage->getResource(), &srv, handle(2));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = outputFormat;
    device->CreateUnorderedAccessView(composed->getResource(), nullptr, &uav, handle(3));
    D3D12_GPU_DESCRIPTOR_HANDLE table = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += uint64_t(firstIndex) * m_cbvSrvUavDescSize;
    const float constants[4] = { float(dstDesc.width), float(dstDesc.height), 1.0f / float(dstDesc.width), 1.0f / float(dstDesc.height) };
    m_cmdList.drain();
    m_cmdList->SetComputeRootSignature(m_hudComposeRootSignature.Get());
    m_cmdList->SetPipelineState(m_hudComposePso.Get());
    ID3D12DescriptorHeap* heaps[] = { m_shaderVisibleCbvSrvUavHeap.Get(), m_shaderVisibleSamplerHeap.Get() };
    m_cmdList->SetDescriptorHeaps(2, heaps);
    m_cmdList->SetComputeRootDescriptorTable(0, table);
    m_cmdList->SetComputeRoot32BitConstants(1, 4, constants, 0);
    m_cmdList->Dispatch((dstDesc.width + 7) / 8, (dstDesc.height + 7) / 8, 1);
    restoreAfterForeignCommands();
    copyImage(dst, ImageSubresource{}, composed, ImageSubresource{});
    transitionResource(dst, D3D12_RESOURCE_STATE_COPY_DEST);
    // Frame generation reads the upscaled picture without the interface.
    transitionResource(upscaled, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    flushBarriers();
    m_frameGenHudless = upscaled;
    return tell(true);
  }

  bool D3D12BackendContext::runInjectedUpscaler(D3D12BackendImage* sceneColor, UpscaleRequest request) {
    ContextLock ctxLock(*this);
    if (m_deviceRemoved || !sceneColor || !request.depth)
      return false;
    const ImageDesc& sceneDesc = sceneColor->getDesc();
    if (sceneDesc.arraySize > 1)
      return false;
    // A multisampled scene (forward renderers with MSAA): the scene resolved
    // in, the result written back into every sample.
    const bool multisampled = sceneDesc.sampleCount > 1;
    request.depth = shaderReadableDepth(request.depth);
    if (!request.depth)
      return false;
    // The input: a copy of the scene color in its own format. The output: a
    // typed format that UAVs can write (sRGB stored as its UNORM bits).
    auto unorm = [](DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:                                return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:                                 return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:                                                               return format;
      }
    };
    const DXGI_FORMAT typed = unorm(sceneDesc.format);
    auto ensure = [&](Rc<IBackendImage>& image, bool uav) {
      const ImageDesc* have = image ? &image->getDesc() : nullptr;
      if (have && have->width == sceneDesc.width && have->height == sceneDesc.height && have->format == typed)
        return true;
      if (image)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = sceneDesc.width;
      desc.height = sceneDesc.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = typed;
      desc.sampleCount = 1;
      // (Inputs allow render targets too: OptiScaler's FSR 4 path moves the
      // color input to RENDER_TARGET, invalid for a resource without the
      // flag - the whole command list failed to close.)
      desc.bindFlags = BindFlags::ShaderResource | (uav ? BindFlags::UnorderedAccess : BindFlags::RenderTarget);
      // 8-bit colors in their sRGB view too (resolving and writing back a
      // multisampled sRGB scene).
      if (isEightBitFamily(typed))
        desc.miscFlags = kResourceMiscCastable;
      image = m_device->createImage(desc);
      return image != nullptr;
    };
    if (!ensure(m_injectInput, false) || !ensure(m_injectOutput, true))
      return false;
    auto* input = static_cast<D3D12BackendImage*>(m_injectInput.get());
    auto* output = static_cast<D3D12BackendImage*>(m_injectOutput.get());
    // A typed sRGB scene takes views in its own format only.
    const DXGI_FORMAT sceneResourceFormat = sceneColor->getResource()->GetDesc().Format;
    const DXGI_FORMAT passFormat = isSrgbFormat(sceneResourceFormat) ? sceneResourceFormat : typed;
    if (!request.prepareOnly) {
      if (multisampled)
        resolveSubresource(input, 0, sceneColor, 0, passFormat);
      else
        copyImage(input, ImageSubresource{}, sceneColor, ImageSubresource{});
      fillSceneEdges(request, input, multisampled ? nullptr : sceneColor);
    }
    request.color = input;
    request.output = output;
    // Camera motion only (velocityMode 2): the depth stands in for the
    // velocity texture the motion pass binds but does not read.
    if (!request.velocity) {
      request.velocity = request.depth;
      request.velocityFormat = depthReadFormat(request.depthFormat != DXGI_FORMAT_UNKNOWN
        ? request.depthFormat : request.depth->getDesc().format);
    }
    if (!runUpscaler(request) || request.prepareOnly) {
      // A scene drawn scaled: what follows takes it and its depth as whole.
      if (!request.prepareOnly && request.scaleDepth && request.directViewSize) {
        rescaleContents(sceneColor, request.contentsScale, true);
        rescaleContents(request.scaleDepth, request.contentsScale, true);
      }
      return false;
    }
    if (multisampled)
      upsampleImage(sceneColor, output, passFormat, passFormat);
    else
      copyImage(sceneColor, ImageSubresource{}, output, ImageSubresource{});
    // A scaled scene: its depth to the whole size for the passes after.
    if (request.scaleDepth && request.directViewSize)
      rescaleDepth(request.scaleDepth, request.contentsScale, true);
    return true;
  }

  // Cards draw no pixel a viewport ends in, and none whose middle lies before
  // it: moved by the jitter, the scene's viewports leave out its last or first
  // column and row, which would show what was there before. In the upscaler's
  // input they become as the ones beside them (from another image that holds
  // the same picture, or the input itself); request.shortEdges tells the
  // passes that read the depth.
  void D3D12BackendContext::fillSceneEdges(UpscaleRequest& request, D3D12BackendImage* input, D3D12BackendImage* from) {
    const ImageDesc& desc = input->getDesc();
    struct Side { uint32_t first, count, missing, beside; };
    const auto side = [&](int axis, uint32_t size) {
      const float start = request.sceneOrigin[axis] + request.jitterValue[axis] * request.jitterScale[axis];
      Side s = { 0, size, ~0u, 0 };
      if (size > 1 && start < 0.0f)
        s = { 0, size - 1, size - 1, size - 2 };
      else if (size > 1 && start > 0.5f)
        s = { 1, size - 1, 0, 1 };
      return s;
    };
    const Side x = side(0, request.directViewSize ? uint32_t(request.viewSizeValue[0]) : desc.width);
    const Side y = side(1, request.directViewSize ? uint32_t(request.viewSizeValue[1]) : desc.height);
    const bool column = x.missing != ~0u, row = y.missing != ~0u;
    request.shortEdges = (column ? x.missing ? 1u : 4u : 0u) | (row ? y.missing ? 2u : 8u : 0u);
    const auto fill = [&](uint32_t toX, uint32_t toY, uint32_t fromX, uint32_t fromY, uint32_t width, uint32_t height) {
      ImageCopyRegion region = { fromX, fromY, 0, width, height, 1 };
      D3D12BackendImage* source = from;
      if (!source) {
        // (Nothing copies within an image: by way of a strip of a column's or
        // a row's size.)
        Rc<IBackendImage>& strip = m_edgeStrips[height > 1 || width == 1 ? 0 : 1];
        const uint32_t stripWidth = &strip == &m_edgeStrips[0] ? 1u : desc.width, stripHeight = &strip == &m_edgeStrips[0] ? desc.height : 1u;
        const ImageDesc* have = strip ? &strip->getDesc() : nullptr;
        if (!have || have->width != stripWidth || have->height != stripHeight || have->format != desc.format) {
          if (strip)
            synchronize();
          ImageDesc made = {};
          made.type = ImageType::Tex2D;
          made.width = stripWidth;
          made.height = stripHeight;
          made.depth = made.mipLevels = made.arraySize = made.sampleCount = 1;
          made.format = desc.format;
          made.bindFlags = BindFlags::ShaderResource;
          strip = m_device->createImage(made);
        }
        source = static_cast<D3D12BackendImage*>(strip.get());
        if (!source)
          return;
        copyImageRegion(source, ImageSubresource{}, 0, 0, 0, input, ImageSubresource{}, &region);
        region.x = region.y = 0;
      }
      copyImageRegion(input, ImageSubresource{}, toX, toY, 0, source, ImageSubresource{}, &region);
    };
    if (column)
      fill(x.missing, y.first, x.beside, y.first, 1, y.count);
    if (row)
      fill(x.first, y.missing, x.first, y.beside, x.count, 1);
    if (column && row)
      fill(x.missing, y.missing, x.beside, y.beside, 1, 1);
  }

  void D3D12BackendContext::rescaleDepth(D3D12BackendImage* depth, float scale, bool up) {
    if (!depth || depth->getDesc().sampleCount > 1 || !(scale > 0.0f && scale < 1.0f))
      return;
    const ImageDesc& depthDesc = depth->getDesc();
    const DXGI_FORMAT imageFormat = depthDesc.format;
    const ImageDesc* have = m_scaleDepthCopy ? &m_scaleDepthCopy->getDesc() : nullptr;
    if (!have || have->width != depthDesc.width || have->height != depthDesc.height || have->format != imageFormat) {
      if (m_scaleDepthCopy)
        synchronize();
      ImageDesc desc = {};
      desc.type = ImageType::Tex2D;
      desc.width = depthDesc.width;
      desc.height = depthDesc.height;
      desc.depth = 1;
      desc.mipLevels = 1;
      desc.arraySize = 1;
      desc.format = imageFormat;
      desc.sampleCount = 1;
      desc.bindFlags = BindFlags::DepthStencil | BindFlags::ShaderResource;
      m_scaleDepthCopy = m_device->createImage(desc);
    }
    if (!m_scaleDepthCopy)
      return;
    auto* copy = static_cast<D3D12BackendImage*>(m_scaleDepthCopy.get());
    const bool paused = pausePredication();
    copyImage(copy, ImageSubresource{}, depth, ImageSubresource{});
    uint32_t constants[4];
    dxbc::scaledPassConstants(depthDesc.width, depthDesc.height, scale, up, constants);
    runMsaaPass(MsaaPass::ScaleDepth, depth, copy, depthViewFormat(imageFormat), depthReadFormat(imageFormat), constants);
    resumePredication(paused);
  }

  void D3D12BackendContext::rescaleContents(IBackendImage* imageIn, float scale, bool up) {
    ContextLock ctxLock(*this);
    auto* image = static_cast<D3D12BackendImage*>(imageIn);
    if (!image || m_deviceRemoved || image->getDesc().sampleCount > 1 || image->getDesc().arraySize > 1 || !(scale > 0.0f && scale < 1.0f))
      return;
    const ImageDesc desc = image->getDesc();
    if ((desc.bindFlags & BindFlags::DepthStencil) != BindFlags::None) {
      rescaleDepth(image, scale, up);
      return;
    }
    // A view that keeps the bits: typeless formats as the one without special
    // values, others as they are.
    bool integer = false;
    DXGI_FORMAT view = desc.format;
    switch (desc.format) {
      case DXGI_FORMAT_R32G32B32A32_TYPELESS: view = DXGI_FORMAT_R32G32B32A32_UINT; break;
      case DXGI_FORMAT_R32G32_TYPELESS:       view = DXGI_FORMAT_R32G32_UINT; break;
      case DXGI_FORMAT_R32_TYPELESS:          view = DXGI_FORMAT_R32_UINT; break;
      case DXGI_FORMAT_R16G16B16A16_TYPELESS: view = DXGI_FORMAT_R16G16B16A16_UNORM; break;
      case DXGI_FORMAT_R16G16_TYPELESS:       view = DXGI_FORMAT_R16G16_UNORM; break;
      case DXGI_FORMAT_R16_TYPELESS:          view = DXGI_FORMAT_R16_UNORM; break;
      case DXGI_FORMAT_R8G8_TYPELESS:         view = DXGI_FORMAT_R8G8_UNORM; break;
      case DXGI_FORMAT_R8_TYPELESS:           view = DXGI_FORMAT_R8_UNORM; break;
      default:                                view = isSrgbFormat(desc.format) ? desc.format : typedUnorm(desc.format); break;
    }
    switch (view) {
      case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32_UINT:
      case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16_UINT:
      case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R10G10B10A2_UINT:
        integer = true;
        break;
      case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R32_SINT:
      case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R16_SINT:
      case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R8_SINT:
        return;
      default:
        break;
    }
    initMipGenResources();
    ID3D12PipelineState* pso = m_mipGenRootSignature ? getOrCreateScalePso(integer ? 4 : 3, view) : nullptr;
    if (!pso)
      return;
    // The contents as they are, and the result where the application's
    // texture is no render target.
    const bool direct = (desc.bindFlags & BindFlags::RenderTarget) != BindFlags::None;
    D3D12BackendImage* work[2] = {};
    uint32_t found = 0;
    for (const auto& have : m_rescaleImages) {
      const ImageDesc& d = have->getDesc();
      if (found < 2 && d.width == desc.width && d.height == desc.height && d.format == desc.format)
        work[found++] = static_cast<D3D12BackendImage*>(have.get());
    }
    for (; found < (direct ? 1u : 2u); found++) {
      ImageDesc own = {};
      own.type = ImageType::Tex2D;
      own.width = desc.width;
      own.height = desc.height;
      own.depth = 1;
      own.mipLevels = 1;
      own.arraySize = 1;
      own.format = desc.format;
      own.sampleCount = 1;
      own.bindFlags = BindFlags::RenderTarget | BindFlags::ShaderResource;
      auto created = m_device->createImage(own);
      if (!created)
        return;
      work[found] = static_cast<D3D12BackendImage*>(created.get());
      m_rescaleImages.push_back(std::move(created));
    }
    const bool paused = pausePredication();
    copyImage(work[0], ImageSubresource{}, image, ImageSubresource{});
    ensureDescriptorHeapSpace();
    uint32_t constants[4];
    dxbc::scaledPassConstants(desc.width, desc.height, scale, up, constants);
    D3D12BackendImage* target = direct ? image : work[1];
    drawScalePass(pso, target, view, work[0], view, constants, 4);
    transitionResource(target, D3D12_RESOURCE_STATE_COPY_SOURCE);
    restoreAfterInternalPass();
    if (!direct)
      copyImage(image, ImageSubresource{}, target, ImageSubresource{});
    m_copyOpsSinceFlush++;
    resumePredication(paused);
  }

  void D3D12BackendContext::fillFromScaled(IBackendImage* dst, IBackendImage* src, float scale) {
    if (!dst || !src)
      return;
    const ImageDesc& to = dst->getDesc();
    const ImageDesc& from = src->getDesc();
    if (to.width != from.width || to.height != from.height || typedUnorm(to.format) != typedUnorm(from.format))
      return;
    copyImage(dst, ImageSubresource{}, src, ImageSubresource{});
    rescaleContents(dst, scale, true);
  }

  bool D3D12BackendContext::ensureUpscaleTextures(uint32_t width, uint32_t height) {
    if (m_upscaleMotion && m_upscaleTextureSize[0] == width && m_upscaleTextureSize[1] == height)
      return true;
    // Commands recorded before may still use the previous ones.
    retireResource(m_upscaleMotion);
    retireResource(m_upscaleDepth);
    retireResource(m_upscaleReactive);

    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto* device = m_device->getDevice();
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    // The motion vector replay draws moving objects into it.
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_upscaleMotion));
    desc.Flags &= ~D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (SUCCEEDED(hr) && !m_upscaleMotionRtvHeap) {
      D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
      heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
      heapDesc.NumDescriptors = 1;
      hr = device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_upscaleMotionRtvHeap));
    }
    if (SUCCEEDED(hr)) {
      D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
      rtv.Format = DXGI_FORMAT_R16G16_FLOAT;
      rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
      device->CreateRenderTargetView(m_upscaleMotion.Get(), &rtv, m_upscaleMotionRtvHeap->GetCPUDescriptorHandleForHeapStart());
    }
    if (SUCCEEDED(hr)) {
      desc.Format = DXGI_FORMAT_R32_FLOAT;
      hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_upscaleDepth));
    }
    if (SUCCEEDED(hr)) {
      desc.Format = DXGI_FORMAT_R8_UNORM;
      hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_upscaleReactive));
    }
    if (FAILED(hr)) {
      logMessage(LogLevel::Error, "upscaler: %ux%u motion textures failed: 0x%08x", width, height, static_cast<unsigned>(hr));
      m_upscaleMotion.Reset();
      m_upscaleDepth.Reset();
      m_upscaleReactive.Reset();
      m_upscaleTextureSize[0] = m_upscaleTextureSize[1] = 0;
      return false;
    }
    m_upscaleTextureSize[0] = width;
    m_upscaleTextureSize[1] = height;
    return true;
  }

  // The motion, depth and reactive textures (in NON_PIXEL_SHADER_RESOURCE)
  // copied to readback memory; written out at the next upscaled frame, after
  // the GPU ran this one.
  void D3D12BackendContext::recordUpscaleDump(uint32_t renderWidth, uint32_t renderHeight, const float jitter[2]) {
    auto* device = m_device->getDevice();
    ID3D12Resource* sources[3] = { m_upscaleMotion.Get(), m_upscaleDepth.Get(), m_upscaleReactive.Get() };
    uint64_t offset = 0;
    for (uint32_t i = 0; i < 3; i++) {
      const D3D12_RESOURCE_DESC desc = sources[i]->GetDesc();
      UINT64 bytes = 0;
      device->GetCopyableFootprints(&desc, 0, 1, offset, &m_upscaleDump.footprints[i], nullptr, nullptr, &bytes);
      offset = (offset + bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    }
    if (!m_upscaleDumpReadback || m_upscaleDumpReadback->GetDesc().Width < offset) {
      m_upscaleDumpReadback.Reset();
      D3D12_HEAP_PROPERTIES heap = {};
      heap.Type = D3D12_HEAP_TYPE_READBACK;
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      desc.Width = offset;
      desc.Height = 1;
      desc.DepthOrArraySize = 1;
      desc.MipLevels = 1;
      desc.SampleDesc.Count = 1;
      desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&m_upscaleDumpReadback))))
        return;
    }
    D3D12_RESOURCE_BARRIER barriers[3] = {};
    for (uint32_t i = 0; i < 3; i++) {
      barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[i].Transition.pResource = sources[i];
      barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    m_cmdList->ResourceBarrier(3, barriers);
    for (uint32_t i = 0; i < 3; i++) {
      D3D12_TEXTURE_COPY_LOCATION dst = {};
      dst.pResource = m_upscaleDumpReadback.Get();
      dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      dst.PlacedFootprint = m_upscaleDump.footprints[i];
      D3D12_TEXTURE_COPY_LOCATION src = {};
      src.pResource = sources[i];
      src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      m_cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
    }
    m_cmdList->ResourceBarrier(3, barriers);
    m_upscaleDump.pending = true;
    m_upscaleDump.width = renderWidth;
    m_upscaleDump.height = renderHeight;
    m_upscaleDump.frame = m_upscaledFrames;
    m_upscaleDump.jitter[0] = jitter[0];
    m_upscaleDump.jitter[1] = jitter[1];
  }

  // dxup_upscaler_dump.bin: "DXUD", version 2, width, height (uint32), the
  // upscaled frame (uint64), the jitter (2 floats, render pixels); then the
  // motion (2 halves a pixel, render pixels from the pixel to where it was
  // the frame before), the depth (a float a pixel) and the reactive mask (a
  // byte a pixel), rows of width.
  void D3D12BackendContext::writeUpscaleDump() {
    m_upscaleDump.pending = false;
    synchronize();
    if (m_deviceRemoved || !m_upscaleDumpReadback)
      return;
    void* mapped = nullptr;
    if (FAILED(m_upscaleDumpReadback->Map(0, nullptr, &mapped)))
      return;
    if (FILE* file = dxupOpenSibling("dxup_upscaler_dump.bin", "wb")) {
      const uint32_t header[4] = { 0x44555844u, 2u, m_upscaleDump.width, m_upscaleDump.height };
      std::fwrite(header, sizeof(header), 1, file);
      std::fwrite(&m_upscaleDump.frame, sizeof(m_upscaleDump.frame), 1, file);
      std::fwrite(m_upscaleDump.jitter, sizeof(m_upscaleDump.jitter), 1, file);
      const uint32_t texelBytes[3] = { 4, 4, 1 };
      for (uint32_t i = 0; i < 3; i++) {
        const auto& footprint = m_upscaleDump.footprints[i];
        for (uint32_t y = 0; y < m_upscaleDump.height; y++) {
          const auto* row = static_cast<const uint8_t*>(mapped) + footprint.Offset + uint64_t(y) * footprint.Footprint.RowPitch;
          std::fwrite(row, texelBytes[i], m_upscaleDump.width, file);
        }
      }
      std::fclose(file);
      logMessage(LogLevel::Warn, "upscaler: frame %llu's inputs written to dxup_upscaler_dump.bin (%ux%u)",
        static_cast<unsigned long long>(m_upscaleDump.frame), m_upscaleDump.width, m_upscaleDump.height);
    }
    D3D12_RANGE nothing = {};
    m_upscaleDumpReadback->Unmap(0, &nothing);
  }

  void D3D12BackendContext::restoreAfterForeignCommands() {
    // The upscalers bind descriptor heaps, a root signature and pipelines of
    // their own: everything DXUP set goes onto the list again, as after a
    // command list reset.
    if (m_shaderVisibleCbvSrvUavHeap && m_shaderVisibleSamplerHeap) {
      ID3D12DescriptorHeap* heaps[] = {
        m_shaderVisibleCbvSrvUavHeap.Get(),
        m_shaderVisibleSamplerHeap.Get()
      };
      m_cmdList->SetDescriptorHeaps(2, heaps);
    }
    if (m_currentRootSignature)
      m_cmdList->SetGraphicsRootSignature(m_currentRootSignature);
    if (m_computeRootSignature)
      m_cmdList->SetComputeRootSignature(m_computeRootSignature);
    invalidateRootCache(false);
    invalidateRootCache(true);
    initNullDescriptorsAndRootTables();
    markAllDescriptorStagesDirty();
    m_psoDirtyAfterFlush = true;

    m_predicationApplied = false;
    applyPredication();

    for (uint32_t i = 0; i < kMaxVertexBuffers; i++) {
      if (m_trackedVBs[i].bound)
        m_cmdList->IASetVertexBuffers(i, 1, &m_trackedVBs[i].view);
    }
    m_vertexBuffersRebound = true;
    if (m_trackedIBBound)
      m_cmdList->IASetIndexBuffer(&m_trackedIB);
    if (m_trackedViewportCount)
      m_cmdList->RSSetViewports(m_trackedViewportCount, m_trackedViewports);
    if (m_trackedScissorCount)
      m_cmdList->RSSetScissorRects(m_trackedScissorCount, m_trackedScissors);
    m_cmdList->OMSetStencilRef(m_trackedStencilRef);
    m_cmdList->OMSetBlendFactor(m_trackedBlendFactor);
    if (m_trackedTopology != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED)
      m_cmdList->IASetPrimitiveTopology(m_trackedTopology);
    if (m_trackedRTVCount || m_trackedDSVBound) {
      m_cmdList->OMSetRenderTargets(
        m_trackedRTVCount,
        m_trackedRTVCount ? m_trackedRTVs : nullptr,
        FALSE,
        m_trackedDSVBound ? &m_trackedDSV : nullptr);
    }
    m_trackedOmBindingValid = true;
    if (m_soBufferCount)
      m_cmdList->SOSetTargets(0, m_soBufferCount, m_soViews);
  }

  bool D3D12BackendContext::runDrawUpscaler(UpscaleRequest request, D3D12BackendImage* target,
                                            D3D12BackendImage* const* copies, size_t copyCount) {
    ContextLock ctxLock(*this);
    if (m_deviceRemoved || !target)
      return false;
    const ImageDesc& targetDesc = target->getDesc();
    if (targetDesc.sampleCount > 1 || targetDesc.mipLevels > 1 || targetDesc.arraySize > 1)
      return false;
    D3D12BackendImage* output = target;
    if ((targetDesc.bindFlags & BindFlags::UnorderedAccess) == BindFlags::None || isSrgbFormat(targetDesc.format)
     || typedUnorm(targetDesc.format) != targetDesc.format) {
      // A typed format UAVs write (sRGB as its UNORM bits); 8-bit ones
      // castable for the copy into a target of the sRGB kind.
      DXGI_FORMAT typed = typedUnorm(targetDesc.format);
      if (typed == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
        typed = DXGI_FORMAT_R8G8B8A8_UNORM;
      else if (typed == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        typed = DXGI_FORMAT_B8G8R8A8_UNORM;
      const ImageDesc* have = m_drawUpscaleOutput ? &m_drawUpscaleOutput->getDesc() : nullptr;
      if (!have || have->width != targetDesc.width || have->height != targetDesc.height || have->format != typed) {
        if (m_drawUpscaleOutput)
          synchronize();
        ImageDesc desc = {};
        desc.type = ImageType::Tex2D;
        desc.width = targetDesc.width;
        desc.height = targetDesc.height;
        desc.depth = 1;
        desc.mipLevels = 1;
        desc.arraySize = 1;
        desc.format = typed;
        desc.sampleCount = 1;
        desc.bindFlags = BindFlags::ShaderResource | BindFlags::UnorderedAccess;
        if (isEightBitFamily(typed))
          desc.miscFlags = kResourceMiscCastable;
        m_drawUpscaleOutput = m_device->createImage(desc);
      }
      if (!m_drawUpscaleOutput)
        return false;
      output = static_cast<D3D12BackendImage*>(m_drawUpscaleOutput.get());
    }
    request.output = output;
    if (!runUpscaler(request))
      return false;
    if (output != target)
      copyImage(target, ImageSubresource{}, output, ImageSubresource{});
    for (size_t i = 0; i < copyCount; i++) {
      if (copies[i] && copies[i] != target)
        copyImage(copies[i], ImageSubresource{}, output, ImageSubresource{});
    }
    return true;
  }

  bool D3D12BackendContext::runUpscaler(const UpscaleRequest& request) {
    ContextLock ctxLock(*this);
    m_upscalerPrepared = false;
    if (m_deviceRemoved || request.kind == upscale::Kind::Off || !m_upscalerFactory)
      return false;
    if (!request.color || !request.depth || !request.velocity || !request.output)
      return false;
    if (m_upscaleDump.pending)
      writeUpscaleDump();
    if (request.reset)
      m_upscalerReset = true;

    // The camera data as the game wrote it for this pass.
    auto read = [](const UpscaleRequest::Constant& constant, float* out, uint32_t size) {
      if (!constant.buffer)
        return false;
      const auto* data = static_cast<const uint8_t*>(constant.buffer->getPersistentMappedData());
      const BufferDesc& desc = constant.buffer->getDesc();
      const uint64_t dataSize = desc.dataSize ? desc.dataSize : desc.size;
      if (!data || uint64_t(constant.offset) + size > dataSize)
        return false;
      std::memcpy(out, data + constant.offset, size);
      return true;
    };
    float viewSize[2] = { float(request.color->getDesc().width), float(request.color->getDesc().height) };
    if (request.directViewSize) {
      viewSize[0] = request.viewSizeValue[0];
      viewSize[1] = request.viewSizeValue[1];
    }
    float jitter[2] = {};
    MotionConstants constants = {};
    if (request.directJitter)
      std::memcpy(jitter, request.jitterValue, sizeof(jitter));
    if (request.directClip)
      std::memcpy(constants.rows, request.clipRows, sizeof(constants.rows));
    if ((request.viewSize.buffer && !read(request.viewSize, viewSize, sizeof(viewSize)))
     || (!request.directJitter && !read(request.jitter, jitter, sizeof(jitter)))
     || (request.velocityMode == 0 && !request.directClip
      && !read(request.clipToPrevClip, constants.rows, sizeof(constants.rows)))) {
      static bool warned = false;
      if (!warned)
        logMessage(LogLevel::Warn, "upscaler: the pass's constants are not readable, the game's pass runs");
      warned = true;
      return false;
    }

    const auto& colorDesc = request.color->getDesc();
    const auto& outputDesc = request.output->getDesc();
    const auto& depthDesc = request.depth->getDesc();
    const uint32_t renderWidth = (std::min)(static_cast<uint32_t>(viewSize[0] + 0.5f), colorDesc.width);
    const uint32_t renderHeight = (std::min)(static_cast<uint32_t>(viewSize[1] + 0.5f), colorDesc.height);
    if (!renderWidth || !renderHeight || depthDesc.sampleCount > 1 || colorDesc.sampleCount > 1
     || depthDesc.width < renderWidth || depthDesc.height < renderHeight
     || request.velocity->getDesc().width < renderWidth || request.velocity->getDesc().height < renderHeight)
      return false;

    // One upscaler for the kind and sizes; another one when they change.
    const uint32_t sizes[4] = { colorDesc.width, colorDesc.height, outputDesc.width, outputDesc.height };
    // (DLSS and XeSS take sizes near the ratio they are made for only.)
    const bool hinted = request.renderHint > 0.0f && request.renderHint < 1.0f
      && (request.kind == upscale::Kind::Dlss || request.kind == upscale::Kind::Xess);
    const uint32_t settings = (request.hdr ? 1u : 0u) | (request.depthInverted ? 2u : 0u) | (request.depthInfinite ? 4u : 0u)
      | (hinted ? uint32_t(request.renderHint * 1000.0f + 0.5f) << 8 : 0u);
    const bool sameSetup = m_upscalerKind == request.kind && std::equal(sizes, sizes + 4, m_upscalerSize)
      && m_upscalerSettings == settings;
    auto pendingDone = [&]() {
      return m_upscalerPending.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    };
    if (sameSetup && m_upscalerPending.valid()) {
      if (!pendingDone())
        return false;
      PendingUpscaler made = m_upscalerPending.get();
      m_upscaler = std::move(made.upscaler);
      if (!m_upscaler) {
        logMessage(LogLevel::Warn, "upscaler: %s not available (%s), the game's pass runs",
          upscale::kindName(request.kind), made.error.c_str());
        liveNoteAvailable(1u << uint32_t(request.kind), false, made.error.find("not found") != std::string::npos);
        m_upscalerFailed = true;
        return false;
      }
      liveNoteAvailable(1u << uint32_t(request.kind), true, false);
      logMessage(LogLevel::Warn, "upscaler: %s for %ux%u (render up to %ux%u, color fmt %u, output fmt %u)",
        upscale::kindName(request.kind), outputDesc.width, outputDesc.height, colorDesc.width, colorDesc.height,
        static_cast<unsigned>(colorDesc.format), static_cast<unsigned>(outputDesc.format));
      m_upscalerReset = true;
    }
    if (!sameSetup || (!m_upscaler && !m_upscalerFailed)) {
      // One for another setup is still being made: it goes first.
      if (m_upscalerPending.valid()) {
        if (!pendingDone())
          return false;
        m_upscalerPending.get();
      }
      m_upscalerSettings = settings;
      if (m_upscaler) {
        synchronize();
        m_upscaler.reset();
      }
      m_upscalerKind = request.kind;
      std::copy(sizes, sizes + 4, m_upscalerSize);
      m_upscalerFailed = false;
      if (isTypelessFormat(colorDesc.format) || isTypelessFormat(outputDesc.format)) {
        logMessage(LogLevel::Warn, "upscaler: typeless color (%u) or output (%u), the game's pass runs",
          static_cast<unsigned>(colorDesc.format), static_cast<unsigned>(outputDesc.format));
        m_upscalerFailed = true;
        return false;
      }
      upscale::CreateInfo info;
      info.kind = request.kind;
      info.device = m_device->getDevice();
      info.maxRenderWidth = hinted ? dxbc::scaledExtent(colorDesc.width, request.renderHint) : colorDesc.width;
      info.maxRenderHeight = hinted ? dxbc::scaledExtent(colorDesc.height, request.renderHint) : colorDesc.height;
      info.outputWidth = outputDesc.width;
      info.outputHeight = outputDesc.height;
      info.settings.hdr = request.hdr;
      info.settings.depthInverted = request.depthInverted;
      info.settings.depthInfinite = request.depthInfinite;
      const UpscalerFactory factory = m_upscalerFactory;
      // The last one has handed over its upscaler: it is done or about to be.
      if (m_upscalerThread.joinable())
        m_upscalerThread.join();
      auto promise = std::make_shared<std::promise<PendingUpscaler>>();
      m_upscalerPending = promise->get_future();
      try {
        m_upscalerThread = Thread([factory, info, promise] {
          PendingUpscaler made;
          try {
            made.upscaler = factory(info, made.error);
          } catch (const std::exception& e) {
            made.upscaler.reset();
            made.error = e.what();
          }
          promise->set_value(std::move(made));
        });
      } catch (const std::system_error&) {
        m_upscalerPending = {};
        m_upscalerFailed = true;
      }
      return false;
    }
    if (!m_upscaler)
      return false;
    if (request.prepareOnly)
      return true;
    if (hinted && !request.directViewSize) {
      m_upscaledWhole = renderWidth == colorDesc.width && renderHeight == colorDesc.height;
      m_upscalerPrepared = true;
      return false;
    }
    if (!createUpscaleMotionPass())
      return false;

    // Room for the pass's descriptors and the tables set again afterwards;
    // this may submit the list, so it comes before anything is recorded.
    ensureDescriptorHeapSpace();
    if (!ensureUpscaleTextures(colorDesc.width, colorDesc.height))
      return false;

    if (m_gpuProfiler.capturing())
      m_gpuProfiler.onDispatch(m_cmdList.raw(), m_computeShaderHash);
    if (m_recentOpsEnabled)
      DXUP_RECENT_OP("Upscale %s %ux%u -> %ux%u", upscale::kindName(request.kind), renderWidth, renderHeight,
        outputDesc.width, outputDesc.height);

    constexpr D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
      | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    transitionResource(request.depth, kRead);
    transitionResource(request.velocity, kRead);
    transitionResource(request.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionResource(request.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    holdBatchResource(request.depth->getResource());
    holdBatchResource(request.velocity->getResource());
    holdBatchResource(request.color->getResource());
    holdBatchResource(request.output->getResource());
    flushBarriers();

    // The motion pass: depth and velocity in, motion and depth out.
    auto* device = m_device->getDevice();
    const D3D12_CPU_DESCRIPTOR_HANDLE first = allocateShaderVisibleCbvSrvUav();
    const uint32_t firstIndex = m_cbvSrvUavHeapOffset - 1;
    for (uint32_t i = 1; i < 8; i++)
      allocateShaderVisibleCbvSrvUav();
    auto handle = [&](uint32_t i) {
      D3D12_CPU_DESCRIPTOR_HANDLE h = first;
      h.ptr += SIZE_T(i) * m_cbvSrvUavDescSize;
      return h;
    };
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = depthReadFormat(request.depthFormat != DXGI_FORMAT_UNKNOWN ? request.depthFormat : depthDesc.format);
    device->CreateShaderResourceView(request.depth->getResource(), &srv, handle(0));
    srv.Format = request.velocityFormat != DXGI_FORMAT_UNKNOWN ? request.velocityFormat : request.velocity->getDesc().format;
    device->CreateShaderResourceView(request.velocity->getResource(), &srv, handle(1));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R16G16_FLOAT;
    device->CreateUnorderedAccessView(m_upscaleMotion.Get(), nullptr, &uav, handle(2));
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    device->CreateUnorderedAccessView(m_upscaleDepth.Get(), nullptr, &uav, handle(3));
    // The motion vector replay reads the depth the pass wrote.
    const DXGI_FORMAT depthFormat = depthReadFormat(request.depthFormat != DXGI_FORMAT_UNKNOWN ? request.depthFormat : depthDesc.format);
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    device->CreateShaderResourceView(m_upscaleDepth.Get(), &srv, handle(4));
    // The reactive mask pass: the frame, its opaque part, the mask.
    auto* opaque = static_cast<D3D12BackendImage*>(m_opaqueScene.get());
    const bool haveOpaque = m_opaqueSceneValid && opaque && opaque->getDesc().width >= renderWidth
      && opaque->getDesc().height >= renderHeight;
    m_opaqueSceneValid = false;
    srv.Format = typedUnorm(colorDesc.format);
    device->CreateShaderResourceView(request.color->getResource(), &srv, handle(5));
    srv.Format = haveOpaque ? typedUnorm(opaque->getDesc().format) : DXGI_FORMAT_R8G8B8A8_UNORM;
    device->CreateShaderResourceView(haveOpaque ? opaque->getResource() : nullptr, &srv, handle(6));
    uav.Format = DXGI_FORMAT_R8_UNORM;
    device->CreateUnorderedAccessView(m_upscaleReactive.Get(), nullptr, &uav, handle(7));
    if (haveOpaque) {
      transitionResource(opaque, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      holdBatchResource(opaque->getResource());
      flushBarriers();
    }
    D3D12_GPU_DESCRIPTOR_HANDLE table = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
    table.ptr += uint64_t(firstIndex) * m_cbvSrvUavDescSize;

    constants.viewSize[0] = float(renderWidth);
    constants.viewSize[1] = float(renderHeight);
    constants.invViewSize[0] = 1.0f / float(renderWidth);
    constants.invViewSize[1] = 1.0f / float(renderHeight);
    if (request.velocityMode == 1)
      velocityCandidateScale(request.velocityCandidate, float(renderWidth), float(renderHeight), constants.velocityScale);
    if (request.velocityMode == 1 && (request.velocityCandidate >> 1) >= 2) {
      constants.velocityScale[0] *= request.pixelVelocityScale;
      constants.velocityScale[1] *= request.pixelVelocityScale;
    }
    m_upscaledWhole = request.directViewSize || (renderWidth == colorDesc.width && renderHeight == colorDesc.height);
    constants.velocityMode = float(request.velocityMode);
    constants.shortEdges = float(request.shortEdges);
    m_cmdList->SetComputeRootSignature(m_upscaleMotionRootSignature.Get());
    m_cmdList->SetPipelineState(m_upscaleMotionPso.Get());
    m_cmdList->SetComputeRootDescriptorTable(0, table);
    m_cmdList->SetComputeRoot32BitConstants(1, sizeof(constants) / 4, &constants, 0);
    m_cmdList->Dispatch((renderWidth + 7) / 8, (renderHeight + 7) / 8, 1);

    if (createReactivePass()) {
      D3D12_GPU_DESCRIPTOR_HANDLE reactiveTable = table;
      reactiveTable.ptr += uint64_t(5) * m_cbvSrvUavDescSize;
      const uint32_t reactiveConstants[4] = { renderWidth, renderHeight, (haveOpaque ? 1u : 0u) | (request.hdr ? 2u : 0u), request.shortEdges };
      m_cmdList->SetComputeRootSignature(m_reactiveRootSignature.Get());
      m_cmdList->SetPipelineState(m_reactivePso.Get());
      m_cmdList->SetComputeRootDescriptorTable(0, reactiveTable);
      m_cmdList->SetComputeRoot32BitConstants(1, 4, reactiveConstants, 0);
      m_cmdList->Dispatch((renderWidth + 7) / 8, (renderHeight + 7) / 8, 1);
    }

    // Moving objects: the scene's draws found again from the frame before,
    // drawn into the motion with last frame's constants as well
    // (d3d12_backend_motion.cpp).
    LARGE_INTEGER replayStart = {}, replayPrepared = {}, replayEnd = {};
    QueryPerformanceCounter(&replayStart);
    const uint32_t replayDraws = prepareMotionReplay();
    QueryPerformanceCounter(&replayPrepared);
    D3D12_RESOURCE_BARRIER barriers[4] = {};
    for (uint32_t i = 0; i < 2; i++) {
      barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      barriers[i].Transition.pResource = i ? m_upscaleDepth.Get() : m_upscaleMotion.Get();
      barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
      barriers[i].Transition.StateAfter = !replayDraws ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
        : i ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    // The mask for the upscaler (barriers[3]; back to unordered access with
    // the motion at the end).
    barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[3].Transition.pResource = m_upscaleReactive.Get();
    barriers[3].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barriers[3].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barriers[3].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    m_cmdList->ResourceBarrier(2, barriers);
    m_cmdList->ResourceBarrier(1, &barriers[3]);
    if (replayDraws) {
      D3D12_GPU_DESCRIPTOR_HANDLE depthTable = table;
      depthTable.ptr += uint64_t(4) * m_cbvSrvUavDescSize;
      recordMotionReplay(depthTable, depthFormat);
      // The worker's time for it, once after a while (diagnostics).
      QueryPerformanceCounter(&replayEnd);
      static uint32_t timed = 0;
      static double prepareUs = 0.0, recordUs = 0.0;
      LARGE_INTEGER frequency = {};
      QueryPerformanceFrequency(&frequency);
      if (timed < 30) {
        prepareUs += double(replayPrepared.QuadPart - replayStart.QuadPart) * 1e6 / double(frequency.QuadPart);
        recordUs += double(replayEnd.QuadPart - replayPrepared.QuadPart) * 1e6 / double(frequency.QuadPart);
        if (++timed == 30)
          logMessage(LogLevel::Warn, "upscaler motion: %u draws drawn again, worker %.0f us pairing + %.0f us recording a frame",
            replayDraws, prepareUs / 30.0, recordUs / 30.0);
      }
      for (uint32_t i = 0; i < 2; i++) {
        barriers[i].Transition.StateBefore = barriers[i].Transition.StateAfter;
        barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
      }
      m_cmdList->ResourceBarrier(2, barriers);
      for (uint32_t i = 0; i < 2; i++)
        barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    // The upscaler, with its own frame timing.
    LARGE_INTEGER now = {}, frequency = {};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    float frameTimeMs = 16.7f;
    if (m_upscalerLastTime && frequency.QuadPart)
      frameTimeMs = (std::min)(float(double(now.QuadPart - m_upscalerLastTime) * 1000.0 / double(frequency.QuadPart)), 100.0f);
    m_upscalerLastTime = now.QuadPart;

    // Diagnostics: this frame's inputs read back (dxup_upscaler_dump.txt).
    m_upscaledFrames++;
    static const int64_t dumpAt = [] {
      if (!dxupSiblingExists("dxup_upscaler_dump.txt"))
        return int64_t(-1);
      long long at = 300;
      if (FILE* file = dxupOpenSibling("dxup_upscaler_dump.txt", "rb")) {
        long long value = 0;
        if (std::fscanf(file, "%lld", &value) == 1 && value > 0)
          at = value;
        std::fclose(file);
      }
      return int64_t(at);
    }();
    if (dumpAt > 0 && m_upscaledFrames == uint64_t(dumpAt)) {
      const float scaledJitter[2] = { jitter[0] * request.jitterScale[0], jitter[1] * request.jitterScale[1] };
      recordUpscaleDump(renderWidth, renderHeight, scaledJitter);
    }

    liveNoteUpscaledFrame(replayDraws ? m_motionReplayed : 0, uint32_t(m_motionDraws[0].size()), renderWidth, renderHeight,
      outputDesc.width, outputDesc.height);

    upscale::Frame frame;
    frame.color = request.color->getResource();
    frame.depth = m_upscaleDepth.Get();
    frame.motion = m_upscaleMotion.Get();
    frame.reactive = m_upscaleReactive.Get();
    frame.output = request.output->getResource();
    frame.renderWidth = renderWidth;
    frame.renderHeight = renderHeight;
    frame.outputWidth = outputDesc.width;
    frame.outputHeight = outputDesc.height;
    frame.jitterX = jitter[0] * request.jitterScale[0];
    frame.jitterY = jitter[1] * request.jitterScale[1];
    frame.sharpness = request.sharpness;
    frame.frameTimeMs = frameTimeMs;
    if (request.cameraNear > 0.0f && request.cameraFar > request.cameraNear && request.cameraFovY > 0.0f) {
      frame.cameraNear = request.cameraNear;
      frame.cameraFar = request.cameraFar;
      frame.fovY = request.cameraFovY;
    }
    frame.reset = m_upscalerReset;
    const bool evaluated = m_upscaler->evaluate(m_cmdList.raw(), frame);
    m_upscalerReset = false;
    // dxgi.frameGeneration: the same inputs for the frames generated
    // between this one and the next.
    if (evaluated && m_frameGeneration) {
      framegen::PrepareData data;
      data.depth = frame.depth;
      data.motion = frame.motion;
      data.renderWidth = renderWidth;
      data.renderHeight = renderHeight;
      data.jitterX = frame.jitterX;
      data.jitterY = frame.jitterY;
      data.frameTimeMs = frameTimeMs;
      data.cameraNear = frame.cameraNear;
      data.cameraFar = frame.cameraFar;
      data.fovY = frame.fovY;
      if (request.cameraAxesKnown) {
        data.cameraKnown = true;
        std::memcpy(data.cameraPosition, request.cameraPosition, sizeof(data.cameraPosition));
        std::memcpy(data.cameraUp, request.cameraUp, sizeof(data.cameraUp));
        std::memcpy(data.cameraRight, request.cameraRight, sizeof(data.cameraRight));
        std::memcpy(data.cameraForward, request.cameraForward, sizeof(data.cameraForward));
      }
      data.depthInverted = request.depthInverted;
      // As the upscaler takes it (decided once: frame by frame the far plane
      // can come out finite in one and infinite in the next, and every
      // change made the frame generation context anew, which flickered).
      data.depthInfinite = request.depthInfinite;
      data.hdr = request.hdr;
      data.reset = frame.reset;
      // (The motion pass's own matrix; velocity textures read everywhere come
      // without one.)
      if (request.velocityMode != 1) {
        data.clipKnown = true;
        std::memcpy(data.clipToPrevClip, constants.rows, sizeof(data.clipToPrevClip));
      }
      m_frameGeneration->prepare(m_device->getDevice(), m_cmdList.raw(), data);
    }

    // The motion textures back to unordered access for the next frame's
    // pass, and the upscaler's writes of the output ordered before what
    // comes next: pending, they go with the batch of the next command
    // (every command flushes the pending barriers before it records).
    for (uint32_t i : { 0u, 1u, 3u })
      std::swap(barriers[i].Transition.StateBefore, barriers[i].Transition.StateAfter);
    barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barriers[2].UAV.pResource = frame.output;
    m_pendingBarriers.insert(m_pendingBarriers.end(), barriers, barriers + 4);
    restoreAfterForeignCommands();

    m_drawOpsSinceFlush++;
    if (!evaluated) {
      logMessage(LogLevel::Warn, "upscaler: %s evaluation failed, the game's pass runs from now on",
        upscale::kindName(request.kind));
      m_upscalerFailed = true;
      synchronize();
      m_upscaler.reset();
      return false;
    }
    return true;
  }

#endif

}
