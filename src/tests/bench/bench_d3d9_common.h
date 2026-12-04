// Shared machinery of the Direct3D 9 benchmark: a D3D9 device, D3D9 timing, and
// the suite registry. Direct3D 9 has no timestamp queries, so a GPU time is
// taken as the wall time of a frame that ends with IDirect3DQuery9(EVENT), which
// is what a D3D9 game itself can see; per-call CPU cost is measured the same way
// as in the Direct3D 11 benchmarks.
//
// The executable is staged next to DXUP's d3d9.dll, d3d11.dll and dxgi.dll for
// the DXUP run and run without them (Windows' own Direct3D 9) for the reference
// run. Which API DLLs it loaded is recorded in the results file, so a baseline
// can never be compared against the wrong implementation.
#pragma once

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bench_common.h"

namespace bench9 {

  // One Direct3D 9 benchmark. The body records through bench::record() with the
  // ids bench_manifest.json names for the `translate` group.
  struct Suite {
    const char* name;
    const char* what;
    bool (*body)(class Context& context, std::string& error);
    // False for a suite that never allocates vertex memory, so a session whose
    // Direct3D 9 device refuses it can still measure that suite.
    bool needsVertexMemory = true;
  };

  class Context {
  public:
    bool initialize(const bench::Options& options, std::string& error);
    void shutdown();

    IDirect3D9* d3d9() const { return m_d3d9.Get(); }
    IDirect3DDevice9* device() const { return m_device.Get(); }
    HWND window() const { return m_window; }
    const bench::Options& options() const { return m_options; }
    bench::Recorder& recorder() { return m_recorder; }

    // Back buffer size and format: what a Present-path benchmark draws into.
    UINT width() const { return m_width; }
    UINT height() const { return m_height; }
    D3DFORMAT backBufferFormat() const { return m_format; }

    HRESULT present();

    // Whether this session has a Direct3D 9 device that can allocate vertex
    // memory at all. Under a remote or headless desktop a HAL device is created
    // and then refuses every vertex buffer with D3DERR_INVALIDCALL, with
    // Windows own d3d9.dll as readily as with DXUP - so every suite in this
    // executable reports a declared gap instead of failing on a crippled
    // session.
    bool vertexMemoryUsable() const { return m_vertexMemoryUsable; }

    // Waits until the GPU finished every command issued so far.
    void waitGpu();
    // Puts the device back to a known state between suites.
    void resetState();

    // Wall time per iteration of `body` in milliseconds, `samples` times, after
    // a warm-up, with the GPU drained after each sample.
    //
    // The iteration count grows until one sample lasts at least `minSampleMs`:
    // a shorter sample measures Windows' timer resolution rather than the call,
    // and a Direct3D 9 texture creation can be microseconds. This mirrors
    // bench::Context so a D3D9 number and a D3D11 number are produced by the
    // same discipline.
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

    // A frame series, and what happened to its presents. The timings alone are
    // not a measurement: a present that starts failing mid-series (device lost,
    // window occluded) turns every later frame into a cheap one, and the suite
    // would report a faster run.
    struct FrameSeries {
      std::vector<double> ms;
      unsigned presentFailures = 0;
      // Presents the desktop did not compose. Direct3D 9 answers S_PRESENT_OCCLUDED
      // (a success code) for those, so without this counter a headless session
      // records submit times and calls them frames.
      unsigned occluded = 0;
      HRESULT firstFailure = S_OK;
      bool anyTimed() const { return !ms.empty(); }
      bool allOccluded() const { return !ms.empty() && occluded >= ms.size(); }
    };

    // Per-frame times in milliseconds, one Present per frame, the GPU drained
    // every `drainEvery` frames (1: pure GPU cost of a frame). Direct3D 9 fixes
    // the swap interval when the device is created, so unlike the Direct3D 11
    // side there is no interval to choose here.
    template <typename Frame>
    FrameSeries frameSeriesMs(unsigned frames, unsigned warmupFrames, unsigned drainEvery, Frame&& frame) {
      FrameSeries series;
      series.ms.reserve(frames);
      for (unsigned i = 0; i < warmupFrames; i++) {
        frame(i);
        notePresent(series, present());
        if (drainEvery == 1)
          waitGpu();
      }
      LARGE_INTEGER frequency = {};
      QueryPerformanceFrequency(&frequency);
      LARGE_INTEGER previous = {};
      QueryPerformanceCounter(&previous);
      for (unsigned i = 0; i < frames; i++) {
        frame(i);
        notePresent(series, present());
        if (drainEvery && (i % drainEvery) == (drainEvery - 1))
          waitGpu();
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        series.ms.push_back(double(now.QuadPart - previous.QuadPart) * 1000.0 / double(frequency.QuadPart));
        // The window is serviced between frames, never inside a measured
        // interval: a shown window on a thread that never pumps is what the
        // shell calls "not responding" and then stops composing.
        pumpMessages();
        QueryPerformanceCounter(&previous);
      }
      waitGpu();
      return series;
    }

    template <typename Frame>
    std::vector<double> frameTimesMs(unsigned frames, unsigned warmupFrames, unsigned drainEvery, Frame&& frame) {
      return frameSeriesMs(frames, warmupFrames, drainEvery, std::forward<Frame>(frame)).ms;
    }

    // Shows the window without activating it. A Direct3D 9 present only waits
    // for the display of a window the desktop composes.
    void setPresentVisible(bool visible);
    bool presentVisible() const { return m_presentVisible; }

  private:
    // Drains this thread's message queue so a shown window stays alive.
    void pumpMessages();

    // Counts what a present actually did: a failure means the frame never
    // reached the display, so its time must not be reported as one.
    void notePresent(FrameSeries& series, HRESULT hr) const {
      if (FAILED(hr)) {
        series.presentFailures++;
        if (series.firstFailure == S_OK)
          series.firstFailure = hr;
      } else if (hr == S_PRESENT_OCCLUDED) {
        series.occluded++;
      }
    }

    bool createWindow(std::string& error);
    bench::AdapterInfo queryAdapterInfo() const;
    std::string loadedModulePath(const char* name) const;

    bench::Options m_options;
    bench::Recorder m_recorder;
    HWND m_window = nullptr;
    bool m_windowClassRegistered = false;
    bench::ComPtr<IDirect3D9> m_d3d9;
    bench::ComPtr<IDirect3DDevice9> m_device;
    bench::ComPtr<IDirect3DQuery9> m_event;
    UINT m_width = 1280;
    UINT m_height = 720;
    D3DFORMAT m_format = D3DFMT_A8R8G8B8;
    bool m_presentVisible = false;
    bool m_vertexMemoryUsable = false;
  };

  // Every suite in the Direct3D 9 executable; bench_d3d9_suite.cpp defines it.
  void registerD3d9Suites(std::vector<Suite>& suites);

} // namespace bench9
