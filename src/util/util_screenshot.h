#pragma once

// Screenshots: dxup_screenshot.txt next to the DLL (looked for four times a
// second) asks for one of the next presented picture and goes. It may hold
// the file name (relative to the DLL's folder, or a full path); empty,
// dxup_screenshot_<date>_<time>.png. The swap chains read the picture back
// on the GPU (D3D12BackendContext::saveScreenshot), so any window may be in
// front.

#include <windows.h>

#include <cstdio>
#include <string>

#include "util_paths.h"

namespace dxup {

  // The path of a screenshot asked for since the last look, true when there
  // is one (lastCheck: GetTickCount64 of the last look, kept by the caller).
  inline bool takeScreenshotRequest(uint64_t& lastCheck, std::wstring& path) {
    const uint64_t now = GetTickCount64();
    if (now - lastCheck < 250)
      return false;
    lastCheck = now;
    const std::wstring marker = dxupSiblingPathW(L"dxup_screenshot.txt");
    if (marker.empty() || GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES)
      return false;
    std::string name;
    if (FILE* file = _wfopen(marker.c_str(), L"rb")) {
      char text[MAX_PATH * 2] = {};
      const size_t read = std::fread(text, 1, sizeof(text) - 1, file);
      std::fclose(file);
      name.assign(text, read);
    }
    DeleteFileW(marker.c_str());
    while (!name.empty() && (name.back() == '\r' || name.back() == '\n' || name.back() == ' ' || name.back() == '\t'))
      name.pop_back();
    while (!name.empty() && (name.front() == ' ' || name.front() == '\t' || name.front() == '\xEF' || name.front() == '\xBB'
        || name.front() == '\xBF'))
      name.erase(name.begin());
    if (name.empty()) {
      SYSTEMTIME time = {};
      GetLocalTime(&time);
      char generated[64];
      sprintf_s(generated, "dxup_screenshot_%04u%02u%02u_%02u%02u%02u_%03u.png", time.wYear, time.wMonth, time.wDay,
        time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
      name = generated;
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), int(name.size()), nullptr, 0);
    path.resize(size_t(length));
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), int(name.size()), path.data(), length);
    const bool absolute = path.size() > 2 && (path[1] == L':' || (path[0] == L'\\' && path[1] == L'\\'));
    if (!absolute)
      path = dxupSiblingPathW(path.c_str());
    return true;
  }

}
