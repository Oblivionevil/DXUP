#include "d3d12_amd_sampler.h"

#ifdef _WIN32
#include "../util/com_ptr.h"

#include <cstring>

namespace dxup::d3d12 {

  namespace {

    struct SamplerWords {
      uint32_t w[4];
    };
    constexpr UINT kSamplerBytes = sizeof(SamplerWords);

    // The handle may lead anywhere with a driver or a tool that means
    // something else by it.
    bool readWords(D3D12_CPU_DESCRIPTOR_HANDLE handle, SamplerWords& words) {
      __try {
        std::memcpy(&words, reinterpret_cast<const void*>(handle.ptr), sizeof(words));
        return true;
      } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
      }
    }

    // SQ_IMG_SAMP: MAX_ANISO_RATIO (log2 of the anisotropy) in bits 9-11 of
    // word 0, ANISO_THRESHOLD in 16-18, ANISO_BIAS in 21-26.
    constexpr uint32_t kRatioShift = 9, kRatioMask = 7;
    constexpr uint32_t kThresholdShift = 16, kBiasShift = 21;
    constexpr uint32_t kThresholdBits = 7u << kThresholdShift, kBiasBits = 0x3fu << kBiasShift;

    // PERF_MIP, 4 bits: at bit 24 of word 1, on RDNA 4 the low two in bits
    // 30-31 of word 2 and the high two in bits 0-1 of word 3.
    constexpr uint32_t kPerfMipShift = 24, kPerfMipBits = 0xfu << kPerfMipShift;
    constexpr uint32_t kPerfMipLowShift = 30, kPerfMipLowBits = 3u << kPerfMipLowShift, kPerfMipHighBits = 3u;

  }

  AmdSamplerLayout detectAmdSamplerLayout(ID3D12Device* device) {
    if (device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER) != kSamplerBytes)
      return AmdSamplerLayout::Unknown;
    D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
    heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    heapDesc.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(heap.GetAddressOf()))))
      return AmdSamplerLayout::Unknown;
    const D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();

    auto sampler = [&](UINT anisotropy, float minLod, float maxLod, SamplerWords& words) {
      D3D12_SAMPLER_DESC desc = {};
      desc.Filter = D3D12_FILTER_ANISOTROPIC;
      desc.AddressU = desc.AddressV = desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
      desc.MaxAnisotropy = anisotropy;
      desc.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      desc.MinLOD = minLod;
      desc.MaxLOD = maxLod;
      device->CreateSampler(&desc, handle);
      return readWords(handle, words);
    };

    // The ratio counts up in its field and nothing else moves.
    SamplerWords base = {};
    if (!sampler(1, 2.0f, 5.0f, base) || ((base.w[0] >> kRatioShift) & kRatioMask))
      return AmdSamplerLayout::Unknown;
    for (uint32_t ratio = 1; ratio <= 4; ratio++) {
      SamplerWords words = {}, expected = base;
      expected.w[0] |= ratio << kRatioShift;
      if (!sampler(1u << ratio, 2.0f, 5.0f, words) || std::memcmp(&words, &expected, sizeof(words)))
        return AmdSamplerLayout::Unknown;
    }
    if (base.w[0] & (kThresholdBits | kBiasBits))
      return AmdSamplerLayout::Unknown;

    // Where the most detailed and the coarsest mip are (8 bits of fraction)
    // tells the generations apart; the fields must be free.
    constexpr uint32_t kMinLod = 2u << 8, kMaxLod = 5u << 8;
    if (base.w[1] == (kMinLod | (kMaxLod << 13)))
      return (base.w[2] & kPerfMipLowBits) || (base.w[3] & kPerfMipHighBits)
        ? AmdSamplerLayout::Unknown : AmdSamplerLayout::Rdna4;
    if (base.w[1] == (kMinLod | (kMaxLod << 12)))
      return AmdSamplerLayout::Rdna;
    return AmdSamplerLayout::Unknown;
  }

  void setAmdFastAnisotropy(D3D12_CPU_DESCRIPTOR_HANDLE sampler, AmdSamplerLayout layout) {
    if (layout == AmdSamplerLayout::Unknown)
      return;
    auto* words = reinterpret_cast<uint32_t*>(sampler.ptr);
    const uint32_t ratio = (words[0] >> kRatioShift) & kRatioMask;
    if (!ratio)
      return;
    const uint32_t perfMip = ratio + 6;
    words[0] = (words[0] & ~(kThresholdBits | kBiasBits)) | ((ratio >> 1) << kThresholdShift) | (ratio << kBiasShift);
    if (layout == AmdSamplerLayout::Rdna4) {
      words[2] = (words[2] & ~kPerfMipLowBits) | (perfMip << kPerfMipLowShift);
      words[3] = (words[3] & ~kPerfMipHighBits) | (perfMip >> 2);
    } else {
      words[1] = (words[1] & ~kPerfMipBits) | (perfMip << kPerfMipShift);
    }
  }

}
#endif
