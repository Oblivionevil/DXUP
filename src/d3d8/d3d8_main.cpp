// d3d8.dll: Direct3D 8 on DXUP's Direct3D 9 (see d3d8_objects.h).

#include "../util/util_headless.h"
#include "d3d8_objects.h"

#include "../d3d9/d3d9_objects.h"
#include "../util/util_types.h"
#include "../util/util_optiscaler.h"
#include "../util/util_reshade.h"
#include "../util/util_start_guard.h"

using namespace dxup;

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID processEnds) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    logMessage(LogLevel::Info, "DXUP d3d8.dll loaded (DLL_PROCESS_ATTACH)");
    if (start_guard::stepAside())
      return TRUE;
    loadOptiScalerIfPresent();
    loadReShadeIfPresent();
    // Headless tests: no window of the process comes to the front.
    dxup::headless::installForThisThread();
  } else if (reason == DLL_PROCESS_DETACH && processEnds) {
    start_guard::noteExit();
  }
  return TRUE;
}

extern "C" {

IDirect3D8* WINAPI Direct3DCreate8(UINT sdkVersion) {
  if (start_guard::stepAside()) {
    using Create = IDirect3D8*(WINAPI*)(UINT);
    const auto create = reinterpret_cast<Create>(start_guard::systemFunction(L"d3d8.dll", "Direct3DCreate8"));
    return create ? create(sdkVersion) : nullptr;
  }
  logMessage(LogLevel::Info, "Direct3DCreate8 (SDK %u)", sdkVersion);
  start_guard::noteStart();
  dxup::legacy::setLegacyBackend(dxup::UserOverrides::get().d3d8Backend);
  return new d3d8::Interface8(new d3d9::Interface(false));
}

// Shaders are checked when they are created.
HRESULT WINAPI ValidatePixelShader(const DWORD* function, const D3DCAPS8*, BOOL, char** errors) {
  if (errors) *errors = nullptr;
  return function ? S_OK : E_FAIL;
}

HRESULT WINAPI ValidateVertexShader(const DWORD* function, const DWORD*, const D3DCAPS8*, BOOL, char** errors) {
  if (errors) *errors = nullptr;
  return function ? S_OK : E_FAIL;
}

void WINAPI DebugSetMute() {}

// A setting of Windows' compatibility shims, nothing to do here.
int WINAPI Direct3D8EnableMaximizedWindowedModeShim(int) { return 0; }

}
