#include "util_vblank.h"

#include <mutex>
#include <unordered_map>

namespace dxup::vblank {

  namespace {
    // d3dkmthk.h, which not every Windows SDK installation has.
    using Handle = UINT;
    struct OpenAdapter {
      WCHAR  deviceName[32];
      Handle adapter;
      LUID   luid;
      UINT   source;
    };
    struct WaitVerticalBlank {
      Handle adapter;
      Handle device;
      UINT   source;
    };
    struct ScanLine {
      Handle  adapter;
      UINT    source;
      BOOLEAN inVerticalBlank;
      UINT    line;
    };
    using OpenAdapterFn = LONG (APIENTRY*)(OpenAdapter*);
    using WaitFn = LONG (APIENTRY*)(const WaitVerticalBlank*);
    using ScanLineFn = LONG (APIENTRY*)(ScanLine*);
    using CloseAdapterFn = LONG (APIENTRY*)(const Handle*);   // (a structure of the handle alone)

    struct Kernel {
      OpenAdapterFn open = nullptr;
      WaitFn        wait = nullptr;
      ScanLineFn    scanLine = nullptr;
      CloseAdapterFn close = nullptr;
      std::mutex    mutex;
      std::unordered_map<HMONITOR, OpenAdapter> displays;   // adapter 0: not to be had
    };
    Kernel& kernel() {
      static Kernel* instance = [] {
        auto* k = new Kernel;
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
          k->open = reinterpret_cast<OpenAdapterFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"));
          k->wait = reinterpret_cast<WaitFn>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent"));
          k->scanLine = reinterpret_cast<ScanLineFn>(GetProcAddress(gdi, "D3DKMTGetScanLine"));
          k->close = reinterpret_cast<CloseAdapterFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
        }
        return k;
      }();
      return *instance;
    }

    HMONITOR monitorOf(HWND window) {
      return MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
    }

    bool displayOf(HMONITOR monitor, OpenAdapter& display) {
      Kernel& k = kernel();
      if (!k.open || !monitor)
        return false;
      std::lock_guard<std::mutex> lock(k.mutex);
      auto [it, added] = k.displays.try_emplace(monitor);
      if (added) {
        MONITORINFOEXW info = {};
        info.cbSize = sizeof(info);
        it->second = {};
        if (GetMonitorInfoW(monitor, &info)) {
          static_assert(sizeof(info.szDevice) == sizeof(it->second.deviceName));
          memcpy(it->second.deviceName, info.szDevice, sizeof(info.szDevice));
          if (k.open(&it->second) < 0)
            it->second.adapter = 0;
        }
      }
      display = it->second;
      return display.adapter != 0;
    }

    // The mode or the adapter changed, or the display is off: opened again
    // for the next call. (A game may ask all the time meanwhile.)
    void forget(HMONITOR monitor, Handle adapter) {
      Kernel& k = kernel();
      std::lock_guard<std::mutex> lock(k.mutex);
      const auto it = k.displays.find(monitor);
      if (it == k.displays.end() || it->second.adapter != adapter)
        return;   // another thread did
      k.displays.erase(it);
      if (k.close)
        k.close(&adapter);
    }
  }

  bool wait(HWND window) {
    const HMONITOR monitor = monitorOf(window);
    OpenAdapter display;
    if (!kernel().wait || !displayOf(monitor, display))
      return false;
    const WaitVerticalBlank args = { display.adapter, 0, display.source };
    if (kernel().wait(&args) >= 0)
      return true;
    forget(monitor, display.adapter);
    return false;
  }

  bool scanLine(HWND window, bool& inVerticalBlank, uint32_t& line) {
    const HMONITOR monitor = monitorOf(window);
    OpenAdapter display;
    if (!kernel().scanLine || !displayOf(monitor, display))
      return false;
    ScanLine args = { display.adapter, display.source, FALSE, 0 };
    if (kernel().scanLine(&args) < 0) {
      forget(monitor, display.adapter);
      return false;
    }
    inVerticalBlank = args.inVerticalBlank != FALSE;
    line = args.line;
    return true;
  }

}
