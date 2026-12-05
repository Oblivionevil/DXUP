#pragma once

// DXUP's in-game menu (dxgi.menu, on by default): dxgi.menuKey (Home)
// opens it while the game has the foreground; the arrow keys choose a line
// and change its value, Enter acts, Esc closes. While it is open a
// low-level keyboard hook keeps those keys from the game. Values change at
// once where DXUP can (util_live.h), the others at the next start; "Save"
// keeps them for the next starts in %LOCALAPPDATA%\DXUP\games.user.cfg (the
// DLLs read it after games.cfg, the DXUP Manager takes it over into
// games.cfg). Present draws the menu (d3d12_menu_overlay.h).

#ifdef _WIN32
#include <windows.h>

#include <string>
#include <vector>

namespace dxup {

  // From the first window of a swap chain on: the thread that reads the keys.
  void startMenu(HWND window);

  struct MenuLine {
    std::wstring label;
    std::wstring value;     // empty for actions
    std::wstring note;      // "next start", "not now"
    bool         action = false;
  };

  struct MenuView {
    bool                  open = false;
    int                   cursor = 0;
    std::wstring          title;
    std::wstring          footer;
    std::wstring          status;  // what the upscaler does (empty: nothing to tell)
    std::wstring          note;    // "saved" and the like, also while closed
    std::vector<MenuLine> lines;
  };

  // What Present draws; false when there is nothing to draw.
  bool menuView(MenuView& view);

  // Changes when what menuView returns may have changed.
  uint32_t menuVersion();

  // The user's settings file (%LOCALAPPDATA%\DXUP\games.user.cfg).
  std::wstring userGamesFile();

}
#endif
