// DXUP's own temporal upscaler (d3d11.upscaler = dxup): no runtime DLLs, any
// GPU and any bitness (NVIDIA's, AMD's and Intel's runtimes are 64-bit only),
// and the one every upscaler test can rely on.
//
// Three compute passes a frame:
//   1. dilate (render size): the motion of the nearest surface in each 3x3
//      neighbourhood, so that edges move with the object in front;
//   2. accumulate (output size): the current frame filtered at the output
//      pixel from the jittered render samples near it, blended with the
//      history reprojected by the motion (Catmull-Rom). The history is kept
//      to the colours around the pixel (a variance box in YCoCg) and dropped
//      where the motion there was another one the frame before (what was
//      behind a moving object). Blending is done on tonemapped colours
//      (c / (1 + max(c))), so that bright pixels do not flicker;
//   3. sharpen (output size, only with sharpness): AMD's RCAS.
// The history holds the accumulated weight in its alpha: a pixel that just
// came into view takes the current frame, one seen for long moves slowly.

#include "upscaler.h"

#ifdef _WIN32

#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../d3d12/d3d12_rcas_shader.h"
#include "../util/com_ptr.h"

namespace dxup::upscale {

  namespace {


    // Shared declarations of the three passes.
    const char kCommon[] = R"(
Texture2D<float4> color       : register(t0);
Texture2D<float>  depth       : register(t1);
Texture2D<float2> motion      : register(t2);
Texture2D<float2> dilated     : register(t3);
Texture2D<float2> dilatedPrev : register(t4);
Texture2D<float4> history     : register(t5);
Texture2D<float>  reactive    : register(t6);
RWTexture2D<float2> dilatedOut : register(u0);
RWTexture2D<float4> historyOut : register(u1);
RWTexture2D<float4> output     : register(u2);
SamplerState linearClamp : register(s0);
cbuffer Constants : register(b0) {
  float2 renderSize;
  float2 outputSize;
  float2 jitter;          // render pixels: what pixel i shows is at i + 0.5 - jitter
  float  maxWeight;
  uint   flags;           // 1 reset, 2 write the output, 4 depth inverted, 8 HDR
  float  con;             // RCAS
  float  pad0, pad1, pad2;
};
float3 tonemap(float3 c)   { return c / (1.0f + max(c.r, max(c.g, c.b))); }
float3 untonemap(float3 c) { return c / max(1.0f / 65536.0f, 1.0f - max(c.r, max(c.g, c.b))); }
float3 toYCoCg(float3 c)   { return float3(dot(c, float3(0.25f, 0.5f, 0.25f)), dot(c, float3(0.5f, 0.0f, -0.5f)), dot(c, float3(-0.25f, 0.5f, -0.25f))); }
float3 fromYCoCg(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }
float4 finite4(float4 c)   { return float4(isfinite(c.r) ? c.r : 0.0f, isfinite(c.g) ? c.g : 0.0f, isfinite(c.b) ? c.b : 0.0f, isfinite(c.a) ? c.a : 1.0f); }
)";

    const char kDilate[] = R"(
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= uint2(renderSize)))
    return;
  const int2 last = int2(renderSize) - 1;
  const int2 p = int2(id.xy);
  const bool inverted = (flags & 4) != 0;
  float best = depth.Load(int3(p, 0));
  int2 at = p;
  [unroll] for (int y = -1; y <= 1; y++) {
    [unroll] for (int x = -1; x <= 1; x++) {
      const int2 q = clamp(p + int2(x, y), 0, last);
      const float d = depth.Load(int3(q, 0));
      if (inverted ? d > best : d < best) {
        best = d;
        at = q;
      }
    }
  }
  const float2 m = motion.Load(int3(at, 0));
  dilatedOut[p] = all(isfinite(m)) ? m : float2(0.0f, 0.0f);
}
)";

    const char kAccumulate[] = R"(
// Catmull-Rom of the history in five bilinear taps (the corners left out).
float4 sampleHistory(float2 uv) {
  const float2 p = uv * outputSize - 0.5f;
  const float2 base = floor(p);
  const float2 f = p - base;
  const float2 w0 = f * (-0.5f + f * (1.0f - 0.5f * f));
  const float2 w1 = 1.0f + f * f * (-2.5f + 1.5f * f);
  const float2 w2 = f * (0.5f + f * (2.0f - 1.5f * f));
  const float2 w3 = f * f * (-0.5f + 0.5f * f);
  const float2 w12 = w1 + w2;
  const float2 inv = 1.0f / outputSize;
  const float2 t0 = (base - 0.5f) * inv;
  const float2 t12 = (base + 0.5f + w2 / w12) * inv;
  const float2 t3 = (base + 2.5f) * inv;
  const float wn = w12.x * w0.y, ww = w0.x * w12.y, wc = w12.x * w12.y, we = w3.x * w12.y, ws = w12.x * w3.y;
  float4 c = history.SampleLevel(linearClamp, float2(t12.x, t0.y), 0.0f) * wn
           + history.SampleLevel(linearClamp, float2(t0.x, t12.y), 0.0f) * ww
           + history.SampleLevel(linearClamp, t12, 0.0f) * wc
           + history.SampleLevel(linearClamp, float2(t3.x, t12.y), 0.0f) * we
           + history.SampleLevel(linearClamp, float2(t12.x, t3.y), 0.0f) * ws;
  c /= wn + ww + wc + we + ws;
  // The weight bilinear (Catmull-Rom overshoots).
  c.a = history.SampleLevel(linearClamp, t12, 0.0f).a;
  return c;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= uint2(outputSize)))
    return;
  const int2 last = int2(renderSize) - 1;
  // The output pixel's centre in render pixels (of the unjittered image).
  const float2 rp = (float2(id.xy) + 0.5f) * renderSize / outputSize;
  // The render pixel whose sample lies nearest: pixel i shows i + 0.5 - jitter.
  const int2 nearest = clamp(int2(floor(rp + jitter)), 0, last);

  // The current frame at the output pixel, and the colours around it.
  float3 sum = 0.0f, m1 = 0.0f, m2 = 0.0f;
  float weightSum = 0.0f, confidence = 0.0f;
  float alpha = 1.0f;
  [unroll] for (int y = -1; y <= 1; y++) {
    [unroll] for (int x = -1; x <= 1; x++) {
      const int2 q = clamp(nearest + int2(x, y), 0, last);
      const float4 raw = finite4(color.Load(int3(q, 0)));
      if (x == 0 && y == 0)
        alpha = raw.a;
      const float3 c = tonemap(max(raw.rgb, 0.0f));
      const float2 d = (float2(q) + 0.5f - jitter) - rp;
      // A Gaussian of sigma ~0.32 render pixels: measured closest to a
      // 16-times supersampled picture (test upscaler_image_quality; UE4's
      // Blackman-Harris width, sigma 0.47, blurred).
      const float w = exp(-5.0f * dot(d, d));
      sum += c * w;
      weightSum += w;
      confidence = max(confidence, w);
      const float3 ycocg = toYCoCg(c);
      m1 += ycocg;
      m2 += ycocg * ycocg;
    }
  }
  const float3 current = sum / max(weightSum, 1e-6f);
  const float3 mean = m1 / 9.0f;
  const float3 sigma = sqrt(max(m2 / 9.0f - mean * mean, 0.0f));

  // The history where this point was the frame before.
  const float2 mv = dilated.Load(int3(nearest, 0));
  const float2 previous = rp + mv;
  float historyWeight = 0.0f;
  float3 past = current;
  if (!(flags & 1) && all(previous >= 0.0f) && all(previous <= renderSize)) {
    const float4 h = sampleHistory(previous / renderSize);
    if (all(isfinite(h))) {
      past = h.rgb;
      historyWeight = h.a;
      // What moved otherwise there the frame before was in front of or
      // behind this (disocclusion): its history does not belong here.
      const float2 before = dilatedPrev.Load(int3(clamp(int2(floor(previous)), 0, last), 0));
      const float change = length(before - mv);
      historyWeight *= change < 1.0f ? 1.0f : exp(-(change - 1.0f) * 0.7f);
      // Transparencies (the reactive mask): the current frame counts more.
      historyWeight *= 1.0f - saturate(reactive.Load(int3(nearest, 0)));
      // Kept within the colours around the pixel (clipped towards their mean).
      const float3 extent = sigma * 1.25f + 1.0f / 1024.0f;
      const float3 offset = toYCoCg(past) - mean;
      const float3 units = abs(offset / extent);
      const float outside = max(units.x, max(units.y, units.z));
      if (outside > 1.0f)
        past = fromYCoCg(mean + offset / outside);
    }
  }
  const float total = historyWeight + confidence;
  const float3 result = (past * historyWeight + current * confidence) / max(total, 1e-6f);
  historyOut[id.xy] = float4(result, min(total, maxWeight));
  if (flags & 2) {
    float3 c = untonemap(result);
    if (!(flags & 8))
      c = saturate(c);
    output[id.xy] = float4(c, alpha);
  }
}
)";

    // RCAS (as d3d12_rcas_shader.h) on the tonemapped history, written to
    // the output untonemapped.
    const char kSharpen[] = R"(
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (any(id.xy >= uint2(outputSize)))
    return;
  const int2 lastOut = int2(outputSize) - 1;
  const int2 p = int2(id.xy);
  const float3 b = history.Load(int3(clamp(p + int2(0, -1), 0, lastOut), 0)).rgb;
  const float3 d = history.Load(int3(clamp(p + int2(-1, 0), 0, lastOut), 0)).rgb;
  const float3 e = history.Load(int3(p, 0)).rgb;
  const float3 f = history.Load(int3(clamp(p + int2(1, 0), 0, lastOut), 0)).rgb;
  const float3 h = history.Load(int3(clamp(p + int2(0, 1), 0, lastOut), 0)).rgb;
  const float bL = b.b * 0.5f + (b.r * 0.5f + b.g);
  const float dL = d.b * 0.5f + (d.r * 0.5f + d.g);
  const float eL = e.b * 0.5f + (e.r * 0.5f + e.g);
  const float fL = f.b * 0.5f + (f.r * 0.5f + f.g);
  const float hL = h.b * 0.5f + (h.r * 0.5f + h.g);
  const float range = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);
  float nz = saturate(abs(0.25f * (bL + dL + fL + hL) - eL) / max(range, 1.0f / 65536.0f));
  nz = -0.5f * nz + 1.0f;
  const float3 mn4 = min(min(b, d), min(f, h));
  const float3 mx4 = max(max(b, d), max(f, h));
  const float3 hitMin = min(mn4, e) / max(4.0f * mx4, 1.0f / 65536.0f);
  const float3 hitMax = (1.0f - max(mx4, e)) / min(4.0f * mn4 - 4.0f, -1.0f / 65536.0f);
  const float3 lobeRgb = max(-hitMin, hitMax);
  const float lobe = max(-0.1875f, min(max(max(lobeRgb.r, lobeRgb.g), lobeRgb.b), 0.0f)) * con * nz;
  const float3 sharpened = saturate((lobe * (b + d + f + h) + e) / (4.0f * lobe + 1.0f));
  const float2 rp = (float2(id.xy) + 0.5f) * renderSize / outputSize;
  const int2 nearest = clamp(int2(floor(rp + jitter)), 0, int2(renderSize) - 1);
  const float alpha = finite4(color.Load(int3(nearest, 0))).a;
  float3 c = untonemap(sharpened);
  if (!(flags & 8))
    c = saturate(c);
  output[id.xy] = float4(c, alpha);
}
)";

    struct Constants {
      float renderSize[2];
      float outputSize[2];
      float jitter[2];
      float maxWeight;
      uint32_t flags;
      float con;
      float pad[3];
    };
    static_assert(sizeof(Constants) == 48, "root constants");

    constexpr uint32_t kTableSize = 10;         // t0-t6, u0-u2
    constexpr uint32_t kPasses = 3;
    // Descriptors are written each frame into a ring the GPU may still read
    // older parts of: as many frames as can be in flight, and more.
    constexpr uint32_t kRingFrames = 32;

    DXGI_FORMAT viewFormat(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:                                return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:                                 return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:                                return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default:                                                               return format;
      }
    }

    class InternalUpscaler final : public Upscaler {
    public:
      explicit InternalUpscaler(const CreateInfo& info) : m_info(info) { }

      bool init(std::string& error) {
        ID3D12Device* device = m_info.device;
        // Root signature: one table (t0-t6, u0-u2), the constants, two samplers.
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 7;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 3;
        ranges[1].OffsetInDescriptorsFromTableStart = 7;
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 2;
        params[0].DescriptorTable.pDescriptorRanges = ranges;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants.ShaderRegister = 0;
        params[1].Constants.Num32BitValues = sizeof(Constants) / 4;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC sampler = {};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 2;
        rootDesc.pParameters = params;
        rootDesc.NumStaticSamplers = 1;
        rootDesc.pStaticSamplers = &sampler;
        ComPtr<ID3DBlob> serialized, errors;
        if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf()))
         || FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
              IID_PPV_ARGS(&m_rootSignature)))) {
          error = "root signature failed";
          return false;
        }
        const char* bodies[kPasses] = { kDilate, kAccumulate, kSharpen };
        for (uint32_t pass = 0; pass < kPasses; pass++) {
          std::string source = std::string(kCommon) + bodies[pass];
          ComPtr<ID3DBlob> code;
          errors.Reset();
          if (FAILED(D3DCompile(source.data(), source.size(), "dxup_upscaler", nullptr, nullptr, "main", "cs_5_0",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf()))) {
            error = std::string("shader compile failed: ") + (errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            return false;
          }
          D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
          psoDesc.pRootSignature = m_rootSignature.Get();
          psoDesc.CS = { code->GetBufferPointer(), code->GetBufferSize() };
          if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_pipelines[pass])))) {
            error = "pipeline failed";
            return false;
          }
        }
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = kRingFrames * kPasses * kTableSize;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_heap)))) {
          error = "descriptor heap failed";
          return false;
        }
        m_descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // History at the output size, dilated motion at the largest render size.
        if (!createTexture(m_history[0], m_info.outputWidth, m_info.outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT)
         || !createTexture(m_history[1], m_info.outputWidth, m_info.outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT)
         || !createTexture(m_dilated[0], m_info.maxRenderWidth, m_info.maxRenderHeight, DXGI_FORMAT_R16G16_FLOAT)
         || !createTexture(m_dilated[1], m_info.maxRenderWidth, m_info.maxRenderHeight, DXGI_FORMAT_R16G16_FLOAT)) {
          error = "textures failed";
          return false;
        }
        return true;
      }

      bool evaluate(ID3D12GraphicsCommandList* list, const Frame& frame) override {
        if (!frame.color || !frame.depth || !frame.motion || !frame.output || !frame.renderWidth || !frame.renderHeight
         || frame.renderWidth > m_info.maxRenderWidth || frame.renderHeight > m_info.maxRenderHeight
         || frame.outputWidth != m_info.outputWidth || frame.outputHeight != m_info.outputHeight)
          return false;
        const uint32_t cur = m_frame & 1, prev = cur ^ 1;
        const bool reset = frame.reset || m_frame == 0;
        Constants constants = {};
        constants.renderSize[0] = float(frame.renderWidth);
        constants.renderSize[1] = float(frame.renderHeight);
        constants.outputSize[0] = float(frame.outputWidth);
        constants.outputSize[1] = float(frame.outputHeight);
        constants.jitter[0] = frame.jitterX;
        constants.jitter[1] = frame.jitterY;
        // About ten frames at the output size, more when the samples of each
        // output pixel are spread over more frames (up to 3x per side).
        const float ratio = (std::max)(float(frame.outputWidth) / float(frame.renderWidth),
                                       float(frame.outputHeight) / float(frame.renderHeight));
        constants.maxWeight = 10.0f * (std::min)((std::max)(ratio * ratio, 1.0f), 3.0f);
        const bool sharpen = frame.sharpness > 0.0f;
        constants.flags = (reset ? 1u : 0u) | (sharpen ? 0u : 2u) | (m_info.settings.depthInverted ? 4u : 0u)
          | (m_info.settings.hdr ? 8u : 0u);
        constants.con = d3d12::rcasConstant(frame.sharpness);

        ID3D12Device* device = m_info.device;
        const uint32_t ring = m_ring++ % kRingFrames;
        auto cpu = [&](uint32_t pass, uint32_t slot) {
          D3D12_CPU_DESCRIPTOR_HANDLE h = m_heap->GetCPUDescriptorHandleForHeapStart();
          h.ptr += SIZE_T((ring * kPasses + pass) * kTableSize + slot) * m_descriptorSize;
          return h;
        };
        auto gpu = [&](uint32_t pass) {
          D3D12_GPU_DESCRIPTOR_HANDLE h = m_heap->GetGPUDescriptorHandleForHeapStart();
          h.ptr += uint64_t((ring * kPasses + pass) * kTableSize) * m_descriptorSize;
          return h;
        };
        auto srv = [&](uint32_t pass, uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT format) {
          D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
          desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
          desc.Texture2D.MipLevels = 1;
          desc.Format = resource ? viewFormat(format ? format : resource->GetDesc().Format) : (format ? format : DXGI_FORMAT_R8G8B8A8_UNORM);
          device->CreateShaderResourceView(resource, &desc, cpu(pass, slot));
        };
        auto uav = [&](uint32_t pass, uint32_t slot, ID3D12Resource* resource, DXGI_FORMAT format) {
          D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
          desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
          desc.Format = resource ? viewFormat(format ? format : resource->GetDesc().Format) : (format ? format : DXGI_FORMAT_R8G8B8A8_UNORM);
          device->CreateUnorderedAccessView(resource, nullptr, &desc, cpu(pass, slot));
        };
        const DXGI_FORMAT rg16 = DXGI_FORMAT_R16G16_FLOAT, rgba16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
        // Every slot of every table is written (null views where a pass reads nothing).
        for (uint32_t pass = 0; pass < kPasses; pass++) {
          srv(pass, 0, pass == 0 ? nullptr : frame.color, pass == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT(0));
          srv(pass, 1, pass == 0 ? frame.depth : nullptr, DXGI_FORMAT_R32_FLOAT);
          srv(pass, 2, pass == 0 ? frame.motion : nullptr, rg16);
          srv(pass, 3, pass == 1 ? m_dilated[cur].Get() : nullptr, rg16);
          srv(pass, 4, pass == 1 ? m_dilated[prev].Get() : nullptr, rg16);
          srv(pass, 5, pass == 1 ? m_history[prev].Get() : pass == 2 ? m_history[cur].Get() : nullptr, rgba16);
          srv(pass, 6, pass == 1 ? frame.reactive : nullptr, DXGI_FORMAT_R8_UNORM);
          uav(pass, 7, pass == 0 ? m_dilated[cur].Get() : nullptr, rg16);
          uav(pass, 8, pass == 1 ? m_history[cur].Get() : nullptr, rgba16);
          uav(pass, 9, pass == 0 ? nullptr : frame.output, pass == 0 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT(0));
        }

        ID3D12DescriptorHeap* heaps[] = { m_heap.Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(m_rootSignature.Get());
        list->SetComputeRoot32BitConstants(1, sizeof(Constants) / 4, &constants, 0);

        // 1. Dilate.
        transition(list, m_dilated[cur], m_dilatedState[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(list, m_dilated[prev], m_dilatedState[prev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(list, m_history[cur], m_historyState[cur], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(list, m_history[prev], m_historyState[prev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->SetPipelineState(m_pipelines[0].Get());
        list->SetComputeRootDescriptorTable(0, gpu(0));
        list->Dispatch((frame.renderWidth + 7) / 8, (frame.renderHeight + 7) / 8, 1);
        transition(list, m_dilated[cur], m_dilatedState[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        // 2. Accumulate.
        list->SetPipelineState(m_pipelines[1].Get());
        list->SetComputeRootDescriptorTable(0, gpu(1));
        list->Dispatch((frame.outputWidth + 7) / 8, (frame.outputHeight + 7) / 8, 1);

        // 3. Sharpen.
        if (sharpen) {
          transition(list, m_history[cur], m_historyState[cur], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
          list->SetPipelineState(m_pipelines[2].Get());
          list->SetComputeRootDescriptorTable(0, gpu(2));
          list->Dispatch((frame.outputWidth + 7) / 8, (frame.outputHeight + 7) / 8, 1);
        }
        // The output's writes before what reads it next.
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = frame.output;
        list->ResourceBarrier(1, &barrier);
        m_frame++;
        return true;
      }

      Kind kind() const override { return Kind::Internal; }

    private:
      bool createTexture(ComPtr<ID3D12Resource>& texture, uint32_t width, uint32_t height, DXGI_FORMAT format) {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc = {};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(m_info.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&texture)));
      }

      static void transition(ID3D12GraphicsCommandList* list, const ComPtr<ID3D12Resource>& resource,
                             D3D12_RESOURCE_STATES& state, D3D12_RESOURCE_STATES wanted) {
        D3D12_RESOURCE_BARRIER barrier = {};
        if (state == wanted) {
          if (wanted != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            return;
          barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
          barrier.UAV.pResource = resource.Get();
        } else {
          barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
          barrier.Transition.pResource = resource.Get();
          barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
          barrier.Transition.StateBefore = state;
          barrier.Transition.StateAfter = wanted;
          state = wanted;
        }
        list->ResourceBarrier(1, &barrier);
      }

      CreateInfo                  m_info;
      ComPtr<ID3D12RootSignature> m_rootSignature;
      ComPtr<ID3D12PipelineState> m_pipelines[kPasses];
      ComPtr<ID3D12DescriptorHeap> m_heap;
      uint32_t                    m_descriptorSize = 0;
      ComPtr<ID3D12Resource>      m_history[2];
      ComPtr<ID3D12Resource>      m_dilated[2];
      D3D12_RESOURCE_STATES       m_historyState[2] = { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
      D3D12_RESOURCE_STATES       m_dilatedState[2] = { D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
      uint64_t                    m_frame = 0;
      uint64_t                    m_ring = 0;
    };

  }

  std::unique_ptr<Upscaler> createInternal(const CreateInfo& info, std::string& error) {
    auto upscaler = std::make_unique<InternalUpscaler>(info);
    if (!upscaler->init(error))
      return nullptr;
    return upscaler;
  }

}

#endif
