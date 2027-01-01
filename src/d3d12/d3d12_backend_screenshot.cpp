// Screenshots of the picture DXUP presents (dxup_screenshot.txt next to the
// DLL, see dxgi_interfaces.h): taken from the swap chain's buffer after
// DXUP's own work on it (upscaling, sharpening), before its overlays, read
// back on the GPU - whatever window is in front - and written as a PNG
// (Windows Imaging Component; a BMP when that is not available) on a thread
// of its own.

#include "d3d12_backend_context.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <wincodec.h>
#endif

namespace dxup::d3d12 {

#ifdef _WIN32

  namespace {

    // (Defined here: windowscodecs.lib is not linked.)
    const GUID kClsidWicImagingFactory = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
    const GUID kContainerFormatPng = { 0x1b7cfaf4, 0x713f, 0x473c, { 0xbb, 0xcd, 0x61, 0x37, 0x42, 0x5f, 0xae, 0xaf } };
    const GUID kPixelFormat24bppBgr = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0c } };

    uint8_t toByte(float v) {
      v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
      return uint8_t(v * 255.0f + 0.5f);
    }

    float halfToFloat(uint16_t h) {
      const uint32_t exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
      const float value = exponent == 31 ? 65504.0f
        : exponent ? std::ldexp(float(mantissa + 1024), int(exponent) - 25) : std::ldexp(float(mantissa), -24);
      return (h & 0x8000) ? -value : value;
    }

    float linearToSrgb(float v) {
      v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
      return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
    }

    bool writePng(const std::wstring& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& bgr) {
      const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
      bool written = false;
      {
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID format = kPixelFormat24bppBgr;
        if (SUCCEEDED(CoCreateInstance(kClsidWicImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))
         && SUCCEEDED(factory->CreateStream(stream.GetAddressOf()))
         && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))
         && SUCCEEDED(factory->CreateEncoder(kContainerFormatPng, nullptr, encoder.GetAddressOf()))
         && SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))
         && SUCCEEDED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr))
         && SUCCEEDED(frame->Initialize(nullptr))
         && SUCCEEDED(frame->SetSize(width, height))
         && SUCCEEDED(frame->SetPixelFormat(&format)) && format == kPixelFormat24bppBgr
         && SUCCEEDED(frame->WritePixels(height, width * 3, UINT(bgr.size()), const_cast<BYTE*>(bgr.data())))
         && SUCCEEDED(frame->Commit())
         && SUCCEEDED(encoder->Commit()))
          written = true;
      }
      if (SUCCEEDED(init))
        CoUninitialize();
      return written;
    }

    bool writeBmp(const std::wstring& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& bgr) {
      FILE* file = _wfopen(path.c_str(), L"wb");
      if (!file)
        return false;
      const uint32_t stride = (width * 3 + 3) & ~3u;
      BITMAPFILEHEADER header = {};
      BITMAPINFOHEADER info = {};
      header.bfType = 0x4D42;
      header.bfOffBits = sizeof(header) + sizeof(info);
      header.bfSize = header.bfOffBits + stride * height;
      info.biSize = sizeof(info);
      info.biWidth = LONG(width);
      info.biHeight = -LONG(height);
      info.biPlanes = 1;
      info.biBitCount = 24;
      std::fwrite(&header, sizeof(header), 1, file);
      std::fwrite(&info, sizeof(info), 1, file);
      std::vector<uint8_t> row(stride, 0);
      for (uint32_t y = 0; y < height; y++) {
        std::memcpy(row.data(), bgr.data() + size_t(y) * width * 3, size_t(width) * 3);
        std::fwrite(row.data(), 1, stride, file);
      }
      std::fclose(file);
      return true;
    }

  }

  bool D3D12BackendContext::saveScreenshot(IBackendImage* imageIn, std::wstring path, bool floatEncoded) {
    ContextLock ctxLock(*this);
    auto* image = static_cast<D3D12BackendImage*>(imageIn);
    if (m_deviceRemoved || !image || !image->getResource())
      return false;
    ID3D12Resource* resource = image->getResource();
    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    enum class Kind { Rgba8, Bgra8, Rgb10a2, Rgba16f } kind;
    switch (desc.Format) {
      case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        kind = Kind::Rgba8; break;
      case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
      case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        kind = Kind::Bgra8; break;
      case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        kind = Kind::Rgb10a2; break;
      case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        kind = Kind::Rgba16f; break;
      default:
        logMessage(LogLevel::Warn, "screenshot: buffer format %u not supported", unsigned(desc.Format));
        return false;
    }
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count > 1)
      return false;
    auto* device = m_device->getDevice();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width = total;
    bufferDesc.Height = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bufferDesc, D3D12_RESOURCE_STATE_COPY_DEST,
          nullptr, IID_PPV_ARGS(&readback))))
      return false;
    transitionResource(image, D3D12_RESOURCE_STATE_COPY_SOURCE);
    flushCommandBarriers();
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = resource;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    m_cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    // A screenshot may wait for the GPU once.
    synchronize();
    void* mapped = nullptr;
    if (m_deviceRemoved || FAILED(readback->Map(0, nullptr, &mapped)))
      return false;
    const uint32_t width = uint32_t(desc.Width), height = desc.Height;
    std::vector<uint8_t> bgr(size_t(width) * height * 3);
    for (uint32_t y = 0; y < height; y++) {
      const auto* row = static_cast<const uint8_t*>(mapped) + footprint.Offset + uint64_t(y) * footprint.Footprint.RowPitch;
      uint8_t* out = bgr.data() + size_t(y) * width * 3;
      for (uint32_t x = 0; x < width; x++, out += 3) {
        switch (kind) {
          case Kind::Rgba8:
            out[0] = row[x * 4 + 2]; out[1] = row[x * 4 + 1]; out[2] = row[x * 4];
            break;
          case Kind::Bgra8:
            out[0] = row[x * 4]; out[1] = row[x * 4 + 1]; out[2] = row[x * 4 + 2];
            break;
          case Kind::Rgb10a2: {
            uint32_t v;
            std::memcpy(&v, row + x * 4, 4);
            out[2] = uint8_t((v & 0x3FF) >> 2);
            out[1] = uint8_t(((v >> 10) & 0x3FF) >> 2);
            out[0] = uint8_t(((v >> 20) & 0x3FF) >> 2);
            break;
          }
          case Kind::Rgba16f: {
            // Linear (scRGB): as SDR white 1.0, clamped.
            uint16_t h[4];
            std::memcpy(h, row + x * 8, 8);
            // (floatEncoded: sRGB values already.)
            for (int i = 0; i < 3; i++) {
              const float v = halfToFloat(h[i]);
              out[2 - i] = toByte(floatEncoded ? v : linearToSrgb(v));
            }
            break;
          }
        }
      }
    }
    D3D12_RANGE nothing = {};
    readback->Unmap(0, &nothing);
    // Encoding takes long at 4K: not on the worker.
    std::thread([path, width, height, bgr = std::move(bgr)]() {
      std::wstring written = path;
      bool ok = writePng(path, width, height, bgr);
      if (!ok) {
        const size_t dot = written.find_last_of(L'.');
        written = (dot == std::wstring::npos ? written : written.substr(0, dot)) + L".bmp";
        ok = writeBmp(written, width, height, bgr);
      }
      char narrow[MAX_PATH * 2] = {};
      WideCharToMultiByte(CP_UTF8, 0, written.c_str(), -1, narrow, int(sizeof(narrow)), nullptr, nullptr);
      logMessage(ok ? LogLevel::Warn : LogLevel::Error, "screenshot: %s %s (%ux%u)", ok ? "wrote" : "could not write",
        narrow, width, height);
    }).detach();
    return true;
  }

#endif

}
