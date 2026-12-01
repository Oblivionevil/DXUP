#pragma once

#ifdef _WIN32
#include <windows.h>

namespace dxup {

  // dxgi.alwaysOnTop: keeps a game's window above the other windows, and a
  // global hotkey (dxgi.alwaysOnTopHotkey) turns that off and on again, also
  // while another program has the focus. Called with the window of every
  // swap chain DXUP creates; does nothing unless the setting is on, and for
  // full screen swap chains (they own the screen anyway).
  //
  // One hotkey thread serves the whole process, whichever DXUP DLL starts it
  // (dxgi.dll for Direct3D 10/11 and for Direct3D 7-9 on DXUP's Direct3D 11,
  // the Direct3D 9, 8 or DirectDraw DLL on the direct Direct3D 12 path): it
  // owns a message-only window named "DXUP.AlwaysOnTop.<process id>" that
  // receives the hotkey. The game's windows carry the property
  // "DXUP.AlwaysOnTop", so the thread finds them all when the key is pressed.
  // A key RegisterHotKey refuses (F12, which Windows keeps for debuggers, or
  // another program's hotkey) is watched by its key state instead.
  // When another program's window comes to the front, the game's windows go
  // on top again (Explorer raises the taskbar over a full screen window that
  // lost the focus); with dxgi.alwaysOnTopFocus the game's window also takes
  // the focus back, other programs cannot take it while the game has it
  // (LockSetForegroundWindow), and the foreground is checked every 50 ms.
  // dxgi.disableWinKey and dxgi.disableAltTab (also without always on top)
  // swallow those keys while the game has the foreground, through a
  // low-level keyboard hook on a thread of its own; the hotkey turns them
  // off and on with the rest.
  void noteGameWindow(HWND window, bool windowed);

  // Parses "ctrl+alt+t" into RegisterHotKey's modifiers and virtual key.
  // False for an empty text, "off" or a text without a key.
  bool parseHotkey(const char* text, UINT& modifiers, UINT& key);

}
#endif
