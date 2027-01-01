#pragma once

// DXUP's in-game menu (util_menu.h), drawn into the picture Present shows:
// written with GDI (the system's font, any character) into pixels of the
// buffer's format, copied in each frame while it shows. Only when there is
// something to show, so it costs nothing otherwise.

#include "d3d12_backend_context.h"
#include "../util/util_menu.h"
#include "../util/util_paths.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "gdi32.lib")

namespace dxup {

  class MenuOverlay {
  public:
    ~MenuOverlay() {
      if (m_font) DeleteObject(m_font);
      if (m_bold) DeleteObject(m_bold);
      if (m_small) DeleteObject(m_small);
    }

    void render(d3d12::D3D12BackendContext* ctx, IBackendImage* target, const d3d12::OutputEncoding& encoding = {}) {
      if (!ctx || !target)
        return;
      MenuView view;
      if (!menuView(view))
        return;
      const ImageDesc& desc = target->getDesc();
      if (desc.sampleCount > 1 || !texelBytes(desc.format))
        return;
      const std::wstring signature = signatureOf(view);
      const bool otherEncoding = encoding.paperWhite != m_encoding.paperWhite;
      m_encoding = encoding;
      if (otherEncoding || signature != m_signature || desc.width != m_targetWidth || desc.height != m_targetHeight || desc.format != m_format) {
        m_signature = signature;
        m_targetWidth = desc.width;
        m_targetHeight = desc.height;
        m_format = desc.format;
        draw(view);
      }
      if (m_width && m_height && m_width + 16 <= desc.width && m_height + 16 <= desc.height) {
        ctx->blitPixels(target, m_x, m_y, m_width, m_height, m_texels.data(), texelBytes(desc.format));
        if (!m_logged) {
          m_logged = true;
          logMessage(LogLevel::Info, "menu: %ux%u at %u,%u on a %ux%u picture (format %u)", m_width, m_height, m_x, m_y,
            desc.width, desc.height, uint32_t(desc.format));
        }
      }
    }

  private:
    static uint32_t texelBytes(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
          return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
          return 8;
        default:
          return 0;
      }
    }

    static std::wstring signatureOf(const MenuView& view) {
      std::wstring text = view.open ? L"1" : L"0";
      text += std::to_wstring(view.cursor) + L"|" + view.note + L"|" + view.status;
      for (const MenuLine& line : view.lines)
        text += L"|" + line.value + L"/" + line.note;
      return text;
    }

    HFONT font(int height, int weight) {
      return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }

    static int textWidth(HDC dc, HFONT f, const std::wstring& text) {
      SelectObject(dc, f);
      SIZE size = {};
      GetTextExtentPoint32W(dc, text.c_str(), int(text.size()), &size);
      return size.cx;
    }

    static void text(HDC dc, HFONT f, COLORREF color, int x, int y, const std::wstring& s) {
      SelectObject(dc, f);
      SetTextColor(dc, color);
      TextOutW(dc, x, y, s.c_str(), int(s.size()));
    }

    static void fill(HDC dc, int x, int y, int w, int h, COLORREF color) {
      RECT rect = { x, y, x + w, y + h };
      HBRUSH brush = CreateSolidBrush(color);
      FillRect(dc, &rect, brush);
      DeleteObject(brush);
    }

    void draw(const MenuView& view) {
      // Sized to the picture: about 1/50 of its height per line of text.
      const int px = std::clamp(int(m_targetHeight / 50), 13, 64);
      if (px != m_fontPx) {
        if (m_font) DeleteObject(m_font);
        if (m_bold) DeleteObject(m_bold);
        if (m_small) DeleteObject(m_small);
        m_font = font(px, FW_NORMAL);
        m_bold = font(px * 13 / 10, FW_SEMIBOLD);
        m_small = font(px * 8 / 10, FW_NORMAL);
        m_fontPx = px;
      }
      HDC dc = CreateCompatibleDC(nullptr);
      if (!dc)
        return;
      const int pad = px, rowH = px * 17 / 10, gap = px * 2;
      int width = 0, height = 0;
      int labelW = 0, valueW = 0;
      if (view.open) {
        for (const MenuLine& line : view.lines) {
          labelW = (std::max)(labelW, textWidth(dc, m_font, line.label));
          int w = textWidth(dc, m_font, L"◀  " + line.value + L"  ▶");
          if (!line.note.empty())
            w += px / 2 + textWidth(dc, m_small, line.note);
          valueW = (std::max)(valueW, w);
        }
        width = (std::max)({ labelW + gap + valueW, textWidth(dc, m_small, view.footer), textWidth(dc, m_small, view.note),
                             textWidth(dc, m_small, view.status) }) + pad * 2;
        height = pad + rowH * 3 / 2 + rowH * int(view.lines.size()) + px / 2 + rowH + (view.note.empty() ? 0 : rowH)
          + (view.status.empty() ? 0 : rowH) + pad / 2;
      } else {
        width = textWidth(dc, m_font, view.note) + pad * 2;
        height = rowH + pad;
      }
      width = (std::min)((width + 3) & ~3, int(m_targetWidth) - 16);
      height = (std::min)(height, int(m_targetHeight) - 16);
      if (width <= 0 || height <= 0) {
        DeleteDC(dc);
        m_width = m_height = 0;
        return;
      }
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = width;
      info.bmiHeader.biHeight = -height;   // top-down
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      info.bmiHeader.biCompression = BI_RGB;
      void* bits = nullptr;
      HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      if (!bitmap || !bits) {
        DeleteDC(dc);
        m_width = m_height = 0;
        return;
      }
      HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
      SetBkMode(dc, TRANSPARENT);
      const COLORREF background = RGB(18, 20, 26), accent = RGB(64, 160, 255), textColor = RGB(232, 234, 240),
                     muted = RGB(150, 156, 170), noteColor = RGB(255, 190, 90), selected = RGB(40, 58, 92);
      fill(dc, 0, 0, width, height, background);
      fill(dc, 0, 0, width, (std::max)(2, px / 6), accent);
      if (view.open) {
        int y = pad / 2 + px / 4;
        text(dc, m_bold, accent, pad, y, view.title);
        y += rowH * 3 / 2;
        for (size_t i = 0; i < view.lines.size(); i++) {
          const MenuLine& line = view.lines[i];
          const bool chosen = int(i) == view.cursor;
          if (chosen)
            fill(dc, pad / 2, y - px / 6, width - pad, rowH, selected);
          text(dc, m_font, line.action && !chosen ? muted : textColor, pad, y, line.label);
          if (!line.action) {
            const std::wstring value = chosen ? L"◀  " + line.value + L"  ▶" : line.value;
            const int x = pad + labelW + gap;
            text(dc, m_font, chosen ? RGB(255, 255, 255) : textColor, x, y, value);
            if (!line.note.empty())
              text(dc, m_small, noteColor, x + textWidth(dc, m_font, value) + px / 2, y + px / 6, line.note);
          }
          y += rowH;
        }
        y += px / 2;
        if (!view.status.empty()) {
          text(dc, m_small, accent, pad, y, view.status);
          y += rowH;
        }
        text(dc, m_small, muted, pad, y, view.footer);
        if (!view.note.empty())
          text(dc, m_small, noteColor, pad, y + rowH, view.note);
      } else {
        text(dc, m_font, noteColor, pad, pad / 2, view.note);
      }
      GdiFlush();
      // Diagnostics: dxup_menu_dump.txt next to the DLL saves what is drawn
      // as dxup_menu.bmp.
      if (dxupSiblingExists("dxup_menu_dump.txt")) {
        if (FILE* file = dxupOpenSibling("dxup_menu.bmp", "wb")) {
          BITMAPFILEHEADER header = {};
          header.bfType = 0x4D42;
          header.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
          header.bfSize = header.bfOffBits + uint32_t(width) * uint32_t(height) * 4;
          std::fwrite(&header, sizeof(header), 1, file);
          std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file);
          std::fwrite(bits, 4, size_t(width) * size_t(height), file);
          std::fclose(file);
        }
      }
      convert(static_cast<const uint32_t*>(bits), width, height);
      SelectObject(dc, oldBitmap);
      DeleteObject(bitmap);
      DeleteDC(dc);
      m_width = uint32_t(width);
      m_height = uint32_t(height);
      // Top left, clear of the edge; a note alone at the top.
      m_x = (std::max)(8u, m_targetWidth / 24);
      m_y = (std::max)(8u, m_targetHeight / 12);
    }

    static uint16_t half(float value) {
      // Non-negative, small values only (colours up to a few times white).
      if (value <= 0.0f)
        return 0;
      uint32_t bits;
      std::memcpy(&bits, &value, sizeof(bits));
      const int exponent = int((bits >> 23) & 0xFF) - 127 + 15;
      if (exponent <= 0)
        return 0;
      if (exponent >= 31)
        return 0x7BFF;
      return uint16_t((exponent << 10) | ((bits >> 13) & 0x3FF));
    }

    static float linear(uint32_t c) {
      const float v = float(c) / 255.0f;
      return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    }

    // GDI's BGRX pixels in the buffer's format, opaque.
    void convert(const uint32_t* bgrx, int width, int height) {
      const size_t count = size_t(width) * size_t(height);
      const uint32_t bytes = texelBytes(m_format);
      m_texels.assign(count * bytes / 4, 0);
      uint32_t last = 0, texel = 0;
      for (size_t i = 0; i < count; i++) {
        const uint32_t p = bgrx[i];
        const uint32_t b = p & 0xFF, g = (p >> 8) & 0xFF, r = (p >> 16) & 0xFF;
        switch (m_format) {
          case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            m_texels[i] = r | (g << 8) | (b << 16) | 0xFF000000u;
            break;
          case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
            // (Few colors: worked out when one changes.)
            if (!i || p != last)
              texel = d3d12::HdrOutput::overlayTexel(m_encoding, r, g, b);
            last = p;
            m_texels[i] = texel;
            break;
          case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            // scRGB: 1.0 is 80 nits; the menu at about 200.
            const float scale = 2.5f;
            m_texels[i * 2] = uint32_t(half(linear(r) * scale)) | (uint32_t(half(linear(g) * scale)) << 16);
            m_texels[i * 2 + 1] = uint32_t(half(linear(b) * scale)) | (uint32_t(half(1.0f)) << 16);
            break;
          }
          default:   // BGRA / BGRX
            m_texels[i] = p | 0xFF000000u;
            break;
        }
      }
    }

    std::wstring          m_signature;
    d3d12::OutputEncoding m_encoding;
    std::vector<uint32_t> m_texels;
    uint32_t              m_width = 0, m_height = 0, m_x = 0, m_y = 0;
    uint32_t              m_targetWidth = 0, m_targetHeight = 0;
    DXGI_FORMAT           m_format = DXGI_FORMAT_UNKNOWN;
    HFONT                 m_font = nullptr, m_bold = nullptr, m_small = nullptr;
    int                   m_fontPx = 0;
    bool                  m_logged = false;
  };

}
