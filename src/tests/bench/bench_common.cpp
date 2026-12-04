#include "bench_common.h"

namespace bench {

  namespace {

    constexpr const char* kWindowClassName = "DxupBenchWindow";

    LRESULT CALLBACK benchWindowProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
      switch (message) {
        case WM_CLOSE:
          return 0;
        case WM_DESTROY:
          PostQuitMessage(0);
          return 0;
        default:
          return DefWindowProcA(hwnd, message, wparam, lparam);
      }
    }

    std::string environmentValue(const char* name, const char* fallback) {
      char value[512] = {};
      const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
      return length > 0 && length < sizeof(value) ? std::string(value) : std::string(fallback);
    }

    // An adapter description is UTF-16; the results file is UTF-8.
    std::string wideToUtf8(const wchar_t* text) {
      if (!text || !*text)
        return "unknown";
      const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
      if (bytes <= 1)
        return "unknown";
      std::string out(static_cast<size_t>(bytes - 1), '\0');
      WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], bytes, nullptr, nullptr);
      return out;
    }

    std::string vendorName(unsigned vendorId) {
      switch (vendorId) {
        case 0x10DE: return "nvidia";
        case 0x1002: return "amd";
        case 0x8086: return "intel";
        case 0x13B5: return "arm";
        default: return "other";
      }
    }

    std::string operatingSystemName() {
      // GetVersionEx lies for a manifest-less process; RtlGetVersion does not.
      using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
      RTL_OSVERSIONINFOW info = {};
      info.dwOSVersionInfoSize = sizeof(info);
      HMODULE ntdll = GetModuleHandleA("ntdll.dll");
      auto rtlGetVersion = ntdll ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
      if (rtlGetVersion && rtlGetVersion(&info) == 0)
        return formatString("Windows %lu.%lu.%lu", info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
      return "Windows";
    }

    std::string cpuName() {
      std::string identifier = environmentValue("PROCESSOR_IDENTIFIER", "unknown CPU");
      SYSTEM_INFO info = {};
      GetNativeSystemInfo(&info);
      return formatString("%s, %u logical processors", identifier.c_str(),
        static_cast<unsigned>(info.dwNumberOfProcessors));
    }

  } // namespace

  bool Context::initialize(const Options& options, std::string& error) {
    m_options = options;
    if (!m_compiler.available()) {
      error = "no D3D compiler runtime (d3dcompiler_47.dll is missing)";
      return false;
    }
    if (!createWindow(error))
      return false;
    if (!createDeviceAndSwapChain(error))
      return false;

    if (!m_options.outputPath.empty()) {
      if (!m_recorder.open(m_options.outputPath, queryAdapterInfo())) {
        error = formatString("cannot open the results file %s", m_options.outputPath.c_str());
        return false;
      }
      m_recorder.note("driverType", m_driverName);
      m_recorder.noteNumber("featureLevel", double(m_featureLevel));
      m_recorder.note("options.samples", formatString("%u", m_options.samples));
    }

    // Timing queries: waitGpu() and the GPU timers every suite uses.
    if (!createEventQuery(m_event, error))
      return false;
    D3D11_QUERY_DESC queryDesc = {};
    queryDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
    if (FAILED(m_device->CreateQuery(&queryDesc, m_disjoint.ReleaseAndGetAddressOf()))) {
      error = "CreateQuery(TIMESTAMP_DISJOINT) failed";
      return false;
    }
    queryDesc.Query = D3D11_QUERY_TIMESTAMP;
    if (FAILED(m_device->CreateQuery(&queryDesc, m_begin.ReleaseAndGetAddressOf()))
     || FAILED(m_device->CreateQuery(&queryDesc, m_end.ReleaseAndGetAddressOf()))) {
      error = "CreateQuery(TIMESTAMP) failed";
      return false;
    }
    return true;
  }

  void Context::shutdown() {
    if (m_context) {
      m_context->ClearState();
      m_context->Flush();
    }
    m_recorder.close();
    m_backBufferRtv.reset();
    m_backBuffer.reset();
    m_swapChain.reset();
    m_end.reset();
    m_begin.reset();
    m_disjoint.reset();
    m_event.reset();
    m_context.reset();
    m_device.reset();
    if (m_window) {
      DestroyWindow(m_window);
      m_window = nullptr;
    }
    if (m_windowClassRegistered) {
      UnregisterClassA(kWindowClassName, GetModuleHandleA(nullptr));
      m_windowClassRegistered = false;
    }
  }

  bool Context::createWindow(std::string& error) {
    WNDCLASSEXA windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = benchWindowProc;
    windowClass.hInstance = GetModuleHandleA(nullptr);
    windowClass.lpszClassName = kWindowClassName;
    if (RegisterClassExA(&windowClass)) {
      m_windowClassRegistered = true;
    } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      error = formatString("RegisterClassExA failed with %lu", static_cast<unsigned long>(GetLastError()));
      return false;
    }

    m_window = CreateWindowExA(0, kWindowClassName, "DXUP benchmark", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
      CW_USEDEFAULT, static_cast<int>(m_width), static_cast<int>(m_height), nullptr, nullptr,
      GetModuleHandleA(nullptr), nullptr);
    if (!m_window) {
      error = formatString("CreateWindowExA failed with %lu", static_cast<unsigned long>(GetLastError()));
      return false;
    }
    ShowWindow(m_window, SW_HIDE);
    return true;
  }

  bool Context::createDeviceAndSwapChain(std::string& error) {
    static const D3D_FEATURE_LEVEL kFeatureLevels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    DXGI_SWAP_CHAIN_DESC swapDesc = {};
    swapDesc.BufferDesc.Width = m_width;
    swapDesc.BufferDesc.Height = m_height;
    swapDesc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.BufferDesc.RefreshRate.Numerator = 0;
    swapDesc.BufferDesc.RefreshRate.Denominator = 0;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = 2;
    swapDesc.OutputWindow = m_window;
    swapDesc.Windowed = TRUE;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    auto tryCreate = [&](D3D_DRIVER_TYPE driverType, const char* driverName) {
      D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
      HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, driverType, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        kFeatureLevels, static_cast<UINT>(std::size(kFeatureLevels)), D3D11_SDK_VERSION, &swapDesc,
        m_swapChain.ReleaseAndGetAddressOf(), m_device.ReleaseAndGetAddressOf(), &featureLevel,
        m_context.ReleaseAndGetAddressOf());
      if (hr == E_INVALIDARG) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, driverType, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
          &kFeatureLevels[1], 1, D3D11_SDK_VERSION, &swapDesc, m_swapChain.ReleaseAndGetAddressOf(),
          m_device.ReleaseAndGetAddressOf(), &featureLevel, m_context.ReleaseAndGetAddressOf());
      }
      if (FAILED(hr)) {
        error = formatString("D3D11CreateDeviceAndSwapChain(%s) failed: %s", driverName,
          formatHResult(hr).c_str());
        return false;
      }
      m_driverName = driverName;
      m_featureLevel = featureLevel;
      return true;
    };

    if (!tryCreate(D3D_DRIVER_TYPE_HARDWARE, "hardware")) {
      if (!tryCreate(D3D_DRIVER_TYPE_WARP, "warp"))
        return false;
    }
    if (m_featureLevel < D3D_FEATURE_LEVEL_11_0) {
      error = formatString("feature level 11.0 is required, got 0x%04X", static_cast<unsigned>(m_featureLevel));
      return false;
    }
    if (FAILED(m_swapChain->GetBuffer(0, IID_PPV_ARGS(m_backBuffer.ReleaseAndGetAddressOf())))
     || FAILED(m_device->CreateRenderTargetView(m_backBuffer.Get(), nullptr, m_backBufferRtv.ReleaseAndGetAddressOf()))) {
      error = "swap chain back buffer render target failed";
      return false;
    }

    DXGI_SWAP_CHAIN_DESC created = {};
    if (SUCCEEDED(m_swapChain->GetDesc(&created))) {
      m_width = created.BufferDesc.Width;
      m_height = created.BufferDesc.Height;
    }
    m_backBufferRtvRaw = m_backBufferRtv.Get();
    m_context->OMSetRenderTargets(1, &m_backBufferRtvRaw, nullptr);
    setViewport(m_width, m_height);
    return true;
  }

  AdapterInfo Context::queryAdapterInfo() const {
    AdapterInfo info;
    info.implementation = environmentValue("DXUP_BENCH_IMPL", "unknown");
    info.commit = environmentValue("DXUP_BENCH_COMMIT", "unknown");
    info.buildType = environmentValue("DXUP_BENCH_BUILD", "unknown");
    info.cpu = cpuName();
    info.os = operatingSystemName();

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (m_device && SUCCEEDED(m_device->QueryInterface(IID_PPV_ARGS(dxgiDevice.ReleaseAndGetAddressOf())))
     && SUCCEEDED(dxgiDevice->GetAdapter(adapter.ReleaseAndGetAddressOf()))) {
      DXGI_ADAPTER_DESC desc = {};
      if (SUCCEEDED(adapter->GetDesc(&desc))) {
        info.adapter = wideToUtf8(desc.Description);
        info.vendorId = desc.VendorId;
        info.deviceId = desc.DeviceId;
        info.vendor = vendorName(desc.VendorId);
        info.memoryBytes = desc.DedicatedVideoMemory;
      }
      // The adapter's UMD version: the driver a baseline was recorded on. DXUP
      // may not answer it, which stays "unknown" rather than failing the run.
      LARGE_INTEGER version = {};
      if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version))) {
        const auto raw = static_cast<unsigned long long>(version.QuadPart);
        info.driver = formatString("%u.%u.%u.%u", unsigned((raw >> 48) & 0xFFFF), unsigned((raw >> 32) & 0xFFFF),
          unsigned((raw >> 16) & 0xFFFF), unsigned(raw & 0xFFFF));
      }
    }
    return info;
  }

  DXGI_FORMAT Context::backBufferFormat() const {
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (m_swapChain && SUCCEEDED(m_swapChain->GetDesc(&desc)))
      return desc.BufferDesc.Format;
    return DXGI_FORMAT_R8G8B8A8_UNORM;
  }

  HRESULT Context::present(unsigned syncInterval, unsigned flags) {
    return m_swapChain ? m_swapChain->Present(syncInterval, flags) : E_FAIL;
  }

  void Context::setPresentVisible(bool visible) {
    if (!m_window)
      return;
    // SW_SHOWNOACTIVATE: a present is only paced to the display for a window
    // the desktop composes, and a benchmark must not steal focus to get one.
    ShowWindow(m_window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    m_presentVisible = visible;
  }

  bool Context::waitForQuery(ID3D11Query* query, void* data, unsigned bytes) {
    if (!query)
      return false;
    for (unsigned spin = 0;; spin++) {
      const HRESULT hr = m_context->GetData(query, data, bytes, 0);
      if (hr == S_OK)
        return true;
      if (FAILED(hr))
        return false;
      // Every 256 polls the device is asked whether it still exists: a removed
      // device answers no query, and the alternative to giving up is a hang.
      if ((spin & 0xFFu) == 0xFFu && m_device && FAILED(m_device->GetDeviceRemovedReason()))
        return false;
    }
  }

  void Context::pumpMessages() {
    if (!m_window)
      return;
    MSG message = {};
    while (PeekMessageA(&message, m_window, 0, 0, PM_REMOVE)) {
      if (message.message == WM_QUIT)
        break;
      TranslateMessage(&message);
      DispatchMessageA(&message);
    }
  }

  bool Context::createColorTarget(UINT width, UINT height, DXGI_FORMAT format, UINT bindFlags, Target& target,
                                  std::string& error) {
    target = Target();
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bindFlags;
    HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, target.texture.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = formatString("CreateTexture2D(%ux%u, format %u) failed: %s", width, height,
        static_cast<unsigned>(format), formatHResult(hr).c_str());
      return false;
    }
    if (bindFlags & D3D11_BIND_RENDER_TARGET) {
      if (FAILED(hr = m_device->CreateRenderTargetView(target.texture.Get(), nullptr, target.rtv.ReleaseAndGetAddressOf()))) {
        error = "CreateRenderTargetView failed: " + formatHResult(hr);
        return false;
      }
    }
    if (bindFlags & D3D11_BIND_SHADER_RESOURCE) {
      if (FAILED(hr = m_device->CreateShaderResourceView(target.texture.Get(), nullptr, target.srv.ReleaseAndGetAddressOf()))) {
        error = "CreateShaderResourceView failed: " + formatHResult(hr);
        return false;
      }
    }
    if (bindFlags & D3D11_BIND_UNORDERED_ACCESS) {
      if (FAILED(hr = m_device->CreateUnorderedAccessView(target.texture.Get(), nullptr, target.uav.ReleaseAndGetAddressOf()))) {
        error = "CreateUnorderedAccessView failed: " + formatHResult(hr);
        return false;
      }
    }
    target.width = width;
    target.height = height;
    target.format = format;
    target.bindFlags = bindFlags;
    return true;
  }

  bool Context::createDepthTarget(UINT width, UINT height, Target& target, std::string& error) {
    target = Target();
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, target.texture.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = formatString("CreateTexture2D(depth) failed: %s", formatHResult(hr).c_str());
      return false;
    }
    if (FAILED(hr = m_device->CreateDepthStencilView(target.texture.Get(), nullptr, target.dsv.ReleaseAndGetAddressOf()))) {
      error = "CreateDepthStencilView failed: " + formatHResult(hr);
      return false;
    }
    target.width = width;
    target.height = height;
    target.format = desc.Format;
    target.bindFlags = D3D11_BIND_DEPTH_STENCIL;
    return true;
  }

  bool Context::createBuffer(UINT bytes, UINT bindFlags, UINT miscFlags, UINT structureStride,
                             const void* initialData, ComPtr<ID3D11Buffer>& buffer, std::string& error) {
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = bytes;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bindFlags;
    desc.MiscFlags = miscFlags;
    desc.StructureByteStride = structureStride;
    D3D11_SUBRESOURCE_DATA data = {};
    data.pSysMem = initialData;
    HRESULT hr = m_device->CreateBuffer(&desc, initialData ? &data : nullptr, buffer.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = formatString("CreateBuffer(%u) failed: %s", bytes, formatHResult(hr).c_str());
      return false;
    }
    return true;
  }

  bool Context::createDynamicBuffer(UINT bytes, UINT bindFlags, ComPtr<ID3D11Buffer>& buffer, std::string& error) {
    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = bytes;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = bindFlags;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    const HRESULT hr = m_device->CreateBuffer(&desc, nullptr, buffer.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = formatString("CreateBuffer(dynamic %u) failed: %s", bytes, formatHResult(hr).c_str());
      return false;
    }
    return true;
  }

  bool Context::createVertexShader(const char* source, const char* entry, ComPtr<ID3D11VertexShader>& shader,
                                   std::string& error) {
    ComPtr<ID3DBlob> bytecode;
    if (!m_compiler.compile(source, entry, "vs_5_0", bytecode, error))
      return false;
    const HRESULT hr = m_device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
      nullptr, shader.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = "CreateVertexShader failed: " + formatHResult(hr);
      return false;
    }
    return true;
  }

  bool Context::createPixelShader(const char* source, const char* entry, ComPtr<ID3D11PixelShader>& shader,
                                  std::string& error) {
    ComPtr<ID3DBlob> bytecode;
    if (!m_compiler.compile(source, entry, "ps_5_0", bytecode, error))
      return false;
    const HRESULT hr = m_device->CreatePixelShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
      nullptr, shader.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = "CreatePixelShader failed: " + formatHResult(hr);
      return false;
    }
    return true;
  }

  bool Context::createComputeShader(const char* source, const char* entry, ComPtr<ID3D11ComputeShader>& shader,
                                    std::string& error) {
    ComPtr<ID3DBlob> bytecode;
    if (!m_compiler.compile(source, entry, "cs_5_0", bytecode, error))
      return false;
    const HRESULT hr = m_device->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
      nullptr, shader.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = "CreateComputeShader failed: " + formatHResult(hr);
      return false;
    }
    return true;
  }

  bool Context::createEventQuery(ComPtr<ID3D11Query>& query, std::string& error) {
    D3D11_QUERY_DESC desc = {};
    desc.Query = D3D11_QUERY_EVENT;
    const HRESULT hr = m_device->CreateQuery(&desc, query.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
      error = "CreateQuery(EVENT) failed: " + formatHResult(hr);
      return false;
    }
    return true;
  }

  void Context::setViewport(UINT width, UINT height) {
    D3D11_VIEWPORT viewport = {};
    viewport.Width = static_cast<float>(width);
    viewport.Height = static_cast<float>(height);
    viewport.MaxDepth = 1.0f;
    m_context->RSSetViewports(1, &viewport);
  }

  void Context::resetState() {
    m_context->ClearState();
    if (m_backBufferRtv) {
      ID3D11RenderTargetView* rtv = m_backBufferRtv.Get();
      m_context->OMSetRenderTargets(1, &rtv, nullptr);
    }
    setViewport(m_width, m_height);
    m_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  }

  void Context::waitGpu() {
    if (!m_context)
      return;
    if (!m_event) {
      m_context->Flush();
      return;
    }
    m_context->End(m_event.Get());
    BOOL done = FALSE;
    // GetData spins until the GPU passes the fence; a game's CPU never does
    // this, a benchmark must, or it measures its own queue depth.
    //
    // A removed device never passes it, so the spin has to be able to give up:
    // every 256 polls the device is asked whether it still exists. Without
    // that, a device removal turns any suite into a hang and the run never
    // reports the numbers it already measured.
    for (unsigned spin = 0;; spin++) {
      const HRESULT hr = m_context->GetData(m_event.Get(), &done, sizeof(done), 0);
      if (hr == S_OK)
        return;
      if (FAILED(hr))
        return;
      if ((spin & 0xFFu) == 0xFFu && m_device && FAILED(m_device->GetDeviceRemovedReason()))
        return;
    }
  }

} // namespace bench
