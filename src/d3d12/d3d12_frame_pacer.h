#pragma once

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>
#include "d3d12_auto_limiter.h"
#include "../util/com_ptr.h"
#include "../util/util_config.h"
#include "../util/util_paths.h"
#include "../util/util_live.h"
#endif

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace dxup::d3d12 {

#ifdef _WIN32
  // dxgi.lowLatency: when each frame's GPU work began and ended, from two
  // timestamps per frame (the begin at the top of the first command list
  // after a present, the end at the present), and when that first list was
  // submitted. The recording thread writes them; the application thread
  // reads a frame's once the fence of its present completed.
  class FrameTimer {
  public:
    void init(ID3D12Device* device, ID3D12CommandQueue* queue) {
      D3D12_QUERY_HEAP_DESC heapDesc = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kFrames * 2, 0 };
      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK };
      D3D12_RESOURCE_DESC desc = {};
      desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      desc.Width = kFrames * 2 * sizeof(uint64_t);
      desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
      desc.SampleDesc.Count = 1;
      desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      void* mapped = nullptr;
      LARGE_INTEGER qpcFrequency;
      QueryPerformanceFrequency(&qpcFrequency);
      if (FAILED(device->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&m_heap)))
       || FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&m_readback)))
       || FAILED(queue->GetTimestampFrequency(&m_frequency)) || !m_frequency
       || FAILED(m_readback->Map(0, nullptr, &mapped))) {
        m_heap.Reset();
        m_readback.Reset();
        return;
      }
      m_queue = queue;
      m_qpcFrequency = qpcFrequency.QuadPart;
      m_ticks = static_cast<const volatile uint64_t*>(mapped);
      for (auto& frame : m_frames)
        frame.store(UINT64_MAX, std::memory_order_relaxed);
      measureCalibrationError(device);
    }

    bool enabled() const { return m_heap.Get() != nullptr; }

    // The top of a new command list: the begin of frame `m_armed`, the first
    // time after its present armed it.
    template<typename List>
    void onListBegin(List& list) {
      if (!m_heap || m_armed == UINT64_MAX)
        return;
      list->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot(m_armed) * 2);
      m_begun = m_armed;
      m_unsubmitted = m_armed;
      m_armed = UINT64_MAX;
    }

    // A command list went to the queue: the first of a frame notes when.
    void onSubmitted() {
      if (m_unsubmitted == UINT64_MAX)
        return;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      m_submitted[slot(m_unsubmitted)] = now.QuadPart;
      m_unsubmitted = UINT64_MAX;
    }

    // At the present of `frame`, before the list with its last work closes:
    // its end and the resolve of both. The next list begins frame + 1.
    template<typename List>
    void onPresent(List& list, uint64_t frame) {
      if (!m_heap)
        return;
      const uint32_t index = slot(frame);
      if (m_begun == frame && m_unsubmitted != frame) {
        // GPU ticks against QPC, renewed now and then (the clocks drift).
        if (!m_calibrationAge--) {
          m_queue->GetClockCalibration(&m_calibrationGpu, &m_calibrationCpu);
          m_calibrationAge = 15;
        }
        m_frameCalibrationGpu[index] = m_calibrationGpu;
        m_frameCalibrationCpu[index] = m_calibrationCpu;
        list->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2 + 1);
        list->ResolveQueryData(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2, 2, m_readback.Get(),
          uint64_t(index) * 2 * sizeof(uint64_t));
        m_frames[index].store(frame, std::memory_order_release);
      } else {
        m_frames[index].store(UINT64_MAX, std::memory_order_release);
      }
      m_armed = frame + 1;
    }

    struct Times {
      double  busyMs = 0.0;   // from the begin to the end of its GPU work
      int64_t submitted = 0;  // QPC of its first list's submission
      int64_t ended = 0;      // QPC of its GPU work's end
    };

    // Any thread, once the fence of `frame`'s present completed; false if it
    // has none (no work, or overwritten).
    bool read(uint64_t frame, Times& times) const {
      if (!m_ticks)
        return false;
      const uint32_t index = slot(frame);
      if (m_frames[index].load(std::memory_order_acquire) != frame)
        return false;
      const uint64_t begin = m_ticks[index * 2];
      const uint64_t end = m_ticks[index * 2 + 1];
      if (end <= begin)
        return false;
      times.busyMs = double(end - begin) * 1000.0 / double(m_frequency);
      times.submitted = m_submitted[index];
      times.ended = toQpc(end, m_frameCalibrationGpu[index], m_frameCalibrationCpu[index]) - m_calibrationError;
      return true;
    }

    int64_t qpcFrequency() const { return m_qpcFrequency; }

  private:
    static constexpr uint32_t kFrames = 64;
    static uint32_t slot(uint64_t frame) { return uint32_t(frame % kFrames); }

    int64_t toQpc(uint64_t ticks, uint64_t calibrationGpu, uint64_t calibrationCpu) const {
      return int64_t(calibrationCpu)
        + int64_t(double(int64_t(ticks - calibrationGpu)) * double(m_qpcFrequency) / double(m_frequency));
    }

    // GetClockCalibration need not be on the clock of the queue's timestamps:
    // with AMD's driver (RX 9070 XT) a timestamp converted with it lies 2.9 ms
    // ahead of the moment its fence completes. A timestamp cannot be later
    // than its fence is seen: a few small lists on the idle queue tell how
    // much later it reads, the closest of them being the least delayed.
    void measureCalibrationError(ID3D12Device* device) {
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      ComPtr<ID3D12Fence> fence;
      if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))
       || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))
       || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return;
      list->Close();
      int64_t error = INT64_MIN;
      for (uint32_t i = 1; i <= kCalibrationLists; i++) {
        if (FAILED(allocator->Reset()) || FAILED(list->Reset(allocator.Get(), nullptr)))
          return;
        list->EndQuery(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
        list->ResolveQueryData(m_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 1, m_readback.Get(), 0);
        if (FAILED(list->Close()))
          return;
        uint64_t calibrationGpu = 0, calibrationCpu = 0;
        if (FAILED(m_queue->GetClockCalibration(&calibrationGpu, &calibrationCpu)))
          return;
        ID3D12CommandList* lists[] = { list.Get() };
        m_queue->ExecuteCommandLists(1, lists);
        if (FAILED(m_queue->Signal(fence.Get(), i)))
          return;
        // Spinning: a wake-up would be what it measures.
        LARGE_INTEGER seen, deadline;
        QueryPerformanceCounter(&deadline);
        deadline.QuadPart += m_qpcFrequency / 10;
        while (fence->GetCompletedValue() < i) {
          QueryPerformanceCounter(&seen);
          if (seen.QuadPart > deadline.QuadPart) {
            // A busy GPU: no measurement, but it still uses the allocator
            // and the list, which go with this function.
            fence->SetEventOnCompletion(i, nullptr);
            return;
          }
          YieldProcessor();
        }
        QueryPerformanceCounter(&seen);
        error = (std::max)(error, toQpc(m_ticks[0], calibrationGpu, calibrationCpu) - seen.QuadPart);
      }
      if (error > 0)
        m_calibrationError = error;
    }

    static constexpr uint32_t kCalibrationLists = 8;
    int64_t                  m_calibrationError = 0;   // QPC ticks

    ComPtr<ID3D12QueryHeap>  m_heap;
    ComPtr<ID3D12Resource>   m_readback;
    ID3D12CommandQueue*      m_queue = nullptr;
    const volatile uint64_t* m_ticks = nullptr;
    uint64_t                 m_frequency = 0;
    int64_t                  m_qpcFrequency = 0;
    // Recording thread.
    uint64_t                 m_armed = UINT64_MAX;
    uint64_t                 m_begun = UINT64_MAX;
    uint64_t                 m_unsubmitted = UINT64_MAX;
    uint64_t                 m_calibrationGpu = 0;
    uint64_t                 m_calibrationCpu = 0;
    uint32_t                 m_calibrationAge = 0;
    // Per slot, published by m_frames.
    int64_t                  m_submitted[kFrames] = {};
    uint64_t                 m_frameCalibrationGpu[kFrames] = {};
    uint64_t                 m_frameCalibrationCpu[kFrames] = {};
    std::atomic<uint64_t>    m_frames[kFrames];   // the frame a slot holds
  };
#endif

#ifdef _WIN32
  // Holds the calling thread back `ms`: on a high-resolution waitable timer
  // (created in `timer` the first time) up to the last half millisecond,
  // which it spins. wait(timer, timeoutMs) waits for the timer; a caller
  // can take sent messages meanwhile (it returns early then, and the sleep
  // goes on).
  template<typename Wait>
  void paceSleep(HANDLE& timer, double ms, Wait&& wait) {
    LARGE_INTEGER frequency, now;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    const int64_t target = now.QuadPart + int64_t(ms * double(frequency.QuadPart) / 1000.0);
    const int64_t spin = frequency.QuadPart / 2000;
    if (!timer) {
      // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803), else the
      // default timer resolution.
      timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2, TIMER_ALL_ACCESS);
      if (!timer)
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    while (timer) {
      QueryPerformanceCounter(&now);
      const int64_t left = target - spin - now.QuadPart;
      if (left <= 0)
        break;
      LARGE_INTEGER due;
      due.QuadPart = -int64_t(double(left) * 1e7 / double(frequency.QuadPart));
      if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        break;
      wait(timer, DWORD(left * 1000 / frequency.QuadPart) + 1);
    }
    do {
      YieldProcessor();
      QueryPerformanceCounter(&now);
    } while (now.QuadPart < target);
  }
#endif

#ifdef _WIN32
  // dxgi.maxFrameRate: at most so many frames a second, on a grid of even
  // steps, so that the average stays at the limit. A frame later than a step
  // lets the next one catch up, or starts the grid anew.
  class FrameLimiter {
  public:
    // shortestStep: how close to the frame before one may follow while
    // catching up, in steps.
    // rate: the frames a second asked for, read again each frame (DXUP's
    // in-game menu changes it); 0 is no limit.
    FrameLimiter(double (*rate)(), double shortestStep)
      : m_rate(rate), m_shortestShare(shortestStep) {
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      m_ticksPerSecond = double(frequency.QuadPart);
      m_msPerTick = 1000.0 / m_ticksPerSecond;
      refresh();
    }
    FrameLimiter(const FrameLimiter&) = delete;
    FrameLimiter& operator=(const FrameLimiter&) = delete;
    ~FrameLimiter() {
      if (m_timer)
        CloseHandle(m_timer);
    }

    bool enabled() const { return m_step != 0; }

    // How long this frame has to wait from `now` (QPC); the next is counted
    // from the moment it may go.
    double waitMs(int64_t now) {
      refresh();
      if (!m_step)
        return 0.0;
      const int64_t due = (std::max)(m_next, m_released + m_shortestStep);
      const int64_t released = (std::max)(due, now);
      m_released = released;
      m_next = (std::max)(m_next, released - m_step) + m_step;
      return double(released - now) * m_msPerTick;
    }

    // Waits for that moment. wait as for paceSleep.
    template<typename Wait>
    void hold(Wait&& wait) {
      refresh();
      if (!m_step)
        return;
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const double ms = waitMs(now.QuadPart);
      if (ms > 0.0)
        paceSleep(m_timer, ms, wait);
    }

  private:
    // A new rate starts a new grid.
    void refresh() {
      const double rate = m_rate ? m_rate() : 0.0;
      if (rate == m_framesPerSecond)
        return;
      m_framesPerSecond = rate;
      m_step = rate > 0.0 ? int64_t(m_ticksPerSecond / rate) : 0;
      m_shortestStep = int64_t(double(m_step) * m_shortestShare);
      m_next = 0;
      m_released = 0;
    }

    double (*m_rate)() = nullptr;
    double  m_shortestShare = 0.0;
    double  m_framesPerSecond = -1.0;
    double  m_ticksPerSecond = 1.0;
    double  m_msPerTick = 0.0;
    int64_t m_step = 0;
    int64_t m_shortestStep = 0;
    int64_t m_next = 0;
    int64_t m_released = 0;
    HANDLE  m_timer = nullptr;
  };

  // dxup_pacing_dump.txt holding a count N: once dxup_pacing_dump_go.txt lies
  // next to the DLL too, the next N frames' times go to
  // dxup_pacing_dump_out.csv (ms from the first frame's start): when the
  // application began each frame (its Present before returned), when it
  // presented it, how long DXUP held the frame back before it began, when
  // the real Present returned and when the frame's GPU work ended.
  class PacingDump {
  public:
    void init() {
      FILE* file = dxupOpenSibling("dxup_pacing_dump.txt", "r");
      if (!file)
        return;
      unsigned count = 0;
      if (fscanf_s(file, "%u", &count) != 1)
        count = 0;
      fclose(file);
      m_records.resize((std::min)(count, 1u << 20));
      LARGE_INTEGER frequency;
      QueryPerformanceFrequency(&frequency);
      m_msPerTick = 1000.0 / double(frequency.QuadPart);
    }

    // The frame the application begins now (start), the frame before it
    // presented at entry, and how long the start was held back.
    void noteStart(uint64_t frame, int64_t start, int64_t entry, double sleptMs) {
      if (m_records.empty())
        return;
      if (m_first == UINT64_MAX) {
        if ((frame & 255) != 0 || !dxupSiblingExists("dxup_pacing_dump_go.txt"))
          return;
        m_first = frame;
      }
      if (frame > m_first && frame - 1 - m_first < m_records.size())
        m_records[frame - 1 - m_first].entry = entry;
      if (frame - m_first < m_records.size()) {
        m_records[frame - m_first].start = start;
        m_records[frame - m_first].sleptMs = sleptMs;
      }
    }

    // A frame the worker presented and the GPU finished.
    void noteDone(uint64_t frame, int64_t presented, int64_t gpuEnd) {
      if (m_records.empty() || m_first == UINT64_MAX || frame < m_first)
        return;
      if (frame - m_first < m_records.size()) {
        m_records[frame - m_first].presented = presented;
        m_records[frame - m_first].gpuEnd = gpuEnd;
      }
      if (frame - m_first + 1 == m_records.size())
        write();
    }

  private:
    struct Record {
      int64_t start = 0, entry = 0, presented = 0, gpuEnd = 0;
      double  sleptMs = 0.0;
    };

    void write() {
      FILE* out = dxupOpenSibling("dxup_pacing_dump_out.csv", "w");
      if (out) {
        const int64_t origin = m_records[0].start;
        auto ms = [&](int64_t t) { return t ? double(t - origin) * m_msPerTick : -1.0; };
        fprintf(out, "frame,start,entry,slept,presented,gpuEnd\n");
        for (size_t i = 0; i < m_records.size(); i++) {
          const Record& r = m_records[i];
          fprintf(out, "%zu,%.3f,%.3f,%.3f,%.3f,%.3f\n", i, ms(r.start), ms(r.entry), r.sleptMs, ms(r.presented), ms(r.gpuEnd));
        }
        fclose(out);
      }
      m_records.clear();
      m_records.shrink_to_fit();
    }

    std::vector<Record> m_records;
    uint64_t            m_first = UINT64_MAX;
    double              m_msPerTick = 0.0;
  };

  // A frame behind the grid of the limiter before the real Present follows the
  // one before at this share of a step at the least.
  constexpr double kPresentLimiterShortestStep = 0.9;

  // Before the real Present, on the thread that presents.
  // (dxgi.maxFrameRate, or what DXUP's in-game menu set.)
  inline double limitedFrameRate() { return double(liveFloat(LiveSetting::MaxFrameRate, UserOverrides::get().maxFrameRate)); }
  // Automatic: the frames are held at their start (noteAppFrame says so; where
  // nothing paces the application the real Present holds them).
  inline bool autoLimitsAtStart() {
    const LiveBlock* block = liveBlock();
    return block && block->limiterLatency.load(std::memory_order_relaxed) != 0;
  }
  inline double smoothFrameRate() {
    const FrameLimiterMode mode = UserOverrides::get().frameLimiter;
    return mode == FrameLimiterMode::Smooth || (mode == FrameLimiterMode::Auto && !autoLimitsAtStart()) ? limitedFrameRate() : 0.0;
  }
  // At the start of the application's next frame.
  inline double latencyFrameRate() {
    const FrameLimiterMode mode = UserOverrides::get().frameLimiter;
    return mode == FrameLimiterMode::Latency || (mode == FrameLimiterMode::Auto && autoLimitsAtStart()) ? limitedFrameRate() : 0.0;
  }
  // Whether the start of the application's frames may have to be held (when
  // the device is made).
  inline bool limitsAtStart() {
    return UserOverrides::get().frameLimiter != FrameLimiterMode::Smooth && limitedFrameRate() > 0.0;
  }

  // The application's own time for a frame, where its frames are paced.
  inline void noteAppFrame(double appMs) {
    if (UserOverrides::get().frameLimiter != FrameLimiterMode::Auto)
      return;
    LiveBlock* block = liveBlock();
    if (!block)
      return;
    static AutoLimiter limiter;
    const double rate = limitedFrameRate();
    const uint32_t atStart = limiter.note(appMs, rate > 0.0 ? 1000.0 / rate : 0.0) ? 0u : 1u;
    if (block->limiterLatency.exchange(atStart, std::memory_order_relaxed) != atStart && rate > 0.0)
      logMessage(LogLevel::Info, "frame limiter: %s", atStart ? "least latency" : "the frames come unevenly - shown at even distances");
  }

  // From the start of a frame to its picture out (for the frame rate display).
  inline void noteFrameLatency(double ms) {
    static double recent[64] = {};
    static uint32_t count = 0;
    recent[count++ % 64] = ms;
    if (count % 32 || count < 64)
      return;
    double sorted[64];
    std::copy(recent, recent + 64, sorted);
    std::nth_element(sorted, sorted + 32, sorted + 64);
    if (LiveBlock* block = liveBlock())
      block->frameLatencyUs.store(uint32_t((std::min)(sorted[32] * 1000.0, 1e9)), std::memory_order_relaxed);
  }
#endif

  // dxgi.lowLatency on the application thread: how long to hold the next
  // frame back, so that its first command list reaches the GPU just before
  // the GPU is done with the frame before (Reflex-like). Without it a
  // GPU-bound game starts a frame as soon as the frame latency allows and its
  // input waits a frame in the queue. A frame whose first list reached the
  // GPU only after the frame before was done (the GPU waited for it: held back
  // too long) widens the margin; frames on time narrow it again, so it settles
  // where the GPU just stays busy. Waits for the display (VSync) do not count.
  class LatencyPacer {
  public:
    // A frame the GPU finished: its GPU time and how long after the end of
    // the frame before its work arrived (0 if before).
    void noteGpuFrame(double busyMs, double lateMs) {
      m_gpu[m_gpuCount++ % kHistory] = busyMs;
      // Grows at once, shrinks by a quarter percent a frame (about one frame
      // in forty late): at most a frame's GPU time, beyond which nothing is
      // held back anyway. By little at a time: a single frame late by
      // milliseconds (the game hitched) says nothing about the next, whose
      // input would wait for hundreds of frames.
      if (lateMs > kLateMs) {
        const double step = (std::min)((std::max)(kMarginStepMs, lateMs), kMarginMaxStepMs);
        m_marginMs = (std::min)(m_marginMs + step, (std::max)(busyMs, kMinMarginMs));
        m_late++;
      } else {
        m_marginMs = (std::max)(m_marginMs - (std::max)(kMarginDecayMs, m_marginMs * kMarginDecay), kMinMarginMs);
      }
    }

    // The application's work for a frame: from the return of the previous
    // Present to this one.
    void noteCpuFrame(double ms) { m_cpu[m_cpuCount++ % kHistory] = ms; }

    // How long to hold the next frame back now, sinceEndMs after the end of
    // the GPU work of the latest frame done (0 when not GPU-bound: the
    // application with its slow frames has no time to spare). The GPU then
    // works on the frame after that for its usual time; the application may
    // still be recording while the GPU begins the next one.
    double sleepMs(double sinceEndMs) const {
      if (m_gpuCount < kHistory || m_cpuCount < kHistory)
        return 0.0;
      const double gpu = percentile(m_gpu, 0.5);
      const double cpu = percentile(m_cpu, 0.75);
      if (gpu - cpu - m_marginMs <= kMinSleepMs)
        return 0.0;
      const double sleep = gpu - m_marginMs - sinceEndMs;
      return sleep > kMinSleepMs ? (std::min)(sleep, gpu) : 0.0;
    }

    double marginMs() const { return m_marginMs; }
    uint64_t lateFrames() const { return m_late; }

  private:
    static constexpr uint32_t kHistory = 16;
    static constexpr double kLateMs = 0.05;
    static constexpr double kMinSleepMs = 0.05;
    static constexpr double kMarginStepMs = 0.25;
    static constexpr double kMarginMaxStepMs = 0.5;
    static constexpr double kMarginDecay = 0.0025;
    static constexpr double kMarginDecayMs = 0.005;
    static constexpr double kMinMarginMs = 0.3;

    static double percentile(const double (&values)[kHistory], double p) {
      double sorted[kHistory];
      std::copy(values, values + kHistory, sorted);
      std::sort(sorted, sorted + kHistory);
      return sorted[(std::min)(uint32_t(p * kHistory), kHistory - 1)];
    }

    double   m_gpu[kHistory] = {};
    double   m_cpu[kHistory] = {};
    uint32_t m_gpuCount = 0;
    uint32_t m_cpuCount = 0;
    double   m_marginMs = 1.0;
    uint64_t m_late = 0;
  };
}
