#pragma once

// Headless games make no sound (util_headless.h): every buffer this process
// hands to Windows' audio engine is marked silent. Only in this process, and
// nothing of it stays (a muted session would be muted at the next start too).

#include <windows.h>
#include <objbase.h>

#include <atomic>

namespace dxup::headless {

  // Windows' audio interfaces as far as they are used here, in their order
  // (mmdeviceapi.h brings a DirectDraw of its own into Direct3D 7 code).
  struct AudioRenderClient : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetBuffer(UINT32 frames, BYTE** data) = 0;
    virtual HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 frames, DWORD flags) = 0;
  };
  struct AudioClient : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Initialize(int shareMode, DWORD flags, LONGLONG duration, LONGLONG period, const void* format, const GUID* session) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStreamLatency(LONGLONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32*) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsFormatSupported(int, const void*, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(void** format) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDevicePeriod(LONGLONG*, LONGLONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE Start() = 0;
    virtual HRESULT STDMETHODCALLTYPE Stop() = 0;
    virtual HRESULT STDMETHODCALLTYPE Reset() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetService(REFIID, void**) = 0;
  };
  struct AudioDevice : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Activate(REFIID, DWORD context, void*, void**) = 0;
  };
  struct AudioDevices : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(int, DWORD, void**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(int flow, int role, AudioDevice**) = 0;
  };
  constexpr DWORD kSilentAudio = 2;   // AUDCLNT_BUFFERFLAGS_SILENT

  using ReleaseAudioBuffer = HRESULT (STDMETHODCALLTYPE*)(AudioRenderClient*, UINT32, DWORD);
  inline std::atomic<ReleaseAudioBuffer>& releaseAudioBuffer() {
    static std::atomic<ReleaseAudioBuffer> function{nullptr};
    return function;
  }
  inline HRESULT STDMETHODCALLTYPE releaseSilentBuffer(AudioRenderClient* client, UINT32 frames, DWORD flags) {
    return releaseAudioBuffer().load(std::memory_order_relaxed)(client, frames, flags | kSilentAudio);
  }

  // XAudio2, DirectSound and waveOut all end in audioses.dll's render client,
  // whose ReleaseBuffer is replaced in its table. On a thread with COM; false
  // without an audio device.
  inline bool silenceProcess() {
    const CLSID enumeratorClass = { 0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e } };
    const IID enumeratorId = { 0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 } };
    const IID clientId = { 0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 } };
    const IID renderId = { 0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 } };
    AudioDevices* devices = nullptr;
    AudioDevice* device = nullptr;
    AudioClient* client = nullptr;
    AudioRenderClient* render = nullptr;
    void* format = nullptr;
    bool done = false;
    if (SUCCEEDED(CoCreateInstance(enumeratorClass, nullptr, CLSCTX_ALL, enumeratorId, reinterpret_cast<void**>(&devices)))
     && SUCCEEDED(devices->GetDefaultAudioEndpoint(0 /* eRender */, 0 /* eConsole */, &device))
     && SUCCEEDED(device->Activate(clientId, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client)))
     && SUCCEEDED(client->GetMixFormat(&format))
     && SUCCEEDED(client->Initialize(0 /* shared */, 0, 1000000, 0, format, nullptr))
     && SUCCEEDED(client->GetService(renderId, reinterpret_cast<void**>(&render)))) {
      void** table = *reinterpret_cast<void***>(render);
      constexpr int kReleaseBuffer = 4;
      DWORD protection = 0;
      if (table[kReleaseBuffer] == reinterpret_cast<void*>(&releaseSilentBuffer)) {
        done = true;
      } else if (VirtualProtect(table + kReleaseBuffer, sizeof(void*), PAGE_READWRITE, &protection)) {
        // (The table is audioses.dll's: it stays loaded.)
        HMODULE audio = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(table), &audio);
        releaseAudioBuffer().store(reinterpret_cast<ReleaseAudioBuffer>(table[kReleaseBuffer]), std::memory_order_relaxed);
        InterlockedExchangePointer(table + kReleaseBuffer, reinterpret_cast<void*>(&releaseSilentBuffer));
        VirtualProtect(table + kReleaseBuffer, sizeof(void*), protection, &protection);
        done = true;
      }
    }
    if (format)
      CoTaskMemFree(format);
    if (render)
      render->Release();
    if (client)
      client->Release();
    if (device)
      device->Release();
    if (devices)
      devices->Release();
    return done;
  }

}
