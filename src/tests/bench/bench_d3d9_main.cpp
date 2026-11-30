// Direct3D 9 benchmark runner: the `translate` group, staged next to DXUP's
// d3d9.dll for the DXUP run and run as-is for the Windows reference run.
//
//   dxup_bench_d3d9.exe [--out=FILE] [--suite=SUBSTRING] [--samples=N] [--list]
#include "bench_d3d9_common.h"

#include <cstring>

namespace bench9 {

  namespace {

    constexpr const char* kWindowClassName = "DxupBenchD3d9Window";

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

    std::string vendorName(unsigned vendorId) {
      switch (vendorId) {
        case 0x10DE: return "nvidia";
        case 0x1002: return "amd";
        case 0x8086: return "intel";
        case 0x13B5: return "arm";
        default: return "other";
      }
    }

  } // namespace

  bool Context::initialize(const bench::Options& options, std::string& error) {
    m_options = options;
    if (FAILED(Direct3DCreate9Ex(D3D_SDK_VERSION, reinterpret_cast<IDirect3D9Ex**>(m_d3d9.ReleaseAndGetAddressOf())))) {
      // DXUP's d3d9.dll answers the plain entry point; Windows answers both.
      m_d3d9.reset();
      m_d3d9.attach(Direct3DCreate9(D3D_SDK_VERSION));
      if (!m_d3d9) {
        error = "Direct3DCreate9 failed (no Direct3D 9 on this system)";
        return false;
      }
    }
    if (!createWindow(error))
      return false;

    D3DPRESENT_PARAMETERS present = {};
    present.Windowed = TRUE;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.BackBufferWidth = m_width;
    present.BackBufferHeight = m_height;
    present.BackBufferFormat = m_format;
    present.hDeviceWindow = m_window;
    present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    present.BackBufferCount = 2;

    const DWORD behaviour = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    if (FAILED(m_d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_window, behaviour, &present,
          m_device.ReleaseAndGetAddressOf()))) {
      if (FAILED(m_d3d9->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, m_window,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present,
            m_device.ReleaseAndGetAddressOf()))) {
        error = "IDirect3D9::CreateDevice failed";
        return false;
      }
    }

    if (!m_options.outputPath.empty()) {
      if (!m_recorder.open(m_options.outputPath, queryAdapterInfo())) {
        error = "cannot open the results file " + m_options.outputPath;
        return false;
      }
      m_recorder.note("api", "d3d9");
      m_recorder.note("options.samples", bench::formatString("%u", m_options.samples));
    }

    // One event query, re-issued by waitGpu(): a D3D9 EVENT query may be reused
    // after its GetData answered.
    if (FAILED(m_device->CreateQuery(D3DQUERYTYPE_EVENT, m_event.ReleaseAndGetAddressOf())))
      m_recorder.note("query", "D3DQUERYTYPE_EVENT unavailable: GPU waits fall back to Present");

    // Can this session allocate vertex memory at all? A HAL device under a
    // remote or headless desktop is created and then answers every
    // CreateVertexBuffer with D3DERR_INVALIDCALL - Windows' own d3d9.dll does
    // exactly the same - so the suites report a declared gap rather than ten
    // failures that look like defects in the code under test.
    {
      IDirect3DVertexBuffer9* probe = nullptr;
      const HRESULT hr = m_device->CreateVertexBuffer(64, 0, D3DFVF_XYZRHW, D3DPOOL_MANAGED, &probe, nullptr);
      if (SUCCEEDED(hr)) {
        m_vertexMemoryUsable = true;
        if (probe)
          probe->Release();
      } else {
        m_vertexMemoryUsable = false;
        m_recorder.note("vertexMemory",
          "this session's Direct3D 9 device refuses vertex buffers ("
          + bench::formatHResult(hr) + "), so the translate suites cannot run here");
      }
    }
    return true;
  }

  void Context::shutdown() {
    if (m_device) {
      m_device->EndScene();
      m_event.reset();
    }
    m_recorder.close();
    m_device.reset();
    m_d3d9.reset();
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
      error = bench::formatString("RegisterClassExA failed with %lu", static_cast<unsigned long>(GetLastError()));
      return false;
    }
    m_window = CreateWindowExA(0, kWindowClassName, "DXUP Direct3D 9 benchmark", WS_OVERLAPPEDWINDOW,
      CW_USEDEFAULT, CW_USEDEFAULT, static_cast<int>(m_width), static_cast<int>(m_height), nullptr, nullptr,
      GetModuleHandleA(nullptr), nullptr);
    if (!m_window) {
      error = bench::formatString("CreateWindowExA failed with %lu", static_cast<unsigned long>(GetLastError()));
      return false;
    }
    ShowWindow(m_window, SW_HIDE);
    return true;
  }

  std::string Context::loadedModulePath(const char* name) const {
    HMODULE module = GetModuleHandleA(name);
    if (!module)
      return "not loaded";
    char path[MAX_PATH * 2] = {};
    const DWORD length = GetModuleFileNameA(module, path, sizeof(path));
    return length > 0 ? std::string(path, length) : std::string("unknown");
  }

  bench::AdapterInfo Context::queryAdapterInfo() const {
    bench::AdapterInfo info;
    info.implementation = environmentValue("DXUP_BENCH_IMPL", "unknown");
    info.commit = environmentValue("DXUP_BENCH_COMMIT", "unknown");
    info.buildType = environmentValue("DXUP_BENCH_BUILD", "unknown");
    info.cpu = bench::formatString("%s, %u logical processors",
      environmentValue("PROCESSOR_IDENTIFIER", "unknown CPU").c_str(),
      static_cast<unsigned>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));
    info.os = "Windows";

    D3DADAPTER_IDENTIFIER9 identifier = {};
    if (m_d3d9 && SUCCEEDED(m_d3d9->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &identifier))) {
      info.adapter = identifier.Description;
      info.vendorId = identifier.VendorId;
      info.deviceId = identifier.DeviceId;
      info.vendor = vendorName(identifier.VendorId);
      const DWORD product = identifier.DriverVersion.HighPart >> 16;
      const DWORD version = identifier.DriverVersion.HighPart & 0xFFFF;
      const DWORD subVersion = identifier.DriverVersion.LowPart >> 16;
      const DWORD build = identifier.DriverVersion.LowPart & 0xFFFF;
      info.driver = bench::formatString("%u.%u.%u.%u", product, version, subVersion, build);
    }
    // Which d3d9.dll answered: the evidence that a run is a DXUP run.
    info.driver += " [d3d9: " + loadedModulePath("d3d9.dll") + "]";
    return info;
  }

  HRESULT Context::present() {
    return m_device ? m_device->Present(nullptr, nullptr, nullptr, nullptr) : E_FAIL;
  }

  void Context::setPresentVisible(bool visible) {
    if (!m_window)
      return;
    // SW_SHOWNOACTIVATE: a present is only paced to the display for a window
    // the desktop composes, and a benchmark must not steal focus to get one.
    ShowWindow(m_window, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    m_presentVisible = visible;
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

  void Context::waitGpu() {
    if (!m_device)
      return;
    if (!m_event) {
      m_device->Present(nullptr, nullptr, nullptr, nullptr);
      return;
    }
    if (FAILED(m_event->Issue(D3DISSUE_END)))
      return;
    BOOL done = FALSE;
    while (m_event->GetData(&done, sizeof(done), D3DGETDATA_FLUSH) == S_FALSE) {
    }
  }

  void Context::resetState() {
    if (!m_device)
      return;
    for (DWORD stage = 0; stage < 8; stage++) {
      m_device->SetTexture(stage, nullptr);
      // The stage arguments, not only the operation: a suite that points them
      // at the diffuse channel would otherwise change what the next suite's
      // texture stage reads, and the same suite would then report a different
      // number depending on which suites ran before it.
      m_device->SetTextureStageState(stage, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      m_device->SetTextureStageState(stage, D3DTSS_COLORARG2, D3DTA_CURRENT);
      m_device->SetTextureStageState(stage, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      m_device->SetTextureStageState(stage, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
      m_device->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
      m_device->SetSamplerState(stage, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
      m_device->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      m_device->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      m_device->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
      m_device->SetTextureStageState(stage, D3DTSS_COLOROP, stage == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE);
    }
    m_device->SetVertexShader(nullptr);
    m_device->SetPixelShader(nullptr);
    m_device->SetStreamSource(0, nullptr, 0, 0);
    m_device->SetIndices(nullptr);
    m_device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    m_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    m_device->SetRenderState(D3DRS_LIGHTING, FALSE);
    m_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    m_device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    // Identity view and projection, so an object-space suite starts from the
    // transforms the runtime itself starts from.
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    m_device->SetTransform(D3DTS_VIEW, &identity);
    m_device->SetTransform(D3DTS_PROJECTION, &identity);
    m_device->SetTransform(D3DTS_WORLD, &identity);
    D3DVIEWPORT9 viewport = { 0, 0, m_width, m_height, 0.0f, 1.0f };
    m_device->SetViewport(&viewport);
  }

} // namespace bench9

int main(int argc, char** argv) {
  bench::Options options;
  for (int i = 1; i < argc; i++) {
    const std::string argument = argv[i];
    if (argument.rfind("--out=", 0) == 0) {
      options.outputPath = argument.substr(6);
    } else if (argument.rfind("--suite=", 0) == 0) {
      options.filter = argument.substr(8);
    } else if (argument.rfind("--samples=", 0) == 0) {
      const int samples = std::atoi(argument.substr(10).c_str());
      options.samples = samples > 0 ? static_cast<unsigned>(samples) : options.samples;
    } else if (argument == "--list") {
      options.listOnly = true;
    } else if (argument == "--no-results") {
      options.outputPath.clear();
    } else {
      std::printf("unknown option: %s\n", argv[i]);
      return 2;
    }
  }

  std::vector<bench9::Suite> suites;
  bench9::registerD3d9Suites(suites);

  if (options.listOnly) {
    for (const bench9::Suite& suite : suites)
      std::printf("%-10s %-40s %s\n", "translate", suite.name, suite.what);
    return 0;
  }

  bench9::Context context;
  std::string error;
  if (!context.initialize(options, error)) {
    std::printf("[FAIL] initialize - %s\n", error.c_str());
    return 1;
  }

  const bench::AdapterInfo& info = context.recorder().info();
  std::printf("DXUP Direct3D 9 benchmark: %s on %s\n", info.implementation.c_str(), info.adapter.c_str());
  std::printf("  vendor %s (0x%04X:0x%04X) driver %s\n", info.vendor.c_str(), info.vendorId, info.deviceId,
    info.driver.c_str());
  std::printf("  commit %s, build %s, %u samples, results %s\n", info.commit.c_str(), info.buildType.c_str(),
    options.samples, options.outputPath.c_str());

  unsigned failures = 0, skipped = 0, ran = 0;
  for (const bench9::Suite& suite : suites) {
    if (!options.filter.empty() && std::strstr(suite.name, options.filter.c_str()) == nullptr)
      continue;
    // A session whose device cannot allocate vertex memory measures nothing in
    // any of these suites, so each one reports the same declared gap instead of
    // failing ten times and looking like ten defects.
    if (!context.vertexMemoryUsable() && suite.needsVertexMemory) {
      skipped++;
      const std::string reason =
        "this session's Direct3D 9 device refuses vertex buffers, so the translate suites cannot run here";
      context.recorder().skip(suite.name, reason);
      std::printf("[SKIP] %s - %s\n", suite.name, reason.c_str());
      std::fflush(stdout);
      continue;
    }
    context.resetState();
    error.clear();
    if (suite.body(context, error)) {
      ran++;
      std::printf("[PASS] %s\n", suite.name);
    } else if (!error.empty() && error.rfind("SKIP:", 0) == 0) {
      skipped++;
      context.recorder().skip(suite.name, error.substr(5));
      std::printf("[SKIP] %s - %s\n", suite.name, error.c_str() + 5);
    } else {
      failures++;
      std::printf("[FAIL] %s - %s\n", suite.name, error.c_str());
    }
    std::fflush(stdout);
  }

  context.shutdown();
  std::printf("Summary: %u ran, %u skipped, %u failed\n", ran, skipped, failures);
  return failures == 0 ? 0 : 1;
}
