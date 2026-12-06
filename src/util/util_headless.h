#pragma once

// Headless mode for tests (DXUP_HEADLESS=1 in the environment, or
// dxup_headless.txt next to DXUP's DLLs for games started through a
// launcher): the process's windows never become active and sit beyond the
// right edge of the desktop, so a game or a test runs while the user works
// in front of it.
//
// - A CBT hook on the threads DXUP's DLLs are loaded on (and, through
//   adoptWindow, the swap chains' windows) refuses activation and places
//   new top-level windows off the desktop; a subclass keeps them there
//   (games move their windows to the monitor for borderless full screen).
//   Windows of other threads are adopted as soon as they are shown or come
//   to the front (a WinEvent watcher thread, startWatcher).
// - DXGI swap chains stay windowed (full screen is only pretended) and do
//   not report occlusion (dxgi_interfaces.h); a cursor clip on the
//   process's window is let go at each Present.
// Everything stays in this process: thread hooks without a module, no
// hooks in other programs. Not for anti-cheat protected games.

#include <windows.h>

#include <cstdlib>
#include <mutex>
#include <unordered_map>

#include "util_paths.h"

namespace dxup::headless {

  inline bool enabled() {
    static const bool on = [] {
      char value[8] = {};
      const DWORD length = GetEnvironmentVariableA("DXUP_HEADLESS", value, DWORD(sizeof(value)));
      if (length && length < sizeof(value) && value[0] && value[0] != '0')
        return true;
      return dxupSiblingExists("dxup_headless.txt");
    }();
    return on;
  }

  // Beyond the right edge of all monitors (top aligned).
  inline POINT offscreenOrigin() {
    POINT p;
    p.x = GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) + 64;
    p.y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return p;
  }

  struct State {
    std::mutex                           mutex;
    std::unordered_map<HWND, WNDPROC>    procs;   // the subclassed windows' own procedures
  };
  inline State& state() {
    static State* s = new State();   // (never destroyed: windows may outlive static destruction)
    return *s;
  }

  constexpr const wchar_t* kProp = L"DXUP.Headless";

  inline bool topLevel(HWND window) {
    if (!window || (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD))
      return false;
    HWND parent = GetAncestor(window, GA_PARENT);
    return !parent || parent == GetDesktopWindow();
  }

  inline LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    WNDPROC original = nullptr;
    {
      std::lock_guard<std::mutex> lock(state().mutex);
      auto it = state().procs.find(window);
      if (it != state().procs.end())
        original = it->second;
    }
    if (message == WM_WINDOWPOSCHANGING && lParam) {
      // Wherever the application moves it: beyond the desktop, not in front.
      auto* pos = reinterpret_cast<WINDOWPOS*>(lParam);
      if (!(pos->flags & SWP_NOMOVE)) {
        const POINT origin = offscreenOrigin();
        pos->x = origin.x;
        pos->y = origin.y;
      }
      pos->flags |= SWP_NOACTIVATE | SWP_NOZORDER;
    } else if (message == WM_NCDESTROY) {
      RemovePropW(window, kProp);
      std::lock_guard<std::mutex> lock(state().mutex);
      state().procs.erase(window);
    }
    return original ? CallWindowProcW(original, window, message, wParam, lParam)
                    : DefWindowProcW(window, message, wParam, lParam);
  }

  inline LRESULT CALLBACK cbtProc(int code, WPARAM wParam, LPARAM lParam);

  // The CBT hook on a thread of this process (once per thread and module).
  inline void installForThread(DWORD thread) {
    static std::mutex mutex;
    static std::unordered_map<DWORD, HHOOK> hooks;
    std::lock_guard<std::mutex> lock(mutex);
    if (!hooks.count(thread))
      hooks[thread] = SetWindowsHookExW(WH_CBT, &cbtProc, nullptr, thread);
  }

  // The front back to the window behind (the user's): the first visible
  // top-level window of another process below this one.
  inline void giveFrontAway(HWND window) {
    if (GetForegroundWindow() != window)
      return;
    for (HWND next = GetWindow(window, GW_HWNDNEXT); next; next = GetWindow(next, GW_HWNDNEXT)) {
      DWORD process = 0;
      GetWindowThreadProcessId(next, &process);
      if (process == GetCurrentProcessId() || !IsWindowVisible(next) || IsIconic(next)
       || (GetWindowLongPtrW(next, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
        continue;
      SetForegroundWindow(next);
      return;
    }
  }

  // A top-level window of this process: beyond the desktop, no taskbar
  // button, not on top, kept there.
  inline void adoptWindow(HWND window) {
    if (!enabled() || !window || !topLevel(window) || GetPropW(window, kProp))
      return;
    DWORD process = 0;
    const DWORD thread = GetWindowThreadProcessId(window, &process);
    if (process != GetCurrentProcessId())
      return;
    // Its thread's other windows too (made before DXUP was loaded, or on
    // another thread than the one that loaded it).
    installForThread(thread);
    SetPropW(window, kProp, reinterpret_cast<HANDLE>(1));
    const LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
    SetWindowLongPtrW(window, GWL_EXSTYLE, (exStyle | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~LONG_PTR(WS_EX_TOPMOST | WS_EX_APPWINDOW));
    {
      std::lock_guard<std::mutex> lock(state().mutex);
      const auto original = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC,
        reinterpret_cast<LONG_PTR>(&windowProc)));
      if (original && original != &windowProc)
        state().procs[window] = original;
    }
    const POINT origin = offscreenOrigin();
    SetWindowPos(window, HWND_NOTOPMOST, origin.x, origin.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    // Never active, the game is told it is (some only render while they
    // think they have the front).
    PostMessageW(window, WM_ACTIVATEAPP, TRUE, 0);
    PostMessageW(window, WM_ACTIVATE, WA_ACTIVE, 0);
    giveFrontAway(window);
  }

  inline LRESULT CALLBACK cbtProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HCBT_ACTIVATE) {
      // No window of this process becomes active (it would take the
      // keyboard and the front from the user).
      return 1;
    }
    if (code == HCBT_CREATEWND && lParam) {
      auto* create = reinterpret_cast<CBT_CREATEWNDW*>(lParam);
      LPCREATESTRUCTW cs = create->lpcs;
      HWND window = reinterpret_cast<HWND>(wParam);
      if (cs && !(cs->style & WS_CHILD) && cs->hwndParent != HWND_MESSAGE) {
        const POINT origin = offscreenOrigin();
        cs->x = origin.x;
        cs->y = origin.y;
        cs->dwExStyle = (cs->dwExStyle | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE) & ~DWORD(WS_EX_TOPMOST | WS_EX_APPWINDOW);
        if (!GetPropW(window, kProp)) {
          SetPropW(window, kProp, reinterpret_cast<HANDLE>(1));
          std::lock_guard<std::mutex> lock(state().mutex);
          const auto original = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(&windowProc)));
          if (original && original != &windowProc)
            state().procs[window] = original;
        }
      }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
  }

  // Windows of threads DXUP's hooks do not cover yet (made before DXUP was
  // loaded, or on a thread of their own before a swap chain names them): a
  // thread of DXUP's watches this process's windows being shown or brought
  // to the front and adopts them at once (out of context, in this process).
  inline void CALLBACK windowEvent(HWINEVENTHOOK, DWORD event, HWND window, LONG object, LONG child, DWORD, DWORD) {
    if (object != OBJID_WINDOW || child != CHILDID_SELF || !topLevel(window))
      return;
    adoptWindow(window);
    if (event == EVENT_SYSTEM_FOREGROUND)
      giveFrontAway(window);
  }

  inline DWORD WINAPI watchThread(void*) {
    const DWORD process = GetCurrentProcessId();
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &windowEvent, process, 0, WINEVENT_OUTOFCONTEXT);
    SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, &windowEvent, process, 0, WINEVENT_OUTOFCONTEXT);
    // The windows there already.
    EnumWindows([](HWND window, LPARAM) -> BOOL {
      DWORD owner = 0;
      GetWindowThreadProcessId(window, &owner);
      if (owner == GetCurrentProcessId() && IsWindowVisible(window))
        adoptWindow(window);
      return TRUE;
    }, 0);
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0)
      DispatchMessageW(&message);
    return 0;
  }

  // One watcher per process (the first of DXUP's modules or the test
  // program); its module stays loaded (the thread runs its code).
  inline void startWatcher() {
    wchar_t name[64];
    wsprintfW(name, L"Local\\DXUP.Headless.%lu", GetCurrentProcessId());
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
      if (mutex)
        CloseHandle(mutex);
      return;
    }
    // (The mutex stays open: its name marks the watcher for the process.)
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&watchThread), &self);
    if (HANDLE thread = CreateThread(nullptr, 64 * 1024, &watchThread, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
      CloseHandle(thread);
  }

  // The CBT hook on the calling thread (once per thread and module) and the
  // process's window watcher.
  inline void installForThisThread() {
    if (!enabled())
      return;
    installForThread(GetCurrentThreadId());
    startWatcher();
  }

  // A cursor clip on this process's window (games confine the cursor to
  // their window) is let go: the window is off the desktop.
  inline void releaseCursorClip(HWND window) {
    if (!enabled() || !window)
      return;
    RECT clip = {}, rect = {};
    if (!GetClipCursor(&clip) || !GetWindowRect(window, &rect))
      return;
    const bool full = clip.left <= GetSystemMetrics(SM_XVIRTUALSCREEN) && clip.top <= GetSystemMetrics(SM_YVIRTUALSCREEN)
      && clip.right >= GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN)
      && clip.bottom >= GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    RECT overlap = {};
    if (!full && IntersectRect(&overlap, &clip, &rect))
      ClipCursor(nullptr);
    // (A clip beyond the desktop is clamped to its edge by Windows.)
    else if (!full && clip.left >= GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN) - 1)
      ClipCursor(nullptr);
  }

}
