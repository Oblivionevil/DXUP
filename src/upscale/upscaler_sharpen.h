#pragma once

// AMD's RCAS after an upscaler that has no sharpening of its own (DLSS and
// XeSS; FSR and DXUP's own sharpen themselves): the upscaler writes into a
// texture of this pass, which sharpens it into the real output.

#ifdef _WIN32

#include <d3d12.h>

#include <cstdint>
#include <string>

#include "../util/com_ptr.h"

namespace dxup::upscale {

  class SharpenPass {
  public:
    // Where the upscaler writes this frame: the pass's texture when
    // sharpness > 0 (made at the first use, in the output's format), else
    // the output itself. Null when the texture cannot be made.
    ID3D12Resource* target(ID3D12Device* device, ID3D12Resource* output, float sharpness, bool hdr);

    // Sharpens what the upscaler wrote into target() into the output (in
    // UNORDERED_ACCESS, left so). Nothing when target() was the output.
    void apply(ID3D12GraphicsCommandList* list, ID3D12Resource* output, float sharpness);

  private:
    bool init(ID3D12Device* device, const D3D12_RESOURCE_DESC& outputDesc);

    ID3D12Device*                m_device = nullptr;
    ComPtr<ID3D12RootSignature>  m_rootSignature;
    ComPtr<ID3D12PipelineState>  m_pipeline;
    ComPtr<ID3D12DescriptorHeap> m_heap;
    ComPtr<ID3D12Resource>       m_texture;
    uint32_t                     m_descriptorSize = 0;
    uint64_t                     m_ring = 0;
    bool                         m_failed = false;
    bool                         m_hdr = false;
    bool                         m_used = false;
  };

}

#endif
