// Shared machinery of DXUP's performance benchmarks: the device and swap chain,
// shader compilation, GPU and CPU timing, and the suite registry.
//
// What a suite must do, so its numbers are comparable and trustworthy:
//   1. create what it needs, run the measured work once untimed (warm-up:
//      pipelines, descriptors, residency and clocks all settle on first use),
//   2. collect at least five timed samples of the same work,
//   3. record them through record() with the metric id the coverage manifest
//      (bench_manifest.json) names, and a policy whose tolerance it can meet,
//   4. touch nothing the other suites own: a suite that leaves state behind
//      distorts the one after it (resetState() is provided).
//
// Everything is measured in milliseconds per operation, per pass or per frame,
// with the GPU drained between samples so a number describes the code it names
// and not the driver's queue depth.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bench_report.h"
#include "bench_stats.h"

namespace bench {

  template <typename T>
  class ComPtr {
  public:
    ComPtr() = default;
    ComPtr(std::nullptr_t) {}
    ComPtr(const ComPtr& other) : m_ptr(other.m_ptr) {
      if (m_ptr)
        m_ptr->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : m_ptr(other.m_ptr) { other.m_ptr = nullptr; }
    ComPtr& operator=(const ComPtr& other) {
      if (this != &other) {
        if (other.m_ptr)
          other.m_ptr->AddRef();
        reset();
        m_ptr = other.m_ptr;
      }
      return *this;
    }
    ComPtr& operator=(ComPtr&& other) noexcept {
      if (this != &other) {
        reset();
        m_ptr = other.m_ptr;
        other.m_ptr = nullptr;
      }
      return *this;
    }
    ~ComPtr() { reset(); }

    void reset() {
      if (m_ptr) {
        m_ptr->Release();
        m_ptr = nullptr;
      }
    }
    // Takes ownership of a reference the caller already holds.
    void attach(T* ptr) {
      reset();
      m_ptr = ptr;
    }
    T* Get() const { return m_ptr; }
    T** GetAddressOf() {
      reset();
      return &m_ptr;
    }
    T** ReleaseAndGetAddressOf() {
      reset();
      return &m_ptr;
    }
    T* operator->() const { return m_ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }

  private:
    T* m_ptr = nullptr;
  };

  inline std::string formatString(const char* format, ...) {
    char buffer[1024] = {};
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    return buffer;
  }

  inline std::string formatHResult(HRESULT hr) {
    return formatString("0x%08lX", static_cast<unsigned long>(hr));
  }

  // The full-screen triangle every pass-oriented benchmark draws.
  inline const char* fullscreenTriangleVs() {
    return R"(
struct VSOutput {
  float4 position : SV_Position;
};
VSOutput main(uint vertexId : SV_VertexID) {
  float2 positions[3] = { float2(-1.0f, -1.0f), float2(-1.0f, 3.0f), float2(3.0f, -1.0f) };
  VSOutput output;
  output.position = float4(positions[vertexId], 0.0f, 1.0f);
  return output;
}
)";
  }

  // Compiles the benchmark shaders through the D3D compiler runtime, the way
  // the test apps do: no import lib, so a missing d3dcompiler_47.dll is a
  // reported error rather than a load failure of the whole benchmark.
  class ShaderCompiler {
  public:
    ShaderCompiler() {
      static const char* kCompilerDlls[] = { "d3dcompiler_47.dll", "d3dcompiler_43.dll" };
      for (const char* dllName : kCompilerDlls) {
        m_module = LoadLibraryA(dllName);
        if (!m_module)
          continue;
        m_compile = reinterpret_cast<D3DCompileFn>(GetProcAddress(m_module, "D3DCompile"));
        if (m_compile)
          return;
        FreeLibrary(m_module);
        m_module = nullptr;
      }
    }

    ~ShaderCompiler() {
      if (m_module)
        FreeLibrary(m_module);
    }

    bool available() const { return m_compile != nullptr; }

    bool compile(const char* source, const char* entry, const char* target,
                 ComPtr<ID3DBlob>& blob, std::string& error) const {
      if (!m_compile) {
        error = "D3DCompile is unavailable (d3dcompiler_47.dll)";
        return false;
      }
      UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
      ComPtr<ID3DBlob> errors;
      HRESULT hr = m_compile(source, std::strlen(source), nullptr, nullptr, nullptr, entry, target, flags, 0,
        blob.ReleaseAndGetAddressOf(), errors.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = formatString("D3DCompile(%s, %s) failed: %s", entry, target, formatHResult(hr).c_str());
        if (errors && errors->GetBufferPointer() && errors->GetBufferSize()) {
          error += " | ";
          error.append(static_cast<const char*>(errors->GetBufferPointer()),
            static_cast<const char*>(errors->GetBufferPointer()) + errors->GetBufferSize());
        }
        return false;
      }
      return true;
    }

  private:
    using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
      LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

    HMODULE m_module = nullptr;
    D3DCompileFn m_compile = nullptr;
  };

  // A texture with the views a benchmark needs; views the bind flags did not
  // allow stay null.
  struct Target {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    ComPtr<ID3D11DepthStencilView> dsv;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT bindFlags = 0;
  };

  struct Options {
    std::string outputPath = "dxup_bench.jsonl";
    std::string filter;        // only suites whose name contains this
    std::string group;         // only this group: cpu, gpu, hitch, translate, vendor
    unsigned samples = 7;      // timed samples per metric (medians hide outliers at 5)
    bool listOnly = false;
    bool verbose = false;
  };

  // One benchmark: its group and metric namespace, the id the coverage manifest
  // requires, and the suite body. A body returns false with `error` set to skip
  // (a missing feature) and true once it has recorded its metrics.
  struct Suite {
    const char* group;
    const char* name;
    const char* what;
    bool (*body)(class Context& context, std::string& error);
  };

  // Where a run's numbers go, and the device they were measured on.
  class Context {
  public:
    bool initialize(const Options& options, std::string& error);
    void shutdown();

    ID3D11Device* device() const { return m_device.Get(); }
    ID3D11DeviceContext* context() const { return m_context.Get(); }
    HWND window() const { return m_window; }
    Options& options() { return m_options; }
    const Options& options() const { return m_options; }
    Recorder& recorder() { return m_recorder; }
    ShaderCompiler& compiler() { return m_compiler; }

    // The swap chain's back buffer format: what a Present-path benchmark must
    // draw into.
    DXGI_FORMAT backBufferFormat() const;
    UINT backBufferWidth() const { return m_width; }
    UINT backBufferHeight() const { return m_height; }

    // Presents and returns the HRESULT, so a benchmark can tell a failed
    // present (occluded window) from a slow one.
    HRESULT present(unsigned syncInterval, unsigned flags);

    // The swap chain, for a suite that has to describe or check it (swap
    // effect, tearing, buffer count) instead of assuming how it was created.
    IDXGISwapChain* swapChain() const { return m_swapChain.Get(); }

    // Shows the window without activating it, or hides it again.
    //
    // A present that waits for the display only waits for a window the desktop
    // composes. Hidden, DXGI answers at once with DXGI_STATUS_OCCLUDED instead
    // of pacing to a vblank, so a VSync-path or Present-cost benchmark must
    // show the window first - otherwise it measures the submit and calls it a
    // frame.
    void setPresentVisible(bool visible);
    bool presentVisible() const { return m_presentVisible; }

    // "hardware" or "warp". A software adapter runs a 4K burst three orders of
    // magnitude slower, so a GPU-bound suite skips itself there instead of
    // taking the run hostage.
    const std::string& driverType() const { return m_driverName; }
    bool isWarp() const { return m_driverName == "warp"; }

    // ----- resource creation ------------------------------------------------
    bool createColorTarget(UINT width, UINT height, DXGI_FORMAT format, UINT bindFlags,
                           Target& target, std::string& error);
    bool createDepthTarget(UINT width, UINT height, Target& target, std::string& error);
    bool createBuffer(UINT bytes, UINT bindFlags, UINT miscFlags, UINT structureStride,
                      const void* initialData, ComPtr<ID3D11Buffer>& buffer, std::string& error);
    // A D3D11_USAGE_DYNAMIC buffer with CPU write access: the only kind that may
    // be mapped with D3D11_MAP_WRITE_DISCARD.
    bool createDynamicBuffer(UINT bytes, UINT bindFlags, ComPtr<ID3D11Buffer>& buffer, std::string& error);
    bool createVertexShader(const char* source, const char* entry, ComPtr<ID3D11VertexShader>& shader,
                            std::string& error);
    bool createPixelShader(const char* source, const char* entry, ComPtr<ID3D11PixelShader>& shader,
                           std::string& error);
    bool createComputeShader(const char* source, const char* entry, ComPtr<ID3D11ComputeShader>& shader,
                             std::string& error);
    bool createEventQuery(ComPtr<ID3D11Query>& query, std::string& error);

    void setViewport(UINT width, UINT height);
    // Puts the immediate context back to a known state between suites.
    void resetState();

    // Waits until the GPU finished every command issued so far.
    void waitGpu();

    // ----- timing -----------------------------------------------------------
    // Wall time per iteration of `body` in milliseconds, `samples` times, after
    // a warm-up, with the GPU drained after each sample. appCycles gets the
    // fewest cycles the calling thread itself spent per iteration
    // (QueryThreadCycleTime): the application thread's share, which the wall
    // time hides while a worker thread records or submits.
    //
    // The iteration count grows until one sample lasts at least `minSampleMs`:
    // a sample shorter than a scheduler timeslice measures Windows' timer
    // resolution, not the call. That also keeps the same suite comparable
    // across machines whose CPUs differ by an order of magnitude.
    template <typename Body>
    std::vector<double> cpuMsPerIteration(unsigned iterations, unsigned samples, Body&& body,
                                          double* appCycles = nullptr, double minSampleMs = 5.0) {
      const unsigned warmup = (std::max)(1u, iterations / 10);
      for (unsigned i = 0; i < warmup; i++)
        body(i);
      waitGpu();

      LARGE_INTEGER frequency = {};
      QueryPerformanceFrequency(&frequency);
      auto wallMs = [&frequency](LARGE_INTEGER start, LARGE_INTEGER end) {
        return double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
      };

      // Scale the iteration count so one sample is long enough to time.
      for (unsigned attempt = 0; attempt < 4; attempt++) {
        LARGE_INTEGER start = {}, end = {};
        QueryPerformanceCounter(&start);
        for (unsigned i = 0; i < iterations; i++)
          body(i);
        QueryPerformanceCounter(&end);
        waitGpu();
        const double ms = wallMs(start, end);
        if (ms >= minSampleMs || iterations > (1u << 24))
          break;
        const double factor = ms > 0.0 ? minSampleMs / ms : 8.0;
        iterations = static_cast<unsigned>(double(iterations) * (std::min)((std::max)(factor, 2.0), 16.0));
      }

      std::vector<double> result;
      result.reserve(samples);
      std::vector<double> cycles;
      cycles.reserve(samples);
      for (unsigned sample = 0; sample < samples; sample++) {
        ULONG64 cyclesBefore = 0, cyclesAfter = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cyclesBefore);
        LARGE_INTEGER start = {}, end = {};
        QueryPerformanceCounter(&start);
        for (unsigned i = 0; i < iterations; i++)
          body(i);
        QueryPerformanceCounter(&end);
        QueryThreadCycleTime(GetCurrentThread(), &cyclesAfter);
        waitGpu();
        result.push_back(wallMs(start, end) / double(iterations));
        cycles.push_back(double(cyclesAfter - cyclesBefore) / double(iterations));
      }
      if (appCycles) {
        std::sort(cycles.begin(), cycles.end());
        *appCycles = cycles.empty() ? 0.0 : cycles.front();
      }
      return result;
    }

    // GPU time of one call of `body` in milliseconds, `samples` times: timestamp
    // queries around the work, GPU drained after each. Samples come back 0.0
    // when the driver reports a disjoint counter (a run is then unusable and
    // summarize() shows it).
    template <typename Body>
    std::vector<double> gpuMsPerPass(unsigned samples, Body&& body) {
      std::vector<double> result;
      if (!m_disjoint || !m_begin || !m_end)
        return result;
      body();
      waitGpu();
      for (unsigned sample = 0; sample < samples; sample++) {
        m_context->Begin(m_disjoint.Get());
        m_context->End(m_begin.Get());
        body();
        m_context->End(m_end.Get());
        m_context->End(m_disjoint.Get());
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData = {};
        UINT64 begin = 0, end = 0;
        // Polled, not spun forever: a removed device never answers a timestamp
        // query, and a benchmark that hangs takes the numbers it already
        // measured with it. A sample the GPU cannot describe stays 0.0, which
        // the suites reject.
        if (!waitForQuery(m_disjoint.Get(), &disjointData, sizeof(disjointData))
         || !waitForQuery(m_begin.Get(), &begin, sizeof(begin))
         || !waitForQuery(m_end.Get(), &end, sizeof(end))) {
          result.push_back(0.0);
          continue;
        }
        result.push_back(disjointData.Disjoint || end <= begin
          ? 0.0
          : double(end - begin) * 1000.0 / double(disjointData.Frequency));
      }
      return result;
    }

    // Per-frame times in milliseconds, one Present per frame (the frame loop of
    // a game with the GPU pipelined behind it). drainEvery 1 waits for the GPU
    // at the end of every frame - the pure GPU cost of a frame, comparable
    // across builds; 0 lets the queue fill as a game's does, which is where
    // stutter and pacing show up.
    template <typename Frame>
    std::vector<double> frameTimesMs(unsigned frames, unsigned warmupFrames, unsigned drainEvery, Frame&& frame) {
      return frameSeriesMs(frames, warmupFrames, drainEvery, 0, std::forward<Frame>(frame)).ms;
    }

    // A frame series, and what happened to its presents.
    //
    // The timings alone are not a measurement: a present that starts failing
    // mid-series (device removed, window occluded) turns every later frame into
    // a cheap one, and the suite would report a faster run. A suite that gates
    // on a frame series must therefore look at presentFailures and occluded and
    // fail or skip, rather than record whatever came back.
    struct FrameSeries {
      std::vector<double> ms;
      // Presents that returned a failure code, and presents the desktop did
      // not compose (DXGI_STATUS_OCCLUDED): both mean the frame was not shown.
      unsigned presentFailures = 0;
      unsigned occluded = 0;
      HRESULT firstFailure = S_OK;
      bool anyTimed() const { return !ms.empty(); }
      // A present the desktop ignored did no work, so a series where every
      // frame was occluded measures the submit path and nothing else.
      bool allOccluded() const { return !ms.empty() && occluded >= ms.size(); }
    };

    // Per-frame times in milliseconds with the present mode spelled out:
    // syncInterval 1 waits for the display (see setPresentVisible, without
    // which DXGI answers at once), 0 presents immediately.
    template <typename Frame>
    FrameSeries frameSeriesMs(unsigned frames, unsigned warmupFrames, unsigned drainEvery, unsigned syncInterval,
                              Frame&& frame) {
      FrameSeries series;
      series.ms.reserve(frames);
      // Warm-up presents are not counted: the counters describe the timed
      // series, and a suite compares them against its own sample count ("more
      // than a fifth occluded"). A warm-up failure still surfaces, because the
      // same failure repeats in the measured frames.
      for (unsigned i = 0; i < warmupFrames; i++) {
        frame(i);
        present(syncInterval, 0);
        if (drainEvery == 1)
          waitGpu();
      }
      LARGE_INTEGER frequency = {};
      QueryPerformanceFrequency(&frequency);
      LARGE_INTEGER previous = {};
      QueryPerformanceCounter(&previous);
      for (unsigned i = 0; i < frames; i++) {
        frame(i);
        notePresent(series, present(syncInterval, 0));
        if (drainEvery && (i % drainEvery) == (drainEvery - 1))
          waitGpu();
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        series.ms.push_back(double(now.QuadPart - previous.QuadPart) * 1000.0 / double(frequency.QuadPart));
        // The window is serviced between frames, never inside a measured
        // interval: a visible window on a thread that never pumps is what the
        // shell calls "not responding" and then stops composing, which turns
        // every later present into a throttle rather than a measurement.
        pumpMessages();
        QueryPerformanceCounter(&previous);
      }
      waitGpu();
      return series;
    }

  private:
    // Waits for one query to answer, and gives up when the device is gone.
    // Returns false when the answer will never come (removal, a lost device, a
    // failed call), so a caller can record a sample it cannot trust instead of
    // hanging with the run's earlier results unflushed.
    bool waitForQuery(ID3D11Query* query, void* data, unsigned bytes);

    // Drains this thread's message queue so a shown window stays alive.
    void pumpMessages();

    // Counts what a present actually did. A failure or an occluded present
    // means the frame never reached the display, so the suite must not report
    // its time as one.
    void notePresent(FrameSeries& series, HRESULT hr) const {
      if (FAILED(hr)) {
        series.presentFailures++;
        if (series.firstFailure == S_OK)
          series.firstFailure = hr;
      } else if (hr == DXGI_STATUS_OCCLUDED) {
        series.occluded++;
      }
    }

    bool createWindow(std::string& error);
    bool createDeviceAndSwapChain(std::string& error);
    AdapterInfo queryAdapterInfo() const;

    Options m_options;
    Recorder m_recorder;
    ShaderCompiler m_compiler;
    HWND m_window = nullptr;
    bool m_windowClassRegistered = false;
    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11DeviceContext> m_context;
    ComPtr<IDXGISwapChain> m_swapChain;
    ComPtr<ID3D11Texture2D> m_backBuffer;
    ComPtr<ID3D11RenderTargetView> m_backBufferRtv;
    // The same view, for OMSetRenderTargets: a ComPtr's GetAddressOf() would
    // release the view it is asked for the address of.
    ID3D11RenderTargetView* m_backBufferRtvRaw = nullptr;
    // Queries for waitGpu() and the GPU timers, created once.
    ComPtr<ID3D11Query> m_event;
    ComPtr<ID3D11Query> m_disjoint;
    ComPtr<ID3D11Query> m_begin;
    ComPtr<ID3D11Query> m_end;
    UINT m_width = 1280;
    UINT m_height = 720;
    D3D_FEATURE_LEVEL m_featureLevel = D3D_FEATURE_LEVEL_11_0;
    std::string m_driverName;
    bool m_presentVisible = false;
  };

  // Records a sample set: the summary line a human reads and the JSON line the
  // comparison tool gates on.
  inline void record(Recorder& recorder, const std::string& suite, const std::string& id, const std::string& unit,
                     std::vector<double> samples, const MetricPolicy& policy, double hitchFactor = 2.0) {
    const Summary summary = summarize(std::move(samples), hitchFactor);
    recorder.metric(suite, id, unit, summary, policy);
    std::printf("  %-44s median %12.6f %-4s  mean %12.6f  1%% low %12.6f  p99 %12.6f  spread %5.1f%%  hitches %zu/%zu\n",
      id.c_str(), summary.median, unit.c_str(), summary.mean, summary.worst1Pct, summary.p99,
      summary.spreadPct, summary.hitches, summary.count);
    std::fflush(stdout);
  }

  // Every suite file registers its own: bench_main.cpp calls these once.
  // The `translate` group lives in dxup_bench_d3d9.exe (bench_d3d9_common.h),
  // because a Direct3D 9 benchmark needs a Direct3D 9 device.
  void registerCpuSuites(std::vector<Suite>& suites);
  void registerGpuSuites(std::vector<Suite>& suites);
  void registerHitchSuites(std::vector<Suite>& suites);
  void registerVendorSuites(std::vector<Suite>& suites);

} // namespace bench
