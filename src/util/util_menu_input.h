#pragma once

// Keeps the keys of DXUP's open menu from the game where the low-level
// keyboard hook does not: Windows may leave a process's own low-level hook
// out when that process reads the keyboard as raw input, as DirectInput does
// (Skyrim: the arrow keys moved the game's menu, not DXUP's). While the menu
// is open, key presses are taken out of
// - what DirectInput's keyboards return (GetDeviceState, GetDeviceData;
//   dinput8.dll and dinput.dll, only if the game loaded them), and
// - the messages of the window's thread (WM_KEYDOWN, WM_INPUT).
// Releases go through, so that no key stays pressed for the game. All of it
// in this process and undone when the menu closes.

#ifdef _WIN32

#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <windows.h>
#include <dinput.h>

#include <atomic>
#include <cstring>

namespace dxup::menu_input {

  constexpr DWORD kKeys[] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_SPACE, VK_ESCAPE, VK_BACK };
  constexpr int kKeyCount = int(sizeof(kKeys) / sizeof(kKeys[0]));

  inline int keyIndex(DWORD key) {
    for (int i = 0; i < kKeyCount; i++)
      if (kKeys[i] == key)
        return i;
    return -1;
  }

  // Set while the game must not see the menu's keys.
  inline std::atomic<bool> g_filter{ false };

  // ---- DirectInput -----------------------------------------------------------

  inline bool menuScanCode(DWORD code) {
    switch (code) {
      case DIK_UP: case DIK_DOWN: case DIK_LEFT: case DIK_RIGHT: case DIK_RETURN: case DIK_NUMPADENTER:
      case DIK_SPACE: case DIK_ESCAPE: case DIK_BACK:
        return true;
      default:
        return false;
    }
  }

  using GetCapabilitiesFn = HRESULT(STDMETHODCALLTYPE*)(void*, DIDEVCAPS*);
  using GetDeviceStateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*);
  using GetDeviceDataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);

  constexpr int kGetCapabilities = 3, kGetDeviceState = 9, kGetDeviceData = 10;   // vtable slots

  // One device vtable: DirectInput 8 and the older one, Unicode and ANSI.
  struct DeviceTable {
    void**                        table = nullptr;
    std::atomic<GetDeviceStateFn> state{ nullptr };
    std::atomic<GetDeviceDataFn>  data{ nullptr };
    bool                          patched = false;
  };
  inline DeviceTable g_tables[4];

  inline bool isKeyboard(void* device) {
    DIDEVCAPS caps = {};
    caps.dwSize = sizeof(caps);
    const auto get = reinterpret_cast<GetCapabilitiesFn>((*static_cast<void***>(device))[kGetCapabilities]);
    if (FAILED(get(device, &caps)))
      return false;
    const DWORD type = caps.dwDevType & 0xff;
    return type == DI8DEVTYPE_KEYBOARD || type == 3;   // 3: DIDEVTYPE_KEYBOARD before DirectInput 8
  }

  template<int Table>
  HRESULT STDMETHODCALLTYPE getDeviceState(void* device, DWORD size, void* data) {
    const HRESULT hr = g_tables[Table].state.load()(device, size, data);
    if (SUCCEEDED(hr) && data && size == 256 && g_filter.load(std::memory_order_relaxed) && isKeyboard(device)) {
      for (DWORD code = 0; code < 256; code++)
        if (menuScanCode(code))
          static_cast<BYTE*>(data)[code] = 0;
    }
    return hr;
  }

  template<int Table>
  HRESULT STDMETHODCALLTYPE getDeviceData(void* device, DWORD size, DIDEVICEOBJECTDATA* data, DWORD* count, DWORD flags) {
    const HRESULT hr = g_tables[Table].data.load()(device, size, data, count, flags);
    if (SUCCEEDED(hr) && data && count && size >= 16 && g_filter.load(std::memory_order_relaxed) && isKeyboard(device)) {
      auto* bytes = reinterpret_cast<BYTE*>(data);
      DWORD kept = 0;
      for (DWORD i = 0; i < *count; i++) {
        const auto* entry = reinterpret_cast<const DIDEVICEOBJECTDATA*>(bytes + size_t(i) * size);
        if (menuScanCode(entry->dwOfs) && (entry->dwData & 0x80))
          continue;
        if (kept != i)
          std::memmove(bytes + size_t(kept) * size, entry, size);
        kept++;
      }
      *count = kept;
    }
    return hr;
  }

  inline bool writeSlot(void** slot, void* value) {
    DWORD protection = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &protection))
      return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), protection, &protection);
    return true;
  }

  // The vtable of the module's keyboard devices, from a device of DXUP's own.
  inline void** deviceTable(HMODULE module, bool eight, bool unicode) {
    static const GUID kKeyboard = { 0x6F1D2B61, 0xD5A0, 0x11CF, { 0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00 } };
    static const GUID kInput8A = { 0xBF798030, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
    static const GUID kInput8W = { 0xBF798031, 0x483A, 0x4DA2, { 0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00 } };
    IDirectInput8W* input = nullptr;   // CreateDevice is the same slot in all of them
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    if (eight) {
      using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, void**, IUnknown*);
      const auto create = reinterpret_cast<Fn>(GetProcAddress(module, "DirectInput8Create"));
      if (!create || FAILED(create(instance, 0x0800, unicode ? kInput8W : kInput8A, reinterpret_cast<void**>(&input), nullptr)))
        return nullptr;
    } else {
      using Fn = HRESULT(WINAPI*)(HINSTANCE, DWORD, void**, IUnknown*);
      const auto create = reinterpret_cast<Fn>(GetProcAddress(module, unicode ? "DirectInputCreateW" : "DirectInputCreateA"));
      if (!create || FAILED(create(instance, 0x0700, reinterpret_cast<void**>(&input), nullptr)))
        return nullptr;
    }
    void** table = nullptr;
    IDirectInputDevice8W* device = nullptr;
    if (input && SUCCEEDED(input->CreateDevice(kKeyboard, &device, nullptr)) && device) {
      table = *reinterpret_cast<void***>(device);
      device->Release();
    }
    if (input)
      input->Release();
    return table;
  }

  inline void patchTable(int index, void* state, void* data) {
    DeviceTable& entry = g_tables[index];
    if (entry.patched)
      return;
    if (!entry.table) {
      const bool eight = index < 2;
      const HMODULE module = GetModuleHandleW(eight ? L"dinput8.dll" : L"dinput.dll");
      if (!module)
        return;
      entry.table = deviceTable(module, eight, (index & 1) != 0);
      // Both character sets may share one table.
      for (int other = 0; other < index; other++)
        if (entry.table && g_tables[other].table == entry.table)
          entry.table = nullptr;
      if (!entry.table)
        return;
    }
    entry.state = reinterpret_cast<GetDeviceStateFn>(entry.table[kGetDeviceState]);
    entry.data = reinterpret_cast<GetDeviceDataFn>(entry.table[kGetDeviceData]);
    entry.patched = writeSlot(&entry.table[kGetDeviceState], state);
    if (entry.patched)
      writeSlot(&entry.table[kGetDeviceData], data);
  }

  inline void restoreTable(int index, void* state, void* data) {
    DeviceTable& entry = g_tables[index];
    if (!entry.patched)
      return;
    // Another hook put on top meanwhile keeps calling ours, which then only
    // passes the calls on.
    if (entry.table[kGetDeviceState] != state || (entry.table[kGetDeviceData] != data
        && entry.table[kGetDeviceData] != reinterpret_cast<void*>(entry.data.load())))
      return;
    writeSlot(&entry.table[kGetDeviceData], reinterpret_cast<void*>(entry.data.load()));
    writeSlot(&entry.table[kGetDeviceState], reinterpret_cast<void*>(entry.state.load()));
    entry.patched = false;
  }

  template<typename Fn>
  void forEachTable(Fn fn) {
    fn(0, reinterpret_cast<void*>(&getDeviceState<0>), reinterpret_cast<void*>(&getDeviceData<0>));
    fn(1, reinterpret_cast<void*>(&getDeviceState<1>), reinterpret_cast<void*>(&getDeviceData<1>));
    fn(2, reinterpret_cast<void*>(&getDeviceState<2>), reinterpret_cast<void*>(&getDeviceData<2>));
    fn(3, reinterpret_cast<void*>(&getDeviceState<3>), reinterpret_cast<void*>(&getDeviceData<3>));
  }

  // ---- window messages ---------------------------------------------------------

  inline LRESULT CALLBACK messageHook(int code, WPARAM remove, LPARAM data) {
    if (code == HC_ACTION && g_filter.load(std::memory_order_relaxed)) {
      auto* message = reinterpret_cast<MSG*>(data);
      if (message->message == WM_KEYDOWN || message->message == WM_SYSKEYDOWN) {
        if (keyIndex(DWORD(message->wParam)) >= 0)
          message->message = WM_NULL;
      } else if (message->message == WM_INPUT) {
        RAWINPUT raw = {};
        UINT size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(message->lParam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != UINT(-1)
         && raw.header.dwType == RIM_TYPEKEYBOARD && !(raw.data.keyboard.Flags & RI_KEY_BREAK)
         && keyIndex(raw.data.keyboard.VKey) >= 0)
          message->message = WM_NULL;
      }
    }
    return CallNextHookEx(nullptr, code, remove, data);
  }

  inline HHOOK g_messageHooks[2] = {};

  // The menu opened (the menu's thread): window is the swap chain's.
  inline void start(HWND window) {
    g_filter = true;
    forEachTable(patchTable);
    const HWND foreground = GetForegroundWindow();
    DWORD process = 0, threads[2] = {};
    threads[0] = GetWindowThreadProcessId(window, nullptr);
    threads[1] = GetWindowThreadProcessId(foreground, &process);
    if (process != GetCurrentProcessId() || threads[1] == threads[0])
      threads[1] = 0;
    for (int i = 0; i < 2; i++)
      if (threads[i] && !g_messageHooks[i])
        g_messageHooks[i] = SetWindowsHookExW(WH_GETMESSAGE, messageHook, nullptr, threads[i]);
  }

  // The menu is closed and its keys are released.
  inline void stop() {
    g_filter = false;
    forEachTable(restoreTable);
    for (HHOOK& hook : g_messageHooks) {
      if (hook)
        UnhookWindowsHookEx(hook);
      hook = nullptr;
    }
  }

}

#endif
