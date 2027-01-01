#pragma once

#ifdef _WIN32
#include <windows.h>

namespace dxup::start_guard {

  // dxgi.startGuard: a game that crashed at its last two starts with DXUP
  // starts on Windows' own Direct3D the next time. DXUP counts a start as
  // failed when it begins to work in the process, and takes that back once
  // the game has run properly (kGoodMs and kGoodFrames after its first
  // Present) or ended in the ordinary way: a crash, a hang the player ended
  // and a game that killed itself leave the count. The record is
  // %LOCALAPPDATA%\DXUP\starts.cfg (environment DXUP_STARTS_FILE: another
  // one, for tests); DXUP Manager shows it and clears it. Another DXUP build
  // tries again.

  // Whether DXUP stays out of this process: every function its DLLs export
  // passes the call to Windows' DLL.
  bool stepAside();

  // DXUP begins to work (a device, a Direct3D object): counted once per process.
  void noteStart();
  // Each Present of the game.
  void notePresent();
  // The process ends in the ordinary way (DllMain).
  void noteExit();

  // A function of Windows' DLL of this name (in the system folder), or null.
  FARPROC systemFunction(const wchar_t* dll, const char* name);

}
#endif
