#pragma once

#ifdef _WIN32
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <memory>

namespace dxup::d3d12 {

  // NVIDIA Reflex on the application's frames: the driver holds the start of
  // a frame back (sleep) until the GPU is about to need it, with its own
  // limit for the frame rate, and is told by markers which part of a frame
  // DXUP is at: the application starts it, the worker records it and presents
  // it. Either straight through the driver's NVAPI (dxgi.reflex) or, with
  // DLSS frame generation, which needs it, through NVIDIA's Streamline
  // (upscale/framegen_dlss.cpp). One per device.
  class Reflex {
  public:
    enum class Marker : uint32_t {   // NV_LATENCY_MARKER_TYPE, sl::PCLMarker
      SimulationStart   = 0,
      SimulationEnd     = 1,
      RenderSubmitStart = 2,
      RenderSubmitEnd   = 3,
      PresentStart      = 4,
      PresentEnd        = 5,
    };

    virtual ~Reflex() = default;

    // At the start of a frame (the numbers begin with 1), on the
    // application's thread: waits as long as the driver says.
    // framesPerSecond: dxgi.maxFrameRate (0 none).
    virtual void sleep(double framesPerSecond, uint64_t frame) = 0;
    virtual void marker(Marker type, uint64_t frame) = 0;

    // On the thread that records and presents: it comes to the frame's
    // commands, the real Present begins and returned.
    void beginSubmit(uint64_t frame) {
      m_submitFrame = frame;
      marker(Marker::RenderSubmitStart, frame);
    }
    void beginPresent() {
      if (m_submitFrame) {
        marker(Marker::RenderSubmitEnd, m_submitFrame);
        marker(Marker::PresentStart, m_submitFrame);
      }
    }
    void endPresent() {
      if (m_submitFrame)
        marker(Marker::PresentEnd, m_submitFrame);
    }
    // The frame whose commands are recorded (that thread; 0 before the first).
    uint64_t submitFrame() const { return m_submitFrame; }

  private:
    uint64_t m_submitFrame = 0;
  };

  // From the driver's own NVAPI, looked up at run time in the system directory
  // (never a stand-in next to the game). Null, with the reason in the log,
  // where the driver has none of it.
  std::shared_ptr<Reflex> createReflex(ID3D12Device* device, bool boost);

}
#endif
