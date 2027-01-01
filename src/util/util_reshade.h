#pragma once

#ifdef _WIN32
#include <windows.h>

#include <string>

#include "util_paths.h"
#include "util_types.h"

namespace dxup {

  // ReShade (reshade.me) usually takes the name of the DLL a game loads
  // (dxgi.dll, d3d9.dll, ...), which is DXUP's. Named ReShade64.dll or
  // ReShade32.dll next to DXUP's DLLs or the game's executable (DXUP Manager
  // renames it so), it is loaded by DXUP: under a name of its own ReShade
  // hooks Windows' Direct3D 12 and DXGI, so its effects run on the picture
  // DXUP presents, in games of every Direct3D version. OptiScaler loads it
  // itself when its OptiScaler.ini says so (LoadReshade=true).
  inline void loadReShadeIfPresent() {
#ifdef _WIN64
    const wchar_t* const name = L"ReShade64.dll";
#else
    const wchar_t* const name = L"ReShade32.dll";
#endif
    std::wstring folders[2] = { dxupSiblingPathW(L""), std::wstring() };
    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameW(nullptr, exe, DWORD(std::size(exe)));
    if (length && length < std::size(exe)) {
      folders[1] = exe;
      folders[1].resize(folders[1].find_last_of(L"\\/") + 1);
    }
    for (const std::wstring& folder : folders) {
      const std::wstring path = folder + name;
      const DWORD attributes = folder.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(path.c_str());
      if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
        continue;
      if (GetModuleHandleW(name))
        return;   // another DXUP DLL of the process, or OptiScaler, loaded it
      if (GetModuleHandleW(L"OptiScaler.dll")) {
        wchar_t value[16] = {};
        for (const std::wstring& ini : folders) {
          if (!ini.empty())
            GetPrivateProfileStringW(L"Plugins", L"LoadReshade", L"", value, DWORD(std::size(value)), (ini + L"OptiScaler.ini").c_str());
          if (_wcsicmp(value, L"true") == 0)
            return;
        }
      }
      if (LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
        logMessage(LogLevel::Warn, "ReShade loaded beside DXUP: %ls", path.c_str());
      else
        logMessage(LogLevel::Warn, "%ls found but not loaded (error %lu)", path.c_str(), GetLastError());
      return;
    }
  }

}
#endif
