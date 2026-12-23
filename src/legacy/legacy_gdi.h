#pragma once

// What GetDC of the older APIs hands out: a DIB with the surface's texels
// for GDI to draw into. ReleaseDC takes back the pixels GDI changed.
//
// Games write their texts with it, several times a frame. The DIBs are kept
// for the next GetDC: a new one is zeroed memory, page by page, for each.

#include "legacy_formats.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

namespace dxup::legacy {

  class GdiCanvas {
  public:
    ~GdiCanvas() {
      if (m_dc) {
        SelectObject(m_dc, m_previous);
        DeleteDC(m_dc);
      }
      if (m_bitmap)
        DeleteObject(m_bitmap);
    }
    GdiCanvas(const GdiCanvas&) = delete;
    GdiCanvas& operator=(const GdiCanvas&) = delete;

    // One of the size, null without memory for it.
    static std::unique_ptr<GdiCanvas> take(uint32_t width, uint32_t height) {
      std::unique_ptr<GdiCanvas> canvas;
      {
        Pool& p = pool();
        std::lock_guard<std::mutex> lock(p.mutex);
        for (auto it = p.free.begin(); it != p.free.end(); ++it) {
          if ((*it)->m_width == width && (*it)->m_height == height) {
            canvas = std::move(*it);
            p.free.erase(it);
            break;
          }
        }
      }
      if (!canvas)
        canvas.reset(new GdiCanvas(width, height));
      return canvas->m_bits && canvas->prepare() ? std::move(canvas) : nullptr;
    }

    // Kept for the next, a few of them.
    static void give(std::unique_ptr<GdiCanvas> canvas) {
      if (!canvas)
        return;
      // Fonts and brushes the application left selected go: it may delete
      // them now.
      RestoreDC(canvas->m_dc, 1);
      canvas->m_saved = false;
      constexpr size_t kMaxFree = 4, kMaxBytes = sizeof(void*) == 4 ? 16u << 20 : 64u << 20;
      std::vector<std::unique_ptr<GdiCanvas>> dropped;   // after the lock
      Pool& p = pool();
      std::lock_guard<std::mutex> lock(p.mutex);
      p.free.insert(p.free.begin(), std::move(canvas));
      size_t bytes = 0;
      for (size_t i = 0; i < p.free.size(); i++) {
        bytes += p.free[i]->m_original.size() * 8;
        if (i >= kMaxFree || bytes > kMaxBytes) {
          std::move(p.free.begin() + i, p.free.end(), std::back_inserter(dropped));
          p.free.resize(i);
          break;
        }
      }
    }

    HDC dc() const { return m_dc; }

    // The surface's texels (null: zeros).
    void fill(Format format, const void* texels, uint32_t pitch) {
      if (!texels) {
        std::memset(m_bits, 0, m_original.size() * 4);
        std::memset(m_original.data(), 0, m_original.size() * 4);
        return;
      }
      for (uint32_t y = 0; y < m_height; y++) {
        uint32_t* row = m_bits + size_t(y) * m_width;
        rowToArgb(format, static_cast<const uint8_t*>(texels) + size_t(y) * pitch, m_width, nullptr, row);
        std::memcpy(m_original.data() + size_t(y) * m_width, row, size_t(m_width) * 4);
      }
    }

    // The box of the pixels GDI changed; false when it changed none.
    bool changed(RECT& box) const {
      GdiFlush();
      box = { LONG(m_width), LONG(m_height), 0, 0 };
      for (uint32_t y = 0; y < m_height; y++) {
        const uint32_t* now = m_bits + size_t(y) * m_width;
        const uint32_t* before = m_original.data() + size_t(y) * m_width;
        if (!std::memcmp(now, before, size_t(m_width) * 4))
          continue;
        uint32_t first = 0, last = m_width;
        while (now[first] == before[first]) first++;
        while (now[last - 1] == before[last - 1]) last--;
        box.left = (std::min)(box.left, LONG(first));
        box.right = (std::max)(box.right, LONG(last));
        box.top = (std::min)(box.top, LONG(y));
        box.bottom = LONG(y + 1);
      }
      return box.bottom != 0;
    }

    // The changed pixels of the box into the surface's texels, the box's
    // first at texels, as GDI left them (alpha 0, as on Windows, where the
    // DC draws into the surface): the others keep theirs, alpha included.
    void store(Format format, const RECT& box, void* texels, uint32_t pitch) const {
      const uint32_t bytes = formatInfo(format).bytesPerBlock;
      for (LONG y = box.top; y < box.bottom; y++) {
        const uint32_t* now = m_bits + size_t(y) * m_width;
        const uint32_t* before = m_original.data() + size_t(y) * m_width;
        uint8_t* row = static_cast<uint8_t*>(texels) + size_t(y - box.top) * pitch;
        for (LONG x = box.left; x < box.right; x++)
          if (now[x] != before[x])
            fromArgb(format, now[x], row + size_t(x - box.left) * bytes);
      }
    }

  private:
    GdiCanvas(uint32_t width, uint32_t height) : m_width(width), m_height(height) {
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = LONG(width);
      info.bmiHeader.biHeight = -LONG(height);
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      info.bmiHeader.biCompression = BI_RGB;
      void* bits = nullptr;
      m_bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      if (!m_bitmap)
        return;
      m_bits = static_cast<uint32_t*>(bits);
      m_original.resize(size_t(width) * height);
    }

    // A DC of this thread with nothing but the bitmap selected: memory DCs
    // end with the thread that made them.
    bool prepare() {
      const DWORD thread = GetCurrentThreadId();
      if (m_dc && m_thread != thread) {
        SelectObject(m_dc, m_previous);
        DeleteDC(m_dc);
        m_dc = nullptr;
        m_saved = false;
      }
      if (!m_dc) {
        m_dc = CreateCompatibleDC(nullptr);
        if (!m_dc)
          return false;
        m_previous = SelectObject(m_dc, m_bitmap);
        m_thread = thread;
      }
      if (!m_saved)
        m_saved = SaveDC(m_dc) != 0;
      return true;
    }

    struct Pool {
      std::mutex mutex;
      std::vector<std::unique_ptr<GdiCanvas>> free;   // the last one back first
    };
    // Never destroyed: at the process's end GDI may be gone before.
    static Pool& pool() {
      static Pool* instance = new Pool;
      return *instance;
    }

    const uint32_t        m_width, m_height;
    HBITMAP               m_bitmap = nullptr;
    uint32_t*             m_bits = nullptr;
    HDC                   m_dc = nullptr;
    HGDIOBJ               m_previous = nullptr;
    DWORD                 m_thread = 0;
    bool                  m_saved = false;
    std::vector<uint32_t> m_original;   // the texels as filled
  };

}
