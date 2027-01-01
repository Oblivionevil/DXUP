#pragma once

#ifdef _WIN32
#include <windows.h>
#include <dxgi1_6.h>

#include "../util/com_ptr.h"
#include "../util/util_config.h"
#include "../util/util_live.h"
#include "../util/util_types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cwchar>
#include <vector>

namespace dxup::d3d12 {

  // How an application's SDR picture goes into the real buffers
  // (D3D12BackendContext::convertImage).
  struct OutputEncoding {
    float gamma      = 0.0f;   // the picture's (0: the sRGB curve)
    float paperWhite = 0.0f;   // HDR10 output: nits of the picture's white, 0 for SDR output
    float peak       = 0.0f;   // and of its brightest highlights
    bool hdr() const { return paperWhite > 0.0f; }
  };

  // SDR pictures on a monitor that runs in HDR: shown with another gamma than
  // Windows' sRGB curve (dxgi.sdrGamma), or as HDR10 with brighter highlights
  // (dxgi.hdr). One per swap chain.
  class HdrOutput {
  public:
    // Whether DXUP draws the picture into the real buffers itself for it,
    // 10-bit ones also when the application's have 8 (decided when they are
    // made).
    static bool wanted() {
      const UserOverrides& overrides = UserOverrides::get();
      return overrides.sdrGamma > 0.0f || overrides.hdr;
    }

    // Now and then, on the application's thread: whether the window's monitor
    // runs in HDR, and how bright. An output's color space is the one of when
    // its factory was made: a new factory when the displays changed.
    void note(HWND window) {
      if (!wanted() || !window)
        return;
      if (m_factory && !m_factory->IsCurrent()) {
        m_factory = nullptr;
        m_monitor = nullptr;
      }
      if (!m_factory) {
        wchar_t path[MAX_PATH] = {};
        if (GetSystemDirectoryW(path, MAX_PATH) && wcscat_s(path, L"\\dxgi.dll") == 0) {
          using CreateFactory1 = HRESULT (WINAPI*)(REFIID, void**);
          HMODULE dxgi = GetModuleHandleW(path);
          if (auto create = dxgi ? reinterpret_cast<CreateFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr)
            create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(m_factory.GetAddressOf()));
        }
        if (!m_factory)
          return;
      }
      const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
      if (monitor == m_monitor)
        return;
      // Tests take any monitor as one in HDR, of 200 and 1000 nits.
      static const bool forced = GetEnvironmentVariableA("DXUP_TEST_FORCE_HDR", nullptr, 0) != 0;
      bool hdr = forced;
      float peak = 1000.0f, white = 200.0f;
      ComPtr<IDXGIAdapter1> adapter;
      for (UINT a = 0; !forced && m_factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf()) == S_OK; a++) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf()) == S_OK; o++) {
          ComPtr<IDXGIOutput6> output6;
          DXGI_OUTPUT_DESC1 desc = {};
          if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc)) || desc.Monitor != monitor)
            continue;
          hdr = desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
          if (desc.MaxLuminance >= 400.0f)
            peak = (std::min)(desc.MaxLuminance, 10000.0f);
          white = sdrWhite(monitor);
        }
      }
      m_monitor = monitor;
      m_peak.store(peak, std::memory_order_relaxed);
      m_white.store(white, std::memory_order_relaxed);
      m_hdr.store(hdr, std::memory_order_release);
      logMessage(LogLevel::Warn, "HDR output: the monitor runs in %s (SDR white %.0f nits, peak %.0f); dxgi.sdrGamma %.2f, dxgi.hdr %d",
        hdr ? "HDR" : "SDR", double(white), double(peak), double(UserOverrides::get().sdrGamma), UserOverrides::get().hdr ? 1 : 0);
    }

    // The application set the real chain's color space, with no present
    // under way: one of its own HDR stays as it is from now on.
    void applicationSpace(DXGI_COLOR_SPACE_TYPE space) {
      m_appSpace.store(space, std::memory_order_relaxed);
      m_applied = 0;
    }

    // How the next frame is drawn (any thread).
    OutputEncoding encoding() const {
      OutputEncoding encoding;
      // An SDR monitor shows it as it is; the application's HDR is its own.
      if (!m_hdr.load(std::memory_order_acquire)
       || m_appSpace.load(std::memory_order_relaxed) != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709)
        return encoding;
      const UserOverrides& overrides = UserOverrides::get();
      encoding.gamma = overrides.sdrGamma;
      if (liveInt(LiveSetting::Hdr, overrides.hdr ? 1 : 0)) {
        const float white = liveFloat(LiveSetting::HdrPaperWhite, overrides.hdrPaperWhite);
        const float peak = liveFloat(LiveSetting::HdrPeak, overrides.hdrPeak);
        encoding.paperWhite = white > 0.0f ? white : m_white.load(std::memory_order_relaxed);
        // (White text is as bright as a highlight: not the monitor's all.)
        encoding.peak = (std::max)(encoding.paperWhite,
          peak > 0.0f ? peak : (std::min)(m_peak.load(std::memory_order_relaxed), 2.5f * encoding.paperWhite));
      }
      return encoding;
    }

    // Whether the application's pictures go out as HDR10 (its own calls for
    // the color space and metadata are not for the real buffers then).
    bool hdrNow() const { return encoding().hdr(); }

    // Right before the real Present of a frame drawn so, on its thread.
    void applyColorSpace(IDXGISwapChain3* chain, const OutputEncoding& encoding) {
      const int space10 = encoding.hdr() ? 1 : 0;
      if (space10 == m_applied && (!space10 || (encoding.peak == m_appliedPeak && encoding.paperWhite == m_appliedWhite)))
        return;
      const DXGI_COLOR_SPACE_TYPE space = encoding.hdr() ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
        : m_appSpace.load(std::memory_order_relaxed);
      const HRESULT hr = chain->SetColorSpace1(space);
      ComPtr<IDXGISwapChain4> chain4;
      if (SUCCEEDED(hr) && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(chain4.GetAddressOf())))) {
        // BT.2020 primaries, D65, in steps of 0.00002; luminance in 0.0001
        // nits (the least) and nits.
        DXGI_HDR_METADATA_HDR10 data = {};
        data.RedPrimary[0] = 35400;   data.RedPrimary[1] = 14600;
        data.GreenPrimary[0] = 8500;  data.GreenPrimary[1] = 39850;
        data.BluePrimary[0] = 6550;   data.BluePrimary[1] = 2300;
        data.WhitePoint[0] = 15635;   data.WhitePoint[1] = 16450;
        data.MaxMasteringLuminance = UINT(encoding.peak);
        data.MinMasteringLuminance = 1;
        data.MaxContentLightLevel = UINT16((std::min)(encoding.peak, 10000.0f));
        data.MaxFrameAverageLightLevel = UINT16((std::min)(encoding.paperWhite, 10000.0f));
        if (encoding.hdr())
          chain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(data), &data);
        else
          chain4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
      }
      if (space10 != m_applied || FAILED(hr))
        logMessage(LogLevel::Warn, "HDR output: %s (white %.0f, peak %.0f nits), hr=0x%08x",
          encoding.hdr() ? "HDR10" : "SDR", double(encoding.paperWhite), double(encoding.peak), static_cast<unsigned>(hr));
      m_applied = space10;
      m_appliedPeak = encoding.peak;
      m_appliedWhite = encoding.paperWhite;
    }

    // The real buffers are new: what was set for them is set again.
    void buffersChanged() {
      if (m_applied)
        m_applied = -1;
    }

    // A color of the interface (sRGB, 0-255) in a 10-bit buffer with this
    // encoding: PQ at the paper white with HDR10 (DXUP's menu and displays).
    static uint32_t overlayTexel(const OutputEncoding& encoding, uint32_t r, uint32_t g, uint32_t b) {
      const auto code = [&](float value) { return uint32_t((std::min)((std::max)(value, 0.0f), 1.0f) * 1023.0f + 0.5f); };
      if (!encoding.hdr())
        return code(float(r) / 255.0f) | (code(float(g) / 255.0f) << 10) | (code(float(b) / 255.0f) << 20) | (3u << 30);
      const auto linear = [](uint32_t c) {
        const float v = float(c) / 255.0f;
        return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
      };
      const auto pq = [](float nits) {
        const float p = std::pow((std::max)(nits, 0.0f) / 10000.0f, 0.1593017578125f);
        return std::pow((0.8359375f + 18.8515625f * p) / (1.0f + 18.6875f * p), 78.84375f);
      };
      const float l[3] = { linear(r) * encoding.paperWhite, linear(g) * encoding.paperWhite, linear(b) * encoding.paperWhite };
      return code(pq(0.627403896f * l[0] + 0.329283038f * l[1] + 0.043313066f * l[2]))
        | (code(pq(0.069097289f * l[0] + 0.919540395f * l[1] + 0.011362316f * l[2])) << 10)
        | (code(pq(0.016391439f * l[0] + 0.088013308f * l[1] + 0.895595253f * l[2])) << 20) | (3u << 30);
    }

  private:
    // Windows' SDR brightness of the monitor (Settings > Display > HDR), nits.
    static float sdrWhite(HMONITOR monitor) {
      MONITORINFOEXW info = {};
      info.cbSize = sizeof(info);
      UINT32 pathCount = 0, modeCount = 0;
      if (!GetMonitorInfoW(monitor, &info) || GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
        return 200.0f;
      std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
      std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
      if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
        return 200.0f;
      for (UINT32 i = 0; i < pathCount; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
        source.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id };
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0)
          continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white = {};
        white.header = { DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL, sizeof(white), paths[i].targetInfo.adapterId, paths[i].targetInfo.id };
        if (DisplayConfigGetDeviceInfo(&white.header) == ERROR_SUCCESS && white.SDRWhiteLevel)
          return (std::min)((std::max)(float(white.SDRWhiteLevel) * 80.0f / 1000.0f, 80.0f), 500.0f);
      }
      return 200.0f;
    }

    ComPtr<IDXGIFactory1> m_factory;
    HMONITOR              m_monitor = nullptr;
    std::atomic<bool>     m_hdr{ false };
    std::atomic<float>    m_white{ 200.0f };
    std::atomic<float>    m_peak{ 1000.0f };
    std::atomic<DXGI_COLOR_SPACE_TYPE> m_appSpace{ DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 };
    // The presenting thread's.
    int                   m_applied = 0;   // 0 the application's (SDR as a swap chain starts), 1 HDR10, -1 not known
    float                 m_appliedPeak = 0.0f, m_appliedWhite = 0.0f;
  };

}
#endif
