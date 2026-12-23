#pragma once

// Formats of the legacy APIs on Direct3D 11: which DXGI format holds a
// legacy one, and the conversions where none matches its memory layout.

#include "legacy_types.h"

#include <dxgiformat.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <emmintrin.h>

namespace dxup::legacy {

  struct FormatInfo {
    uint32_t bytesPerBlock;   // bytes per texel, or per 4x4 block
    bool     block;           // block compressed (DXT)
    bool     depth;
    bool     stencil;
  };

  inline FormatInfo formatInfo(Format format) {
    switch (format) {
      case FormatR8G8B8:   return { 3, false, false, false };
      case FormatA8R8G8B8:
      case FormatX8R8G8B8:
      case FormatA8B8G8R8:
      case FormatX8B8G8R8: return { 4, false, false, false };
      case FormatR5G6B5:
      case FormatX1R5G5B5:
      case FormatA1R5G5B5:
      case FormatA4R4G4B4:
      case FormatX4R4G4B4:
      case FormatA8L8:
      case FormatV8U8:     return { 2, false, false, false };
      case FormatR3G3B2:
      case FormatA8:
      case FormatP8:
      case FormatL8:
      case FormatA4L4:     return { 1, false, false, false };
      case FormatD16Lockable:
      case FormatD16:      return { 2, false, true, false };
      case FormatD15S1:    return { 2, false, true, true };
      case FormatD32:
      case FormatD24X8:    return { 4, false, true, false };
      case FormatD24S8:
      case FormatD24X4S4:  return { 4, false, true, true };
      case FormatDXT1:
      case FormatATI1:     return { 8, true, false, false };
      case FormatDXT2:
      case FormatDXT3:
      case FormatDXT4:
      case FormatDXT5:
      case FormatATI2:     return { 16, true, false, false };
      case FormatL16:
      case FormatYUY2:
      case FormatUYVY:
      case FormatR16F:     return { 2, false, false, false };
      case FormatDF16:     return { 2, false, true, false };
      case FormatD32FLockable:
      case FormatDF24:     return { 4, false, true, false };
      case FormatD24FS8:
      case FormatINTZ:     return { 4, false, true, true };
      case FormatA16B16G16R16:
      case FormatA16B16G16R16F:
      case FormatQ16W16V16U16:
      case FormatG32R32F:  return { 8, false, false, false };
      case FormatA32B32G32R32F: return { 16, false, false, false };
      default:             return { 4, false, false, false };
    }
  }

  // Bytes per row of a subresource in the application's layout (rows of
  // blocks for compressed formats), whole DWORDs as Direct3D 9 drivers
  // give them (an L8 surface 6 pixels wide has a pitch of 8).
  inline uint32_t legacyPitch(Format format, uint32_t width) {
    const FormatInfo info = formatInfo(format);
    const uint32_t bytes = info.block ? ((width + 3) / 4) * info.bytesPerBlock : width * info.bytesPerBlock;
    return (bytes + 3) & ~3u;
  }

  // The pitch a lock reports. Direct3D 9 drivers give ATI1 and ATI2 (BC4,
  // BC5) the pitch of an 8-bit format, the width in whole DWORDs, and games
  // write height rows of it (Trine 2 its ATI2 normal maps); the blocks lie
  // in the same bytes for ATI2 as with a pitch of block rows.
  inline uint32_t legacyLockPitch(Format format, uint32_t width) {
    if (format == FormatATI1 || format == FormatATI2)
      return (width + 3) & ~3u;
    return legacyPitch(format, width);
  }

  inline uint32_t legacyRows(Format format, uint32_t height) {
    return formatInfo(format).block ? (height + 3) / 4 : height;
  }

  // Rows of the lock pitch the application may write: height rows for ATI1
  // and ATI2, rows of blocks for the other compressed formats.
  inline uint32_t legacyLockRows(Format format, uint32_t height) {
    return format == FormatATI1 || format == FormatATI2 ? height : legacyRows(format, height);
  }

  // The DXGI format with the same memory layout, or UNKNOWN when the data
  // converts (to B8G8R8A8).
  inline DXGI_FORMAT directDxgiFormat(Format format) {
    switch (format) {
      case FormatA8R8G8B8: return DXGI_FORMAT_B8G8R8A8_UNORM;
      case FormatX8R8G8B8: return DXGI_FORMAT_B8G8R8X8_UNORM;
      case FormatA8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case FormatR5G6B5:   return DXGI_FORMAT_B5G6R5_UNORM;
      case FormatA1R5G5B5: return DXGI_FORMAT_B5G5R5A1_UNORM;
      case FormatA4R4G4B4: return DXGI_FORMAT_B4G4R4A4_UNORM;
      case FormatA8:       return DXGI_FORMAT_A8_UNORM;
      // Read with the missing channels put in (shaderComponentMapping);
      // targets and textures making their mipmaps convert (convertedTarget).
      case FormatL8:       return DXGI_FORMAT_R8_UNORM;
      case FormatA8L8:     return DXGI_FORMAT_R8G8_UNORM;
      case FormatX8B8G8R8: return DXGI_FORMAT_R8G8B8A8_UNORM;
      case FormatX1R5G5B5: return DXGI_FORMAT_B5G5R5A1_UNORM;
      case FormatX4R4G4B4: return DXGI_FORMAT_B4G4R4A4_UNORM;
      case FormatV8U8:     return DXGI_FORMAT_R8G8_SNORM;
      case FormatDXT1:     return DXGI_FORMAT_BC1_UNORM;
      case FormatDXT2:
      case FormatDXT3:     return DXGI_FORMAT_BC2_UNORM;
      case FormatDXT4:
      case FormatDXT5:     return DXGI_FORMAT_BC3_UNORM;
      case FormatATI1:     return DXGI_FORMAT_BC4_UNORM;
      case FormatATI2:     return DXGI_FORMAT_BC5_UNORM;
      case FormatD16Lockable:
      case FormatD16:
      case FormatDF16:     return DXGI_FORMAT_D16_UNORM;
      case FormatD15S1:
      case FormatD24S8:
      case FormatD24X8:
      case FormatD24X4S4:
      case FormatD24FS8:
      case FormatINTZ:
      case FormatDF24:
      case FormatD32:      return DXGI_FORMAT_D24_UNORM_S8_UINT;
      case FormatD32FLockable: return DXGI_FORMAT_D32_FLOAT;
      case FormatA2B10G10R10:
      case FormatA2R10G10B10: return DXGI_FORMAT_R10G10B10A2_UNORM;
      case FormatG16R16:   return DXGI_FORMAT_R16G16_UNORM;
      case FormatA16B16G16R16: return DXGI_FORMAT_R16G16B16A16_UNORM;
      case FormatV16U16:   return DXGI_FORMAT_R16G16_SNORM;
      case FormatQ8W8V8U8: return DXGI_FORMAT_R8G8B8A8_SNORM;
      case FormatQ16W16V16U16: return DXGI_FORMAT_R16G16B16A16_SNORM;
      // Read as (L, L, L, 1) through the view (Texture::srv): all 16 bits
      // (heightmaps: Risen 3's terrain), not converted to 8.
      case FormatL16:      return DXGI_FORMAT_R16_UNORM;
      case FormatR16F:     return DXGI_FORMAT_R16_FLOAT;
      case FormatG16R16F:  return DXGI_FORMAT_R16G16_FLOAT;
      case FormatA16B16G16R16F: return DXGI_FORMAT_R16G16B16A16_FLOAT;
      case FormatR32F:     return DXGI_FORMAT_R32_FLOAT;
      case FormatG32R32F:  return DXGI_FORMAT_R32G32_FLOAT;
      case FormatA32B32G32R32F: return DXGI_FORMAT_R32G32B32A32_FLOAT;
      default:             return DXGI_FORMAT_UNKNOWN;
    }
  }

  // Formats held as they are whose views have channels of their own making:
  // drawn into, the memory would get what the view does not show.
  inline bool convertedTarget(Format format) {
    return format == FormatL8 || format == FormatA8L8 || format == FormatX8B8G8R8 || format == FormatX1R5G5B5
        || format == FormatX4R4G4B4;
  }

  // How a shader view reads the DXGI format to give what Direct3D 9 gives
  // (D3D12 shader component mapping; 0: as it is). Direct3D 9 reads missing
  // color channels as 1, Direct3D 10+ as 0; ATI2 is (green, red, 1, 1), L16
  // (L, L, L, 1), INTZ depth (d, d, d, d). DXVK swizzles its Vulkan views the
  // same way. The device's self-test (legacy_selftest.cpp) checks every
  // format against it.
  inline uint32_t shaderComponentMapping(Format format) {
    auto map = [](uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | (g << 3) | (b << 6) | (a << 9) | (1u << 12); };
    constexpr uint32_t R = 0, G = 1, B = 2, A = 3, Zero = 4, One = 5;
    switch (format) {
      case FormatATI2:     return map(G, R, One, One);
      case FormatL8:
      case FormatL16:      return map(R, R, R, One);
      case FormatA8L8:     return map(R, R, R, G);
      case FormatX8B8G8R8:
      case FormatX1R5G5B5:
      case FormatX4R4G4B4: return map(R, G, B, One);
      case FormatA2R10G10B10: return map(B, G, R, A);   // (not swapped: swapsRedBlue)
      case FormatINTZ:     return map(R, R, R, R);   // depth in every channel (NVIDIA)
      case FormatDF16:
      case FormatDF24:     return map(R, Zero, Zero, One);   // (AMD)
      case FormatG16R16:
      case FormatV8U8:
      case FormatV16U16:
      case FormatG16R16F:
      case FormatG32R32F:  return map(R, G, One, One);
      case FormatR16F:
      case FormatR32F:     return map(R, One, One, One);
      default:             return 0;
    }
  }

  // The same for formats converted to B8G8R8A8: only the border color, which
  // a luminance texture takes from red.
  inline uint32_t convertedComponentMapping(Format format) {
    return format == FormatA4L4 ? 0u | (0u << 3) | (0u << 6) | (3u << 9) | (1u << 12) : 0u;
  }

  // Functions with SSE loops, never inlined: in 32-bit code the callers,
  // which every draw runs through, would align their stack for the registers.
#if defined(_MSC_VER)
  #define DXUP_ROW_SCAN __declspec(noinline)
#else
  #define DXUP_ROW_SCAN __attribute__((noinline))
#endif

  // A2R10G10B10 keeps red in the high bits, DXGI's R10G10B10A2 in the low:
  // swapped when written to and read from the GPU (so shaders and render
  // targets see red as red).
  DXUP_ROW_SCAN inline void swapRedBlue1010102(uint8_t* data, size_t texels) {
    size_t i = 0;
    const __m128i keep = _mm_set1_epi32(int(0xc00ffc00u)), low = _mm_set1_epi32(0x3ff);
    for (; i + 4 <= texels; i += 4) {
      __m128i* p = reinterpret_cast<__m128i*>(data + i * 4);
      const __m128i v = _mm_loadu_si128(p);
      _mm_storeu_si128(p, _mm_or_si128(_mm_and_si128(v, keep),
        _mm_or_si128(_mm_slli_epi32(_mm_and_si128(v, low), 20), _mm_and_si128(_mm_srli_epi32(v, 20), low))));
    }
    for (; i < texels; i++) {
      uint32_t v;
      std::memcpy(&v, data + i * 4, 4);
      v = (v & 0xc00ffc00u) | ((v & 0x3ffu) << 20) | ((v >> 20) & 0x3ffu);
      std::memcpy(data + i * 4, &v, 4);
    }
  }

  // Formats with an sRGB twin: created typeless, viewed both ways.
  struct SrgbFormats { DXGI_FORMAT typeless, linear, srgb; };
  inline bool srgbFormats(DXGI_FORMAT format, SrgbFormats& out) {
    switch (format) {
      case DXGI_FORMAT_B8G8R8A8_UNORM: out = { DXGI_FORMAT_B8G8R8A8_TYPELESS, format, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB }; return true;
      case DXGI_FORMAT_B8G8R8X8_UNORM: out = { DXGI_FORMAT_B8G8R8X8_TYPELESS, format, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB }; return true;
      case DXGI_FORMAT_R8G8B8A8_UNORM: out = { DXGI_FORMAT_R8G8B8A8_TYPELESS, format, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB }; return true;
      case DXGI_FORMAT_BC1_UNORM: out = { DXGI_FORMAT_BC1_TYPELESS, format, DXGI_FORMAT_BC1_UNORM_SRGB }; return true;
      case DXGI_FORMAT_BC2_UNORM: out = { DXGI_FORMAT_BC2_TYPELESS, format, DXGI_FORMAT_BC2_UNORM_SRGB }; return true;
      case DXGI_FORMAT_BC3_UNORM: out = { DXGI_FORMAT_BC3_TYPELESS, format, DXGI_FORMAT_BC3_UNORM_SRGB }; return true;
      default: return false;
    }
  }

  // Depth formats a shader samples: the resource, depth view and shader view.
  struct DepthFormats { DXGI_FORMAT typeless, dsv, srv; };
  inline bool depthFormats(DXGI_FORMAT format, DepthFormats& out) {
    switch (format) {
      case DXGI_FORMAT_D24_UNORM_S8_UINT: out = { DXGI_FORMAT_R24G8_TYPELESS, format, DXGI_FORMAT_R24_UNORM_X8_TYPELESS }; return true;
      case DXGI_FORMAT_D16_UNORM: out = { DXGI_FORMAT_R16_TYPELESS, format, DXGI_FORMAT_R16_UNORM }; return true;
      case DXGI_FORMAT_D32_FLOAT: out = { DXGI_FORMAT_R32_TYPELESS, format, DXGI_FORMAT_R32_FLOAT }; return true;
      default: return false;
    }
  }

  // Depth textures sampled with a comparison (shadow maps of NVIDIA's
  // Direct3D 9) rather than read: all depth formats but INTZ, DF16, DF24.
  inline bool shadowFormat(Format format) {
    return formatInfo(format).depth && format != FormatINTZ && format != FormatDF16 && format != FormatDF24
      && format != FormatRAWZ;
  }

  // Formats AMD's drivers fetch four texels of (sampler state 'GET4').
  inline bool fetch4Format(Format format) {
    switch (format) {
      case FormatR32F: case FormatR16F: case FormatL8: case FormatL16: case FormatINTZ: case FormatDF16: case FormatDF24:
      case FormatA8:   // (0: the red channel)
        return true;
      default:
        return false;
    }
  }

  inline uint32_t expand5(uint32_t v) { return (v << 3) | (v >> 2); }
  inline uint32_t expand6(uint32_t v) { return (v << 2) | (v >> 4); }
  inline uint32_t expand4(uint32_t v) { return v * 17u; }

  // One texel of a legacy format as 0xAARRGGBB.
  inline uint32_t toArgb(Format format, const uint8_t* src, const uint32_t* palette) {
    uint32_t v16 = 0;
    // Not into v16 itself: its load would wait for the narrower store.
    auto load16 = [](const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return uint32_t(v); };
    switch (format) {
      case FormatA8R8G8B8: { uint32_t v; std::memcpy(&v, src, 4); return v; }
      case FormatX8R8G8B8: { uint32_t v; std::memcpy(&v, src, 4); return v | 0xff000000u; }
      case FormatA8B8G8R8: { uint32_t v; std::memcpy(&v, src, 4);
        return (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu); }
      case FormatX8B8G8R8: { uint32_t v; std::memcpy(&v, src, 4);
        return 0xff000000u | (v & 0x0000ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu); }
      case FormatR8G8B8:   return 0xff000000u | (uint32_t(src[2]) << 16) | (uint32_t(src[1]) << 8) | src[0];
      case FormatR5G6B5:   v16 = load16(src);
        return 0xff000000u | (expand5(v16 >> 11) << 16) | (expand6((v16 >> 5) & 63) << 8) | expand5(v16 & 31);
      case FormatX1R5G5B5:
      case FormatA1R5G5B5: v16 = load16(src);
        return ((format == FormatX1R5G5B5 || (v16 & 0x8000)) ? 0xff000000u : 0u)
          | (expand5((v16 >> 10) & 31) << 16) | (expand5((v16 >> 5) & 31) << 8) | expand5(v16 & 31);
      case FormatA4R4G4B4:
      case FormatX4R4G4B4: v16 = load16(src);
        return ((format == FormatX4R4G4B4 ? 15u : (v16 >> 12)) * 17u << 24)
          | (expand4((v16 >> 8) & 15) << 16) | (expand4((v16 >> 4) & 15) << 8) | expand4(v16 & 15);
      case FormatR3G3B2: {
        const uint32_t r = (src[0] >> 5) & 7, g = (src[0] >> 2) & 7, b = src[0] & 3;
        return 0xff000000u | ((r * 255 / 7) << 16) | ((g * 255 / 7) << 8) | (b * 85);
      }
      case FormatA8:       return uint32_t(src[0]) << 24;
      case FormatL8:       return 0xff000000u | uint32_t(src[0]) * 0x010101u;
      case FormatA8L8:     return (uint32_t(src[1]) << 24) | uint32_t(src[0]) * 0x010101u;
      case FormatA4L4:     return (expand4(src[0] >> 4) << 24) | expand4(src[0] & 15) * 0x010101u;
      case FormatP8:       return palette ? palette[src[0]] : 0xff000000u;
      case FormatL16:      return 0xff000000u | uint32_t(src[1]) * 0x010101u;
      default:             return 0xffff00ffu;
    }
  }

  // And back (render targets read back in a converted format).
  // Pixel x of a YUY2/UYVY row (two pixels share U and V), BT.601 full
  // range (Windows' Direct3D 9 StretchRect: Y 0-255, not 16-235).
  inline uint32_t yuvToArgb(Format format, const uint8_t* row, uint32_t x) {
    const uint8_t* pair = row + size_t(x & ~1u) * 2;
    const bool yuy2 = format == FormatYUY2;
    const int y = yuy2 ? pair[(x & 1) ? 2 : 0] : pair[(x & 1) ? 3 : 1];
    const int u = yuy2 ? pair[1] : pair[0];
    const int v = yuy2 ? pair[3] : pair[2];
    const int c = y * 256, d = u - 128, e = v - 128;
    auto clamp = [](int value) { return uint32_t(value < 0 ? 0 : value > 255 ? 255 : value); };
    const uint32_t r = clamp((c + 359 * e + 128) >> 8);
    const uint32_t g = clamp((c - 88 * d - 183 * e + 128) >> 8);
    const uint32_t b = clamp((c + 454 * d + 128) >> 8);
    return 0xff000000u | (r << 16) | (g << 8) | b;
  }

  // Texels x to x + count of a YUY2 or UYVY row, as yuvToArgb converts them.
  DXUP_ROW_SCAN inline void yuvRowToArgb(Format format, const uint8_t* row, uint32_t x, uint32_t count, uint32_t* dst) {
    uint32_t i = 0;
    if ((x & 1) && count)
      dst[i++] = yuvToArgb(format, row, x);
    const bool yuy2 = format == FormatYUY2;
    const __m128i bytes = _mm_set1_epi16(0xff), center = _mm_set1_epi16(128), round = _mm_set1_epi32(128);
    const __m128i one = _mm_set1_epi16(1), opaque = _mm_set1_epi8(-1);
    const __m128i red = _mm_set1_epi32(256 | (359 << 16)), blue = _mm_set1_epi32(256 | (454 << 16));
    const __m128i greenU = _mm_set1_epi32(int(256u | (uint32_t(-88) << 16)));
    const __m128i greenV = _mm_set1_epi32(int((uint32_t(-183) & 0xffffu) | (128u << 16)));
    for (; i + 8 <= count; i += 8) {
      const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + size_t(x + i) * 2));
      const __m128i luma = yuy2 ? _mm_and_si128(v, bytes) : _mm_srli_epi16(v, 8);
      // u v u v ..., each for two texels.
      const __m128i chroma = _mm_sub_epi16(yuy2 ? _mm_srli_epi16(v, 8) : _mm_and_si128(v, bytes), center);
      const __m128i d = _mm_shufflehi_epi16(_mm_shufflelo_epi16(chroma, _MM_SHUFFLE(2, 2, 0, 0)), _MM_SHUFFLE(2, 2, 0, 0));
      const __m128i e = _mm_shufflehi_epi16(_mm_shufflelo_epi16(chroma, _MM_SHUFFLE(3, 3, 1, 1)), _MM_SHUFFLE(3, 3, 1, 1));
      auto channel = [&](__m128i other, __m128i factors) {
        const __m128i a = _mm_madd_epi16(_mm_unpacklo_epi16(luma, other), factors);
        const __m128i b = _mm_madd_epi16(_mm_unpackhi_epi16(luma, other), factors);
        return _mm_packs_epi32(_mm_srai_epi32(_mm_add_epi32(a, round), 8), _mm_srai_epi32(_mm_add_epi32(b, round), 8));
      };
      const __m128i r = channel(e, red), b = channel(d, blue);
      const __m128i ga = _mm_add_epi32(_mm_madd_epi16(_mm_unpacklo_epi16(luma, d), greenU), _mm_madd_epi16(_mm_unpacklo_epi16(e, one), greenV));
      const __m128i gb = _mm_add_epi32(_mm_madd_epi16(_mm_unpackhi_epi16(luma, d), greenU), _mm_madd_epi16(_mm_unpackhi_epi16(e, one), greenV));
      const __m128i g = _mm_packs_epi32(_mm_srai_epi32(ga, 8), _mm_srai_epi32(gb, 8));
      const __m128i bg = _mm_unpacklo_epi8(_mm_packus_epi16(b, b), _mm_packus_epi16(g, g));
      const __m128i ra = _mm_unpacklo_epi8(_mm_packus_epi16(r, r), opaque);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_unpacklo_epi16(bg, ra));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i + 4), _mm_unpackhi_epi16(bg, ra));
    }
    for (; i < count; i++)
      dst[i] = yuvToArgb(format, row, x + i);
  }

  // A row of A4L4 texels.
  DXUP_ROW_SCAN inline void rowFromA4L4(const uint8_t* src, uint32_t count, const uint32_t* palette, uint32_t* dst) {
    uint32_t i = 0;
    const __m128i nibble = _mm_set1_epi8(15);
    for (; i + 16 <= count; i += 16) {
      const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
      __m128i l = _mm_and_si128(v, nibble), a = _mm_and_si128(_mm_srli_epi16(v, 4), nibble);
      l = _mm_or_si128(l, _mm_slli_epi16(l, 4));
      a = _mm_or_si128(a, _mm_slli_epi16(a, 4));
      const __m128i ll0 = _mm_unpacklo_epi8(l, l), ll1 = _mm_unpackhi_epi8(l, l);
      const __m128i la0 = _mm_unpacklo_epi8(l, a), la1 = _mm_unpackhi_epi8(l, a);
      __m128i* out = reinterpret_cast<__m128i*>(dst + i);
      _mm_storeu_si128(out, _mm_unpacklo_epi16(ll0, la0));
      _mm_storeu_si128(out + 1, _mm_unpackhi_epi16(ll0, la0));
      _mm_storeu_si128(out + 2, _mm_unpacklo_epi16(ll1, la1));
      _mm_storeu_si128(out + 3, _mm_unpackhi_epi16(ll1, la1));
    }
    for (; i < count; i++)
      dst[i] = toArgb(FormatA4L4, src + i, palette);
  }

  // Half floats of values 0 to 1 (colors), rounded to nearest.
  inline uint16_t unitToHalf(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const int32_t exponent = int32_t((bits >> 23) & 255) - 112;
    if (exponent <= 0)
      return 0;
    const uint32_t half = (uint32_t(exponent) << 10) | ((bits >> 13) & 1023);
    return uint16_t(half + ((bits >> 12) & 1));
  }

  // A color in a format's texel (up to 16 bytes); formats it has no
  // conversion for are left alone.
  inline void fromArgb(Format format, uint32_t argb, uint8_t* dst) {
    const uint32_t a = argb >> 24, r = (argb >> 16) & 255, g = (argb >> 8) & 255, b = argb & 255;
    const float fr = float(r) / 255.0f, fg = float(g) / 255.0f, fb = float(b) / 255.0f, fa = float(a) / 255.0f;
    uint16_t v16 = 0;
    switch (format) {
      case FormatA2R10G10B10: { const uint32_t v = ((a >> 6) << 30) | ((r * 1023 + 127) / 255 << 20) | ((g * 1023 + 127) / 255 << 10)
                                  | ((b * 1023 + 127) / 255); std::memcpy(dst, &v, 4); return; }
      case FormatA2B10G10R10: { const uint32_t v = ((a >> 6) << 30) | ((b * 1023 + 127) / 255 << 20) | ((g * 1023 + 127) / 255 << 10)
                                  | ((r * 1023 + 127) / 255); std::memcpy(dst, &v, 4); return; }
      case FormatG16R16: { const uint16_t v[2] = { uint16_t(r * 257), uint16_t(g * 257) }; std::memcpy(dst, v, 4); return; }
      case FormatA16B16G16R16: { const uint16_t v[4] = { uint16_t(r * 257), uint16_t(g * 257), uint16_t(b * 257), uint16_t(a * 257) };
                                 std::memcpy(dst, v, 8); return; }
      case FormatR16F: { const uint16_t v = unitToHalf(fr); std::memcpy(dst, &v, 2); return; }
      case FormatG16R16F: { const uint16_t v[2] = { unitToHalf(fr), unitToHalf(fg) }; std::memcpy(dst, v, 4); return; }
      case FormatA16B16G16R16F: { const uint16_t v[4] = { unitToHalf(fr), unitToHalf(fg), unitToHalf(fb), unitToHalf(fa) };
                                  std::memcpy(dst, v, 8); return; }
      case FormatR32F: std::memcpy(dst, &fr, 4); return;
      case FormatG32R32F: { const float v[2] = { fr, fg }; std::memcpy(dst, v, 8); return; }
      case FormatA32B32G32R32F: { const float v[4] = { fr, fg, fb, fa }; std::memcpy(dst, v, 16); return; }
      case FormatA8R8G8B8:
      case FormatX8R8G8B8: std::memcpy(dst, &argb, 4); return;
      case FormatA8B8G8R8:
      case FormatX8B8G8R8: { const uint32_t v = (argb & 0xff00ff00u) | (r) | (b << 16); std::memcpy(dst, &v, 4); return; }
      case FormatR8G8B8:   dst[0] = uint8_t(b); dst[1] = uint8_t(g); dst[2] = uint8_t(r); return;
      case FormatR5G6B5:   v16 = uint16_t(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)); break;
      case FormatX1R5G5B5:
      case FormatA1R5G5B5: v16 = uint16_t((a >= 128 ? 0x8000 : 0) | ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3)); break;
      case FormatA4R4G4B4:
      case FormatX4R4G4B4: v16 = uint16_t(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4)); break;
      case FormatR3G3B2:   dst[0] = uint8_t(((r >> 5) << 5) | ((g >> 5) << 2) | (b >> 6)); return;
      case FormatA8:       dst[0] = uint8_t(a); return;
      case FormatL8:       dst[0] = uint8_t(r); return;
      case FormatA8L8:     dst[0] = uint8_t(r); dst[1] = uint8_t(a); return;
      case FormatA4L4:     dst[0] = uint8_t(((a >> 4) << 4) | (r >> 4)); return;
      case FormatL16:      dst[0] = uint8_t(r); dst[1] = uint8_t(r); return;
      default: return;
    }
    std::memcpy(dst, &v16, 2);
  }

  // Calls function with the format as a constant (a template argument), so
  // that loops over texels convert without choosing the format for each one.
  // False for formats toArgb and fromArgb do not both know.
  template<Format F> struct FormatConstant { static constexpr Format value = F; };
  template<typename Function>
  inline bool withFormat(Format format, Function&& function) {
    switch (format) {
#define DXUP_FORMAT(f) case f: function(FormatConstant<f>()); return true;
      DXUP_FORMAT(FormatA8R8G8B8) DXUP_FORMAT(FormatX8R8G8B8) DXUP_FORMAT(FormatA8B8G8R8) DXUP_FORMAT(FormatX8B8G8R8)
      DXUP_FORMAT(FormatR8G8B8) DXUP_FORMAT(FormatR5G6B5) DXUP_FORMAT(FormatX1R5G5B5) DXUP_FORMAT(FormatA1R5G5B5)
      DXUP_FORMAT(FormatA4R4G4B4) DXUP_FORMAT(FormatX4R4G4B4) DXUP_FORMAT(FormatR3G3B2) DXUP_FORMAT(FormatA8)
      DXUP_FORMAT(FormatL8) DXUP_FORMAT(FormatA8L8) DXUP_FORMAT(FormatA4L4) DXUP_FORMAT(FormatP8) DXUP_FORMAT(FormatL16)
#undef DXUP_FORMAT
      default: return false;
    }
  }

  // A row of texels as toArgb converts them.
  inline void rowToArgb(Format format, const uint8_t* src, uint32_t count, const uint32_t* palette, uint32_t* dst) {
    const size_t bpp = formatInfo(format).bytesPerBlock;
    if (format == FormatA4L4)
      return rowFromA4L4(src, count, palette, dst);
    if (withFormat(format, [&](auto f) {
          constexpr Format kFormat = decltype(f)::value;
          constexpr size_t kBytes = kFormat == FormatR8G8B8 ? 3
            : kFormat == FormatA8R8G8B8 || kFormat == FormatX8R8G8B8 || kFormat == FormatA8B8G8R8 || kFormat == FormatX8B8G8R8 ? 4
            : kFormat == FormatR3G3B2 || kFormat == FormatA8 || kFormat == FormatL8 || kFormat == FormatA4L4 || kFormat == FormatP8 ? 1 : 2;
          for (uint32_t i = 0; i < count; i++)
            dst[i] = toArgb(kFormat, src + size_t(i) * kBytes, palette);
        }))
      return;
    for (uint32_t i = 0; i < count; i++)
      dst[i] = toArgb(format, src + size_t(i) * bpp, palette);
  }

  // A row of texels as fromArgb converts them.
  inline void rowFromArgb(Format format, const uint32_t* src, uint32_t count, uint8_t* dst) {
    const size_t bpp = formatInfo(format).bytesPerBlock;
    if (withFormat(format, [&](auto f) {
          for (uint32_t i = 0; i < count; i++)
            fromArgb(decltype(f)::value, src[i], dst + size_t(i) * bpp);
        }))
      return;
    for (uint32_t i = 0; i < count; i++)
      fromArgb(format, src[i], dst + size_t(i) * bpp);
  }

  // The smallest and largest of count indices (lo UINT32_MAX, hi 0 for none).
  DXUP_ROW_SCAN inline void indexMinMax(const uint16_t* indices, uint32_t count, uint32_t& lo, uint32_t& hi) {
    lo = UINT32_MAX;
    hi = 0;
    uint32_t i = 0;
    if (count >= 8) {
      // SSE2 compares signed words: the indices moved down by 0x8000.
      const __m128i bias = _mm_set1_epi16(int16_t(-0x8000));
      __m128i low = _mm_set1_epi16(0x7fff), high = bias;
      for (; i + 8 <= count; i += 8) {
        const __m128i v = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(indices + i)), bias);
        low = _mm_min_epi16(low, v);
        high = _mm_max_epi16(high, v);
      }
      uint16_t lows[8], highs[8];
      _mm_storeu_si128(reinterpret_cast<__m128i*>(lows), _mm_xor_si128(low, bias));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(highs), _mm_xor_si128(high, bias));
      for (uint32_t k = 0; k < 8; k++) {
        lo = lows[k] < lo ? lows[k] : lo;
        hi = highs[k] > hi ? highs[k] : hi;
      }
    }
    for (; i < count; i++) {
      const uint32_t v = indices[i];
      lo = v < lo ? v : lo;
      hi = v > hi ? v : hi;
    }
  }

  DXUP_ROW_SCAN inline void indexMinMax(const uint32_t* indices, uint32_t count, uint32_t& lo, uint32_t& hi) {
    lo = UINT32_MAX;
    hi = 0;
    uint32_t i = 0;
    if (count >= 4) {
      const __m128i bias = _mm_set1_epi32(INT32_MIN);
      __m128i low = _mm_set1_epi32(INT32_MAX), high = bias;
      for (; i + 4 <= count; i += 4) {
        const __m128i v = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(indices + i)), bias);
        const __m128i below = _mm_cmplt_epi32(v, low), above = _mm_cmpgt_epi32(v, high);
        low = _mm_or_si128(_mm_and_si128(below, v), _mm_andnot_si128(below, low));
        high = _mm_or_si128(_mm_and_si128(above, v), _mm_andnot_si128(above, high));
      }
      uint32_t lows[4], highs[4];
      _mm_storeu_si128(reinterpret_cast<__m128i*>(lows), _mm_xor_si128(low, bias));
      _mm_storeu_si128(reinterpret_cast<__m128i*>(highs), _mm_xor_si128(high, bias));
      for (uint32_t k = 0; k < 4; k++) {
        lo = lows[k] < lo ? lows[k] : lo;
        hi = highs[k] > hi ? highs[k] : hi;
      }
    }
    for (; i < count; i++) {
      lo = indices[i] < lo ? indices[i] : lo;
      hi = indices[i] > hi ? indices[i] : hi;
    }
  }

}
