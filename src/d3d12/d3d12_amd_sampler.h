#pragma once

#ifdef _WIN32
#include <d3d12.h>

#include <cstdint>

namespace dxup::d3d12 {

  // Anisotropic filtering as AMD's Direct3D 11 driver does it.
  //
  // Three fields of the hardware's sampler make anisotropic filtering take
  // fewer samples where they hardly show: the anisotropy below which it takes
  // fewer (ANISO_THRESHOLD), a bias of the ratio (ANISO_BIAS) and how narrow
  // the blend between two mips is (PERF_MIP). AMD's Direct3D 11 driver sets
  // them, as Mesa's drivers do; its Direct3D 12 driver leaves them 0 and D3D12
  // has no way to ask for them. Block compressed textures cost half with them
  // (Radeon RX 9070 XT, 16x), and the picture is the Direct3D 11 driver's to
  // the bit.
  //
  // The driver keeps the hardware's sampler as it is (SQ_IMG_SAMP, 16 bytes)
  // at the descriptor's CPU address, so the fields can be set after
  // CreateSampler. That layout is the driver's own business: it is used only
  // when samplers made for the purpose show it, field by field.
  enum class AmdSamplerLayout : uint32_t {
    Unknown,    // another driver, another layout, or something in between
    Rdna,       // up to RDNA 3: PERF_MIP in word 1 (from Mesa's register list, not tried here)
    Rdna4,
  };

  // Makes a few samplers and looks at their descriptors.
  AmdSamplerLayout detectAmdSamplerLayout(ID3D12Device* device);

  // Sets the fields for the anisotropy the sampler has; a sampler without
  // anisotropic filtering stays as it is.
  void setAmdFastAnisotropy(D3D12_CPU_DESCRIPTOR_HANDLE sampler, AmdSamplerLayout layout);

}
#endif
