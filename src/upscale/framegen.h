#pragma once

#ifdef _WIN32

#include <d3d12.h>
#include <dxgi1_4.h>

#include "../d3d12/d3d12_reflex.h"

#include <memory>
#include <string>

namespace dxup::framegen {

  // dxgi.frameGeneration = fsr: AMD FSR frame generation through the
  // FidelityFX API, as a Direct3D 12 game uses it. The swap chain's real
  // buffers come from FidelityFX's frame generation swap chain, and every
  // frame the upscaler ran for hands its inputs (depth, motion vectors,
  // jitter, camera) to it; the frames between are generated at Present. With
  // OptiScaler loaded (util_optiscaler.h) the calls go to its FidelityFX DLLs,
  // which it hooks: it takes them as a game's FSR frame generation and can
  // put its own (FSR4 frame generation, XeFG) in their place.
  //
  // The object is made by the DLL that creates the swap chain (dxgi.dll) and
  // used through its virtual functions by the backend context (d3d11.dll's
  // upscaler code too): one copy of the FidelityFX state.

  // The inputs of one frame, at render resolution, in
  // NON_PIXEL_SHADER_RESOURCE (FidelityFX's compute read).
  struct PrepareData {
    ID3D12Resource* depth  = nullptr;   // R32_FLOAT device depth
    ID3D12Resource* motion = nullptr;   // R16G16_FLOAT, pixels from this frame to the previous one
    uint32_t renderWidth  = 0;
    uint32_t renderHeight = 0;
    float jitterX = 0.0f;               // render pixels
    float jitterY = 0.0f;
    float frameTimeMs = 16.7f;
    float cameraNear = 10.0f;
    float cameraFar  = 100000.0f;
    float fovY       = 1.0f;
    // The camera's place and axes in world space (cameraKnown).
    bool  cameraKnown = false;
    float cameraPosition[3] = {};
    float cameraUp[3] = { 0.0f, 1.0f, 0.0f };
    float cameraRight[3] = { 1.0f, 0.0f, 0.0f };
    float cameraForward[3] = { 0.0f, 0.0f, 1.0f };
    bool  depthInverted = true;
    bool  depthInfinite = true;
    bool  hdr   = false;
    bool  reset = false;
    // Clip space of this frame to that of the one before (row vectors times
    // rows), without jitter (clipKnown).
    bool  clipKnown = false;
    float clipToPrevClip[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
  };

  class FrameGeneration {
  public:
    virtual ~FrameGeneration() = default;
    // On the thread that records: the inputs of the frame Present shows
    // next, recorded into the list (FidelityFX's prepare pass). The list's
    // descriptor heaps, root signature and pipeline state are FidelityFX's
    // afterwards.
    virtual void prepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const PrepareData& data) = 0;
    // The frame's picture without the interface, at the swap chain's size
    // and format, in NON_PIXEL_SHADER_RESOURCE (null: none): FidelityFX takes
    // the interface out of the generated frames and puts it on top. For the
    // next beforePresent; the resource stays unchanged until the frame after.
    virtual void setHudless(ID3D12Resource* hudless) = 0;
    // Right before the swap chain's Present: the frame's settings (frames
    // are generated when it was prepared), then the next frame.
    // enabled: frames are generated (DXUP's in-game menu turns it off and
    // on again).
    virtual void beforePresent(bool enabled = true) = 0;
    // Right after it.
    virtual void afterPresent() { }
    // Before the swap chain's buffers or full screen state change.
    virtual void beforeResize() { }
    // What holds the application's frames back with it (DLSS needs NVIDIA
    // Reflex); null: as without.
    virtual std::shared_ptr<d3d12::Reflex> reflex() { return nullptr; }
    // Whether DXUP may wait on the swap chain's frame latency object.
    virtual bool ownsLatencyWaitable() const { return false; }
    // Frames generated so far (the log, tests).
    virtual uint64_t generatedFrames() const = 0;
    // Before the swap chain goes: generated frames in flight finish and the
    // frame generation context goes (the swap chain context with the object).
    virtual void shutdown() = 0;
  };

  // d3d11.upscalerQuality: the render size FidelityFX gives for the
  // quality mode (1-4) and the display size, asked without a context as a
  // game asks before it renders (OptiScaler answers with its own ratio when
  // its DLLs are the ones in runtimeDir). False when the runtime is missing:
  // the caller takes FidelityFX's own ratios.
  bool upscaleRenderSize(const std::wstring& runtimeDir, uint32_t quality, uint32_t width, uint32_t height,
                         uint32_t& renderWidth, uint32_t& renderHeight);

  // The real swap chain through FidelityFX frame generation, for the
  // command queue; the factory is the one FidelityFX makes the plain swap
  // chain with. Null (and *swapChain untouched) when the runtime is missing
  // or creation failed: the caller makes a plain swap chain. runtimeDir is
  // the folder with amd_fidelityfx_framegeneration_dx12.dll and the loader.
  std::shared_ptr<FrameGeneration> createSwapChain(const std::wstring& runtimeDir, IDXGIFactory* factory,
    ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1* desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** swapChain, std::string& error);

  // The same through NVIDIA's Streamline (dxgi.frameGeneration = dlss), from
  // sl.interposer.dll, its plugins and nvngx_dlssg.dll in runtimeDir. frames:
  // shown for each one drawn (2-6, 0 as many as the display takes). The swap
  // chain's desc loses its frame latency object.
  std::shared_ptr<FrameGeneration> createDlssSwapChain(const std::wstring& runtimeDir, IDXGIFactory* factory,
    ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1* desc,
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, uint32_t frames, bool boost, IDXGISwapChain1** swapChain, std::string& error);

}

#endif
