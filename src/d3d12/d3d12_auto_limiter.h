#pragma once

#include <algorithm>
#include <cstdint>

namespace dxup::d3d12 {

  // dxgi.frameLimiter = auto: whether the game's frames come so unevenly that
  // they are better shown at even distances (smooth, a frame more latency)
  // than started at even distances (latency). Long frames move the pictures
  // after them only in the latency mode, so what counts is the same in both:
  // the application's own time for its frames. Single hitches change nothing,
  // nor does a game that cannot reach the limit anyway.
  class AutoLimiter {
  public:
    // A frame: the application's time for it and the limit's step (0: no
    // limit). Returns whether frames are to be shown evenly.
    bool note(double appMs, double stepMs) {
      if (!(stepMs > 0.0)) {
        *this = AutoLimiter();
        return false;
      }
      m_clock += (std::max)(appMs, stepMs);
      m_times[m_count++ % kTimes] = appMs;
      if (m_count < kTimes)
        return m_smooth;
      if (m_count % 16 == 0) {
        double sorted[kTimes];
        std::copy(m_times, m_times + kTimes, sorted);
        std::nth_element(sorted, sorted + kTimes / 2, sorted + kTimes);
        m_median = sorted[kTimes / 2];
      }
      // A long frame (the first of several) pushes its picture back by this.
      const bool longFrame = m_median > 0.0 && m_median < stepMs && appMs > m_median + kUneven * stepMs;
      if (longFrame && !m_lastLong) {
        m_long[m_longCount++ % kLongFrames] = m_clock;
        // (The oldest kept is the next to go.)
        if (m_longCount >= kLongFrames && m_clock - m_long[m_longCount % kLongFrames] <= kWindowMs)
          m_uneven = m_clock;
      }
      m_lastLong = longFrame;
      if (!m_smooth && m_uneven == m_clock) {
        m_smooth = true;
        // Uneven again soon after the last time: longer until the next try.
        m_calmMs = m_left > 0.0 && m_clock - m_left < 3.0 * m_calmMs ? (std::min)(2.0 * m_calmMs, kLongestCalmMs) : kCalmMs;
      } else if (m_smooth && m_clock - m_uneven >= m_calmMs) {
        m_smooth = false;
        m_left = m_clock;
      }
      return m_smooth;
    }

  private:
    static constexpr int    kTimes = 64;          // frames the usual time comes from
    static constexpr int    kLongFrames = 6;      // so many long frames
    static constexpr double kWindowMs = 2000.0;   // within this are uneven
    static constexpr double kUneven = 0.25;       // of a step: a frame that much longer is long
    static constexpr double kCalmMs = 10000.0;    // without, the latency mode is tried again
    static constexpr double kLongestCalmMs = 160000.0;

    double   m_times[kTimes] = {};
    double   m_long[kLongFrames] = {};
    uint64_t m_count = 0;
    uint64_t m_longCount = 0;
    double   m_median = 0.0;
    double   m_clock = 0.0;
    double   m_uneven = -1.0;   // last time it was
    double   m_left = 0.0;      // smooth given up
    double   m_calmMs = kCalmMs;
    bool     m_lastLong = false;
    bool     m_smooth = false;
  };

}
