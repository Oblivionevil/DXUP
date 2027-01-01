// DirectDraw 7 / Direct3D 7 tests: the same checks with Windows' ddraw.dll
// and with DXUP's next to the executable.

#include "../util/util_headless.h"
#include <windows.h>
#include <ddraw.h>
#include <d3d.h>

#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

  template<typename T>
  struct Com {
    T* p = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    ~Com() { if (p) p->Release(); }
    T** put() { if (p) { p->Release(); p = nullptr; } return &p; }
    T* operator->() const { return p; }
    T* get() const { return p; }
  };

  std::string format(const char* fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    return text;
  }

  struct Context {
    HWND window = nullptr;
    Com<IDirectDraw7> dd;
    Com<IDirect3D7> d3d;
    Com<IDirectDrawSurface7> target;
    Com<IDirectDrawSurface7> depth;
    Com<IDirect3DDevice7> device;
    static constexpr DWORD size = 64;
  };

  DDPIXELFORMAT rgbFormat(DWORD bits, DWORD r, DWORD g, DWORD b, DWORD a) {
    DDPIXELFORMAT pf = {};
    pf.dwSize = sizeof(pf);
    pf.dwFlags = DDPF_RGB | (a ? DDPF_ALPHAPIXELS : 0);
    pf.dwRGBBitCount = bits;
    pf.dwRBitMask = r;
    pf.dwGBitMask = g;
    pf.dwBBitMask = b;
    pf.dwRGBAlphaBitMask = a;
    return pf;
  }

  bool setup(Context& c, std::string& error) {
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "Dx7Test";
    RegisterClassA(&wc);
    c.window = CreateWindowExA(0, "Dx7Test", "dx7", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, nullptr, nullptr, wc.hInstance, nullptr);
    HRESULT hr = DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(c.dd.put()), IID_IDirectDraw7, nullptr);
    if (FAILED(hr)) { error = format("DirectDrawCreateEx 0x%08lx", hr); return false; }
    hr = c.dd->SetCooperativeLevel(c.window, DDSCL_NORMAL);
    if (FAILED(hr)) { error = format("SetCooperativeLevel 0x%08lx", hr); return false; }
    hr = c.dd->QueryInterface(IID_IDirect3D7, reinterpret_cast<void**>(c.d3d.put()));
    if (FAILED(hr)) { error = "no IDirect3D7"; return false; }

    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = Context::size;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE | DDSCAPS_VIDEOMEMORY;
    desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
    hr = c.dd->CreateSurface(&desc, c.target.put(), nullptr);
    if (FAILED(hr)) { error = format("render target 0x%08lx", hr); return false; }

    DDSURFACEDESC2 zd = {};
    zd.dwSize = sizeof(zd);
    zd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    zd.dwWidth = zd.dwHeight = Context::size;
    zd.ddsCaps.dwCaps = DDSCAPS_ZBUFFER | DDSCAPS_VIDEOMEMORY;
    zd.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    zd.ddpfPixelFormat.dwFlags = DDPF_ZBUFFER;
    zd.ddpfPixelFormat.dwZBufferBitDepth = 16;
    zd.ddpfPixelFormat.dwZBitMask = 0xffff;
    hr = c.dd->CreateSurface(&zd, c.depth.put(), nullptr);
    if (FAILED(hr)) { error = format("z-buffer 0x%08lx", hr); return false; }
    hr = c.target->AddAttachedSurface(c.depth.get());
    if (FAILED(hr)) { error = format("AddAttachedSurface 0x%08lx", hr); return false; }

    hr = c.d3d->CreateDevice(IID_IDirect3DTnLHalDevice, c.target.get(), c.device.put());
    if (FAILED(hr))
      hr = c.d3d->CreateDevice(IID_IDirect3DHALDevice, c.target.get(), c.device.put());
    if (FAILED(hr)) { error = format("CreateDevice 0x%08lx", hr); return false; }
    D3DVIEWPORT7 vp = { 0, 0, Context::size, Context::size, 0.0f, 1.0f };
    c.device->SetViewport(&vp);
    return true;
  }

  bool readPixel(Context& c, DWORD x, DWORD y, DWORD& pixel, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    HRESULT hr = c.target->Lock(nullptr, &desc, DDLOCK_WAIT | DDLOCK_READONLY, nullptr);
    if (FAILED(hr)) { error = format("Lock 0x%08lx", hr); return false; }
    pixel = static_cast<const DWORD*>(desc.lpSurface)[y * (desc.lPitch / 4) + x] & 0xffffff;
    c.target->Unlock(nullptr);
    return true;
  }

  bool closeTo(DWORD a, DWORD b, int tolerance = 3) {
    for (int shift = 0; shift < 24; shift += 8) {
      const int ca = int((a >> shift) & 255), cb = int((b >> shift) & 255);
      if (std::abs(ca - cb) > tolerance)
        return false;
    }
    return true;
  }

  bool expectPixel(Context& c, DWORD x, DWORD y, DWORD expected, const char* what, std::string& error, int tolerance = 3) {
    DWORD pixel = 0;
    if (!readPixel(c, x, y, pixel, error))
      return false;
    if (!closeTo(pixel, expected, tolerance)) {
      error = format("%s: pixel (%lu,%lu) 0x%06lx, expected 0x%06lx", what, x, y, pixel, expected);
      return false;
    }
    return true;
  }

  struct TLVertex { float x, y, z, rhw; DWORD diffuse; float u, v; };

  void quad(TLVertex* v, float x0, float y0, float x1, float y1, DWORD color, float z = 0.5f) {
    v[0] = { x0, y0, z, 1.0f, color, 0.0f, 0.0f };
    v[1] = { x1, y0, z, 1.0f, color, 1.0f, 0.0f };
    v[2] = { x0, y1, z, 1.0f, color, 0.0f, 1.0f };
    v[3] = { x1, y1, z, 1.0f, color, 1.0f, 1.0f };
  }

  const DWORD kTLFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;

  bool clearAndRead(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xffff0000, 1.0f, 0);
    if (!expectPixel(c, 5, 5, 0xff0000, "clear red", error)) return false;
    D3DRECT rect = { 16, 16, 32, 32 };
    c.device->Clear(1, &rect, D3DCLEAR_TARGET, 0xff0000ff, 1.0f, 0);
    return expectPixel(c, 20, 20, 0x0000ff, "partial clear inside", error)
        && expectPixel(c, 40, 40, 0xff0000, "partial clear outside", error);
  }

  bool transformedQuad(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetTexture(0, nullptr);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    c.device->SetRenderState(D3DRENDERSTATE_CULLMODE, D3DCULL_NONE);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
    TLVertex v[4];
    quad(v, 8.0f, 8.0f, 40.0f, 40.0f, 0xff00ff00);
    c.device->BeginScene();
    HRESULT hr = c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    if (FAILED(hr)) { error = format("DrawPrimitive 0x%08lx", hr); return false; }
    // Pixel coverage: (8,8) inside, (40,40) outside, as Direct3D 7 rasterizes.
    return expectPixel(c, 8, 8, 0x00ff00, "quad corner inside", error)
        && expectPixel(c, 39, 39, 0x00ff00, "quad last pixel", error)
        && expectPixel(c, 40, 40, 0x000000, "quad outside", error)
        && expectPixel(c, 7, 20, 0x000000, "quad left outside", error);
  }

  bool texturedQuad(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 4;
    desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
    desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0xff000000);
    Com<IDirectDrawSurface7> texture;
    HRESULT hr = c.dd->CreateSurface(&desc, texture.put(), nullptr);
    if (FAILED(hr)) { error = format("texture 0x%08lx", hr); return false; }
    DDSURFACEDESC2 locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_WRITEONLY, nullptr))) { error = "texture Lock"; return false; }
    for (DWORD y = 0; y < 4; y++)
      for (DWORD x = 0; x < 4; x++)
        static_cast<DWORD*>(locked.lpSurface)[y * (locked.lPitch / 4) + x] = x < 2 ? 0xff0000ff : 0xffffff00;
    texture->Unlock(nullptr);

    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetTexture(0, texture.get());
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    c.device->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTFG_POINT);
    c.device->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTFN_POINT);
    TLVertex v[4];
    quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0xffffffff);
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    c.device->SetTexture(0, nullptr);
    return expectPixel(c, 10, 30, 0x0000ff, "texture left half", error)
        && expectPixel(c, 50, 30, 0xffff00, "texture right half", error);
  }

  // Colour keying turned on after the texture was drawn without it: DXUP
  // uploads it again with the key from the application's copy, which in a
  // 32-bit process went after the first upload and comes back from the GPU.
  // The key's texels are dropped whatever the stages do with alpha (an
  // alpha operation taking the diffuse alpha here), as Windows' Direct3D 7
  // does. A lock reads the texels back too.
  bool lateColorKey(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 128;
    desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
    desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    // A format DXUP keeps as it is (64 KB): its copy goes after the upload.
    desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0xff000000);
    Com<IDirectDrawSurface7> texture;
    HRESULT hr = c.dd->CreateSurface(&desc, texture.put(), nullptr);
    if (FAILED(hr)) { error = format("texture 0x%08lx", hr); return false; }
    DDSURFACEDESC2 locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_WRITEONLY, nullptr))) { error = "texture Lock"; return false; }
    for (DWORD y = 0; y < 128; y++)
      for (DWORD x = 0; x < 128; x++)
        reinterpret_cast<DWORD*>(static_cast<BYTE*>(locked.lpSurface) + y * locked.lPitch)[x] = x < 64 ? 0xff0000ffu : 0xffff00ffu;
    texture->Unlock(nullptr);
    DDCOLORKEY key = { 0xffff00ffu, 0xffff00ffu };   // the whole texel, alpha too (Windows compares it)
    if (FAILED(texture->SetColorKey(DDCKEY_SRCBLT, &key))) { error = "SetColorKey"; return false; }

    c.device->SetTexture(0, texture.get());
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);   // as transformed_quad left them
    c.device->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTFG_POINT);
    c.device->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTFN_POINT);
    TLVertex v[4];
    quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0xffffffff);
    for (int pass = 0; pass < 2; pass++) {
      c.device->SetRenderState(D3DRENDERSTATE_COLORKEYENABLE, pass == 1);
      c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xffff0000, 1.0f, 0);
      c.device->BeginScene();
      c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
      c.device->EndScene();
      if (pass == 0 && !expectPixel(c, 50, 30, 0xff00ff, "without keying", error))
        return false;
    }
    c.device->SetRenderState(D3DRENDERSTATE_COLORKEYENABLE, FALSE);
    c.device->SetTexture(0, nullptr);
    if (!expectPixel(c, 10, 30, 0x0000ff, "left half", error) || !expectPixel(c, 50, 30, 0xff0000, "keyed half", error))
      return false;
    locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) { error = "texture Lock again"; return false; }
    const DWORD left = reinterpret_cast<DWORD*>(static_cast<BYTE*>(locked.lpSurface) + 100 * locked.lPitch)[10];
    const DWORD right = reinterpret_cast<DWORD*>(static_cast<BYTE*>(locked.lpSurface) + 100 * locked.lPitch)[100];
    texture->Unlock(nullptr);
    if (left != 0xff0000ffu || right != 0xffff00ffu) {
      error = format("locked again: texels 0x%08lx 0x%08lx", left, right);
      return false;
    }
    return true;
  }

  bool alphaBlend(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff0000ff, 1.0f, 0);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    c.device->SetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_SRCBLEND, D3DBLEND_SRCALPHA);
    c.device->SetRenderState(D3DRENDERSTATE_DESTBLEND, D3DBLEND_INVSRCALPHA);
    TLVertex v[4];
    quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0x80ff0000);
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    c.device->SetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, FALSE);
    return expectPixel(c, 32, 32, 0x80007f, "alpha blend", error, 4);
  }

  bool depthTest(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetRenderState(D3DRENDERSTATE_ZENABLE, D3DZB_TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_ZWRITEENABLE, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_ZFUNC, D3DCMP_LESSEQUAL);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    TLVertex front[4], back[4];
    quad(front, 0.0f, 0.0f, 64.0f, 64.0f, 0xff00ff00, 0.2f);
    quad(back, 0.0f, 0.0f, 64.0f, 64.0f, 0xffff0000, 0.6f);
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, front, 4, 0);
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, back, 4, 0);
    c.device->EndScene();
    return expectPixel(c, 32, 32, 0x00ff00, "depth test keeps the front", error);
  }

  bool transformAndLight(Context& c, std::string& error) {
    struct Vertex { float x, y, z, nx, ny, nz; };
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    c.device->SetTransform(D3DTRANSFORMSTATE_WORLD, &identity);
    c.device->SetTransform(D3DTRANSFORMSTATE_VIEW, &identity);
    c.device->SetTransform(D3DTRANSFORMSTATE_PROJECTION, &identity);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_AMBIENT, 0);
    D3DMATERIAL7 material = {};
    material.diffuse.r = 1.0f; material.diffuse.g = 0.5f; material.diffuse.b = 0.25f; material.diffuse.a = 1.0f;
    c.device->SetMaterial(&material);
    D3DLIGHT7 light = {};
    light.dltType = D3DLIGHT_DIRECTIONAL;
    light.dcvDiffuse.r = light.dcvDiffuse.g = light.dcvDiffuse.b = 1.0f;
    light.dvDirection.x = 0.0f; light.dvDirection.y = 0.0f; light.dvDirection.z = 1.0f;
    c.device->SetLight(0, &light);
    c.device->LightEnable(0, TRUE);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    const Vertex v[4] = { { -1, -1, 0.5f, 0, 0, -1 }, { -1, 1, 0.5f, 0, 0, -1 }, { 1, -1, 0.5f, 0, 0, -1 }, { 1, 1, 0.5f, 0, 0, -1 } };
    c.device->BeginScene();
    HRESULT hr = c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, D3DFVF_XYZ | D3DFVF_NORMAL, const_cast<Vertex*>(v), 4, 0);
    c.device->EndScene();
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    c.device->LightEnable(0, FALSE);
    if (FAILED(hr)) { error = format("DrawPrimitive 0x%08lx", hr); return false; }
    return expectPixel(c, 32, 32, 0xff7f3f, "directional light on the material", error, 4);
  }

  // Light changes the device compares: the same light again, a disabled
  // light set and changed, enabled, changed while enabled, and a spot light
  // whose cone narrows (its cosines).
  bool lightUpdates(Context& c, std::string& error) {
    struct Vertex { float x, y, z, nx, ny, nz; };
    D3DMATRIX identity = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    c.device->SetTransform(D3DTRANSFORMSTATE_WORLD, &identity);
    c.device->SetTransform(D3DTRANSFORMSTATE_VIEW, &identity);
    c.device->SetTransform(D3DTRANSFORMSTATE_PROJECTION, &identity);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_AMBIENT, 0);
    D3DMATERIAL7 material = {};
    material.diffuse.r = 1.0f; material.diffuse.g = 0.5f; material.diffuse.b = 0.25f; material.diffuse.a = 1.0f;
    c.device->SetMaterial(&material);
    auto directional = [](float r, float g, float b) {
      D3DLIGHT7 light = {};
      light.dltType = D3DLIGHT_DIRECTIONAL;
      light.dcvDiffuse.r = r; light.dcvDiffuse.g = g; light.dcvDiffuse.b = b;
      light.dvDirection.z = 1.0f;
      return light;
    };
    D3DLIGHT7 dim = directional(0.5f, 0.5f, 0.5f);
    c.device->SetLight(0, &dim);
    c.device->LightEnable(0, TRUE);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    // A small quad: its corners inside the spot light's inner cone below.
    const Vertex v[4] = { { -0.1f, -0.1f, 0.5f, 0, 0, -1 }, { -0.1f, 0.1f, 0.5f, 0, 0, -1 }, { 0.1f, -0.1f, 0.5f, 0, 0, -1 },
                          { 0.1f, 0.1f, 0.5f, 0, 0, -1 } };
    auto draw = [&](DWORD expected, const char* what) {
      c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
      c.device->BeginScene();
      const HRESULT hr = c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, D3DFVF_XYZ | D3DFVF_NORMAL, const_cast<Vertex*>(v), 4, 0);
      c.device->EndScene();
      if (FAILED(hr)) {
        error = format("DrawPrimitive 0x%08lx", hr);
        return false;
      }
      return expectPixel(c, 32, 32, expected, what, error, 4);
    };
    bool ok = draw(0x7f3f1f, "one light");
    c.device->SetLight(0, &dim);
    c.device->SetMaterial(&material);
    c.device->SetTransform(D3DTRANSFORMSTATE_VIEW, &identity);
    ok = ok && draw(0x7f3f1f, "the same light, material and view again");
    D3DLIGHT7 green = directional(0.0f, 1.0f, 0.0f);
    c.device->SetLight(1, &green);
    ok = ok && draw(0x7f3f1f, "a second light not enabled");
    c.device->LightEnable(1, TRUE);
    ok = ok && draw(0x7fbf1f, "the second light enabled");
    D3DLIGHT7 blue = directional(0.0f, 0.0f, 1.0f);
    c.device->SetLight(1, &blue);
    ok = ok && draw(0x7f3f5f, "the second light changed while enabled");
    c.device->LightEnable(1, FALSE);
    c.device->SetLight(1, &green);
    ok = ok && draw(0x7f3f1f, "the second light disabled and changed");
    D3DLIGHT7 spot = {};
    spot.dltType = D3DLIGHT_SPOT;
    spot.dcvDiffuse.r = spot.dcvDiffuse.g = spot.dcvDiffuse.b = 1.0f;
    spot.dvPosition.z = -1.0f;
    spot.dvDirection.z = 1.0f;
    spot.dvRange = 10.0f;
    spot.dvFalloff = 1.0f;
    spot.dvAttenuation0 = 1.0f;
    spot.dvTheta = 0.4f;
    spot.dvPhi = 0.8f;
    c.device->SetLight(2, &spot);
    c.device->LightEnable(2, TRUE);
    ok = ok && draw(0xffbf5f, "a spot light around the quad");
    spot.dvTheta = 0.05f;
    spot.dvPhi = 0.1f;
    c.device->SetLight(2, &spot);
    ok = ok && draw(0x7f3f1f, "the spot light narrowed past the quad");
    c.device->LightEnable(2, FALSE);
    c.device->LightEnable(0, FALSE);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    return ok;
  }

  // Software transform and lighting into a vertex buffer of transformed
  // vertices, then drawn: as the transform_and_light quad, at half size.
  bool processVertices(Context& c, std::string& error) {
    struct Vertex { float x, y, z, nx, ny, nz; };
    D3DVERTEXBUFFERDESC desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwCaps = D3DVBCAPS_SYSTEMMEMORY;
    desc.dwFVF = D3DFVF_XYZ | D3DFVF_NORMAL;
    desc.dwNumVertices = 4;
    Com<IDirect3DVertexBuffer7> source, transformed;
    HRESULT hr = c.d3d->CreateVertexBuffer(&desc, source.put(), 0);
    desc.dwFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
    if (SUCCEEDED(hr)) hr = c.d3d->CreateVertexBuffer(&desc, transformed.put(), 0);
    if (FAILED(hr)) { error = format("CreateVertexBuffer 0x%08lx", hr); return false; }
    void* data = nullptr;
    if (FAILED(source->Lock(DDLOCK_WAIT, &data, nullptr))) { error = "VB Lock"; return false; }
    const Vertex v[4] = { { -1, -1, 0.5f, 0, 0, -1 }, { -1, 1, 0.5f, 0, 0, -1 }, { 1, -1, 0.5f, 0, 0, -1 }, { 1, 1, 0.5f, 0, 0, -1 } };
    std::memcpy(data, v, sizeof(v));
    source->Unlock();
    D3DMATRIX identity = {}, half = {};
    identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
    half._11 = half._22 = 0.5f;
    half._33 = half._44 = 1.0f;
    c.device->SetTransform(D3DTRANSFORMSTATE_WORLD, &half);
    c.device->SetTransform(D3DTRANSFORMSTATE_VIEW, &identity);
    c.device->SetTransform(D3DTRANSFORMSTATE_PROJECTION, &identity);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_AMBIENT, 0);
    D3DMATERIAL7 material = {};
    material.diffuse.r = 1.0f; material.diffuse.g = 0.5f; material.diffuse.b = 0.25f; material.diffuse.a = 1.0f;
    c.device->SetMaterial(&material);
    D3DLIGHT7 light = {};
    light.dltType = D3DLIGHT_DIRECTIONAL;
    light.dcvDiffuse.r = light.dcvDiffuse.g = light.dcvDiffuse.b = 1.0f;
    light.dvDirection.z = 1.0f;
    c.device->SetLight(0, &light);
    c.device->LightEnable(0, TRUE);
    hr = transformed->ProcessVertices(D3DVOP_TRANSFORM | D3DVOP_LIGHT, 0, 4, source.get(), 0, c.device.get(), 0);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    c.device->LightEnable(0, FALSE);
    c.device->SetTransform(D3DTRANSFORMSTATE_WORLD, &identity);
    if (FAILED(hr)) { error = format("ProcessVertices 0x%08lx", hr); return false; }
    D3DVIEWPORT7 viewport = {};
    c.device->GetViewport(&viewport);
    struct TL { float x, y, z, rhw; DWORD diffuse; };
    if (FAILED(transformed->Lock(DDLOCK_WAIT | DDLOCK_READONLY, &data, nullptr))) { error = "VB Lock"; return false; }
    const TL first = static_cast<const TL*>(data)[0];
    transformed->Unlock();
    const float expectedX = float(viewport.dwX) + 0.25f * float(viewport.dwWidth);
    const float expectedY = float(viewport.dwY) + 0.75f * float(viewport.dwHeight);
    if (std::fabs(first.x - expectedX) > 0.01f || std::fabs(first.y - expectedY) > 0.01f || std::fabs(first.rhw - 1.0f) > 1e-5f
     || !closeTo(first.diffuse & 0xffffff, 0xff8040, 1)) {
      error = format("vertex 0: %.2f %.2f %.3f %.3f 0x%08lx, expected %.2f %.2f, 0xffff8040", first.x, first.y, first.z, first.rhw,
        first.diffuse, expectedX, expectedY);
      return false;
    }
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    c.device->BeginScene();
    hr = c.device->DrawPrimitiveVB(D3DPT_TRIANGLESTRIP, transformed.get(), 0, 4, 0);
    c.device->EndScene();
    if (FAILED(hr)) { error = format("DrawPrimitiveVB 0x%08lx", hr); return false; }
    const DWORD cx = viewport.dwX + viewport.dwWidth / 2, cy = viewport.dwY + viewport.dwHeight / 2;
    return expectPixel(c, cx, cy, 0xff7f3f, "lit by ProcessVertices", error, 4)
        && expectPixel(c, viewport.dwX + 2, viewport.dwY + 2, 0x000000, "outside the half-size quad", error);
  }

  bool vertexBufferFan(Context& c, std::string& error) {
    D3DVERTEXBUFFERDESC desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwCaps = D3DVBCAPS_WRITEONLY;
    desc.dwFVF = kTLFvf;
    desc.dwNumVertices = 4;
    Com<IDirect3DVertexBuffer7> vb;
    HRESULT hr = c.d3d->CreateVertexBuffer(&desc, vb.put(), 0);
    if (FAILED(hr)) { error = format("CreateVertexBuffer 0x%08lx", hr); return false; }
    void* data = nullptr;
    if (FAILED(vb->Lock(DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_DISCARDCONTENTS, &data, nullptr))) { error = "VB Lock"; return false; }
    auto* v = static_cast<TLVertex*>(data);
    v[0] = { 0.0f, 0.0f, 0.5f, 1.0f, 0xffffff00, 0, 0 };
    v[1] = { 64.0f, 0.0f, 0.5f, 1.0f, 0xffffff00, 0, 0 };
    v[2] = { 64.0f, 64.0f, 0.5f, 1.0f, 0xffffff00, 0, 0 };
    v[3] = { 0.0f, 64.0f, 0.5f, 1.0f, 0xffffff00, 0, 0 };
    vb->Unlock();
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->BeginScene();
    hr = c.device->DrawPrimitiveVB(D3DPT_TRIANGLEFAN, vb.get(), 0, 4, 0);
    c.device->EndScene();
    if (FAILED(hr)) { error = format("DrawPrimitiveVB 0x%08lx", hr); return false; }
    return expectPixel(c, 10, 50, 0xffff00, "fan from a vertex buffer", error)
        && expectPixel(c, 50, 10, 0xffff00, "fan from a vertex buffer, second triangle", error);
  }

  bool fogTable(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetRenderState(D3DRENDERSTATE_FOGENABLE, TRUE);
    c.device->SetRenderState(D3DRENDERSTATE_FOGCOLOR, 0xff0000ff);
    c.device->SetRenderState(D3DRENDERSTATE_FOGTABLEMODE, D3DFOG_LINEAR);
    float start = 0.0f, end = 1.0f;
    c.device->SetRenderState(D3DRENDERSTATE_FOGSTART, *reinterpret_cast<DWORD*>(&start));
    c.device->SetRenderState(D3DRENDERSTATE_FOGEND, *reinterpret_cast<DWORD*>(&end));
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    TLVertex v[4];
    quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0xffff0000, 0.5f);
    for (auto& vertex : v) vertex.rhw = 2.0f;   // w = 0.5: half fogged
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    c.device->SetRenderState(D3DRENDERSTATE_FOGENABLE, FALSE);
    return expectPixel(c, 32, 32, 0x7f0080, "linear table fog at half depth", error, 6);
  }

  bool bltAndFill(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 16;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
    desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
    Com<IDirectDrawSurface7> source;
    if (FAILED(c.dd->CreateSurface(&desc, source.put(), nullptr))) { error = "system memory surface"; return false; }
    DDBLTFX fx = {};
    fx.dwSize = sizeof(fx);
    fx.dwFillColor = 0x00ff00ff;
    if (FAILED(source->Blt(nullptr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx))) { error = "color fill"; return false; }
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
    RECT dst = { 24, 24, 40, 40 };
    if (FAILED(c.target->Blt(&dst, source.get(), nullptr, DDBLT_WAIT, nullptr))) { error = "Blt"; return false; }
    return expectPixel(c, 30, 30, 0xff00ff, "Blt from system memory", error)
        && expectPixel(c, 10, 10, 0x000000, "Blt leaves the rest", error);
  }

  bool dxtTexture(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 8;
    desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
    desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
    desc.ddpfPixelFormat.dwFourCC = MAKEFOURCC('D', 'X', 'T', '1');
    Com<IDirectDrawSurface7> texture;
    HRESULT hr = c.dd->CreateSurface(&desc, texture.put(), nullptr);
    if (FAILED(hr)) { error = format("DXT1 texture 0x%08lx", hr); return false; }
    DDSURFACEDESC2 locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "DXT1 Lock"; return false; }
    // Every block: color 0 = pure green (565 0x07e0), all texels index 0.
    auto* bytes = static_cast<uint8_t*>(locked.lpSurface);
    for (int block = 0; block < 4; block++) {
      // Rows of blocks lie one after the other (Lock reports the linear size).
      uint8_t* b = bytes + (block / 2) * 16 + (block % 2) * 8;
      b[0] = 0xe0; b[1] = 0x07; b[2] = 0x00; b[3] = 0x00;
      b[4] = b[5] = b[6] = b[7] = 0;
    }
    texture->Unlock(nullptr);
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
    c.device->SetTexture(0, texture.get());
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    TLVertex v[4];
    quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0xffffffff);
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    c.device->SetTexture(0, nullptr);
    return expectPixel(c, 32, 32, 0x00ff00, "DXT1 texture", error);
  }

  // A source colour key on a DXT1 texture: Windows' Direct3D 7 draws it as
  // it is with colour keying on, whatever the key (as a 565 colour of its
  // blocks or as RGB). The key comes after a first draw (in a 32-bit
  // process the 32 KB copy went after the upload), and the blocks lock as
  // written.
  bool dxtColorKey(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 256;
    desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
    desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
    desc.ddpfPixelFormat.dwFourCC = MAKEFOURCC('D', 'X', 'T', '1');
    Com<IDirectDrawSurface7> texture;
    HRESULT hr = c.dd->CreateSurface(&desc, texture.put(), nullptr);
    if (FAILED(hr)) { error = format("DXT1 texture 0x%08lx", hr); return false; }
    DDSURFACEDESC2 locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "DXT1 Lock"; return false; }
    // Left half magenta (565 0xf81f), right half magenta and blue texels
    // alternating (4-colour blocks, indices 0 and 1).
    auto block = [&](uint32_t bx, uint32_t by) { return static_cast<uint8_t*>(locked.lpSurface) + (by * 64 + bx) * 8; };
    for (uint32_t by = 0; by < 64; by++)
      for (uint32_t bx = 0; bx < 64; bx++) {
        uint8_t* b = block(bx, by);
        const uint8_t right = bx >= 32;
        const uint8_t texels[8] = { 0x1f, 0xf8, uint8_t(right ? 0x1f : 0), 0, uint8_t(right ? 0x44 : 0),
                                    uint8_t(right ? 0x44 : 0), uint8_t(right ? 0x44 : 0), uint8_t(right ? 0x44 : 0) };
        std::memcpy(b, texels, 8);
      }
    texture->Unlock(nullptr);
    c.device->SetTexture(0, texture.get());
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    c.device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_MAGFILTER, D3DTFG_POINT);
    c.device->SetTextureStageState(0, D3DTSS_MINFILTER, D3DTFN_POINT);
    const DWORD keys[3] = { 0, 0xf81f, 0xff00ff };
    for (int k = 0; k < 3; k++) {
      DDCOLORKEY key = { keys[k], keys[k] };
      if (k && FAILED(texture->SetColorKey(DDCKEY_SRCBLT, &key))) { error = "SetColorKey"; return false; }
      c.device->SetRenderState(D3DRENDERSTATE_COLORKEYENABLE, k != 0);
      c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff404040, 1.0f, 0);
      // Texels 96 to 159 of each row, one per pixel (pixel 36: texel 132).
      const TLVertex v[4] = { { -0.5f, -0.5f, 0.5f, 1.0f, 0xffffffff, 0.375f, 0.0f },
                              { 63.5f, -0.5f, 0.5f, 1.0f, 0xffffffff, 0.625f, 0.0f },
                              { -0.5f, 63.5f, 0.5f, 1.0f, 0xffffffff, 0.375f, 1.0f },
                              { 63.5f, 63.5f, 0.5f, 1.0f, 0xffffffff, 0.625f, 1.0f } };
      c.device->BeginScene();
      c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, const_cast<TLVertex*>(v), 4, 0);
      c.device->EndScene();
      const std::string what = format("key 0x%06lx", keys[k]);
      if (!expectPixel(c, 10, 20, 0xff00ff, (what + " left").c_str(), error)
       || !expectPixel(c, 36, 20, 0xff00ff, (what + " right, index 0").c_str(), error)
       || !expectPixel(c, 37, 20, 0x0000ff, (what + " right, index 1").c_str(), error))
        return false;
    }
    c.device->SetRenderState(D3DRENDERSTATE_COLORKEYENABLE, FALSE);
    c.device->SetTexture(0, nullptr);
    locked = {};
    locked.dwSize = sizeof(locked);
    if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) { error = "DXT1 Lock again"; return false; }
    const uint8_t* b = block(40, 20);
    const bool same = b[0] == 0x1f && b[1] == 0xf8 && b[2] == 0x1f && b[3] == 0 && b[4] == 0x44 && b[7] == 0x44;
    texture->Unlock(nullptr);
    if (!same) {
      error = format("locked again: block %02x%02x %02x%02x %02x", b[0], b[1], b[2], b[3], b[4]);
      return false;
    }
    return true;
  }

  // State blocks of each type hold the states Windows' Direct3D 7 puts in
  // them: pixel blocks the blend states and all stage states, vertex blocks
  // the lighting states, TEXCOORDINDEX, TEXTURETRANSFORMFLAGS and whether
  // lights are enabled (not the lights), ALL blocks the lights that exist
  // (captured again by CaptureStateBlock; lights made later stay out).
  // Unset lights do not exist; enabled ones read 128.
  bool stateBlockTypes(Context& c, std::string& error) {
    IDirect3DDevice7* d = c.device.get();
    struct Probe { D3DRENDERSTATETYPE state; DWORD captured, changed; bool pixel, vertex; };
    const Probe probes[] = {
      { D3DRENDERSTATE_ALPHABLENDENABLE, 1, 0, true, false }, { D3DRENDERSTATE_ZBIAS, 1, 0, true, false },
      { D3DRENDERSTATE_LIGHTING, 1, 0, false, true }, { D3DRENDERSTATE_CULLMODE, D3DCULL_CW, D3DCULL_CCW, false, true },
      { D3DRENDERSTATE_FOGSTART, 1, 0, true, true }, { D3DRENDERSTATE_COLORKEYENABLE, 1, 0, true, false },
    };
    for (D3DSTATEBLOCKTYPE type : { D3DSBT_PIXELSTATE, D3DSBT_VERTEXSTATE, D3DSBT_ALL }) {
      for (const Probe& p : probes) {
        DWORD old = 0, value = 0, block = 0;
        d->GetRenderState(p.state, &old);
        d->SetRenderState(p.state, p.captured);
        if (FAILED(d->CreateStateBlock(type, &block))) { error = "CreateStateBlock"; return false; }
        d->SetRenderState(p.state, p.changed);
        d->ApplyStateBlock(block);
        d->DeleteStateBlock(block);
        d->GetRenderState(p.state, &value);
        d->SetRenderState(p.state, old);
        const bool expected = type == D3DSBT_ALL || (type == D3DSBT_PIXELSTATE ? p.pixel : p.vertex);
        if ((value == p.captured) != expected) {
          error = format("type %d: render state %d %s", int(type), int(p.state), expected ? "not captured" : "captured");
          return false;
        }
      }
      for (D3DTEXTURESTAGESTATETYPE t : { D3DTSS_COLOROP, D3DTSS_TEXCOORDINDEX }) {
        DWORD value = 0, block = 0;
        d->SetTextureStageState(1, t, 1);
        d->CreateStateBlock(type, &block);
        d->SetTextureStageState(1, t, 2);
        d->ApplyStateBlock(block);
        d->DeleteStateBlock(block);
        d->GetTextureStageState(1, t, &value);
        const bool expected = type != D3DSBT_VERTEXSTATE || t == D3DTSS_TEXCOORDINDEX;
        if ((value == 1) != expected) {
          error = format("type %d: stage state %d %s", int(type), int(t), expected ? "not captured" : "captured");
          return false;
        }
      }
    }
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
    D3DLIGHT7 light = {}, got = {};
    BOOL enabled = 5;
    if (d->GetLight(6, &got) != DDERR_INVALIDPARAMS || d->GetLightEnable(6, &enabled) != DDERR_INVALIDPARAMS) {
      error = "an unset light exists";
      return false;
    }
    light.dltType = D3DLIGHT_DIRECTIONAL;
    light.dvDirection.z = 1.0f;
    for (D3DSTATEBLOCKTYPE type : { D3DSBT_ALL, D3DSBT_VERTEXSTATE, D3DSBT_PIXELSTATE }) {
      light.dcvDiffuse.r = 0.25f;
      d->SetLight(4, &light);
      d->LightEnable(4, FALSE);
      DWORD block = 0;
      d->CreateStateBlock(type, &block);
      light.dcvDiffuse.r = 0.5f;
      d->SetLight(4, &light);
      d->LightEnable(4, TRUE);
      d->SetLight(10 + type, &light);   // made after the block
      d->CaptureStateBlock(block);
      light.dcvDiffuse.r = 0.75f;
      d->SetLight(4, &light);
      d->LightEnable(4, FALSE);
      d->SetLight(10 + type, &light);
      d->ApplyStateBlock(block);
      d->DeleteStateBlock(block);
      D3DLIGHT7 later = {};
      d->GetLight(4, &got);
      d->GetLight(10 + type, &later);
      d->GetLightEnable(4, &enabled);
      const float expectedLight = type == D3DSBT_ALL ? 0.5f : 0.75f;
      const BOOL expectedEnable = type == D3DSBT_PIXELSTATE ? FALSE : 128;
      if (got.dcvDiffuse.r != expectedLight || enabled != expectedEnable || later.dcvDiffuse.r != 0.75f) {
        error = format("type %d: light %.2f enabled %d, light made later %.2f", int(type), got.dcvDiffuse.r, enabled,
          later.dcvDiffuse.r);
        return false;
      }
    }
    d->LightEnable(4, FALSE);
    return true;
  }

  // Direct3D 7 keeps the viewport when the render target changes.
  bool renderTargetViewport(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    desc.dwWidth = desc.dwHeight = 32;
    desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE | DDSCAPS_VIDEOMEMORY;
    desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
    Com<IDirectDrawSurface7> other;
    if (FAILED(c.dd->CreateSurface(&desc, other.put(), nullptr))) { error = "second target"; return false; }
    D3DVIEWPORT7 narrow = { 2, 3, 20, 10, 0.0f, 1.0f }, vp = {};
    c.device->SetViewport(&narrow);
    HRESULT hr = c.device->SetRenderTarget(other.get(), 0);
    c.device->GetViewport(&vp);
    c.device->SetRenderTarget(c.target.get(), 0);
    D3DVIEWPORT7 full = { 0, 0, Context::size, Context::size, 0.0f, 1.0f };
    c.device->SetViewport(&full);
    if (FAILED(hr) || vp.dwX != 2 || vp.dwY != 3 || vp.dwWidth != 20 || vp.dwHeight != 10) {
      error = format("SetRenderTarget 0x%08lx, viewport %lu %lu %lu %lu", hr, vp.dwX, vp.dwY, vp.dwWidth, vp.dwHeight);
      return false;
    }
    return true;
  }

  // DXT1 mip levels: descriptions and locks report each level's linear
  // size (not a pitch), with the flags of the description.
  bool dxtMipLevels(Context& c, std::string& error) {
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);
    desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT;
    desc.dwWidth = desc.dwHeight = 16;
    desc.dwMipMapCount = 3;
    desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE | DDSCAPS_MIPMAP | DDSCAPS_COMPLEX;
    desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    desc.ddpfPixelFormat.dwFlags = DDPF_FOURCC;
    desc.ddpfPixelFormat.dwFourCC = MAKEFOURCC('D', 'X', 'T', '1');
    Com<IDirectDrawSurface7> texture;
    if (FAILED(c.dd->CreateSurface(&desc, texture.put(), nullptr))) { error = "DXT1 mipmap"; return false; }
    IDirectDrawSurface7* level = texture.get();
    level->AddRef();
    for (DWORD i = 0, size = 128; level; i++, size /= 4) {
      DDSURFACEDESC2 got = {}, locked = {};
      got.dwSize = locked.dwSize = sizeof(DDSURFACEDESC2);
      level->GetSurfaceDesc(&got);
      const HRESULT hr = level->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr);
      if (SUCCEEDED(hr)) level->Unlock(nullptr);
      DDSCAPS2 caps = {};
      caps.dwCaps = DDSCAPS_MIPMAP;
      IDirectDrawSurface7* next = nullptr;
      level->GetAttachedSurface(&caps, &next);
      level->Release();
      level = next;
      if (FAILED(hr) || got.dwLinearSize != size || !(got.dwFlags & DDSD_LINEARSIZE) || (got.dwFlags & DDSD_PITCH)
       || locked.dwLinearSize != size || (locked.dwFlags & DDSD_PITCH) || !locked.lpSurface) {
        error = format("level %lu: description flags 0x%lx size %lu, lock 0x%08lx flags 0x%lx size %lu", i, got.dwFlags,
          got.dwLinearSize, hr, locked.dwFlags, locked.dwLinearSize);
        if (level) level->Release();
        return false;
      }
    }
    return true;
  }

  // Flat shading: a triangle has its first vertex's color, one of a fan its
  // second's.
  bool flatShading(Context& c, std::string& error) {
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetTexture(0, nullptr);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    c.device->SetRenderState(D3DRENDERSTATE_CULLMODE, D3DCULL_NONE);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    c.device->SetRenderState(D3DRENDERSTATE_SHADEMODE, D3DSHADE_FLAT);
    const DWORD colors[4] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
    TLVertex strip[4], fan[4];
    quad(strip, 0.0f, 0.0f, 20.0f, 20.0f, 0);
    quad(fan, 30.0f, 0.0f, 50.0f, 20.0f, 0);
    std::swap(fan[2], fan[3]);   // around the quad
    for (int i = 0; i < 4; i++) {
      strip[i].diffuse = colors[i];
      fan[i].diffuse = colors[i];
    }
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, strip, 4, 0);
    c.device->DrawPrimitive(D3DPT_TRIANGLEFAN, kTLFvf, fan, 4, 0);
    c.device->EndScene();
    c.device->SetRenderState(D3DRENDERSTATE_SHADEMODE, D3DSHADE_GOURAUD);
    return expectPixel(c, 4, 4, 0xff0000, "strip, first triangle", error)
        && expectPixel(c, 16, 16, 0x00ff00, "strip, second triangle", error)
        && expectPixel(c, 44, 4, 0x00ff00, "fan, first triangle", error)
        && expectPixel(c, 34, 16, 0x0000ff, "fan, second triangle", error);
  }

  // The calls games time their frames with: the end of a vertical blank
  // comes once a refresh, and both states and the lines between are seen.
  bool verticalBlank(Context& c, std::string& error) {
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    DWORD hz = 0;
    c.dd->GetMonitorFrequency(&hz);
    if (hz < 20 || hz > 1000)
      hz = 60;
    c.dd->WaitForVerticalBlank(DDWAITVB_BLOCKEND, nullptr);
    QueryPerformanceCounter(&start);
    for (int i = 0; i < 12; i++) {
      const HRESULT hr = c.dd->WaitForVerticalBlank(DDWAITVB_BLOCKEND, nullptr);
      if (FAILED(hr)) { error = format("WaitForVerticalBlank 0x%08lx", hr); return false; }
    }
    QueryPerformanceCounter(&end);
    const double refreshes = double(end.QuadPart - start.QuadPart) / double(frequency.QuadPart) * hz;
    // (More when the test waits for a processor.)
    if (refreshes < 10.0) { error = format("12 waits took %.1f refreshes", refreshes); return false; }
    bool inside = false, outside = false;
    DWORD lines = 0;
    for (int i = 0; i < 2000000 && !(inside && outside && lines > 100); i++) {
      BOOL blank = FALSE;
      DWORD line = 77;
      if (FAILED(c.dd->GetVerticalBlankStatus(&blank))) { error = "GetVerticalBlankStatus"; return false; }
      (blank ? inside : outside) = true;
      const HRESULT hr = c.dd->GetScanLine(&line);
      if (hr == DD_OK)
        lines = (std::max)(lines, line);
      else if (hr != DDERR_VERTICALBLANKINPROGRESS || line) { error = format("GetScanLine 0x%08lx, line %lu", hr, line); return false; }
    }
    if (!inside || !outside || lines <= 100) { error = format("within %d, outside %d, lines to %lu", inside, outside, lines); return false; }
    const HRESULT event = c.dd->WaitForVerticalBlank(DDWAITVB_BLOCKBEGINEVENT, nullptr);
    if (event != DDERR_UNSUPPORTED) { error = format("the event wait 0x%08lx", event); return false; }
    return true;
  }

  // IDirectDrawSurface7::SetLOD: the most detailed level a managed texture
  // is drawn with, others refuse it.
  bool textureLod(Context& c, std::string& error) {
    const DWORD colors[4] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
    c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
    c.device->SetRenderState(D3DRENDERSTATE_CULLMODE, D3DCULL_NONE);
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTFP_POINT);
    for (const bool managed : { true, false }) {
      DDSURFACEDESC2 desc = {};
      desc.dwSize = sizeof(desc);
      desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT;
      desc.dwWidth = desc.dwHeight = 8;
      desc.dwMipMapCount = 4;
      desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE | DDSCAPS_MIPMAP | DDSCAPS_COMPLEX | (managed ? 0u : DDSCAPS_VIDEOMEMORY);
      desc.ddsCaps.dwCaps2 = managed ? DDSCAPS2_TEXTUREMANAGE : 0u;
      desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0xff000000);
      Com<IDirectDrawSurface7> texture;
      if (FAILED(c.dd->CreateSurface(&desc, texture.put(), nullptr))) { error = "mipmap"; return false; }
      IDirectDrawSurface7* level = texture.get();
      level->AddRef();
      for (DWORD i = 0; level; i++) {
        DDSURFACEDESC2 locked = {};
        locked.dwSize = sizeof(locked);
        if (FAILED(level->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "Lock"; level->Release(); return false; }
        for (DWORD y = 0; y < 8u >> i; y++)
          for (DWORD x = 0; x < 8u >> i; x++)
            reinterpret_cast<DWORD*>(static_cast<BYTE*>(locked.lpSurface) + y * locked.lPitch)[x] = colors[i];
        level->Unlock(nullptr);
        DDSCAPS2 caps = {};
        caps.dwCaps = DDSCAPS_MIPMAP;
        IDirectDrawSurface7* next = nullptr;
        level->GetAttachedSurface(&caps, &next);
        level->Release();
        level = next;
      }
      c.device->SetTexture(0, texture.get());
      const DWORD lods[4] = { 0, 2, 9, 0 };
      const DWORD managedColors[4] = { 0xff0000, 0x0000ff, 0x0000ff, 0xff0000 };   // (9 is refused)
      for (int i = 0; i < 4; i++) {
        const HRESULT hr = texture->SetLOD(lods[i]);
        DWORD lod = 77;
        const HRESULT got = texture->GetLOD(&lod);
        if (std::getenv("DXUP_TEST_PRINT"))
          std::printf("managed %d SetLOD(%lu) 0x%08lx, GetLOD 0x%08lx %lu\n", managed, lods[i], hr, got, lod);
        const float x = float(i * 12), y = managed ? 0.0f : 20.0f;
        TLVertex v[4];
        quad(v, x, y, x + 8.0f, y + 8.0f, 0xffffffff);
        c.device->BeginScene();
        c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
        c.device->EndScene();
        if (!expectPixel(c, int(x) + 4, int(y) + 4, managed ? managedColors[i] : colors[0] & 0xffffff,
              managed ? "managed texture" : "video memory texture", error)) {
          error += format(" after SetLOD(%lu)", lods[i]);
          c.device->SetTexture(0, nullptr);
          return false;
        }
      }
      c.device->SetTexture(0, nullptr);
    }
    c.device->SetTextureStageState(0, D3DTSS_MIPFILTER, D3DTFP_NONE);
    return true;
  }

  // GetDC of surfaces with alpha: what GDI draws gets alpha 0 (the DC
  // draws into the surface), untouched texels keep theirs.
  bool getDcAlpha(Context& c, std::string& error) {
    struct Case { DWORD bits, r, g, b, a, texel, drawn; };
    const Case cases[] = { { 32, 0xff0000, 0xff00, 0xff, 0xff000000u, 0x5500ff00u, 0x00ff0000u },
                           { 16, 0x7c00, 0x3e0, 0x1f, 0x8000, 0x83e0, 0x7c00 } };
    for (const Case& k : cases) {
      DDSURFACEDESC2 desc = {};
      desc.dwSize = sizeof(desc);
      desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
      desc.dwWidth = desc.dwHeight = 8;
      desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE | DDSCAPS_SYSTEMMEMORY;
      desc.ddpfPixelFormat = rgbFormat(k.bits, k.r, k.g, k.b, k.a);
      Com<IDirectDrawSurface7> surface;
      if (FAILED(c.dd->CreateSurface(&desc, surface.put(), nullptr))) { error = "surface"; return false; }
      const DWORD bytes = k.bits / 8;
      DDSURFACEDESC2 locked = {};
      locked.dwSize = sizeof(locked);
      if (FAILED(surface->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "Lock"; return false; }
      for (DWORD y = 0; y < 8; y++)
        for (DWORD x = 0; x < 8; x++)
          std::memcpy(static_cast<BYTE*>(locked.lpSurface) + y * locked.lPitch + x * bytes, &k.texel, bytes);
      surface->Unlock(nullptr);
      HDC dc = nullptr;
      if (FAILED(surface->GetDC(&dc))) { error = "GetDC"; return false; }
      const RECT r = { 0, 0, 4, 4 };
      HBRUSH brush = CreateSolidBrush(RGB(255, 0, 0));
      FillRect(dc, &r, brush);
      DeleteObject(brush);
      surface->ReleaseDC(dc);
      locked = {};
      locked.dwSize = sizeof(locked);
      if (FAILED(surface->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) { error = "Lock again"; return false; }
      DWORD drawn = 0, kept = 0;
      std::memcpy(&drawn, static_cast<BYTE*>(locked.lpSurface) + locked.lPitch + bytes, bytes);
      std::memcpy(&kept, static_cast<BYTE*>(locked.lpSurface) + 6 * locked.lPitch + 6 * bytes, bytes);
      surface->Unlock(nullptr);
      if (drawn != k.drawn || kept != k.texel) {
        error = format("%lu bits: drawn 0x%08lx, untouched 0x%08lx", k.bits, drawn, kept);
        return false;
      }
    }
    return true;
  }

  // What 2D games do with surfaces, against a model of it: blits between
  // video, target and system memory and within one surface (scrolling, also
  // with overlap), with a color key, fills, locks of a part, GDI, and
  // writes through the pointer of a lock long over. (Windows' DirectDraw
  // on Windows 11 loses some of it unless each step is looked at.)
  bool runningOnDxup();
  bool surfaceCopies(Context& c, std::string& error) {
    if (!runningOnDxup())
      return true;
    constexpr int kSize = 96;
    const DWORD kCaps[4] = { DDSCAPS_OFFSCREENPLAIN | DDSCAPS_VIDEOMEMORY, DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE | DDSCAPS_VIDEOMEMORY,
                             DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY, DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY };
    const char* const kNames[4] = { "video", "target", "system", "system 2" };
    for (const DWORD bits : { DWORD(32), DWORD(16) }) {
      const DWORD bytes = bits / 8, mask = bits == 32 ? 0xffffffu : 0xffffu, key = 0x0155;
      Com<IDirectDrawSurface7> surfaces[4];
      std::vector<DWORD> model[4];
      uint8_t* memory[4] = {};
      LONG pitches[4] = {};
      auto access = [&](int s, bool write) {
        DDSURFACEDESC2 l = {};
        l.dwSize = sizeof(l);
        if (FAILED(surfaces[s]->Lock(nullptr, &l, DDLOCK_WAIT | (write ? 0 : DDLOCK_READONLY), nullptr)))
          return false;
        memory[s] = static_cast<uint8_t*>(l.lpSurface);
        pitches[s] = l.lPitch;
        for (int y = 0; y < kSize; y++)
          for (int x = 0; x < kSize; x++) {
            uint8_t* texel = memory[s] + y * l.lPitch + x * int(bytes);
            DWORD& m = model[s][size_t(y) * kSize + x];
            if (write) {
              std::memcpy(texel, &m, bytes);
              continue;
            }
            DWORD v = 0;
            std::memcpy(&v, texel, bytes);
            if ((v & mask) != m && error.empty())
              error = format("%s, %lu bits, at %d,%d: 0x%06lx instead of 0x%06lx", kNames[s], bits, x, y, v & mask, m);
          }
        surfaces[s]->Unlock(nullptr);
        return true;
      };
      uint32_t random = 12345;
      auto next = [&](int below) { random = random * 1664525u + 1013904223u; return int((random >> 12) % uint32_t(below)); };
      for (int s = 0; s < 4; s++) {
        DDSURFACEDESC2 desc = {};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
        desc.dwWidth = desc.dwHeight = kSize;
        desc.ddsCaps.dwCaps = kCaps[s];
        desc.ddpfPixelFormat = bits == 32 ? rgbFormat(32, 0xff0000, 0xff00, 0xff, 0) : rgbFormat(16, 0xf800, 0x7e0, 0x1f, 0);
        if (FAILED(c.dd->CreateSurface(&desc, surfaces[s].put(), nullptr))) { error = "surface"; return false; }
        for (int i = 0; i < kSize * kSize; i++)
          model[s].push_back(next(4) ? DWORD(i * 7919 + s * 104729) & mask : key);
        DDCOLORKEY ck = { key, key };
        surfaces[s]->SetColorKey(DDCKEY_SRCBLT, &ck);
        if (!access(s, true)) { error = "Lock"; return false; }
      }
      for (int step = 1; step <= 400; step++) {
        const int to = next(4), from = next(3) ? next(4) : to, w = 1 + next(kSize), h = 1 + next(kSize);
        const int dx = next(kSize - w + 1), dy = next(kSize - h + 1), sx = next(kSize - w + 1), sy = next(kSize - h + 1);
        RECT dr = { dx, dy, dx + w, dy + h }, sr = { sx, sy, sx + w, sy + h };
        const int kind = next(12);
        HRESULT hr = DD_OK;
        if (kind < 8) {
          // (AMD's driver leaves out no key of 16-bit video memory.)
          const bool keyed = next(2) && (bits == 32 || kCaps[from] & DDSCAPS_SYSTEMMEMORY) && (bits == 32 || kCaps[to] & DDSCAPS_SYSTEMMEMORY);
          hr = surfaces[to]->Blt(&dr, surfaces[from].get(), &sr, DDBLT_WAIT | (keyed ? DDBLT_KEYSRC : 0), nullptr);
          const std::vector<DWORD> source = model[from];
          for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
              const DWORD v = source[size_t(sy + y) * kSize + sx + x];
              if (!keyed || v != key)
                model[to][size_t(dy + y) * kSize + dx + x] = v;
            }
        } else if (kind < 10) {
          DDBLTFX fx = {};
          fx.dwSize = sizeof(fx);
          fx.dwFillColor = DWORD(step * 40503) & mask;
          hr = surfaces[to]->Blt(&dr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
          for (int y = dr.top; y < dr.bottom; y++)
            for (int x = dr.left; x < dr.right; x++) model[to][size_t(y) * kSize + x] = fx.dwFillColor;
        } else if (kind == 10) {
          HDC dc = nullptr;
          hr = surfaces[to]->GetDC(&dc);
          if (SUCCEEDED(hr)) {
            const HBRUSH brush = CreateSolidBrush(RGB(255, 0, 0));
            FillRect(dc, &dr, brush);
            DeleteObject(brush);
            hr = surfaces[to]->ReleaseDC(dc);
          }
          for (int y = dr.top; y < dr.bottom; y++)
            for (int x = dr.left; x < dr.right; x++) model[to][size_t(y) * kSize + x] = bits == 32 ? 0xff0000u : 0xf800u;
        } else if (kCaps[to] & DDSCAPS_SYSTEMMEMORY) {
          // The memory stays the surface's after the unlock.
          for (int x = dr.left; x < dr.right; x++) {
            DWORD& m = model[to][size_t(dy) * kSize + x];
            m = DWORD(step * 7 + x * 65537) & mask;
            std::memcpy(memory[to] + dy * pitches[to] + x * int(bytes), &m, bytes);
          }
        }
        if (FAILED(hr)) { error = format("step %d, kind %d: 0x%08lx", step, kind, hr); return false; }
        if (step % 40 == 0) {
          for (int s = 0; s < 4; s++)
            if (!access(s, false)) { error = "Lock to read"; return false; }
          if (!error.empty()) { error += format(" after step %d", step); return false; }
        }
      }
    }
    return true;
  }

  bool runningOnDxup() {
    HMODULE module = GetModuleHandleA("ddraw.dll");
    char path[MAX_PATH] = {}, exe[MAX_PATH] = {};
    GetModuleFileNameA(module, path, MAX_PATH);
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    if (char* slash = strrchr(path, '\\')) *slash = 0;
    if (char* slash = strrchr(exe, '\\')) *slash = 0;
    return _stricmp(path, exe) == 0;
  }

  // CPU cost of a Gothic-like frame: many small draws from application
  // memory with a texture and a state change between them. Reports
  // milliseconds per frame (the last frame waits for the GPU).
  int runBench(Context& c, int frames, int draws, bool transformAndLight) {
    std::vector<Com<IDirectDrawSurface7>> textures(8);
    for (auto& texture : textures) {
      DDSURFACEDESC2 desc = {};
      desc.dwSize = sizeof(desc);
      desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
      desc.dwWidth = desc.dwHeight = 64;
      desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
      desc.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
      desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0xff000000);
      if (FAILED(c.dd->CreateSurface(&desc, texture.put(), nullptr))) {
        std::printf("texture creation failed\n");
        return 1;
      }
    }
    c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    c.device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    TLVertex quadVertices[4];
    struct LitVertex { float x, y, z, nx, ny, nz, u, v; };
    LitVertex litQuad[4] = { { -1, -1, 0, 0, 0, -1, 0, 1 }, { -1, 1, 0, 0, 0, -1, 0, 0 },
                             { 1, -1, 0, 0, 0, -1, 1, 1 }, { 1, 1, 0, 0, 0, -1, 1, 0 } };
    if (transformAndLight) {
      D3DMATRIX identity = {};
      identity._11 = identity._22 = identity._33 = identity._44 = 1.0f;
      c.device->SetTransform(D3DTRANSFORMSTATE_VIEW, &identity);
      c.device->SetTransform(D3DTRANSFORMSTATE_PROJECTION, &identity);
      D3DMATERIAL7 material = {};
      material.diffuse.r = material.diffuse.g = material.diffuse.b = material.diffuse.a = 1.0f;
      c.device->SetMaterial(&material);
      D3DLIGHT7 light = {};
      light.dltType = D3DLIGHT_DIRECTIONAL;
      light.dcvDiffuse.r = light.dcvDiffuse.g = light.dcvDiffuse.b = 1.0f;
      light.dvDirection.z = 1.0f;
      c.device->SetLight(0, &light);
      c.device->LightEnable(0, TRUE);
      c.device->SetRenderState(D3DRENDERSTATE_LIGHTING, TRUE);
    }
    LARGE_INTEGER frequency, start, end;
    QueryPerformanceFrequency(&frequency);
    double best = 1e9, total = 0.0;
    for (int frame = 0; frame < frames; frame++) {
      QueryPerformanceCounter(&start);
      c.device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
      c.device->BeginScene();
      for (int i = 0; i < draws; i++) {
        c.device->SetTexture(0, textures[i % 8].get());
        c.device->SetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, (i & 1) ? TRUE : FALSE);
        if (transformAndLight) {
          // Objects: a world matrix each, lit.
          D3DMATRIX world = {};
          world._11 = world._22 = world._33 = 0.05f;
          world._44 = 1.0f;
          world._41 = float(i % 40) / 20.0f - 1.0f;
          world._42 = float((i / 40) % 40) / 20.0f - 1.0f;
          world._43 = 0.5f;
          c.device->SetTransform(D3DTRANSFORMSTATE_WORLD, &world);
          c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1, litQuad, 4, 0);
        } else {
          const float x = float(i % 60), y = float((i / 60) % 60);
          quad(quadVertices, x, y, x + 4.0f, y + 4.0f, 0xff808080u + DWORD(i & 0x7f), 0.5f);
          c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, quadVertices, 4, 0);
        }
      }
      c.device->EndScene();
      if (frame == frames - 1) {
        DDSURFACEDESC2 locked = {};
        locked.dwSize = sizeof(locked);
        if (SUCCEEDED(c.target->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr)))
          c.target->Unlock(nullptr);
      }
      QueryPerformanceCounter(&end);
      const double ms = double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
      if (frame >= 3 && frame < frames - 1) {
        best = ms < best ? ms : best;
        total += ms;
      }
    }
    std::printf("bench%s: %d draws per frame, %.3f ms per frame avg, %.3f best (%.0f ns per draw)\n",
      transformAndLight ? " (transform and light)" : "", draws, total / (frames - 4), best, best * 1e6 / draws);
    return 0;
  }

}

// DirectDraw 1 to 6 objects (Windows' ddraw.dll draws them under DXUP).
static bool directDrawV1(Context&, std::string& error) {
  IDirectDraw* dd = nullptr;
  HRESULT hr = DirectDrawCreate(nullptr, &dd, nullptr);
  if (FAILED(hr) || !dd) { error = "DirectDrawCreate failed"; return false; }
  IDirectDraw2* dd2 = nullptr;
  hr = dd->QueryInterface(IID_IDirectDraw2, reinterpret_cast<void**>(&dd2));
  DDCAPS caps = { sizeof(caps) };
  if (SUCCEEDED(hr)) hr = dd2->GetCaps(&caps, nullptr);
  if (dd2) dd2->Release();
  dd->Release();
  if (FAILED(hr)) { error = "IDirectDraw2 0x" + std::to_string(hr); return false; }
  return true;
}

// A surface of Windows' DirectDraw blitted into ours, as DirectShow's
// video streams hand them to games (16-bit, so the pixels are converted).
static bool foreignSurfaceBlt(Context& c, std::string& error) {
  // Windows refuses blits between its DirectDraw objects (E_NOTIMPL).
  if (!runningOnDxup())
    return true;
  IDirectDraw* dd = nullptr;
  if (FAILED(DirectDrawCreate(nullptr, &dd, nullptr)) || !dd) { error = "DirectDrawCreate failed"; return false; }
  Com<IDirectDraw7> dd7;
  HRESULT hr = dd->QueryInterface(IID_IDirectDraw7, reinterpret_cast<void**>(dd7.put()));
  dd->Release();
  if (FAILED(hr)) { error = "IDirectDraw7 of Windows' DirectDraw"; return false; }
  dd7->SetCooperativeLevel(nullptr, DDSCL_NORMAL);
  DDSURFACEDESC2 desc = {};
  desc.dwSize = sizeof(desc);
  desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
  desc.dwWidth = desc.dwHeight = 16;
  desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
  desc.ddpfPixelFormat = rgbFormat(16, 0xf800, 0x07e0, 0x001f, 0);
  Com<IDirectDrawSurface7> source;
  if (FAILED(hr = dd7->CreateSurface(&desc, source.put(), nullptr))) { error = format("foreign surface 0x%08lx", hr); return false; }
  DDSURFACEDESC2 locked = {};
  locked.dwSize = sizeof(locked);
  if (FAILED(source->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "foreign Lock"; return false; }
  for (DWORD y = 0; y < 16; y++)
    for (DWORD x = 0; x < 16; x++)
      reinterpret_cast<WORD*>(static_cast<uint8_t*>(locked.lpSurface) + y * locked.lPitch)[x] = 0x07ff;  // cyan
  source->Unlock(nullptr);
  c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
  RECT dst = { 24, 24, 56, 56 };
  if (FAILED(hr = c.target->Blt(&dst, source.get(), nullptr, DDBLT_WAIT, nullptr))) { error = format("Blt 0x%08lx", hr); return false; }
  return expectPixel(c, 40, 40, 0x00ffff, "Blt from a foreign surface", error)
      && expectPixel(c, 10, 10, 0x000000, "Blt leaves the rest", error);
}

// The game's DirectDraw under its DirectDraw 1 interface, as DirectShow's
// multimedia streams use it for their video samples.
static bool directDraw1Interface(Context& c, std::string& error) {
  Com<IDirectDraw> dd1;
  if (FAILED(c.dd->QueryInterface(IID_IDirectDraw, reinterpret_cast<void**>(dd1.put())))) { error = "no IDirectDraw"; return false; }
  DDSURFACEDESC desc = {};
  desc.dwSize = sizeof(desc);
  desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
  desc.dwWidth = desc.dwHeight = 16;
  desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
  desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
  Com<IDirectDrawSurface> surface;
  HRESULT hr = dd1->CreateSurface(&desc, surface.put(), nullptr);
  if (FAILED(hr)) { error = format("IDirectDraw::CreateSurface 0x%08lx", hr); return false; }
  DDSURFACEDESC locked = {};
  locked.dwSize = sizeof(locked);
  if (FAILED(surface->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "IDirectDrawSurface::Lock"; return false; }
  if (locked.dwWidth != 16 || !locked.lpSurface) { error = "Lock description"; surface->Unlock(nullptr); return false; }
  for (DWORD y = 0; y < 16; y++)
    for (DWORD x = 0; x < 16; x++)
      reinterpret_cast<DWORD*>(static_cast<uint8_t*>(locked.lpSurface) + y * locked.lPitch)[x] = 0x00ffff00;
  surface->Unlock(locked.lpSurface);
  Com<IDirectDrawSurface7> surface7;
  if (FAILED(surface->QueryInterface(IID_IDirectDrawSurface7, reinterpret_cast<void**>(surface7.put())))) { error = "IDirectDrawSurface7"; return false; }
  c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
  RECT dst = { 8, 8, 24, 24 };
  if (FAILED(c.target->Blt(&dst, surface7.get(), nullptr, DDBLT_WAIT, nullptr))) { error = "Blt"; return false; }
  if (!expectPixel(c, 16, 16, 0xffff00, "Blt of a DirectDraw 1 surface", error))
    return false;
  // Games pass the DirectDraw 1 interface where DirectDraw 7 takes a surface
  // (DirectShow's samples hand out only that one); Windows accepts it.
  c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
  if (FAILED(c.target->Blt(&dst, reinterpret_cast<IDirectDrawSurface7*>(surface.get()), nullptr, DDBLT_WAIT, nullptr))) {
    error = "Blt of the DirectDraw 1 interface";
    return false;
  }
  return expectPixel(c, 16, 16, 0xffff00, "Blt of the DirectDraw 1 interface", error);
}

// dxup.conf d3d11.msaaForce in a windowed DirectDraw game: after the primary
// surface, render targets of the window's size get forced samples (DXUP's
// swap chain comes only at the first Blt to the primary). A white triangle
// on black: partly covered edge pixels with forced multisampling, none
// without. Returns how many, or -1.
static int forcedMsaaEdgePixels() {
  WNDCLASSA wc = {};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "Dx7MsaaTest";
  RegisterClassA(&wc);
  RECT r = { 0, 0, 160, 120 };
  AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
  HWND window = CreateWindowExA(0, "Dx7MsaaTest", "dx7 msaa", WS_OVERLAPPEDWINDOW, 0, 0, r.right - r.left, r.bottom - r.top,
                                nullptr, nullptr, wc.hInstance, nullptr);
  // The game's buffers: the window's client area (Windows widens small windows).
  RECT client = {};
  GetClientRect(window, &client);
  const DWORD width = DWORD(client.right), height = DWORD(client.bottom);
  Com<IDirectDraw7> dd;
  Com<IDirect3D7> d3d;
  Com<IDirectDrawSurface7> primary, target, depth;
  Com<IDirect3DDevice7> device;
  if (FAILED(DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(dd.put()), IID_IDirectDraw7, nullptr))
   || FAILED(dd->SetCooperativeLevel(window, DDSCL_NORMAL))
   || FAILED(dd->QueryInterface(IID_IDirect3D7, reinterpret_cast<void**>(d3d.put()))))
    return -1;
  DDSURFACEDESC2 pd = {};
  pd.dwSize = sizeof(pd);
  pd.dwFlags = DDSD_CAPS;
  pd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
  DDSURFACEDESC2 desc = {};
  desc.dwSize = sizeof(desc);
  desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
  desc.dwWidth = width;
  desc.dwHeight = height;
  desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_3DDEVICE | DDSCAPS_VIDEOMEMORY;
  desc.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
  DDSURFACEDESC2 zd = {};
  zd.dwSize = sizeof(zd);
  zd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
  zd.dwWidth = width;
  zd.dwHeight = height;
  zd.ddsCaps.dwCaps = DDSCAPS_ZBUFFER | DDSCAPS_VIDEOMEMORY;
  zd.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
  zd.ddpfPixelFormat.dwFlags = DDPF_ZBUFFER;
  zd.ddpfPixelFormat.dwZBufferBitDepth = 16;
  zd.ddpfPixelFormat.dwZBitMask = 0xffff;
  if (FAILED(dd->CreateSurface(&pd, primary.put(), nullptr)) || FAILED(dd->CreateSurface(&desc, target.put(), nullptr))
   || FAILED(dd->CreateSurface(&zd, depth.put(), nullptr)) || FAILED(target->AddAttachedSurface(depth.get())))
    return -1;
  if (FAILED(d3d->CreateDevice(IID_IDirect3DTnLHalDevice, target.get(), device.put()))
   && FAILED(d3d->CreateDevice(IID_IDirect3DHALDevice, target.get(), device.put())))
    return -1;
  D3DVIEWPORT7 vp = { 0, 0, width, height, 0.0f, 1.0f };
  device->SetViewport(&vp);
  struct V { float x, y, z, rhw; DWORD color; };
  V triangle[3] = {
    { 0.0f, 0.0f, 0.5f, 1.0f, 0xffffffffu }, { float(width), 0.0f, 0.5f, 1.0f, 0xffffffffu },
    { 0.0f, float(height), 0.5f, 1.0f, 0xffffffffu },
  };
  device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000, 1.0f, 0);
  device->BeginScene();
  device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
  device->SetRenderState(D3DRENDERSTATE_CULLMODE, D3DCULL_NONE);
  device->DrawPrimitive(D3DPT_TRIANGLELIST, D3DFVF_XYZRHW | D3DFVF_DIFFUSE, triangle, 3, 0);
  device->EndScene();
  DDSURFACEDESC2 locked = {};
  locked.dwSize = sizeof(locked);
  if (FAILED(target->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr)))
    return -1;
  int partial = 0;
  for (DWORD y = 0; y < height; y++)
    for (DWORD x = 0; x < width; x++) {
      const DWORD red = (reinterpret_cast<const DWORD*>(static_cast<const uint8_t*>(locked.lpSurface) + y * locked.lPitch)[x] >> 16) & 255;
      partial += red > 16 && red < 240;
    }
  target->Unlock(nullptr);
  DestroyWindow(window);
  return partial;
}

// A P8 texture takes palette entries set after SetPalette for the next draw
// (DXUP only: Windows' Direct3D 7 draws P8 textures black on today's drivers).
static bool paletteEntries(Context& c, std::string& error) {
  if (!runningOnDxup())
    return true;
  DDSURFACEDESC2 desc = {};
  desc.dwSize = sizeof(desc);
  desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
  desc.dwWidth = desc.dwHeight = 4;
  desc.ddsCaps.dwCaps = DDSCAPS_TEXTURE;
  desc.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
  desc.ddpfPixelFormat.dwFlags = DDPF_RGB | DDPF_PALETTEINDEXED8;
  desc.ddpfPixelFormat.dwRGBBitCount = 8;
  Com<IDirectDrawSurface7> texture;
  if (FAILED(c.dd->CreateSurface(&desc, texture.put(), nullptr))) { error = "P8 texture"; return false; }
  PALETTEENTRY entries[256] = {};
  entries[3] = { 255, 0, 0, 0 };
  Com<IDirectDrawPalette> palette;
  if (FAILED(c.dd->CreatePalette(DDPCAPS_8BIT | DDPCAPS_ALLOW256, entries, palette.put(), nullptr))
   || FAILED(texture->SetPalette(palette.get()))) { error = "palette"; return false; }
  DDSURFACEDESC2 locked = {};
  locked.dwSize = sizeof(locked);
  if (FAILED(texture->Lock(nullptr, &locked, DDLOCK_WAIT, nullptr))) { error = "Lock"; return false; }
  for (DWORD y = 0; y < 4; y++)
    std::memset(static_cast<BYTE*>(locked.lpSurface) + y * locked.lPitch, 3, 4);
  texture->Unlock(nullptr);
  c.device->SetTexture(0, texture.get());
  c.device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  c.device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
  TLVertex v[4];
  quad(v, 0.0f, 0.0f, 64.0f, 64.0f, 0xffffffff);
  bool ok = true;
  for (int pass = 0; pass < 2 && ok; pass++) {
    if (pass == 1) {
      const PALETTEENTRY blue = { 0, 0, 255, 0 };
      palette->SetEntries(0, 3, 1, const_cast<PALETTEENTRY*>(&blue));
    }
    c.device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000, 1.0f, 0);
    c.device->BeginScene();
    c.device->DrawPrimitive(D3DPT_TRIANGLESTRIP, kTLFvf, v, 4, 0);
    c.device->EndScene();
    ok = expectPixel(c, 32, 32, pass ? 0x0000ff : 0xff0000, pass ? "entry set after SetPalette" : "palette", error);
  }
  c.device->SetTexture(0, nullptr);
  return ok;
}

// A windowed primary is the screen: blits land at their screen rectangle in
// the window - from system memory and P8 surfaces too (with their palette)
// - and several small blits do not each wait for the display. On DXUP only
// (Windows draws on the desktop); the window shows for a moment, away from
// overlays' corner. The capture may come darker (HDR desktops): hues only.
static bool windowedPrimary(Context&, std::string& error) {
  if (!runningOnDxup())
    return true;
  WNDCLASSA wc = {};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "Dx7PrimaryTest";
  RegisterClassA(&wc);
  RECT frame = { 0, 0, 256, 192 };
  AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
  HWND window = CreateWindowExA(0, "Dx7PrimaryTest", "dx7 primary", WS_OVERLAPPEDWINDOW, 0, 0, frame.right - frame.left,
                                frame.bottom - frame.top, nullptr, nullptr, wc.hInstance, nullptr);
  // Without the opening animation (it would fade the capture).
  if (HMODULE dwm = LoadLibraryA("dwmapi.dll")) {
    using SetAttribute = HRESULT (WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    if (auto set = reinterpret_cast<SetAttribute>(GetProcAddress(dwm, "DwmSetWindowAttribute"))) {
      const BOOL disabled = TRUE;
      set(window, 3 /* DWMWA_TRANSITIONS_FORCEDISABLED */, &disabled, sizeof(disabled));
    }
  }
  ShowWindow(window, SW_SHOWNOACTIVATE);
  RECT client = {};
  GetClientRect(window, &client);
  POINT origin = { 0, 0 };
  ClientToScreen(window, &origin);
  auto screen = [&](LONG x0, LONG y0, LONG x1, LONG y1) { return RECT{ origin.x + x0, origin.y + y0, origin.x + x1, origin.y + y1 }; };
  // Each channel of the expected colour lit (0xff) or dark (0).
  auto hue = [](DWORD pixel, DWORD expected) {
    for (int shift = 0; shift < 24; shift += 8) {
      const DWORD value = (pixel >> shift) & 255;
      if (((expected >> shift) & 255) ? value < 0x30 : value > 0x18)
        return false;
    }
    return true;
  };
  bool ok = false;
  {
    Com<IDirectDraw7> dd;
    Com<IDirectDrawSurface7> primary, source, indexed;
    Com<IDirectDrawClipper> clipper;
    Com<IDirectDrawPalette> palette;
    DDSURFACEDESC2 pd = {};
    pd.dwSize = sizeof(pd);
    pd.dwFlags = DDSD_CAPS;
    pd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
    DDSURFACEDESC2 sd = {};
    sd.dwSize = sizeof(sd);
    sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
    sd.dwWidth = sd.dwHeight = 16;
    sd.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
    sd.ddpfPixelFormat = rgbFormat(32, 0xff0000, 0xff00, 0xff, 0);
    DDSURFACEDESC2 id = sd;
    id.ddpfPixelFormat = {};
    id.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    id.ddpfPixelFormat.dwFlags = DDPF_RGB | DDPF_PALETTEINDEXED8;
    id.ddpfPixelFormat.dwRGBBitCount = 8;
    PALETTEENTRY entries[256] = {};
    entries[7] = { 0, 255, 0, 0 };
    if (FAILED(DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(dd.put()), IID_IDirectDraw7, nullptr))
     || FAILED(dd->SetCooperativeLevel(window, DDSCL_NORMAL)) || FAILED(dd->CreateSurface(&pd, primary.put(), nullptr))
     || FAILED(dd->CreateClipper(0, clipper.put(), nullptr)) || FAILED(clipper->SetHWnd(0, window))
     || FAILED(primary->SetClipper(clipper.get())) || FAILED(dd->CreateSurface(&sd, source.put(), nullptr))
     || FAILED(dd->CreateSurface(&id, indexed.put(), nullptr))
     || FAILED(dd->CreatePalette(DDPCAPS_8BIT | DDPCAPS_ALLOW256, entries, palette.put(), nullptr))
     || FAILED(indexed->SetPalette(palette.get()))) {
      error = "setup";
    } else {
      DDBLTFX fx = {};
      fx.dwSize = sizeof(fx);
      fx.dwFillColor = 0x00ff00ff;
      source->Blt(nullptr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      fx.dwFillColor = 7;
      indexed->Blt(nullptr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      fx.dwFillColor = 0;
      RECT whole = screen(0, 0, client.right, client.bottom);
      RECT a = screen(150, 120, 166, 136), b = screen(190, 120, 206, 136);
      HRESULT hr = primary->Blt(&whole, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      if (SUCCEEDED(hr)) hr = primary->Blt(&a, source.get(), nullptr, DDBLT_WAIT, nullptr);
      if (SUCCEEDED(hr)) hr = primary->Blt(&b, indexed.get(), nullptr, DDBLT_WAIT, nullptr);
      // Entries set after the first blit: the next one shows them.
      const PALETTEENTRY blue = { 0, 0, 255, 0 };
      palette->SetEntries(0, 7, 1, const_cast<PALETTEENTRY*>(&blue));
      if (SUCCEEDED(hr)) hr = primary->Blt(&b, indexed.get(), nullptr, DDBLT_WAIT, nullptr);
      // Indexed with a color key: index 7 is left out, black is not. (The
      // white it goes onto shows around.)
      RECT c0 = screen(100, 20, 132, 52), c1 = screen(108, 28, 124, 44);
      fx.dwFillColor = 0x00ffffff;
      if (SUCCEEDED(hr)) hr = primary->Blt(&c0, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      fx.dwFillColor = 0;
      RECT half = { 0, 0, 8, 16 };
      indexed->Blt(&half, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      DDCOLORKEY index7 = { 7, 7 };
      indexed->SetColorKey(DDCKEY_SRCBLT, &index7);
      if (SUCCEEDED(hr)) hr = primary->Blt(&c1, indexed.get(), nullptr, DDBLT_WAIT | DDBLT_KEYSRC, nullptr);
      LARGE_INTEGER frequency, start, end;
      QueryPerformanceFrequency(&frequency);
      QueryPerformanceCounter(&start);
      const RECT texel = { 0, 0, 1, 1 };
      for (int i = 0; i < 30 && SUCCEEDED(hr); i++) {
        RECT dot = screen(150 + i, 160, 151 + i, 161);
        hr = primary->Blt(&dot, source.get(), const_cast<RECT*>(&texel), DDBLT_WAIT, nullptr);
      }
      QueryPerformanceCounter(&end);
      const double elapsed = double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
      double period = 1000.0 / 60.0;
      DEVMODEA mode = {};
      mode.dmSize = sizeof(mode);
      if (EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        period = 1000.0 / mode.dmDisplayFrequency;
      // The last blits show by the window's timer.
      for (int i = 0; i < 20; i++) {
        MSG message;
        while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE))
          DispatchMessageA(&message);
        Sleep(10);
      }
      HDC windowDc = GetDC(window);
      HDC memory = CreateCompatibleDC(windowDc);
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = client.right;
      info.bmiHeader.biHeight = -client.bottom;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      void* bits = nullptr;
      HBITMAP bitmap = CreateDIBSection(windowDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old = SelectObject(memory, bitmap);
      PrintWindow(window, memory, PW_CLIENTONLY | 2 /* PW_RENDERFULLCONTENT */);
      GdiFlush();
      const auto at = [&](int x, int y) { return static_cast<const DWORD*>(bits)[y * client.right + x] & 0xffffff; };
      // (RivaTuner's overlay draws into the window: then one pixel of the same
      // area with the right colour is enough.)
      const bool overlay = GetModuleHandleA(sizeof(void*) == 8 ? "RTSSHooks64.dll" : "RTSSHooks.dll") != nullptr;
      const auto seen = [&](RECT area, int x, int y, DWORD expected) {
        for (int v = area.top; overlay && v < area.bottom; v++)
          for (int u = area.left; u < area.right; u++)
            if (hue(at(u, v), expected))
              return true;
        return hue(at(x, y), expected);
      };
      const DWORD pixels[7] = { at(158, 128), at(198, 128), at(120, 100), at(151, 160), at(178, 160), at(112, 36), at(120, 36) };
      const bool shown = seen({ 151, 121, 165, 135 }, 158, 128, 0xff00ff) && seen({ 191, 121, 205, 135 }, 198, 128, 0x0000ff)
        && seen({ 100, 60, 140, 110 }, 120, 100, 0) && seen({ 151, 160, 165, 161 }, 151, 160, 0xff00ff)
        && seen({ 166, 160, 179, 161 }, 178, 160, 0xff00ff) && seen({ 109, 29, 115, 43 }, 112, 36, 0) && seen({ 117, 29, 123, 43 }, 120, 36, 0xffffff);
      // DXUP_KEEP_PICTURES: the window's picture in the temporary folder.
      char keep[8], path[MAX_PATH];
      if (GetEnvironmentVariableA("DXUP_KEEP_PICTURES", keep, sizeof(keep)) && GetTempPathA(MAX_PATH, path)) {
        strcat_s(path, "dxup_windowed_primary.bmp");
        BITMAPFILEHEADER header = { 0x4d42, 0, 0, 0, sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER) };
        const DWORD size = DWORD(client.right * client.bottom * 4);
        header.bfSize = header.bfOffBits + size;
        if (FILE* file = nullptr; !fopen_s(&file, path, "wb")) {
          fwrite(&header, sizeof(header), 1, file);
          fwrite(&info.bmiHeader, sizeof(BITMAPINFOHEADER), 1, file);
          fwrite(bits, size, 1, file);
          fclose(file);
        }
      }
      SelectObject(memory, old);
      DeleteObject(bitmap);
      DeleteDC(memory);
      ReleaseDC(window, windowDc);
      // 30 blits take 0.1 ms; waiting for the display each would take 30
      // refreshes. A thread that lost the CPU once may take 12 at 240 Hz.
      ok = SUCCEEDED(hr) && shown && elapsed < 20.0 * period;
      if (!ok)
        error = format("hr 0x%08lx, pixels 0x%06lx 0x%06lx 0x%06lx, dots 0x%06lx 0x%06lx, keyed 0x%06lx 0x%06lx, 30 blits took %.1f ms (refresh %.1f ms)",
          hr, pixels[0], pixels[1], pixels[2], pixels[3], pixels[4], pixels[5], pixels[6], elapsed, period);
    }
  }
  DestroyWindow(window);
  return ok;
}

// Blt's extras as Windows' DirectDraw does them: mirrored pictures, black and
// white by raster operation, destination color keys, clip lists, and
// rectangles beyond a surface, which draw nothing. In system and video memory
// with 32 and 16 bits a pixel, against a model.
static bool bltExtras(Context& c, std::string& error) {
  constexpr int kSize = 64;
  struct Op {
    const char* name;
    DWORD flags, effects, rop;
    bool source, key, underKey;
    RECT to, from;
    int clips;
    HRESULT result;
  };
  const RECT q = { 8, 8, 40, 40 }, r = { 0, 0, 32, 32 }, beyond = { 48, 48, 80, 80 }, before = { -8, -8, 24, 24 }, empty = { 8, 8, 8, 40 };
  const DWORD lr = DDBLTFX_MIRRORLEFTRIGHT, ud = DDBLTFX_MIRRORUPDOWN;
  const Op ops[] = {
    { "copy", 0, 0, 0, true, false, false, q, r, 0, DD_OK },
    { "mirrored left to right", DDBLT_DDFX, lr, 0, true, false, false, q, r, 0, DD_OK },
    { "mirrored up and down", DDBLT_DDFX, ud, 0, true, false, false, q, r, 0, DD_OK },
    { "mirrored with a key", DDBLT_DDFX | DDBLT_KEYSRC, lr | ud, 0, true, true, false, q, r, 0, DD_OK },
    { "SRCCOPY", DDBLT_ROP, 0, SRCCOPY, true, false, false, q, r, 0, DD_OK },
    { "BLACKNESS", DDBLT_ROP, 0, BLACKNESS, false, false, false, q, r, 0, DD_OK },
    { "WHITENESS", DDBLT_ROP, 0, WHITENESS, false, false, false, q, r, 0, DD_OK },
    { "BLACKNESS with a source", DDBLT_ROP, 0, BLACKNESS, true, false, false, q, r, 0, DD_OK },
    { "SRCPAINT", DDBLT_ROP, 0, SRCPAINT, true, false, false, q, r, 0, DDERR_NORASTEROPHW },
    { "turned", DDBLT_DDFX, DDBLTFX_ROTATE90, 0, true, false, false, q, r, 0, DDERR_NOROTATIONHW },
    { "destination key", DDBLT_KEYDEST, 0, 0, true, false, true, q, r, 0, DD_OK },
    { "target beyond", 0, 0, 0, true, false, false, beyond, r, 0, DDERR_INVALIDRECT },
    { "target before", 0, 0, 0, true, false, false, before, r, 0, DDERR_INVALIDRECT },
    { "source beyond", 0, 0, 0, true, false, false, q, beyond, 0, DDERR_INVALIDRECT },
    { "empty target", 0, 0, 0, true, false, false, empty, r, 0, DDERR_INVALIDRECT },
    { "fill beyond", DDBLT_COLORFILL, 0, 0, false, false, false, beyond, r, 0, DDERR_INVALIDRECT },
    { "clipped beyond", 0, 0, 0, true, false, false, beyond, r, 1, DD_OK },
    { "clipped before, mirrored", DDBLT_DDFX, lr, 0, true, false, false, before, r, 1, DD_OK },
    { "two clip rectangles", 0, 0, 0, true, false, false, q, r, 2, DD_OK },
    { "two clip rectangles, mirrored with a key", DDBLT_DDFX | DDBLT_KEYSRC, lr, 0, true, true, false, q, r, 2, DD_OK },
    { "two clip rectangles, fill", DDBLT_COLORFILL, 0, 0, false, false, false, q, r, 2, DD_OK },
    { "clipped, destination key", DDBLT_KEYDEST, 0, 0, true, false, true, before, r, 2, DD_OK },
  };
  for (int bits : { 32, 16 }) {
    for (int video = 0; video < 2; video++) {
      DDSURFACEDESC2 desc = {};
      desc.dwSize = sizeof(desc);
      desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
      desc.dwWidth = desc.dwHeight = kSize;
      desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | (video ? DDSCAPS_VIDEOMEMORY : DDSCAPS_SYSTEMMEMORY);
      desc.ddpfPixelFormat = bits == 32 ? rgbFormat(32, 0xff0000, 0xff00, 0xff, 0) : rgbFormat(16, 0xf800, 0x07e0, 0x001f, 0);
      Com<IDirectDrawSurface7> source, target;
      if (FAILED(c.dd->CreateSurface(&desc, source.put(), nullptr)) || FAILED(c.dd->CreateSurface(&desc, target.put(), nullptr))) {
        error = "surfaces";
        return false;
      }
      const DWORD mask = bits == 32 ? 0xffffffu : 0xffffu, key = bits == 32 ? 0xff00ffu : 0xf81fu;
      DDCOLORKEY colorKey = { key, key };
      source->SetColorKey(DDCKEY_SRCBLT, &colorKey);
      target->SetColorKey(DDCKEY_DESTBLT, &colorKey);
      // Stripes of the key across both.
      const auto pattern = [&](int which, int x, int y) {
        if (which ? x >= 20 && x < 30 : y >= 8 && y < 12)
          return key;
        const DWORD value = (DWORD(which * 60 + x * 9) & 255) << 16 | (DWORD(y * 7 + which * 33) & 255) << 8 | (DWORD(x * 3 + y * 5) & 255);
        return bits == 32 ? value : ((value >> 8) & 0xf800) | ((value >> 5) & 0x07e0) | ((value >> 3) & 0x001f);
      };
      const auto write = [&](IDirectDrawSurface7* surface, int which) {
        DDSURFACEDESC2 l = {};
        l.dwSize = sizeof(l);
        if (FAILED(surface->Lock(nullptr, &l, DDLOCK_WAIT, nullptr)))
          return;
        for (int y = 0; y < kSize; y++)
          for (int x = 0; x < kSize; x++) {
            const DWORD value = pattern(which, x, y);
            std::memcpy(static_cast<BYTE*>(l.lpSurface) + y * l.lPitch + x * bits / 8, &value, size_t(bits / 8));
          }
        surface->Unlock(nullptr);
      };
      for (const Op& op : ops) {
        // System memory takes no destination key on Windows.
        if (op.underKey && !video && !runningOnDxup())
          continue;
        write(source.get(), 0);
        write(target.get(), 1);
        Com<IDirectDrawClipper> clipper;
        struct { RGNDATAHEADER header; RECT rects[2]; } list = {
          { sizeof(RGNDATAHEADER), RDH_RECTANGLES, DWORD(op.clips), DWORD(op.clips * sizeof(RECT)), { 0, 0, kSize, kSize } },
          { { 0, 0, op.clips == 2 ? 20 : kSize, kSize }, { 36, 0, kSize, kSize } } };
        if (op.clips) {
          c.dd->CreateClipper(0, clipper.put(), nullptr);
          clipper->SetClipList(reinterpret_cast<RGNDATA*>(&list), 0);
          target->SetClipper(clipper.get());
        }
        DDBLTFX fx = {};
        fx.dwSize = sizeof(fx);
        fx.dwDDFX = op.effects;
        fx.dwROP = op.rop;
        if (op.flags & DDBLT_COLORFILL)
          fx.dwFillColor = 0x1234;
        RECT to = op.to, from = op.from;
        const HRESULT hr = target->Blt(&to, op.source ? source.get() : nullptr, op.source ? &from : nullptr, op.flags | DDBLT_WAIT, &fx);
        target->SetClipper(nullptr);
        int wrong = 0, wrongX = 0, wrongY = 0;
        DWORD got = 0, wanted = 0;
        DDSURFACEDESC2 l = {};
        l.dwSize = sizeof(l);
        if (FAILED(target->Lock(nullptr, &l, DDLOCK_WAIT | DDLOCK_READONLY, nullptr))) { error = "Lock"; return false; }
        for (int y = 0; y < kSize; y++)
          for (int x = 0; x < kSize; x++) {
            DWORD expected = pattern(1, x, y);
            bool inside = SUCCEEDED(op.result) && x >= to.left && x < to.right && y >= to.top && y < to.bottom;
            if (op.clips == 2) inside = inside && (x < 20 || x >= 36);
            if (inside && op.underKey) inside = expected == key;
            if (inside) {
              const int u = (op.effects & lr) ? to.right - 1 - x : x - to.left, v = (op.effects & ud) ? to.bottom - 1 - y : y - to.top;
              const DWORD texel = op.rop == BLACKNESS ? 0 : op.rop == WHITENESS ? mask : (op.flags & DDBLT_COLORFILL) ? 0x1234
                : pattern(0, from.left + u, from.top + v);
              if (!op.key || texel != key)
                expected = texel;
            }
            DWORD value = 0;
            std::memcpy(&value, static_cast<const BYTE*>(l.lpSurface) + y * l.lPitch + x * bits / 8, size_t(bits / 8));
            if ((value & mask) != (expected & mask) && !wrong++) {
              wrongX = x; wrongY = y; got = value & mask; wanted = expected & mask;
            }
          }
        target->Unlock(nullptr);
        if (hr != op.result || wrong) {
          error = format("%s, %d bits, %s memory: hr 0x%08lx (0x%08lx), %d pixels wrong, first %d,%d 0x%06lx, not 0x%06lx", op.name, bits,
            video ? "video" : "system", hr, op.result, wrong, wrongX, wrongY, got, wanted);
          return false;
        }
      }
    }
  }
  return true;
}

// A full screen primary drawn onto in small parts (Blt, Lock, GetDC): all of
// them show, the last ones too when the game handles no messages, and they do
// not wait for the display one by one. Whole pictures and Flips between them:
// what is drawn after a Flip goes onto the picture flipped to.
static bool fullscreenParts(Context&, std::string& error) {
  if (!runningOnDxup())
    return true;
  WNDCLASSA wc = {};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "Dx7PartsTest";
  RegisterClassA(&wc);
  HWND window = CreateWindowExA(0, "Dx7PartsTest", "dx7 parts", WS_POPUP, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
  bool ok = false;
  {
    Com<IDirectDraw7> dd;
    Com<IDirectDrawSurface7> primary, back, source;
    DDSURFACEDESC2 pd = {};
    pd.dwSize = sizeof(pd);
    pd.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
    pd.dwBackBufferCount = 1;
    pd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
    DDSCAPS2 backCaps = {};
    backCaps.dwCaps = DDSCAPS_BACKBUFFER;
    DDSURFACEDESC2 sd = {};
    sd.dwSize = sizeof(sd);
    sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
    sd.dwWidth = sd.dwHeight = 32;
    sd.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
    if (FAILED(DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(dd.put()), IID_IDirectDraw7, nullptr))
     || FAILED(dd->SetCooperativeLevel(window, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN)) || FAILED(dd->SetDisplayMode(640, 480, 32, 0, 0))
     || FAILED(dd->CreateSurface(&pd, primary.put(), nullptr)) || FAILED(primary->GetAttachedSurface(&backCaps, back.put()))
     || FAILED(dd->CreateSurface(&sd, source.put(), nullptr))) {
      error = "setup";
    } else {
      RECT client = {};
      GetClientRect(window, &client);
      HDC windowDc = GetDC(window);
      HDC memory = CreateCompatibleDC(windowDc);
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = client.right;
      info.bmiHeader.biHeight = -client.bottom;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      void* bits = nullptr;
      HBITMAP bitmap = CreateDIBSection(windowDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old = SelectObject(memory, bitmap);
      const auto capture = [&] {
        Sleep(150);   // (no messages meanwhile)
        PrintWindow(window, memory, PW_CLIENTONLY | 2 /* PW_RENDERFULLCONTENT */);
        GdiFlush();
      };
      // The middle of a pixel of the 640x480 picture.
      const auto shown = [&](int x, int y) {
        const int wx = (2 * x + 1) * client.right / 1280, wy = (2 * y + 1) * client.bottom / 960;
        return static_cast<const DWORD*>(bits)[size_t(wy) * client.right + wx] & 0xffffff;
      };
      auto close = [](DWORD a, DWORD b) {
        for (int shift = 0; shift < 24; shift += 8)
          if (std::abs(int((a >> shift) & 255) - int((b >> shift) & 255)) > 6) return false;
        return true;
      };
      DDBLTFX fx = {};
      fx.dwSize = sizeof(fx);
      auto fill = [&](IDirectDrawSurface7* to, const RECT* rect, DWORD color) {
        fx.dwFillColor = color;
        return to->Blt(const_cast<RECT*>(rect), nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      };
      ok = true;
      for (int round = 0; round < 4 && ok; round++) {
        // Whole pictures: onto the primary, by a Flip, and enough of them for
        // the buffer to be the swap chain's again.
        const DWORD ground = round == 0 ? 0x000080 : round == 1 ? 0x800000 : round == 2 ? 0x404040 : 0x008000;
        HRESULT hr = S_OK;
        if (round & 1) {
          fill(back.get(), nullptr, ground);
          hr = primary->Flip(nullptr, DDFLIP_WAIT | DDFLIP_NOVSYNC);
          // The game goes on with its next picture meanwhile.
          if (round == 3) fill(back.get(), nullptr, 0x123456);
        } else {
          hr = fill(primary.get(), nullptr, ground);
        }
        for (int i = 0; round == 2 && i < 250 && SUCCEEDED(hr); i++)
          hr = fill(primary.get(), nullptr, i == 249 ? ground : DWORD(i));
        LARGE_INTEGER frequency, start, end;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);
        fill(source.get(), nullptr, 0xff8000);
        const RECT texels = { 0, 0, 8, 8 };
        for (int i = 0; i < 200 && SUCCEEDED(hr); i++) {
          const RECT part = { 8 + (i % 40) * 15, 340 + i / 40 * 15, 16 + (i % 40) * 15, 348 + i / 40 * 15 };
          hr = primary->Blt(const_cast<RECT*>(&part), source.get(), const_cast<RECT*>(&texels), DDBLT_WAIT, nullptr);
        }
        QueryPerformanceCounter(&end);
        const double elapsed = double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
        RECT locked = { 100, 200, 120, 220 };
        DDSURFACEDESC2 ld = {};
        ld.dwSize = sizeof(ld);
        if (SUCCEEDED(hr)) hr = primary->Lock(&locked, &ld, DDLOCK_WAIT, nullptr);
        if (SUCCEEDED(hr)) {
          for (int y = 0; y < 20; y++)
            for (int x = 0; x < 20; x++)
              reinterpret_cast<DWORD*>(static_cast<BYTE*>(ld.lpSurface) + y * ld.lPitch)[x] = 0x00ffff;
          hr = primary->Unlock(&locked);
        }
        HDC dc = nullptr;
        if (SUCCEEDED(hr)) hr = primary->GetDC(&dc);
        if (SUCCEEDED(hr)) {
          RECT box = { 300, 300, 340, 320 };
          HBRUSH brush = CreateSolidBrush(RGB(255, 0, 255));
          FillRect(dc, &box, brush);
          DeleteObject(brush);
          hr = primary->ReleaseDC(dc);
        }
        const RECT last = { 600, 440, 640, 480 };
        if (SUCCEEDED(hr)) hr = fill(primary.get(), &last, 0xffff00);
        capture();
        // (Not at the top right, where RivaTuner's overlay is by default.)
        struct { int x, y; DWORD color; const char* what; } checks[] = {
          { 12, 344, 0xff8000, "first part" }, { 12 + 39 * 15, 344 + 4 * 15, 0xff8000, "last part" }, { 12 + 20 * 15, 344 + 2 * 15, 0xff8000, "part" },
          { 4, 344, ground, "beside the parts" }, { 320, 240, ground, "ground" }, { 110, 210, 0x00ffff, "locked" }, { 90, 210, ground, "beside the lock" },
          { 320, 310, 0xff00ff, "GDI" }, { 620, 460, 0xffff00, "last fill" }, { 590, 460, ground, "beside the last fill" },
        };
        for (const auto& check : checks) {
          const DWORD pixel = shown(check.x, check.y);
          if (ok && !close(pixel, check.color)) {
            ok = false;
            error = format("round %d, %s: 0x%06lx, not 0x%06lx (hr 0x%08lx)", round, check.what, pixel, check.color, hr);
          }
        }
        // (The way through d3d11.dll shows each part by itself.)
        char backend[16] = {};
        GetEnvironmentVariableA("DXUP_D3D9_BACKEND", backend, sizeof(backend));
        if (ok && (FAILED(hr) || (std::strcmp(backend, "d3d11") && elapsed > 250.0))) {
          ok = false;
          error = format("round %d: hr 0x%08lx, 200 parts took %.1f ms", round, hr, elapsed);
        }
      }
      SelectObject(memory, old);
      DeleteObject(bitmap);
      DeleteDC(memory);
      ReleaseDC(window, windowDc);
    }
  }
  DestroyWindow(window);
  return ok;
}

// A scene drawn straight onto a full screen primary shows at EndScene, all of
// it (also after a Flip, on top of the picture flipped to), and a Clear with
// the next thing shown, however small that is.
static bool fullscreenScene(Context&, std::string& error) {
  if (!runningOnDxup())
    return true;
  WNDCLASSA wc = {};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "Dx7SceneTest";
  RegisterClassA(&wc);
  HWND window = CreateWindowExA(0, "Dx7SceneTest", "dx7 scene", WS_POPUP, 0, 0, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
  bool ok = false;
  {
    Com<IDirectDraw7> dd;
    Com<IDirect3D7> d3d;
    Com<IDirectDrawSurface7> primary, back;
    Com<IDirect3DDevice7> device;
    DDSURFACEDESC2 pd = {};
    pd.dwSize = sizeof(pd);
    pd.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
    pd.dwBackBufferCount = 1;
    pd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_3DDEVICE;
    DDSCAPS2 backCaps = {};
    backCaps.dwCaps = DDSCAPS_BACKBUFFER;
    HRESULT hr = DirectDrawCreateEx(nullptr, reinterpret_cast<void**>(dd.put()), IID_IDirectDraw7, nullptr);
    if (SUCCEEDED(hr)) hr = dd->SetCooperativeLevel(window, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN);
    if (SUCCEEDED(hr)) hr = dd->SetDisplayMode(640, 480, 32, 0, 0);
    if (SUCCEEDED(hr)) hr = dd->CreateSurface(&pd, primary.put(), nullptr);
    if (SUCCEEDED(hr)) hr = primary->GetAttachedSurface(&backCaps, back.put());
    if (SUCCEEDED(hr)) hr = dd->QueryInterface(IID_IDirect3D7, reinterpret_cast<void**>(d3d.put()));
    if (SUCCEEDED(hr)) hr = d3d->CreateDevice(IID_IDirect3DHALDevice, primary.get(), device.put());
    if (FAILED(hr)) {
      error = format("setup: 0x%08lx", hr);
    } else {
      RECT client = {};
      GetClientRect(window, &client);
      HDC windowDc = GetDC(window);
      HDC memory = CreateCompatibleDC(windowDc);
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = client.right;
      info.bmiHeader.biHeight = -client.bottom;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      void* bits = nullptr;
      HBITMAP bitmap = CreateDIBSection(windowDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old = SelectObject(memory, bitmap);
      const auto fill = [](IDirectDrawSurface7* to, RECT* rect, DWORD color) {
        DDBLTFX fx = {};
        fx.dwSize = sizeof(fx);
        fx.dwFillColor = color;
        return to->Blt(rect, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fx);
      };
      const auto scene = [&](float left, float top, float right, float bottom, DWORD color) {
        struct Vertex { float x, y, z, w; DWORD color; };
        Vertex quad[4] = { { left, top, 0.5f, 1.0f, color }, { right, top, 0.5f, 1.0f, color },
                           { left, bottom, 0.5f, 1.0f, color }, { right, bottom, 0.5f, 1.0f, color } };
        device->SetRenderState(D3DRENDERSTATE_LIGHTING, FALSE);
        device->SetRenderState(D3DRENDERSTATE_ZENABLE, D3DZB_FALSE);
        device->SetRenderState(D3DRENDERSTATE_CULLMODE, D3DCULL_NONE);
        HRESULT result = device->BeginScene();
        if (SUCCEEDED(result)) result = device->DrawPrimitive(D3DPT_TRIANGLESTRIP, D3DFVF_XYZRHW | D3DFVF_DIFFUSE, quad, 4, 0);
        return SUCCEEDED(result) ? device->EndScene() : result;
      };
      // The middle of a pixel of the 640x480 picture, each channel within 6.
      const auto shows = [&](int x, int y, DWORD color) {
        const int wx = (2 * x + 1) * client.right / 1280, wy = (2 * y + 1) * client.bottom / 960;
        const DWORD pixel = static_cast<const DWORD*>(bits)[size_t(wy) * client.right + wx];
        for (int shift = 0; shift < 24; shift += 8)
          if (std::abs(int((pixel >> shift) & 255) - int((color >> shift) & 255)) > 6) {
            error += format(" at %d,%d 0x%06lx, not 0x%06lx;", x, y, pixel & 0xffffff, color);
            return false;
          }
        return true;
      };
      const auto check = [&](const char* step, std::initializer_list<std::array<int, 3>> pixels) {
        Sleep(150);
        PrintWindow(window, memory, PW_CLIENTONLY | 2 /* PW_RENDERFULLCONTENT */);
        GdiFlush();
        bool good = SUCCEEDED(hr);
        for (const auto& pixel : pixels)
          good = shows(pixel[0], pixel[1], DWORD(pixel[2])) && good;
        if (!good)
          error = format("%s (hr 0x%08lx):", step, hr) + error;
        return good;
      };
      RECT corner = { 0, 440, 40, 480 };
      hr = fill(primary.get(), nullptr, 0x000080);
      if (SUCCEEDED(hr)) hr = fill(primary.get(), &corner, 0xffff00);   // shown in parts from here
      if (SUCCEEDED(hr)) hr = scene(100, 200, 300, 400, 0xffff8000);
      ok = check("scene", { { 200, 300, 0xff8000 }, { 400, 300, 0x000080 }, { 20, 460, 0xffff00 } });
      if (ok) {
        fill(back.get(), nullptr, 0x008000);
        hr = primary->Flip(nullptr, DDFLIP_WAIT | DDFLIP_NOVSYNC);
        if (SUCCEEDED(hr)) hr = scene(100, 200, 300, 400, 0xff00ffff);
        ok = check("scene after a Flip", { { 200, 300, 0x00ffff }, { 400, 300, 0x008000 }, { 20, 460, 0x008000 } });
      }
      if (ok) {
        hr = device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff800000, 1.0f, 0);
        if (SUCCEEDED(hr)) hr = fill(primary.get(), &corner, 0xffff00);
        ok = check("Clear and a small part", { { 200, 300, 0x800000 }, { 400, 300, 0x800000 }, { 20, 460, 0xffff00 } });
      }
      SelectObject(memory, old);
      DeleteObject(bitmap);
      DeleteDC(memory);
      ReleaseDC(window, windowDc);
    }
  }
  DestroyWindow(window);
  return ok;
}

// Runs this program with the argument; its exit code (-1: not started).
static int runSelf(const char* argument) {
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string command = std::string("\"") + exe + "\" " + argument;
  STARTUPINFOA si = { sizeof(si) };
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessA(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
    return -1;
  WaitForSingleObject(pi.hProcess, 60000);
  DWORD code = DWORD(-1);
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return int(code);
}

// On DXUP: forced multisampling from dxup.conf next to the DLLs, in a child.
static bool forcedMsaa(Context&, std::string& error) {
  if (!runningOnDxup())
    return true;
  char exe[MAX_PATH] = {};
  GetModuleFileNameA(nullptr, exe, MAX_PATH);
  std::string conf = exe;
  conf.resize(conf.find_last_of('\\') + 1);
  conf += "dxup.conf";
  FILE* file = nullptr;
  if (fopen_s(&file, conf.c_str(), "w") || !file) { error = "cannot write " + conf; return false; }
  std::fputs("d3d11.msaaSamples = 4\nd3d11.msaaForce = true\n", file);
  std::fclose(file);
  const int with = runSelf("--forced-msaa-child");
  DeleteFileA(conf.c_str());
  const int without = runSelf("--forced-msaa-child");
  // The triangle's edge crosses about 200 pixels.
  if (with < 40 || with >= 255 || without != 0) {
    error = format("edge pixels partly covered: %d forced, %d without", with, without);
    return false;
  }
  return true;
}

int main(int argc, char** argv) {
  // DXUP_HEADLESS: no window of the tests comes to the front (util_headless.h).
  dxup::headless::installForThisThread();
  if (argc > 1 && std::strcmp(argv[1], "--forced-msaa-child") == 0) {
    const int partial = forcedMsaaEdgePixels();
    return partial < 0 ? 255 : (std::min)(partial, 254);
  }
  Context context;
  std::string error;
  std::printf("DirectDraw 7 tests on %s\n", runningOnDxup() ? "DXUP" : "Windows");
  if (!setup(context, error)) {
    std::printf("[FAIL] setup - %s\n", error.c_str());
    return 1;
  }
  if (argc > 1 && (std::strcmp(argv[1], "--bench") == 0 || std::strcmp(argv[1], "--bench-tl") == 0))
    return runBench(context, argc > 2 ? std::atoi(argv[2]) : 50, argc > 3 ? std::atoi(argv[3]) : 3000,
      std::strcmp(argv[1], "--bench-tl") == 0);
  const std::pair<const char*, std::function<bool(Context&, std::string&)>> tests[] = {
    { "clear", clearAndRead },
    { "transformed_quad", transformedQuad },
    { "textured_quad", texturedQuad },
    { "late_color_key", lateColorKey },
    { "alpha_blend", alphaBlend },
    { "depth_test", depthTest },
    { "transform_and_light", transformAndLight },
    { "light_updates", lightUpdates },
    { "vertex_buffer_fan", vertexBufferFan },
    { "process_vertices", processVertices },
    { "fog_table", fogTable },
    { "blt_and_fill", bltAndFill },
    { "dxt_texture", dxtTexture },
    { "dxt_color_key", dxtColorKey },
    { "directdraw_v1", directDrawV1 },
    { "foreign_surface_blt", foreignSurfaceBlt },
    { "directdraw1_interface", directDraw1Interface },
    { "forced_msaa", forcedMsaa },
    { "state_block_types", stateBlockTypes },
    { "render_target_viewport", renderTargetViewport },
    { "dxt_mip_levels", dxtMipLevels },
    { "flat_shading", flatShading },
    { "texture_lod", textureLod },
    { "vertical_blank", verticalBlank },
    { "getdc_alpha", getDcAlpha },
    { "surface_copies", surfaceCopies },
    { "blt_extras", bltExtras },
    { "palette_entries", paletteEntries },
    { "windowed_primary", windowedPrimary },
    { "fullscreen_parts", fullscreenParts },
    { "fullscreen_scene", fullscreenScene },
  };
  int failed = 0;
  for (const auto& [name, test] : tests) {
    error.clear();
    const bool ok = test(context, error);
    std::printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", name, ok ? "" : " - ", ok ? "" : error.c_str());
    failed += ok ? 0 : 1;
  }
  std::printf("Summary: %d failed, %zu total\n", failed, sizeof(tests) / sizeof(tests[0]));
  return failed ? 1 : 0;
}
