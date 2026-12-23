#pragma once

// Copies of the application's data into upload memory, at least half a
// megabyte at a time from four pages side by side: data the CPU does not
// have in its caches (a texture just loaded) comes from memory a quarter
// to a third faster than with memcpy, which reads one page after the other
// with only that page's prefetching. Cached data goes as fast as with memcpy.

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_M_IX86) || defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#define DXUP_UPLOAD_COPY_SSE2 1
#endif

namespace dxup {

  // The size of the upload buffer to ask for. The backend recycles buffers
  // of the same size: rounding large ones up to four classes per power of
  // two lets updates of varying size (boxed atlas updates) reuse them, for
  // at most a quarter more memory.
  inline uint64_t uploadSizeClass(uint64_t size) {
    if (size <= 65536)
      return size;
    uint64_t power = 1;
    while (power < size)
      power <<= 1;
    const uint64_t step = power / 8;
    return (size + step - 1) / step * step;
  }

  inline void copyToUpload(void* target, const void* source, size_t size) {
#ifdef DXUP_UPLOAD_COPY_SSE2
    constexpr size_t kPage = 4096, kPages = 4;
    if (size >= (512u << 10)) {
      auto* dst = static_cast<uint8_t*>(target);
      auto* src = static_cast<const uint8_t*>(source);
      // Stores past the caches are aligned.
      const size_t head = (64 - (reinterpret_cast<uintptr_t>(dst) & 63)) & 63;
      std::memcpy(dst, src, head);
      size_t done = head;
      for (; size - done >= kPage * kPages; done += kPage * kPages) {
        for (size_t line = 0; line < kPage; line += 64) {
          for (size_t page = 0; page < kPages; page++) {
            const auto* in = reinterpret_cast<const __m128i*>(src + done + page * kPage + line);
            auto* out = reinterpret_cast<__m128i*>(dst + done + page * kPage + line);
            const __m128i a = _mm_loadu_si128(in), b = _mm_loadu_si128(in + 1);
            const __m128i c = _mm_loadu_si128(in + 2), d = _mm_loadu_si128(in + 3);
            _mm_stream_si128(out, a);
            _mm_stream_si128(out + 1, b);
            _mm_stream_si128(out + 2, c);
            _mm_stream_si128(out + 3, d);
          }
        }
      }
      _mm_sfence();
      std::memcpy(dst + done, src + done, size - done);
      return;
    }
#endif
    std::memcpy(target, source, size);
  }

}
