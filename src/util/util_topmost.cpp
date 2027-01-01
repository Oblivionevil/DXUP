#include "util_headless.h"
#include "util_menu.h"
#include "util_topmost.h"

#ifdef _WIN32
#include "util_config.h"
#include "util_types.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace dxup {

  namespace {

    // On the game's windows: DXUP keeps them on top while the hotkey has not
    // turned it off.
    constexpr wchar_t kWindowProp[] = L"DXUP.AlwaysOnTop";
    // On the hotkey window while the user has turned it off: windows noted
    // later (a swap chain created anew) stay where they are, too.
    constexpr wchar_t kOffProp[] = L"DXUP.AlwaysOnTop.Off";
    constexpr wchar_t kClassName[] = L"DXUP.AlwaysOnTop";
    constexpr int kHotkeyId = 0x4458;
    constexpr UINT_PTR kWatchTimer = 1;
    // How often a key Windows does not register is looked at: a short tap
    // lasts about 50 ms or more.
    constexpr UINT kWatchMilliseconds = 25;
    // After another program's window comes to the front, the game's windows
    // go on top again, then three more times 100 ms apart: Explorer puts the
    // taskbar (a topmost window too) back in front of a full screen window
    // that lost the focus, a moment after the switch.
    constexpr UINT_PTR kRaiseTimer = 2;
    constexpr UINT kRaiseMilliseconds = 100;
    constexpr int kRaiseRepeats = 3;
    // Hotkey window and raise counter: the hotkey thread's only.
    HWND g_hotkeyWindow = nullptr;
    int g_raisesLeft = 0;
    // dxgi.alwaysOnTop, dxgi.alwaysOnTopFocus (with it), dxgi.disableWinKey
    // and dxgi.disableAltTab (set before the hotkey thread starts).
    bool g_onTop = false;
    bool g_takeFocus = false;
    bool g_blockWinKey = false;
    bool g_blockAltTab = false;
    // With it, the hotkey thread also checks the foreground 20 times a second:
    // a switch it was not told about (or one Windows let through before the
    // lock below took hold) is undone within 50 ms.
    constexpr UINT_PTR kGuardTimer = 3;
    constexpr UINT kGuardMilliseconds = 50;

    bool gameIsForeground() {
      DWORD process = 0;
      const HWND foreground = GetForegroundWindow();
      if (foreground)
        GetWindowThreadProcessId(foreground, &process);
      return process == GetCurrentProcessId();
    }

    // While the game is in the foreground, other programs cannot take it
    // (SetForegroundWindow fails for them, a new window opens behind). Windows
    // lifts the lock itself when the user presses Alt or clicks another
    // window, so it is set again each time the game has the foreground.
    void lockForeground() {
      if (gameIsForeground())
        LockSetForegroundWindow(LSFW_LOCK);
    }

    // The key the hotkey thread watches when RegisterHotKey refused it
    // (written before the timer starts, read on that thread only).
    UINT g_watchModifiers = 0;
    UINT g_watchKey = 0;
    bool g_watchDown = false;

    bool modifierDown(int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; }

    // The watched combination is down: its key, its modifiers and no other
    // modifier (ctrl+f12 is not f12).
    bool watchedKeyDown() {
      if (!(GetAsyncKeyState(static_cast<int>(g_watchKey)) & 0x8000))
        return false;
      const bool win = modifierDown(VK_LWIN) || modifierDown(VK_RWIN);
      return modifierDown(VK_CONTROL) == ((g_watchModifiers & MOD_CONTROL) != 0)
          && modifierDown(VK_MENU) == ((g_watchModifiers & MOD_ALT) != 0)
          && modifierDown(VK_SHIFT) == ((g_watchModifiers & MOD_SHIFT) != 0)
          && win == ((g_watchModifiers & MOD_WIN) != 0);
    }

    HMODULE thisModule(DWORD extraFlags) {
      HMODULE module = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | extraFlags,
        reinterpret_cast<LPCWSTR>(&thisModule), &module);
      return module;
    }

    void hotkeyWindowName(wchar_t (&name)[64]) {
      std::swprintf(name, 64, L"DXUP.AlwaysOnTop.%lu", static_cast<unsigned long>(GetCurrentProcessId()));
    }

    void placeWindow(HWND window, bool onTop) {
      // From the hotkey thread the window belongs to another thread: an
      // asynchronous move cannot wait for a game thread that is busy (or
      // waits for us).
      UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
      if (GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId())
        flags |= SWP_ASYNCWINDOWPOS;
      SetWindowPos(window, onTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, flags);
    }

    // onTop: 0 off, 1 on, 2 on again for the windows that show.
    BOOL CALLBACK placeProcessWindow(HWND window, LPARAM onTop) {
      DWORD process = 0;
      GetWindowThreadProcessId(window, &process);
      if (process == GetCurrentProcessId() && GetPropW(window, kWindowProp)
       && (onTop != 2 || (IsWindowVisible(window) && !IsIconic(window))))
        placeWindow(window, onTop != 0);
      return TRUE;
    }

    BOOL CALLBACK findFocusWindow(HWND window, LPARAM result) {
      DWORD process = 0;
      GetWindowThreadProcessId(window, &process);
      if (process == GetCurrentProcessId() && GetPropW(window, kWindowProp) && IsWindowVisible(window) && !IsIconic(window)) {
        *reinterpret_cast<HWND*>(result) = window;
        return FALSE;
      }
      return TRUE;
    }

    // dxgi.alwaysOnTopFocus: the game's window (the top one that shows, not
    // a minimized one: the user put it away) takes the foreground back.
    // Windows lets only the foreground's own input take it, so this thread
    // joins the foreground thread's input for the call. Never for a game
    // that hangs (its window would hold the focus without answering) nor
    // with a hung foreground program.
    // The game's thread has the window active and the keyboard focus in it,
    // as after a click: games decide by that (and by WM_ACTIVATEAPP) whether
    // they run in the background (Heroes of the Storm then caps at 30 fps).
    bool gameThreadActive(HWND window) {
      GUITHREADINFO info = {};
      info.cbSize = sizeof(info);
      if (!GetGUIThreadInfo(GetWindowThreadProcessId(window, nullptr), &info))
        return true;
      return info.hwndActive == window && info.hwndFocus && (info.hwndFocus == window || IsChild(window, info.hwndFocus));
    }

    // After the foreground came back, how long the guard makes sure the game
    // thread took the activation too (GetTickCount64 time).
    ULONGLONG g_checkActiveUntil = 0;

    // Brings the game's window to the foreground the way a click does: this
    // thread joins the input of the foreground thread (Windows lets only the
    // foreground's input move the foreground) and of the game's thread, so
    // that the window also becomes the game thread's active window with the
    // keyboard focus. The game thread answers the activation messages from
    // its message loop, like after a click.
    void activateGameWindow(HWND window, HWND foreground) {
      const DWORD self = GetCurrentThreadId();
      const DWORD gameThread = GetWindowThreadProcessId(window, nullptr);
      const DWORD foregroundThread = foreground ? GetWindowThreadProcessId(foreground, nullptr) : 0;
      const bool attachedForeground = foregroundThread && foregroundThread != self && foregroundThread != gameThread
                                   && AttachThreadInput(self, foregroundThread, TRUE);
      const bool attachedGame = gameThread != self && AttachThreadInput(self, gameThread, TRUE);
      SetForegroundWindow(window);
      if (attachedGame) {
        SetActiveWindow(window);
        const HWND focus = GetFocus();
        if (!focus || (focus != window && !IsChild(window, focus)))
          SetFocus(window);
        AttachThreadInput(self, gameThread, FALSE);
      }
      if (attachedForeground)
        AttachThreadInput(self, foregroundThread, FALSE);
    }

    void takeFocus() {
      HWND window = nullptr;
      EnumWindows(findFocusWindow, reinterpret_cast<LPARAM>(&window));
      const HWND foreground = GetForegroundWindow();
      DWORD foregroundProcess = 0;
      if (foreground)
        GetWindowThreadProcessId(foreground, &foregroundProcess);
      if (!window || IsHungAppWindow(window)) {
        lockForeground();
        return;
      }
      if (foregroundProcess == GetCurrentProcessId()) {
        // The foreground is back, but the game thread may not have taken the
        // activation (focus nowhere): finish it as a click would.
        if (GetTickCount64() < g_checkActiveUntil && !gameThreadActive(window))
          activateGameWindow(window, nullptr);
        lockForeground();
        return;
      }
      if (foreground && IsHungAppWindow(foreground))
        return;
      activateGameWindow(window, foreground);
      g_checkActiveUntil = GetTickCount64() + 1000;
      logMessage(LogLevel::Info, "always on top: took the focus back from process %lu (foreground %d, game thread active %d)",
        static_cast<unsigned long>(foregroundProcess), gameIsForeground() ? 1 : 0, gameThreadActive(window) ? 1 : 0);
      lockForeground();
    }

    void raiseWindows() {
      if (!g_hotkeyWindow || GetPropW(g_hotkeyWindow, kOffProp))
        return;
      if (g_onTop)
        EnumWindows(placeProcessWindow, 2);
      if (g_takeFocus)
        takeFocus();
    }

    // dxgi.disableWinKey / dxgi.disableAltTab: swallows the Windows keys
    // (and Ctrl+Esc, which opens the Start menu too), Alt+Tab and Alt+Esc
    // while the game has the foreground and the hotkey has not turned it off.
    // Runs on a thread of its own that does nothing else: Windows waits for a
    // low-level hook before it passes any key on, so it must never wait for
    // the game (as the hotkey thread does when it activates the window).
    // The slowest key since the last report (ms): in DXUP, and until Windows
    // handed it over. Written by the hook, reported by its thread's timer.
    double g_keySlowest = 0.0;
    DWORD  g_keyLatest = 0;
    HHOOK  g_keyHook = nullptr;

    // Times a key's stay in DXUP.
    struct KeyTime {
      LARGE_INTEGER begin;
      explicit KeyTime(const KBDLLHOOKSTRUCT& key) {
        QueryPerformanceCounter(&begin);
        const DWORD late = GetTickCount() - key.time;
        if (late < 60000)   // (made up keys have other times)
          g_keyLatest = (std::max)(g_keyLatest, late);
      }
      ~KeyTime() {
        LARGE_INTEGER end, frequency;
        QueryPerformanceCounter(&end);
        QueryPerformanceFrequency(&frequency);
        g_keySlowest = (std::max)(g_keySlowest, double(end.QuadPart - begin.QuadPart) * 1000.0 / double(frequency.QuadPart));
      }
    };

    bool swallowedKey(int code, LPARAM lParam) {
      if (code == HC_ACTION && !(g_hotkeyWindow && GetPropW(g_hotkeyWindow, kOffProp)) && gameIsForeground()) {
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        const bool alt = (key->flags & LLKHF_ALTDOWN) != 0;
        const bool winKey = key->vkCode == VK_LWIN || key->vkCode == VK_RWIN
                         || (key->vkCode == VK_ESCAPE && (GetAsyncKeyState(VK_CONTROL) & 0x8000) && !alt);
        const bool altSwitch = alt && (key->vkCode == VK_TAB || key->vkCode == VK_ESCAPE);
        return (g_blockWinKey && winKey) || (g_blockAltTab && altSwitch);
      }
      return false;
    }

    LRESULT CALLBACK keyboardHook(int code, WPARAM wParam, LPARAM lParam) {
      bool swallowed = false;
      if (code == HC_ACTION) {
        const KeyTime time(*reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam));
        swallowed = swallowedKey(code, lParam);
      }
      return swallowed ? 1 : CallNextHookEx(nullptr, code, wParam, lParam);
    }

    // Every key of the system waits for a low-level hook: DXUP's is there
    // only while the game has the foreground.
    void updateKeyHook() {
      const bool wanted = gameIsForeground();
      if (wanted && !g_keyHook) {
        g_keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHook, thisModule(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT), 0);
        static bool said = false;
        if (!g_keyHook && !said) {
          said = true;
          logMessage(LogLevel::Warn, "keyboard: no low-level keyboard hook (error %lu)", GetLastError());
        }
      } else if (!wanted && g_keyHook) {
        UnhookWindowsHookEx(g_keyHook);
        g_keyHook = nullptr;
      }
    }

    void CALLBACK foregroundMoved(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) { updateKeyHook(); }

    DWORD WINAPI keyboardThread(void*) {
      logMessage(LogLevel::Info, "keyboard: %s%s%s blocked while the game has the foreground", g_blockWinKey ? "Windows key" : "",
        g_blockWinKey && g_blockAltTab ? " and " : "", g_blockAltTab ? "Alt+Tab" : "");
      // (Also of the game's own windows; the timer catches what no event tells.)
      const HWINEVENTHOOK events = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, foregroundMoved, 0, 0, WINEVENT_OUTOFCONTEXT);
      SetTimer(nullptr, 0, 1000, nullptr);
      updateKeyHook();
      ULONGLONG reported = 0;
      MSG message;
      while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_TIMER && !message.hwnd) {
          updateKeyHook();
          // Keys the game got late through DXUP or a busy system (the event's
          // time has steps of 16 ms).
          const ULONGLONG now = GetTickCount64();
          if ((g_keySlowest > 1.0 || g_keyLatest > 50) && now - reported >= 10000) {
            logMessage(LogLevel::Warn, "keyboard: a key waited %.2f ms in DXUP, one reached it %lu ms late", g_keySlowest, g_keyLatest);
            reported = now;
            g_keySlowest = 0.0;
            g_keyLatest = 0;
          }
          continue;
        }
        DispatchMessageW(&message);
      }
      if (events)
        UnhookWinEvent(events);
      if (g_keyHook)
        UnhookWindowsHookEx(g_keyHook);
      return 0;
    }

    // Another process's window came to the front (the game lost the focus).
    void CALLBACK foregroundChanged(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD) {
      if (!g_hotkeyWindow || GetPropW(g_hotkeyWindow, kOffProp) || !(g_onTop || g_takeFocus))
        return;
      raiseWindows();
      g_raisesLeft = kRaiseRepeats;
      SetTimer(g_hotkeyWindow, kRaiseTimer, kRaiseMilliseconds, nullptr);
    }

    LRESULT CALLBACK hotkeyWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
      if (message == WM_TIMER && wParam == kGuardTimer) {
        if (!GetPropW(window, kOffProp)) {
          if (gameIsForeground() && GetTickCount64() >= g_checkActiveUntil)
            lockForeground();
          else
            raiseWindows();
        }
        return 0;
      }
      if (message == WM_TIMER && wParam == kRaiseTimer) {
        raiseWindows();
        if (--g_raisesLeft <= 0)
          KillTimer(window, kRaiseTimer);
        return 0;
      }
      if (message == WM_TIMER && wParam == kWatchTimer) {
        // Toggles once per press, when the combination goes down.
        const bool down = watchedKeyDown();
        const bool pressed = down && !g_watchDown;
        g_watchDown = down;
        if (!pressed)
          return 0;
        message = WM_HOTKEY;
        wParam = kHotkeyId;
      }
      if (message == WM_HOTKEY && wParam == kHotkeyId) {
        const bool onTop = GetPropW(window, kOffProp) != nullptr;
        if (onTop)
          RemovePropW(window, kOffProp);
        else
          SetPropW(window, kOffProp, reinterpret_cast<HANDLE>(1));
        if (g_onTop)
          EnumWindows(placeProcessWindow, onTop ? 1 : 0);
        if (onTop && g_takeFocus)
          takeFocus();
        else if (!onTop && g_takeFocus)
          LockSetForegroundWindow(LSFW_UNLOCK);
        logMessage(LogLevel::Info, "always on top: %s by the hotkey", onTop ? "on" : "off");
        return 0;
      }
      return DefWindowProcW(window, message, wParam, lParam);
    }

    struct StartInfo {
      HANDLE  ready     = nullptr;
      HWND    window    = nullptr;
      UINT    modifiers = 0;
      UINT    key       = 0;
      wchar_t name[64]  = {};
    };

    DWORD WINAPI hotkeyThread(void* param) {
      auto* info = static_cast<StartInfo*>(param);
      const HMODULE module = thisModule(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT);
      WNDCLASSEXW windowClass = {};
      windowClass.cbSize = sizeof(windowClass);
      windowClass.lpfnWndProc = hotkeyWindowProc;
      windowClass.hInstance = module;
      windowClass.lpszClassName = kClassName;
      RegisterClassExW(&windowClass);
      const HWND window = CreateWindowExW(0, kClassName, info->name, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, module, nullptr);
      const UINT modifiers = info->modifiers;
      const UINT key = info->key;
      info->window = window;
      // info lives on the starting thread's stack: not used after this.
      SetEvent(info->ready);
      if (!window)
        return 1;
      g_hotkeyWindow = window;
      // Out of context: Windows tells this thread through its message loop,
      // nothing is loaded into other processes. Switches inside the game's
      // own process need nothing: the game's window comes to the front itself.
      if (!SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, foregroundChanged, 0, 0,
                           WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS))
        logMessage(LogLevel::Warn, "always on top: no foreground notifications (error %lu)", GetLastError());
      if (g_takeFocus) {
        SetTimer(window, kGuardTimer, kGuardMilliseconds, nullptr);
        lockForeground();
      }
      if (g_blockWinKey || g_blockAltTab) {
        const HANDLE keyboard = CreateThread(nullptr, 64 * 1024, keyboardThread, nullptr, 0, nullptr);
        if (keyboard) {
          // Keys wait for the hook: it must not be slowed by the game's work.
          SetThreadPriority(keyboard, THREAD_PRIORITY_TIME_CRITICAL);
          CloseHandle(keyboard);
        }
      }
      // A key Windows does not register (F12 is reserved for debuggers,
      // other keys may be another program's hotkey) is watched instead: the
      // hotkey thread looks at the key's state 40 times a second. The game
      // and the other program see the key, too.
      if (key && !RegisterHotKey(window, kHotkeyId, modifiers | MOD_NOREPEAT, key)) {
        const DWORD error = GetLastError();
        g_watchModifiers = modifiers;
        g_watchKey = key;
        const bool watched = SetTimer(window, kWatchTimer, kWatchMilliseconds, nullptr) != 0;
        logMessage(LogLevel::Info, "always on top: Windows did not register the hotkey (error %lu)%s", error,
          watched ? ", watching the key instead" : "");
      }
      MSG message;
      while (GetMessageW(&message, nullptr, 0, 0) > 0)
        DispatchMessageW(&message);
      return 0;
    }

    // The process's hotkey window, started by the first DXUP DLL that needs it.
    HWND hotkeyWindow(const std::string& hotkey) {
      static std::mutex lock;
      std::lock_guard<std::mutex> guard(lock);
      wchar_t name[64];
      hotkeyWindowName(name);
      // Another DXUP DLL of the process may be starting one right now.
      std::wstring mutexName = std::wstring(L"Local\\") + name;
      const HANDLE mutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
      if (mutex)
        WaitForSingleObject(mutex, INFINITE);
      HWND window = FindWindowExW(HWND_MESSAGE, nullptr, nullptr, name);
      if (!window) {
        StartInfo info;
        std::memcpy(info.name, name, sizeof(name));
        const UserOverrides& overrides = UserOverrides::get();
        g_onTop = overrides.alwaysOnTop;
        g_takeFocus = overrides.alwaysOnTop && overrides.alwaysOnTopFocus;
        g_blockWinKey = overrides.disableWinKey;
        g_blockAltTab = overrides.disableAltTab;
        if (!parseHotkey(hotkey.c_str(), info.modifiers, info.key) && hotkey != "off" && !hotkey.empty())
          logMessage(LogLevel::Warn, "always on top: hotkey \"%s\" not understood", hotkey.c_str());
        info.ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // The thread runs this DLL's code until the process ends.
        thisModule(GET_MODULE_HANDLE_EX_FLAG_PIN);
        const HANDLE thread = info.ready ? CreateThread(nullptr, 64 * 1024, hotkeyThread, &info, 0, nullptr) : nullptr;
        if (thread) {
          WaitForSingleObject(info.ready, INFINITE);
          CloseHandle(thread);
          window = info.window;
        }
        if (info.ready)
          CloseHandle(info.ready);
        logMessage(LogLevel::Info, "always on top: hotkey \"%s\"%s%s", hotkey.c_str(), g_takeFocus ? ", keeps the focus" : "",
          window ? "" : " (no window: no hotkey)");
      }
      if (mutex) {
        ReleaseMutex(mutex);
        CloseHandle(mutex);
      }
      return window;
    }

  }

  bool parseHotkey(const char* text, UINT& modifiers, UINT& key) {
    modifiers = 0;
    key = 0;
    if (!text)
      return false;
    std::string token;
    for (const char* p = text;; ++p) {
      if (*p && *p != '+') {
        if (!std::isspace(static_cast<unsigned char>(*p)))
          token += static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
        continue;
      }
      if (token == "ctrl" || token == "control") modifiers |= MOD_CONTROL;
      else if (token == "alt") modifiers |= MOD_ALT;
      else if (token == "shift") modifiers |= MOD_SHIFT;
      else if (token == "win" || token == "windows") modifiers |= MOD_WIN;
      else if (token.size() == 1 && std::isalnum(static_cast<unsigned char>(token[0])))
        key = static_cast<UINT>(std::toupper(static_cast<unsigned char>(token[0])));
      else if (token.size() >= 2 && token.size() <= 3 && token[0] == 'f' && std::isdigit(static_cast<unsigned char>(token[1]))) {
        const int number = std::atoi(token.c_str() + 1);
        if (number < 1 || number > 24)
          return false;
        key = VK_F1 + static_cast<UINT>(number - 1);
      }
      else if (token == "space") key = VK_SPACE;
      else if (token == "pause") key = VK_PAUSE;
      else if (token == "insert") key = VK_INSERT;
      else if (token == "delete") key = VK_DELETE;
      else if (token == "home") key = VK_HOME;
      else if (token == "end") key = VK_END;
      else if (token == "pageup") key = VK_PRIOR;
      else if (token == "pagedown") key = VK_NEXT;
      else if (token == "scrolllock") key = VK_SCROLL;
      else if (!token.empty())
        return false;
      token.clear();
      if (!*p)
        break;
    }
    return key != 0;
  }

  void noteGameWindow(HWND window, bool windowed) {
    // DXUP's in-game menu reads its key from the first game window on.
    startMenu(window);
    // Headless (tests): beyond the desktop, never in front; nothing on top.
    if (headless::enabled()) {
      const HWND root = window ? GetAncestor(window, GA_ROOT) : nullptr;
      headless::adoptWindow(root ? root : window);
      return;
    }
    const UserOverrides& overrides = UserOverrides::get();
    if (!(overrides.alwaysOnTop || overrides.disableWinKey || overrides.disableAltTab) || !window)
      return;
    // A child window (an editor's viewport) goes on top with its top-level window.
    const HWND root = GetAncestor(window, GA_ROOT);
    if (root)
      window = root;
    SetPropW(window, kWindowProp, reinterpret_cast<HANDLE>(1));
    const HWND hotkey = hotkeyWindow(overrides.alwaysOnTopHotkey);
    if (overrides.alwaysOnTop && windowed && !(hotkey && GetPropW(hotkey, kOffProp)))
      placeWindow(window, true);
  }

}
#endif
