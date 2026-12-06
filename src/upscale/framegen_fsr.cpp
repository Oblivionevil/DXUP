// AMD FSR frame generation through the FidelityFX API (see framegen.h). The
// API headers (MIT) come from the FidelityFX SDK at build time; AMD's signed
// amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_framegeneration_dx12.dll
// load at run time.

#include "framegen.h"

#if defined(_WIN32) && defined(DXUP_HAVE_FFX)

#include <windows.h>

#include <ffx_api.h>
#include <ffx_upscale.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include "../util/util_types.h"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace dxup::framegen {

  namespace {

    class FsrFrameGeneration final : public FrameGeneration {
    public:
      ~FsrFrameGeneration() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_context && m_destroy)
          m_destroy(&m_context, nullptr);
        if (m_swapChainContext && m_destroy)
          m_destroy(&m_swapChainContext, nullptr);
        // The modules stay: the swap chain (released by its owner after
        // this) still runs FidelityFX's code.
      }

      bool load(const std::wstring& dir, std::string& error) {
        // The loader finds its providers among the loaded modules: the frame
        // generation provider loads from the runtime folder first.
        const std::wstring provider = dir + L"\\amd_fidelityfx_framegeneration_dx12.dll";
        if (!LoadLibraryExW(provider.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
          error = "amd_fidelityfx_framegeneration_dx12.dll not found";
          return false;
        }
        HMODULE loader = nullptr;
        for (const wchar_t* name : { L"\\amd_fidelityfx_loader_dx12.dll", L"\\amd_fidelityfx_dx12.dll" }) {
          const std::wstring path = dir + name;
          loader = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
          if (loader)
            break;
        }
        if (!loader) {
          error = "amd_fidelityfx_loader_dx12.dll not found";
          return false;
        }
        m_create = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(loader, "ffxCreateContext"));
        m_destroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(loader, "ffxDestroyContext"));
        m_configure = reinterpret_cast<PfnFfxConfigure>(GetProcAddress(loader, "ffxConfigure"));
        m_dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(loader, "ffxDispatch"));
        if (!m_create || !m_destroy || !m_configure || !m_dispatch) {
          error = "FidelityFX loader without its entry points";
          return false;
        }
        return true;
      }

      bool createSwapChain(IDXGIFactory* factory, ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1* desc,
                           DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** swapChain, std::string& error) {
        IDXGISwapChain4* created = nullptr;
        ffxCreateContextDescFrameGenerationSwapChainForHwndDX12 create = {};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_FOR_HWND_DX12;
        create.swapchain = &created;
        create.hwnd = window;
        create.desc = desc;
        create.fullscreenDesc = fullscreenDesc;
        create.dxgiFactory = factory;
        create.gameQueue = queue;
        ffxCreateContextDescFrameGenerationSwapChainVersionDX12 version = {};
        version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_DX12;
        version.version = FFX_FRAMEGENERATION_SWAPCHAIN_DX12_VERSION;
        create.header.pNext = &version.header;
        const ffxReturnCode_t result = m_create(&m_swapChainContext, &create.header, nullptr);
        if (result != FFX_API_RETURN_OK || !created) {
          error = "frame generation swap chain: error " + std::to_string(result);
          m_swapChainContext = nullptr;
          return false;
        }
        m_swapChain = created;
        m_displayWidth = desc->Width;
        m_displayHeight = desc->Height;
        m_format = desc->Format;
        *swapChain = created;   // the creation's reference goes to the caller
        return true;
      }

      void prepare(ID3D12Device* device, ID3D12GraphicsCommandList* list, const PrepareData& data) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_swapChain || !data.depth || !data.motion || !data.renderWidth || !data.renderHeight)
          return;
        // The display size and format follow the swap chain (ResizeBuffers).
        DXGI_SWAP_CHAIN_DESC1 desc = {};
        if (SUCCEEDED(m_swapChain->GetDesc1(&desc)) && desc.Width && desc.Height) {
          m_displayWidth = desc.Width;
          m_displayHeight = desc.Height;
          m_format = desc.Format;
        }
        const uint32_t flags = (data.depthInverted ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED : 0u)
          | (data.depthInfinite ? FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE : 0u)
          | (data.hdr ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE : 0u);
        const uint32_t maxWidth = (std::max)(data.renderWidth, m_displayWidth);
        const uint32_t maxHeight = (std::max)(data.renderHeight, m_displayHeight);
        if (m_failed && flags == m_flags && maxWidth == m_maxRenderWidth && maxHeight == m_maxRenderHeight
         && m_displayWidth == m_contextDisplayWidth && m_displayHeight == m_contextDisplayHeight)
          return;
        if (!m_context || flags != m_flags || maxWidth > m_maxRenderWidth || maxHeight > m_maxRenderHeight
         || m_displayWidth != m_contextDisplayWidth || m_displayHeight != m_contextDisplayHeight || m_format != m_contextFormat) {
          if (m_context) {
            // Generated frames still in flight use it.
            ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {};
            wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
            m_dispatch(&m_swapChainContext, &wait.header);
            m_callbackContext.store(nullptr, std::memory_order_release);
            m_destroy(&m_context, nullptr);
            m_context = nullptr;
          }
          m_flags = flags;
          m_maxRenderWidth = maxWidth;
          m_maxRenderHeight = maxHeight;
          m_contextDisplayWidth = m_displayWidth;
          m_contextDisplayHeight = m_displayHeight;
          m_contextFormat = m_format;
          ffxCreateContextDescFrameGeneration create = {};
          create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
          create.flags = flags;
          create.displaySize = { m_displayWidth, m_displayHeight };
          create.maxRenderSize = { maxWidth, maxHeight };
          create.backBufferFormat = ffxApiGetSurfaceFormatDX12(m_format);
          ffxCreateBackendDX12Desc backend = {};
          backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
          backend.device = device;
          ffxCreateContextDescFrameGenerationVersion version = {};
          version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
          version.version = FFX_FRAMEGENERATION_VERSION;
          // The picture without the interface comes in the back buffer's format.
          ffxCreateContextDescFrameGenerationHudless hudless = {};
          hudless.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS;
          hudless.hudlessBackBufferFormat = create.backBufferFormat;
          create.header.pNext = &backend.header;
          backend.header.pNext = &version.header;
          version.header.pNext = &hudless.header;
          const ffxReturnCode_t result = m_create(&m_context, &create.header, nullptr);
          if (result != FFX_API_RETURN_OK) {
            logMessage(LogLevel::Warn, "frame generation: context for %ux%u (render up to %ux%u, fmt %u) failed: error %u",
              m_displayWidth, m_displayHeight, maxWidth, maxHeight, static_cast<unsigned>(m_format), static_cast<unsigned>(result));
            m_context = nullptr;
            m_failed = true;
            return;
          }
          m_failed = false;
          m_callbackContext.store(m_context, std::memory_order_release);
          logMessage(LogLevel::Warn, "frame generation: FSR for %ux%u (render up to %ux%u, fmt %u, depth %s%s%s)",
            m_displayWidth, m_displayHeight, maxWidth, maxHeight, static_cast<unsigned>(m_format),
            data.depthInverted ? "inverted" : "standard", data.depthInfinite ? " infinite" : "", data.hdr ? ", HDR" : "");
        }
        ffxDispatchDescFrameGenerationPrepareV2 prepare = {};
        prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
        prepare.frameID = m_frameId;
        prepare.flags = 0;
        prepare.commandList = list;
        prepare.renderSize = { data.renderWidth, data.renderHeight };
        prepare.jitterOffset = { data.jitterX, data.jitterY };
        prepare.motionVectorScale = { 1.0f, 1.0f };
        prepare.frameTimeDelta = data.frameTimeMs;
        prepare.reset = data.reset;
        prepare.cameraNear = data.cameraNear;
        prepare.cameraFar = data.cameraFar;
        prepare.cameraFovAngleVertical = data.fovY;
        prepare.viewSpaceToMetersFactor = 1.0f;
        prepare.depth = ffxApiGetResourceDX12(data.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        prepare.motionVectors = ffxApiGetResourceDX12(data.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        // The camera's place and axes (when unknown: an upright camera at
        // the origin looking along +z).
        for (int i = 0; i < 3; i++) {
          prepare.cameraPosition[i] = data.cameraPosition[i];
          prepare.cameraUp[i] = data.cameraUp[i];
          prepare.cameraRight[i] = data.cameraRight[i];
          prepare.cameraForward[i] = data.cameraForward[i];
        }
        if (m_dispatch(&m_context, &prepare.header) == FFX_API_RETURN_OK)
          m_preparedFrame = m_frameId;
      }

      void beforePresent(bool enabled) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_context) {
          ffxConfigureDescFrameGeneration configure = {};
          configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
          configure.swapChain = m_swapChain;
          configure.presentCallback = nullptr;
          configure.frameGenerationCallback = &FsrFrameGeneration::generate;
          configure.frameGenerationCallbackUserContext = this;
          configure.frameGenerationEnabled = enabled && m_preparedFrame == m_frameId;
          configure.allowAsyncWorkloads = false;
          configure.HUDLessColor = m_hudless ? ffxApiGetResourceDX12(m_hudless, FFX_API_RESOURCE_STATE_COMPUTE_READ)
                                             : FfxApiResource {};
          configure.flags = 0;
          configure.onlyPresentGenerated = false;
          configure.generationRect = { 0, 0, int32_t(m_displayWidth), int32_t(m_displayHeight) };
          configure.frameID = m_frameId;
          if (m_configure(&m_context, &configure.header) == FFX_API_RETURN_OK && configure.frameGenerationEnabled)
            m_generated.fetch_add(1, std::memory_order_relaxed);
        }
        m_hudless = nullptr;
        m_frameId++;
      }

      void setHudless(ID3D12Resource* hudless) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_hudless = hudless;
      }

      uint64_t generatedFrames() const override {
        return m_generated.load(std::memory_order_relaxed);
      }

      void shutdown() override {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_context) {
          // The swap chain lets go of the context (no more generation
          // callbacks), the frames it still has go out, then it goes.
          ffxConfigureDescFrameGeneration configure = {};
          configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
          configure.swapChain = m_swapChain;
          configure.frameGenerationEnabled = false;
          configure.generationRect = { 0, 0, int32_t(m_displayWidth), int32_t(m_displayHeight) };
          configure.frameID = m_frameId++;
          m_configure(&m_context, &configure.header);
          ffxDispatchDescFrameGenerationSwapChainWaitForPresentsDX12 wait = {};
          wait.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WAIT_FOR_PRESENTS_DX12;
          m_dispatch(&m_swapChainContext, &wait.header);
          m_callbackContext.store(nullptr, std::memory_order_release);
          m_destroy(&m_context, nullptr);
          m_context = nullptr;
        }
        logMessage(LogLevel::Warn, "frame generation: %llu frames generated",
          static_cast<unsigned long long>(m_generated.load(std::memory_order_relaxed)));
        m_swapChain = nullptr;
      }

    private:
      // On the swap chain's thread: the generation itself.
      static ffxReturnCode_t generate(ffxDispatchDescFrameGeneration* params, void* user) {
        auto* self = static_cast<FsrFrameGeneration*>(user);
        ffxContext context = self->m_callbackContext.load(std::memory_order_acquire);
        if (!context)
          return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        return self->m_dispatch(&context, &params->header);
      }

      std::mutex             m_mutex;
      PfnFfxCreateContext    m_create = nullptr;
      PfnFfxDestroyContext   m_destroy = nullptr;
      PfnFfxConfigure        m_configure = nullptr;
      PfnFfxDispatch         m_dispatch = nullptr;
      ffxContext             m_swapChainContext = nullptr;
      ffxContext             m_context = nullptr;
      std::atomic<ffxContext> m_callbackContext{ nullptr };   // m_context for the swap chain's thread
      IDXGISwapChain4*       m_swapChain = nullptr;   // owned by the caller
      ID3D12Resource*        m_hudless = nullptr;     // this frame's, owned by the backend context
      uint32_t               m_displayWidth = 0, m_displayHeight = 0;
      DXGI_FORMAT            m_format = DXGI_FORMAT_UNKNOWN;
      uint32_t               m_contextDisplayWidth = 0, m_contextDisplayHeight = 0;
      DXGI_FORMAT            m_contextFormat = DXGI_FORMAT_UNKNOWN;
      uint32_t               m_flags = 0, m_maxRenderWidth = 0, m_maxRenderHeight = 0;
      bool                   m_failed = false;
      uint64_t               m_frameId = 1;
      uint64_t               m_preparedFrame = 0;
      std::atomic<uint64_t>  m_generated{ 0 };
    };

  }

  bool upscaleRenderSize(const std::wstring& runtimeDir, uint32_t quality, uint32_t width, uint32_t height,
                         uint32_t& renderWidth, uint32_t& renderHeight) {
    // The provider first (the loader finds it among the loaded modules).
    const std::wstring provider = runtimeDir + L"\\amd_fidelityfx_upscaler_dx12.dll";
    if (!LoadLibraryExW(provider.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
      return false;
    HMODULE loader = nullptr;
    for (const wchar_t* name : { L"\\amd_fidelityfx_loader_dx12.dll", L"\\amd_fidelityfx_dx12.dll" }) {
      const std::wstring path = runtimeDir + name;
      loader = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
      if (loader)
        break;
    }
    auto query = loader ? reinterpret_cast<PfnFfxQuery>(GetProcAddress(loader, "ffxQuery")) : nullptr;
    if (!query)
      return false;
    uint32_t outWidth = 0, outHeight = 0;
    ffxQueryDescUpscaleGetRenderResolutionFromQualityMode desc = {};
    desc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
    desc.displayWidth = width;
    desc.displayHeight = height;
    desc.qualityMode = quality;
    desc.pOutRenderWidth = &outWidth;
    desc.pOutRenderHeight = &outHeight;
    if (query(nullptr, &desc.header) != FFX_API_RETURN_OK || !outWidth || !outHeight || outWidth > width || outHeight > height)
      return false;
    renderWidth = outWidth;
    renderHeight = outHeight;
    return true;
  }

  std::shared_ptr<FrameGeneration> createSwapChain(const std::wstring& runtimeDir, IDXGIFactory* factory,
      ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1* desc,
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, IDXGISwapChain1** swapChain, std::string& error) {
    auto frameGeneration = std::make_shared<FsrFrameGeneration>();
    if (!frameGeneration->load(runtimeDir, error)
     || !frameGeneration->createSwapChain(factory, queue, window, desc, fullscreenDesc, swapChain, error))
      return nullptr;
    return frameGeneration;
  }

}

#elif defined(_WIN32)

namespace dxup::framegen {

  bool upscaleRenderSize(const std::wstring&, uint32_t, uint32_t, uint32_t, uint32_t&, uint32_t&) {
    return false;
  }

  std::shared_ptr<FrameGeneration> createSwapChain(const std::wstring&, IDXGIFactory*, ID3D12CommandQueue*, HWND,
      DXGI_SWAP_CHAIN_DESC1*, DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGISwapChain1**, std::string& error) {
    error = "built without the FidelityFX SDK";
    return nullptr;
  }

}

#endif
