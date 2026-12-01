#pragma once

#ifdef _WIN32
#include <windows.h>

#include <string>

#include "util_paths.h"
#include "util_types.h"

namespace dxup {

  // OptiScaler (github.com/optiscaler/OptiScaler) is usually installed as
  // dxgi.dll, which is DXUP's. Named OptiScaler.dll (a name it supports) and
  // put next to DXUP's DLLs or the game's executable, it is loaded by every
  // DXUP DLL when the DLL loads: for a game that links DXUP's DLLs, before
  // the game's entry point, as early as a proxy DLL would be (OptiScaler
  // defers its DXGI hooks to that entry point). Loaded once per process and
  // never unloaded. A 64-bit OptiScaler does not load into a 32-bit game;
  // the log says why.
  inline void loadOptiScalerIfPresent() {
    std::wstring candidates[2] = { dxupSiblingPathW(L"OptiScaler.dll"), std::wstring() };
    std::wstring exe(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, &exe[0], static_cast<DWORD>(exe.size()));
    if (length && length < exe.size()) {
      exe.resize(length);
      const size_t slash = exe.find_last_of(L"\\/");
      if (slash != std::wstring::npos)
        candidates[1] = exe.substr(0, slash + 1) + L"OptiScaler.dll";
    }
    for (const std::wstring& path : candidates) {
      if (path.empty())
        continue;
      const DWORD attributes = GetFileAttributesW(path.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
        continue;
      // Another DXUP DLL of this process loaded it already.
      if (GetModuleHandleW(path.c_str()))
        return;
      // Its own DLLs (FSR, XeSS, ...) come from its folder.
      if (LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
        logMessage(LogLevel::Info, "OptiScaler.dll loaded from %ls", path.c_str());
      } else {
        const DWORD error = GetLastError();
        logMessage(LogLevel::Warn, "OptiScaler.dll found but not loaded (error %lu%s): %ls", error,
          error == ERROR_BAD_EXE_FORMAT ? ", a DLL for the other bitness" : "", path.c_str());
      }
      return;
    }
  }

  // The folder of the OptiScaler.dll this process loaded, without a trailing
  // separator, when it holds AMD's FidelityFX DLLs (OptiScaler brings them:
  // amd_fidelityfx_dx12.dll, the loader, and the upscaler and frame
  // generation DLLs). DXUP then calls FidelityFX through those: OptiScaler
  // hooks them when they load and takes the calls as a game's FSR inputs.
  // Empty without OptiScaler.
  inline std::wstring optiScalerFfxFolder() {
    HMODULE module = GetModuleHandleW(L"OptiScaler.dll");
    if (!module)
      return std::wstring();
    std::wstring path(MAX_PATH, L'\0');
    const DWORD length = GetModuleFileNameW(module, &path[0], static_cast<DWORD>(path.size()));
    if (!length || length >= path.size())
      return std::wstring();
    path.resize(length);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
      return std::wstring();
    path.resize(slash);
    const DWORD attributes = GetFileAttributesW((path + L"\\amd_fidelityfx_upscaler_dx12.dll").c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY) ? path : std::wstring();
  }

}
#endif
