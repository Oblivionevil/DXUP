#include "upscaler_sharpen.h"

#ifdef _WIN32

#include <d3dcompiler.h>

#include <cstring>

#include "../d3d12/d3d12_rcas_shader.h"

namespace dxup::upscale {

  namespace {

    // RCAS (d3d12_rcas_shader.h) as a compute pass; HDR colours sharpened
    // tonemapped (RCAS keeps to [0, 1]).
    const char kShader[] = R"(
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
cbuffer Constants : register(b0) { float con; uint hdr; uint width; uint height; };
float3 tonemap(float3 c)   { return hdr ? c / (1.0f + max(c.r, max(c.g, c.b))) : saturate(c); }
float3 untonemap(float3 c) { return hdr ? c / max(1.0f / 65536.0f, 1.0f - max(c.r, max(c.g, c.b))) : c; }
float3 at(int2 p, int2 last) { return tonemap(max(src.Load(int3(clamp(p, 0, last), 0)).rgb, 0.0f)); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= width || id.y >= height)
    return;
  const int2 last = int2(width, height) - 1;
  const int2 p = int2(id.xy);
  const float4 centre = src.Load(int3(p, 0));
  const float3 b = at(p + int2(0, -1), last), d = at(p + int2(-1, 0), last), e = tonemap(max(centre.rgb, 0.0f));
  const float3 f = at(p + int2(1, 0), last), h = at(p + int2(0, 1), last);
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
  dst[p] = float4(untonemap(saturate((lobe * (b + d + f + h) + e) / (4.0f * lobe + 1.0f))), centre.a);
}
)";

    DXGI_FORMAT typedFormat(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:                                return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:                                 return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:                                                               return format;
      }
    }

    constexpr uint32_t kRing = 32;

  }

  bool SharpenPass::init(ID3D12Device* device, const D3D12_RESOURCE_DESC& outputDesc) {
    m_device = device;
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].OffsetInDescriptorsFromTableStart = 1;
    D3D12_ROOT_PARAMETER params[2] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable.NumDescriptorRanges = 2;
    params[0].DescriptorTable.pDescriptorRanges = ranges;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].Constants.Num32BitValues = 4;
    D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
    rootDesc.NumParameters = 2;
    rootDesc.pParameters = params;
    ComPtr<ID3DBlob> serialized, errors, code;
    if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.ReleaseAndGetAddressOf(),
          errors.ReleaseAndGetAddressOf()))
     || FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
          IID_PPV_ARGS(&m_rootSignature)))
     || FAILED(D3DCompile(kShader, std::strlen(kShader), "dxup_sharpen", nullptr, nullptr, "main", "cs_5_0",
          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf())))
      return false;
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
    psoDesc.pRootSignature = m_rootSignature.Get();
    psoDesc.CS = { code->GetBufferPointer(), code->GetBufferSize() };
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heapDesc.NumDescriptors = kRing * 2;
    heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&m_pipeline)))
     || FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&m_heap))))
      return false;
    m_descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = outputDesc;
    desc.Format = typedFormat(outputDesc.Format);
    desc.MipLevels = 1;
    desc.DepthOrArraySize = 1;
    desc.SampleDesc = { 1, 0 };
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Alignment = 0;
    return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&m_texture)));
  }

  ID3D12Resource* SharpenPass::target(ID3D12Device* device, ID3D12Resource* output, float sharpness, bool hdr) {
    m_used = false;
    if (sharpness <= 0.0f || !output || m_failed)
      return output;
    const D3D12_RESOURCE_DESC desc = output->GetDesc();
    if (m_texture) {
      const D3D12_RESOURCE_DESC have = m_texture->GetDesc();
      if (have.Width != desc.Width || have.Height != desc.Height || have.Format != typedFormat(desc.Format))
        m_texture.Reset();   // the upscaler is made anew for another size: nothing in flight uses it
    }
    if (!m_texture && !init(device, desc)) {
      m_failed = true;
      return output;
    }
    m_hdr = hdr;
    m_used = true;
    return m_texture.Get();
  }

  void SharpenPass::apply(ID3D12GraphicsCommandList* list, ID3D12Resource* output, float sharpness) {
    if (!m_used || !output)
      return;
    const uint32_t slot = uint32_t(m_ring++ % kRing) * 2;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = m_heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += SIZE_T(slot) * m_descriptorSize;
    const D3D12_RESOURCE_DESC desc = m_texture->GetDesc();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = desc.Format;
    m_device->CreateShaderResourceView(m_texture.Get(), &srv, cpu);
    cpu.ptr += m_descriptorSize;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = typedFormat(output->GetDesc().Format);
    m_device->CreateUnorderedAccessView(output, nullptr, &uav, cpu);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_texture.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &barrier);
    ID3D12DescriptorHeap* heaps[] = { m_heap.Get() };
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(m_rootSignature.Get());
    list->SetPipelineState(m_pipeline.Get());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_heap->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += uint64_t(slot) * m_descriptorSize;
    list->SetComputeRootDescriptorTable(0, gpu);
    const uint32_t width = uint32_t(desc.Width), height = desc.Height;
    float con = d3d12::rcasConstant(sharpness);
    uint32_t constants[4] = { 0, m_hdr ? 1u : 0u, width, height };
    std::memcpy(&constants[0], &con, 4);
    list->SetComputeRoot32BitConstants(1, 4, constants, 0);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    D3D12_RESOURCE_BARRIER barriers[2] = { barrier, {} };
    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barriers[1].UAV.pResource = output;
    list->ResourceBarrier(2, barriers);
  }

}

#endif
