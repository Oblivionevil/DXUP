#include "framegen.h"

#ifdef _WIN32

#include "../util/util_types.h"
#include "../util/com_ptr.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#ifdef DXUP_HAVE_STREAMLINE

// NVIDIA Streamline 2 (MIT license, github.com/NVIDIA-RTX/Streamline): its
// headers only, everything else from the DLLs at run time.
#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_dlss_g.h>
#include <sl_helpers.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

namespace dxup::framegen {

  namespace {

    // (Any fixed one: NVIDIA's override settings in its app go by it.)
    constexpr char kProjectId[] = "7b0f2f5c-3c1e-4a8e-9d5d-5f1f7a2e6c11";

    void logStreamline(sl::LogType type, const char* message) {
      // (Streamline's own account of itself: DXUP_STREAMLINE_LOG.)
      static const bool all = GetEnvironmentVariableA("DXUP_STREAMLINE_LOG", nullptr, 0) != 0;
      if ((type == sl::LogType::eInfo && !all) || !message)
        return;
      // (Its own lines end in one or two line breaks.)
      std::string text(message);
      while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
      static std::atomic<uint32_t> count{ 0 };
      if (count.fetch_add(1) < 60 || all)
        logMessage(type == sl::LogType::eError || all ? LogLevel::Warn : LogLevel::Info, "Streamline: %s", text.c_str());
    }

    // The library, once per process, for its first device.
    class Streamline {
    public:
      PFun_slInit*                init = nullptr;
      PFun_slIsFeatureSupported*  isFeatureSupported = nullptr;
      PFun_slSetD3DDevice*        setDevice = nullptr;
      PFun_slUpgradeInterface*    upgradeInterface = nullptr;
      PFun_slGetFeatureFunction*  getFeatureFunction = nullptr;
      PFun_slGetNewFrameToken*    getNewFrameToken = nullptr;
      PFun_slSetConstants*        setConstants = nullptr;
      PFun_slSetTagForFrame*      setTagForFrame = nullptr;
      PFun_slDLSSGSetOptions*     setOptions = nullptr;
      PFun_slDLSSGGetState*       getState = nullptr;
      PFun_slReflexSetOptions*    reflexSetOptions = nullptr;
      PFun_slReflexSleep*         reflexSleep = nullptr;
      PFun_slPCLSetMarker*        pclSetMarker = nullptr;

      static Streamline& get() {
        static Streamline* streamline = new Streamline;   // never taken down: its DLLs hook the process's exit themselves
        return *streamline;
      }

      bool start(const std::wstring& dir, ID3D12Device* device, std::string& error) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_device) {
          error = m_error;
          if (m_error.empty() && m_device != device)
            error = "Streamline runs for another device";
          return error.empty();
        }
        m_error = load(dir, device);
        m_device = device;
        error = m_error;
        return error.empty();
      }

      sl::FrameToken* token(uint64_t frame) {
        sl::FrameToken* token = nullptr;
        const uint32_t index = uint32_t(frame);
        return getNewFrameToken(token, &index) == sl::Result::eOk ? token : nullptr;
      }

    private:
      std::string load(const std::wstring& dir, ID3D12Device* device) {
        if (GetModuleHandleW(L"sl.interposer.dll"))
          return "the game uses NVIDIA Streamline itself";
        const std::wstring path = dir + L"\\sl.interposer.dll";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
          return "sl.interposer.dll not found";
        for (const wchar_t* name : { L"sl.common.dll", L"sl.dlss_g.dll", L"sl.reflex.dll", L"sl.pcl.dll", L"nvngx_dlssg.dll" }) {
          if (GetFileAttributesW((dir + L"\\" + name).c_str()) == INVALID_FILE_ATTRIBUTES)
            return "its DLLs not found";
        }
        HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module)
          return "sl.interposer.dll could not be loaded (" + std::to_string(GetLastError()) + ")";
        const auto function = [&](auto*& pointer, const char* name) {
          pointer = reinterpret_cast<std::remove_reference_t<decltype(pointer)>>(GetProcAddress(module, name));
          return pointer != nullptr;
        };
        if (!function(init, "slInit") || !function(isFeatureSupported, "slIsFeatureSupported") || !function(setDevice, "slSetD3DDevice")
         || !function(upgradeInterface, "slUpgradeInterface") || !function(getFeatureFunction, "slGetFeatureFunction")
         || !function(getNewFrameToken, "slGetNewFrameToken") || !function(setConstants, "slSetConstants")
         || !function(setTagForFrame, "slSetTagForFrame"))
          return "sl.interposer.dll is of another version";

        // No plugins from elsewhere, no updates over the air.
        sl::Preferences preferences;
        const wchar_t* paths[] = { dir.c_str() };
        preferences.pathsToPlugins = paths;
        preferences.numPathsToPlugins = 1;
        preferences.logMessageCallback = logStreamline;
        preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking
          | sl::PreferenceFlags::eUseDXGIFactoryProxy | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        const sl::Feature features[] = { sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
        preferences.featuresToLoad = features;
        preferences.numFeaturesToLoad = 3;
        preferences.engine = sl::EngineType::eCustom;
        preferences.engineVersion = "1.0";
        preferences.projectId = kProjectId;
        preferences.renderAPI = sl::RenderAPI::eD3D12;
        if (const sl::Result result = init(preferences, sl::kSDKVersion); result != sl::Result::eOk)
          return std::string("slInit: ") + sl::getResultAsStr(result);
        if (const sl::Result result = setDevice(device); result != sl::Result::eOk)
          return std::string("slSetD3DDevice: ") + sl::getResultAsStr(result);
        LUID luid = device->GetAdapterLuid();
        sl::AdapterInfo adapter;
        adapter.deviceLUID = reinterpret_cast<uint8_t*>(&luid);
        adapter.deviceLUIDSizeInBytes = sizeof(luid);
        if (const sl::Result result = isFeatureSupported(sl::kFeatureDLSS_G, adapter); result != sl::Result::eOk) {
          return result == sl::Result::eErrorOSDisabledHWS
            ? "Windows' hardware-accelerated GPU scheduling is off (Settings, System, Display, Graphics)"
            : std::string("DLSS frame generation: ") + sl::getResultAsStr(result);
        }
        const auto feature = [&](auto*& pointer, sl::Feature of, const char* name) {
          void* address = nullptr;
          if (getFeatureFunction(of, name, address) != sl::Result::eOk || !address)
            return false;
          pointer = reinterpret_cast<std::remove_reference_t<decltype(pointer)>>(address);
          return true;
        };
        if (!feature(setOptions, sl::kFeatureDLSS_G, "slDLSSGSetOptions") || !feature(getState, sl::kFeatureDLSS_G, "slDLSSGGetState")
         || !feature(reflexSetOptions, sl::kFeatureReflex, "slReflexSetOptions") || !feature(reflexSleep, sl::kFeatureReflex, "slReflexSleep")
         || !feature(pclSetMarker, sl::kFeaturePCL, "slPCLSetMarker"))
          return "a Streamline plugin is missing";
        return {};
      }

      std::mutex    m_mutex;
      ID3D12Device* m_device = nullptr;
      std::string   m_error;
    };

    // DLSS frame generation asks for NVIDIA Reflex, through Streamline.
    class StreamlineReflex final : public d3d12::Reflex {
    public:
      explicit StreamlineReflex(bool boost) : m_boost(boost) { setMode(0.0); }

      void sleep(double framesPerSecond, uint64_t frame) override {
        if (framesPerSecond != m_framesPerSecond)
          setMode(framesPerSecond);
        if (sl::FrameToken* token = Streamline::get().token(frame))
          Streamline::get().reflexSleep(*token);
      }

      void marker(Marker type, uint64_t frame) override {
        if (sl::FrameToken* token = Streamline::get().token(frame))
          Streamline::get().pclSetMarker(sl::PCLMarker(uint32_t(type)), *token);
      }

    private:
      void setMode(double framesPerSecond) {
        sl::ReflexOptions options;
        options.mode = m_boost ? sl::ReflexMode::eLowLatencyWithBoost : sl::ReflexMode::eLowLatency;
        options.frameLimitUs = framesPerSecond > 0.0 ? uint32_t(1000000.0 / framesPerSecond) : 0u;
        options.useMarkersToOptimize = true;
        Streamline::get().reflexSetOptions(options);
        m_framesPerSecond = framesPerSecond;
      }

      const bool m_boost;
      double     m_framesPerSecond = 0.0;
    };

    bool invert(const float in[16], float out[16]) {
      double a[4][8] = {};
      for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++)
          a[r][c] = in[r * 4 + c];
        a[r][4 + r] = 1.0;
      }
      for (int c = 0; c < 4; c++) {
        int pivot = c;
        for (int r = c + 1; r < 4; r++)
          pivot = std::fabs(a[r][c]) > std::fabs(a[pivot][c]) ? r : pivot;
        if (std::fabs(a[pivot][c]) < 1e-20)
          return false;
        std::swap(a[pivot], a[c]);
        const double scale = 1.0 / a[c][c];
        for (double& value : a[c])
          value *= scale;
        for (int r = 0; r < 4; r++) {
          const double factor = r == c ? 0.0 : a[r][c];
          for (int k = 0; factor != 0.0 && k < 8; k++)
            a[r][k] -= factor * a[c][k];
        }
      }
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
          out[r * 4 + c] = float(a[r][4 + c]);
      return true;
    }

    sl::float4x4 matrix(const float m[16]) {
      sl::float4x4 out;
      for (int r = 0; r < 4; r++)
        out.setRow(r, sl::float4(m[r * 4], m[r * 4 + 1], m[r * 4 + 2], m[r * 4 + 3]));
      return out;
    }

    class DlssFrameGeneration final : public FrameGeneration {
    public:
      DlssFrameGeneration(uint32_t frames, bool boost) : m_frames(frames), m_reflex(std::make_shared<StreamlineReflex>(boost)) { }

      void prepare(ID3D12Device*, ID3D12GraphicsCommandList* list, const PrepareData& data) override {
        Streamline& streamline = Streamline::get();
        sl::FrameToken* token = m_reflex->submitFrame() ? streamline.token(m_reflex->submitFrame()) : nullptr;
        if (!token || !data.renderWidth || !data.renderHeight)
          return;
        sl::Constants constants;
        const float aspect = float(data.renderWidth) / float(data.renderHeight);
        const float fov = data.fovY > 0.01f ? data.fovY : 1.0f;
        const float znear = (std::max)(data.cameraNear, 1e-4f);
        const float zfar = (std::max)(data.cameraFar, znear * 1.01f);
        const float focal = 1.0f / std::tan(fov * 0.5f);
        float projection[16] = {};
        projection[0] = focal / aspect;
        projection[5] = focal;
        projection[11] = 1.0f;
        if (data.depthInfinite) {
          projection[10] = data.depthInverted ? 0.0f : 1.0f;
          projection[14] = data.depthInverted ? znear : -znear;
        } else {
          projection[10] = data.depthInverted ? -znear / (zfar - znear) : zfar / (zfar - znear);
          projection[14] = (data.depthInverted ? 1.0f : -1.0f) * znear * zfar / (zfar - znear);
        }
        float inverse[16] = {}, previous[16] = {}, next[16] = {};
        invert(projection, inverse);
        for (int i = 0; i < 16; i++)
          previous[i] = next[i] = i % 5 ? 0.0f : 1.0f;
        if (data.clipKnown && invert(data.clipToPrevClip, next))
          std::memcpy(previous, data.clipToPrevClip, sizeof(previous));
        constants.cameraViewToClip = matrix(projection);
        constants.clipToCameraView = matrix(inverse);
        constants.clipToPrevClip = matrix(previous);
        constants.prevClipToClip = matrix(next);
        constants.jitterOffset = { data.jitterX, data.jitterY };
        constants.mvecScale = { 1.0f / float(data.renderWidth), 1.0f / float(data.renderHeight) };
        constants.cameraPinholeOffset = { 0.0f, 0.0f };
        constants.cameraPos = { data.cameraPosition[0], data.cameraPosition[1], data.cameraPosition[2] };
        constants.cameraUp = { data.cameraUp[0], data.cameraUp[1], data.cameraUp[2] };
        constants.cameraRight = { data.cameraRight[0], data.cameraRight[1], data.cameraRight[2] };
        constants.cameraFwd = { data.cameraForward[0], data.cameraForward[1], data.cameraForward[2] };
        constants.cameraNear = znear;
        constants.cameraFar = zfar;
        constants.cameraFOV = fov;
        constants.cameraAspectRatio = aspect;
        constants.depthInverted = data.depthInverted ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        constants.cameraMotionIncluded = sl::Boolean::eTrue;
        constants.motionVectors3D = sl::Boolean::eFalse;
        constants.reset = data.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
        if (!ok("slSetConstants", streamline.setConstants(constants, *token, m_viewport)))
          return;
        // Both go back to unordered access after the upscaler, and stay so
        // until Present.
        sl::Resource depth(sl::ResourceType::eTex2d, data.depth, uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        sl::Resource motion(sl::ResourceType::eTex2d, data.motion, uint32_t(D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        const sl::Extent extent{ 0, 0, data.renderWidth, data.renderHeight };
        const sl::ResourceTag tags[] = {
          sl::ResourceTag(&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent),
          sl::ResourceTag(&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent) };
        m_prepared = ok("slSetTagForFrame", streamline.setTagForFrame(*token, m_viewport, tags, 2, list));
      }

      void setHudless(ID3D12Resource* hudless) override { m_hudless = hudless; }

      void beforePresent(bool enabled) override {
        Streamline& streamline = Streamline::get();
        sl::FrameToken* token = m_reflex->submitFrame() ? streamline.token(m_reflex->submitFrame()) : nullptr;
        const bool on = m_prepared && enabled && token;
        if (on) {
          sl::Resource hudless(sl::ResourceType::eTex2d, m_hudless, uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
          const sl::ResourceTag tag(m_hudless ? &hudless : nullptr, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent);
          ok("slSetTagForFrame", streamline.setTagForFrame(*token, m_viewport, &tag, 1, nullptr));
        }
        setOptions(on);
        m_prepared = false;
        m_hudless = nullptr;
      }

      void afterPresent() override {
        if (!m_on)
          return;
        sl::DLSSGState state;
        if (Streamline::get().getState(m_viewport, state, nullptr) != sl::Result::eOk)
          return;
        static const bool all = GetEnvironmentVariableA("DXUP_STREAMLINE_LOG", nullptr, 0) != 0;
        if (all && m_asked++ < 400 && m_asked % 20 == 0)
          logMessage(LogLevel::Warn, "frame generation: %u frames presented, status 0x%x, at least %u pixels", state.numFramesActuallyPresented,
            uint32_t(state.status), state.minWidthOrHeight);
        if (state.numFramesActuallyPresented > 1)
          m_generated += state.numFramesActuallyPresented - 1;
        if (state.numFramesToGenerateMax && state.numFramesToGenerateMax != m_most) {
          m_most = state.numFramesToGenerateMax;
          m_dynamic = state.bIsDynamicMFGSupported == sl::Boolean::eTrue;
          logMessage(LogLevel::Warn, "frame generation: DLSS shows up to %u frames for each one drawn here%s", m_most + 1,
            m_dynamic ? ", or as many as the display takes" : "");
        }
        if (state.status != sl::DLSSGStatus::eOk && uint32_t(state.status) != m_status) {
          m_status = uint32_t(state.status);
          logMessage(LogLevel::Warn, "frame generation: DLSS generates nothing now (status 0x%x%s%s%s%s%s)", m_status,
            m_status & 1 ? ", the picture is too small" : "", m_status & 2 ? ", Reflex not seen" : "", m_status & 4 ? ", the HDR format" : "",
            m_status & 8 ? ", the camera's constants" : "", m_status & 16 ? ", the back buffer index not asked for" : "");
        }
      }

      void beforeResize() override { setOptions(false); }
      std::shared_ptr<d3d12::Reflex> reflex() override { return m_reflex; }
      bool ownsLatencyWaitable() const override { return true; }
      uint64_t generatedFrames() const override { return m_generated; }

      void shutdown() override {
        setOptions(false);
        logMessage(LogLevel::Warn, "frame generation: %llu frames generated", static_cast<unsigned long long>(m_generated.load()));
      }

    private:
      bool ok(const char* call, sl::Result result) {
        if (result == sl::Result::eOk)
          return true;
        if (m_failures++ < 8)
          logMessage(LogLevel::Warn, "frame generation: %s: %s", call, sl::getResultAsStr(result));
        return false;
      }

      // Taken by the next Present on this thread.
      void setOptions(bool on) {
        uint32_t generate = m_frames ? m_frames - 1 : 1;
        if (m_most)
          generate = (std::min)(generate, m_most);
        const sl::DLSSGMode mode = !on ? sl::DLSSGMode::eOff : m_frames ? sl::DLSSGMode::eOn : m_dynamic ? sl::DLSSGMode::eDynamic : sl::DLSSGMode::eAuto;
        if (m_told && on == m_on && mode == m_mode && generate == m_generate)
          return;
        sl::DLSSGOptions options;
        options.mode = mode;
        options.numFramesToGenerate = generate;
        options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
        ok("slDLSSGSetOptions", Streamline::get().setOptions(m_viewport, options));
        m_told = true;
        m_on = on;
        m_mode = mode;
        m_generate = generate;
      }

      const sl::ViewportHandle           m_viewport{ 0u };
      const uint32_t                     m_frames;
      std::shared_ptr<StreamlineReflex>  m_reflex;
      ID3D12Resource*                    m_hudless = nullptr;
      bool                               m_prepared = false, m_on = false, m_told = false, m_dynamic = false;
      sl::DLSSGMode                      m_mode = sl::DLSSGMode::eOff;
      uint32_t                           m_generate = 1, m_most = 0, m_status = 0, m_failures = 0, m_asked = 0;
      std::atomic<uint64_t>              m_generated{ 0 };
    };

  }

  std::shared_ptr<FrameGeneration> createDlssSwapChain(const std::wstring& runtimeDir, IDXGIFactory* factory,
      ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1* desc,
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreenDesc, uint32_t frames, bool boost, IDXGISwapChain1** swapChain, std::string& error) {
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf())))) {
      error = "no device";
      return nullptr;
    }
    Streamline& streamline = Streamline::get();
    if (!streamline.start(runtimeDir, device.Get(), error))
      return nullptr;
    // Streamline's stand-in for the factory makes its swap chain. (It and the
    // reference it takes stay: one per swap chain.)
    IDXGIFactory* proxy = factory;
    proxy->AddRef();
    if (const sl::Result result = streamline.upgradeInterface(reinterpret_cast<void**>(&proxy)); result != sl::Result::eOk || !proxy) {
      error = std::string("slUpgradeInterface: ") + sl::getResultAsStr(result);
      return nullptr;
    }
    ComPtr<IDXGIFactory2> factory2;
    HRESULT hr = proxy->QueryInterface(IID_PPV_ARGS(factory2.GetAddressOf()));
    // The pacing of the presents is Streamline's, its frame latency object too.
    desc->Flags &= ~UINT(DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
    if (SUCCEEDED(hr))
      hr = factory2->CreateSwapChainForHwnd(queue, window, desc, fullscreenDesc, nullptr, swapChain);
    if (FAILED(hr)) {
      char text[64];
      std::snprintf(text, sizeof(text), "Streamline's swap chain: 0x%08x", unsigned(hr));
      error = text;
      return nullptr;
    }
    return std::make_shared<DlssFrameGeneration>(frames, boost);
  }

}

#else

namespace dxup::framegen {
  std::shared_ptr<FrameGeneration> createDlssSwapChain(const std::wstring&, IDXGIFactory*, ID3D12CommandQueue*, HWND, DXGI_SWAP_CHAIN_DESC1*,
      DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, uint32_t, bool, IDXGISwapChain1**, std::string& error) {
    error = "DLSS frame generation is not in this build";
    return nullptr;
  }
}

#endif
#endif
