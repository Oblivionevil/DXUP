// Direct3D 9 scenes drawn by Windows' d3d9.dll and by DXUP's (dxup_d3d9.dll
// next to this program, with DXUP's d3d11.dll and dxgi.dll), compared pixel
// by pixel.
//
//   d3d9_test_app [--dump] [scene-name-filter]
//   d3d9_test_app --bench FRAMES DRAWS     (draw calls per second on DXUP and Windows)
//   d3d9_test_app --bench-shaders FILE [N] (GPU time of a d3d9_variants.bin's pixel shaders on both;
//     DXUP_BENCH_SIZE=N an N x N target, DXUP_BENCH_DXUP_FIRST, DXUP_BENCH_DXUP_ONLY (Windows' D3D9
//     needs the display on), DXUP_BENCH_CHECK pixels and failures of the first shaders)

#define WIN32_LEAN_AND_MEAN
#include "../util/util_headless.h"
#include <windows.h>
#include <psapi.h>
#include <dxgi1_4.h>
#include <d3d9.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <functional>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

  bool g_trace = false;
#define TRACE(...) do { if (g_trace) { std::printf(__VA_ARGS__); std::fflush(stdout); } } while (0)

  constexpr UINT kWidth = 64;
  constexpr UINT kHeight = 48;

  using CreateFunction = IDirect3D9* (WINAPI*)(UINT);

  struct Runtime {
    const char* name;
    HMODULE module = nullptr;
    CreateFunction create = nullptr;
  };

  HWND createWindow(UINT width = kWidth, UINT height = kHeight) {
    static bool registered = false;
    if (!registered) {
      WNDCLASSW wc = {};
      wc.lpfnWndProc = DefWindowProcW;
      wc.hInstance = GetModuleHandleW(nullptr);
      wc.lpszClassName = L"dxup_d3d9_test";
      RegisterClassW(&wc);
      registered = true;
    }
    RECT r = { 0, 0, LONG(width), LONG(height) };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    return CreateWindowW(L"dxup_d3d9_test", L"d3d9 test", WS_OVERLAPPEDWINDOW, 0, 0, r.right - r.left, r.bottom - r.top,
                         nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
  }

  std::vector<DWORD> compile(const char* source, const char* target) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    std::vector<DWORD> tokens;
    if (SUCCEEDED(D3DCompile(source, std::strlen(source), "scene", nullptr, nullptr, "main", target, 0, 0, &code, &errors))) {
      tokens.resize(code->GetBufferSize() / 4);
      std::memcpy(tokens.data(), code->GetBufferPointer(), tokens.size() * 4);
    } else if (errors) {
      std::printf("compile error: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
    }
    if (code) code->Release();
    if (errors) errors->Release();
    return tokens;
  }

  std::vector<DWORD> assemble(const char* source) {
    using Assemble = HRESULT (WINAPI*)(const char*, UINT, const void*, void*, DWORD, ID3DBlob**, ID3DBlob**);
    static Assemble function = [] {
      HMODULE module = LoadLibraryW(L"d3dx9_43.dll");
      return module ? reinterpret_cast<Assemble>(GetProcAddress(module, "D3DXAssembleShader")) : nullptr;
    }();
    std::vector<DWORD> tokens;
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    if (function && SUCCEEDED(function(source, UINT(std::strlen(source)), nullptr, nullptr, 0, &code, &errors))) {
      tokens.resize(code->GetBufferSize() / 4);
      std::memcpy(tokens.data(), code->GetBufferPointer(), tokens.size() * 4);
    } else if (errors) {
      std::printf("assemble error: %s\n", static_cast<const char*>(errors->GetBufferPointer()));
    }
    if (code) code->Release();
    if (errors) errors->Release();
    return tokens;
  }

  // ---- Helpers for scenes ----

  struct TLVertex { float x, y, z, rhw; DWORD color; };
  struct TexVertex { float x, y, z; float u, v; };
  struct LitVertex { float x, y, z; float nx, ny, nz; };

  D3DMATRIX identity() {
    D3DMATRIX m = {};
    m._11 = m._22 = m._33 = m._44 = 1.0f;
    return m;
  }

  D3DMATRIX perspective(float fovY, float aspect, float zn, float zf) {
    D3DMATRIX m = {};
    const float y = 1.0f / std::tan(fovY * 0.5f), x = y / aspect;
    m._11 = x;
    m._22 = y;
    m._33 = zf / (zf - zn);
    m._34 = 1.0f;
    m._43 = -zn * zf / (zf - zn);
    return m;
  }

  D3DMATRIX translation(float x, float y, float z) {
    D3DMATRIX m = identity();
    m._41 = x; m._42 = y; m._43 = z;
    return m;
  }

  D3DMATRIX rotationY(float a) {
    D3DMATRIX m = identity();
    m._11 = std::cos(a); m._13 = -std::sin(a);
    m._31 = std::sin(a); m._33 = std::cos(a);
    return m;
  }

  IDirect3DTexture9* checkerTexture(IDirect3DDevice9* device, UINT size, D3DFORMAT format = D3DFMT_A8R8G8B8, UINT levels = 1) {
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(device->CreateTexture(size, size, levels, 0, format, D3DPOOL_MANAGED, &texture, nullptr)))
      return nullptr;
    for (UINT level = 0; level < texture->GetLevelCount(); level++) {
      D3DLOCKED_RECT rect;
      texture->LockRect(level, &rect, nullptr, 0);
      const UINT s = (std::max)(1u, size >> level);
      for (UINT y = 0; y < s; y++)
        for (UINT x = 0; x < s; x++) {
          const DWORD c = ((x / 2 + y / 2) & 1) ? 0xffe03020u : 0x8020c0f0u;
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = (c & 0x00ffffffu) | ((level * 60 + 80) << 24);
        }
      texture->UnlockRect(level);
    }
    return texture;
  }

  void fullscreenTL(IDirect3DDevice9* device, DWORD color, float z = 0.5f) {
    const TLVertex quad[4] = {
      { -0.5f, -0.5f, z, 1.0f, color }, { kWidth - 0.5f, -0.5f, z, 1.0f, color },
      { -0.5f, kHeight - 0.5f, z, 1.0f, color }, { kWidth - 0.5f, kHeight - 0.5f, z, 1.0f, color },
    };
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
  }

  // ---- Scenes ----

  struct Scene {
    const char* name;
    std::function<bool(IDirect3DDevice9*)> draw;
    int tolerance = 2;
    // D3DCREATE_MULTITHREADED: a second thread sets and reads states the
    // scene does not use while it draws (the device's lock taken by both).
    DWORD createFlags = 0;
  };

  bool sceneClear(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff336699u, 1.0f, 0);
    D3DRECT rects[2] = { { 4, 4, 20, 20 }, { 30, 10, 60, 40 } };
    d->Clear(2, rects, D3DCLEAR_TARGET, 0xffff8000u, 1.0f, 0);
    return true;
  }

  bool sceneTransformed(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    const TLVertex tri[3] = {
      { 8.0f, 4.0f, 0.5f, 1.0f, 0xffff0000u }, { 58.0f, 20.0f, 0.5f, 1.0f, 0xff00ff00u }, { 20.0f, 44.0f, 0.5f, 1.0f, 0xff0000ffu },
    };
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    return true;
  }

  bool sceneTextured(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff101010u, 1.0f, 0);
    IDirect3DTexture9* texture = checkerTexture(d, 16);
    if (!texture) return false;
    const TexVertex quad[4] = {
      { -1.0f, 1.0f, 0.0f, 0.0f, 0.0f }, { 1.0f, 1.0f, 0.0f, 1.0f, 0.0f },
      { -1.0f, -1.0f, 0.0f, 0.0f, 1.0f }, { 1.0f, -1.0f, 0.0f, 1.0f, 1.0f },
    };
    D3DMATRIX world = rotationY(0.4f), view = translation(0.0f, 0.0f, 2.5f), proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 10.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TexVertex));
    d->SetTexture(0, nullptr);
    texture->Release();
    return true;
  }

  bool sceneLit(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000020u, 1.0f, 0);
    std::vector<LitVertex> vertices;
    const int rings = 12, segments = 16;
    for (int r = 0; r < rings; r++) {
      for (int s = 0; s < segments; s++) {
        auto point = [&](int ri, int si) {
          const float t = 3.14159265f * float(ri) / rings, p = 6.2831853f * float(si) / segments;
          const float x = std::sin(t) * std::cos(p), y = std::cos(t), z = std::sin(t) * std::sin(p);
          return LitVertex{ x, y, z, x, y, z };
        };
        const LitVertex a = point(r, s), b = point(r, s + 1), c = point(r + 1, s), e = point(r + 1, s + 1);
        vertices.insert(vertices.end(), { a, b, c, b, e, c });
      }
    }
    D3DMATRIX world = identity(), view = translation(0.0f, 0.0f, 3.0f), proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 10.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    D3DMATERIAL9 material = {};
    material.Diffuse = { 1.0f, 0.6f, 0.2f, 1.0f };
    material.Ambient = { 0.2f, 0.2f, 0.4f, 1.0f };
    material.Specular = { 1.0f, 1.0f, 1.0f, 1.0f };
    material.Power = 16.0f;
    d->SetMaterial(&material);
    D3DLIGHT9 light = {};
    light.Type = D3DLIGHT_DIRECTIONAL;
    light.Diffuse = { 1.0f, 1.0f, 1.0f, 1.0f };
    light.Specular = { 0.5f, 0.5f, 0.5f, 1.0f };
    light.Direction = { -0.5f, -0.7f, 0.6f };
    d->SetLight(0, &light);
    d->LightEnable(0, TRUE);
    D3DLIGHT9 point = {};
    point.Type = D3DLIGHT_POINT;
    point.Diffuse = { 0.2f, 0.8f, 0.3f, 1.0f };
    point.Position = { 1.5f, 1.0f, 1.0f };
    point.Range = 10.0f;
    point.Attenuation0 = 1.0f;
    point.Attenuation1 = 0.2f;
    d->SetLight(1, &point);
    d->LightEnable(1, TRUE);
    d->SetRenderState(D3DRS_LIGHTING, TRUE);
    d->SetRenderState(D3DRS_SPECULARENABLE, TRUE);
    d->SetRenderState(D3DRS_AMBIENT, 0xff202020u);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(vertices.size() / 3), vertices.data(), sizeof(LitVertex));
    return true;
  }

  const char* kVs2 = R"(
float4x4 worldViewProj : register(c0);
float4 tint : register(c4);
struct VO { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };
VO main(float3 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) {
  VO o; o.p = mul(float4(p, 1), worldViewProj); o.c = c * tint; o.t = t; return o;
})";

  const char* kPs2 = R"(
sampler2D tex : register(s0);
float4 k : register(c0);
float4 main(float4 c : COLOR0, float2 t : TEXCOORD0) : COLOR { return tex2D(tex, t) * c + k * t.x; }
)";

  bool sceneShaders(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto vsCode = compile(kVs2, "vs_2_0");
    const auto psCode = compile(kPs2, "ps_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    // Two streams: positions, colors and coordinates; indexed.
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 1, 0, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
      { 1, 4, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    d->CreateVertexDeclaration(elements, &decl);
    const float positions[] = { -0.9f, 0.8f, 0.5f, 0.9f, 0.9f, 0.5f, -0.8f, -0.9f, 0.5f, 0.85f, -0.7f, 0.5f };
    struct Attr { DWORD color; float u, v; };
    const Attr attrs[] = { { 0xffffffffu, 0.0f, 0.0f }, { 0xffff8080u, 1.0f, 0.0f }, { 0xff80ff80u, 0.0f, 1.0f },
                           { 0xff8080ffu, 1.0f, 1.0f } };
    const WORD indices[] = { 0, 1, 2, 1, 3, 2 };
    IDirect3DVertexBuffer9 *vb0 = nullptr, *vb1 = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    void* data;
    d->CreateVertexBuffer(sizeof(positions), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb0, nullptr);
    vb0->Lock(0, 0, &data, 0); std::memcpy(data, positions, sizeof(positions)); vb0->Unlock();
    d->CreateVertexBuffer(sizeof(attrs), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb1, nullptr);
    vb1->Lock(0, 0, &data, 0); std::memcpy(data, attrs, sizeof(attrs)); vb1->Unlock();
    d->CreateIndexBuffer(sizeof(indices), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr);
    ib->Lock(0, 0, &data, 0); std::memcpy(data, indices, sizeof(indices)); ib->Unlock();
    IDirect3DTexture9* texture = checkerTexture(d, 8);
    D3DMATRIX m = identity();
    const float tint[4] = { 1.0f, 0.9f, 0.8f, 1.0f };
    const float k[4] = { 0.1f, 0.0f, 0.2f, 0.0f };
    d->SetVertexShaderConstantF(0, &m._11, 4);
    d->SetVertexShaderConstantF(4, tint, 1);
    d->SetPixelShaderConstantF(0, k, 1);
    d->SetVertexDeclaration(decl);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetStreamSource(0, vb0, 0, 12);
    d->SetStreamSource(1, vb1, 0, sizeof(Attr));
    d->SetIndices(ib);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetStreamSource(1, nullptr, 0, 0);
    d->SetIndices(nullptr);
    texture->Release(); ib->Release(); vb1->Release(); vb0->Release(); decl->Release(); ps->Release(); vs->Release();
    return true;
  }

  bool sceneBlendAlphaTest(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff204060u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    const TLVertex tri[3] = {
      { 2.0f, 2.0f, 0.5f, 1.0f, 0x80ff0000u }, { 62.0f, 2.0f, 0.5f, 1.0f, 0x20ffff00u }, { 30.0f, 46.0f, 0.5f, 1.0f, 0xf000ff00u },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
    d->SetRenderState(D3DRS_ALPHAREF, 0x60);
    d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    const TLVertex tri2[3] = {
      { 2.0f, 46.0f, 0.4f, 1.0f, 0x00ffffffu }, { 62.0f, 46.0f, 0.4f, 1.0f, 0xff0000ffu }, { 62.0f, 10.0f, 0.4f, 1.0f, 0xffff00ffu },
    };
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri2, sizeof(TLVertex));
    d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    return true;
  }

  bool sceneDepthStencil(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
    // A near triangle writes stencil 1; a far quad draws where stencil is 0 only.
    d->SetRenderState(D3DRS_STENCILENABLE, TRUE);
    d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
    d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
    d->SetRenderState(D3DRS_STENCILREF, 1);
    const TLVertex tri[3] = {
      { 4.0f, 4.0f, 0.2f, 1.0f, 0xffff0000u }, { 40.0f, 4.0f, 0.2f, 1.0f, 0xffff0000u }, { 4.0f, 40.0f, 0.2f, 1.0f, 0xffff0000u },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    d->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
    d->SetRenderState(D3DRS_STENCILREF, 0);
    d->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    fullscreenTL(d, 0xff00ff00u, 0.6f);
    d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
    // Depth: behind the triangle, nothing; in front, blue.
    fullscreenTL(d, 0xff0000ffu, 0.1f);
    return true;
  }

  bool sceneRenderToTexture(IDirect3DDevice9* d) {
    IDirect3DTexture9* target = nullptr;
    if (FAILED(d->CreateTexture(32, 32, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &target, nullptr)))
      return false;
    IDirect3DSurface9 *surface = nullptr, *back = nullptr;
    target->GetSurfaceLevel(0, &surface);
    d->GetRenderTarget(0, &back);
    d->SetRenderTarget(0, surface);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff800000u, 1.0f, 0);
    const TLVertex tri[3] = {
      { 0.0f, 0.0f, 0.5f, 1.0f, 0xff00ff00u }, { 32.0f, 0.0f, 0.5f, 1.0f, 0xff0000ffu }, { 0.0f, 32.0f, 0.5f, 1.0f, 0xffffffffu },
    };
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    d->SetRenderTarget(0, back);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    // Sampled, and stretched.
    struct TLTex { float x, y, z, rhw; float u, v; };
    const TLTex quad[4] = {
      { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { 31.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
      { -0.5f, 47.5f, 0.5f, 1.0f, 0.0f, 1.0f }, { 31.5f, 47.5f, 0.5f, 1.0f, 1.0f, 1.0f },
    };
    d->SetTexture(0, target);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
    d->SetTexture(0, nullptr);
    RECT dst = { 32, 0, 64, 32 };
    d->StretchRect(surface, nullptr, back, &dst, D3DTEXF_POINT);
    RECT fill = { 40, 36, 60, 46 };
    d->ColorFill(back, &fill, 0xffffff00u);
    surface->Release();
    back->Release();
    target->Release();
    return true;
  }

  bool sceneFog(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    D3DMATRIX world = rotationY(1.2f), view = translation(0.0f, 0.0f, 2.0f), proj = perspective(1.2f, 4.0f / 3.0f, 0.5f, 20.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_FOGENABLE, TRUE);
    d->SetRenderState(D3DRS_FOGCOLOR, 0xff8090a0u);
    d->SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
    const float start = 1.0f, end = 3.5f;
    d->SetRenderState(D3DRS_FOGSTART, *reinterpret_cast<const DWORD*>(&start));
    d->SetRenderState(D3DRS_FOGEND, *reinterpret_cast<const DWORD*>(&end));
    struct V { float x, y, z; DWORD c; };
    const V quad[4] = { { -2.0f, 1.0f, 0.0f, 0xffff0000u }, { 2.0f, 1.0f, 0.0f, 0xff00ff00u },
                        { -2.0f, -1.0f, 0.0f, 0xff0000ffu }, { 2.0f, -1.0f, 0.0f, 0xffffffffu } };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    return true;
  }

  bool sceneDynamicBuffer(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    IDirect3DVertexBuffer9* vb = nullptr;
    if (FAILED(d->CreateVertexBuffer(sizeof(TLVertex) * 12, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                     D3DFVF_XYZRHW | D3DFVF_DIFFUSE, D3DPOOL_DEFAULT, &vb, nullptr)))
      return false;
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
    for (int frame = 0; frame < 8; frame++) {
      const UINT slot = UINT(frame % 4) * 3;
      TLVertex* v = nullptr;
      vb->Lock(slot * sizeof(TLVertex), 3 * sizeof(TLVertex), reinterpret_cast<void**>(&v),
               slot ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD);
      const float x = float(frame * 7);
      const DWORD c = 0xff000000u | (frame * 30u << 16) | ((255 - frame * 30u) << 8);
      v[0] = { x, 2.0f + frame * 4.0f, 0.5f, 1.0f, c };
      v[1] = { x + 20.0f, 4.0f + frame * 4.0f, 0.5f, 1.0f, c };
      v[2] = { x + 4.0f, 14.0f + frame * 4.0f, 0.5f, 1.0f, c | 0xff };
      vb->Unlock();
      d->DrawPrimitive(D3DPT_TRIANGLELIST, slot, 1);
    }
    d->SetStreamSource(0, nullptr, 0, 0);
    vb->Release();
    return true;
  }

  // A dynamic buffer drawn again unchanged: DXUP draws it from where its
  // last upload into the vertex ring put it while the buffer is unwritten and
  // the ring's memory the same (Mirror's Edge draws one ten times a frame).
  // Additive blending counts the draws of each triangle: one drawn from the
  // wrong place of the ring is too bright or missing. Written in place, and
  // after the ring wrapped (8 MB of degenerate triangles), it is uploaded
  // again.
  bool sceneDynamicRedraw(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    IDirect3DVertexBuffer9* filler = nullptr;
    const UINT ring = 8u << 20;
    if (FAILED(d->CreateVertexBuffer(sizeof(TLVertex) * 9, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                     D3DFVF_XYZRHW | D3DFVF_DIFFUSE, D3DPOOL_DEFAULT, &vb, nullptr))
     || FAILED(d->CreateIndexBuffer(9 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr))
     || FAILED(d->CreateVertexBuffer(ring, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE,
                                     D3DPOOL_DEFAULT, &filler, nullptr)))
      return false;
    auto triangle = [](TLVertex* v, float x, float y, DWORD c) {
      v[0] = { x, y, 0.5f, 1.0f, c };
      v[1] = { x + 20.0f, y, 0.5f, 1.0f, c };
      v[2] = { x, y + 14.0f, 0.5f, 1.0f, c };
    };
    TLVertex* v = nullptr;
    vb->Lock(0, 0, reinterpret_cast<void**>(&v), D3DLOCK_DISCARD);
    triangle(v, 2.0f, 2.0f, 0xff200000u);
    triangle(v + 3, 26.0f, 2.0f, 0xff002000u);
    triangle(v + 6, 50.0f, 2.0f, 0xff000020u);
    vb->Unlock();
    WORD* indices = nullptr;
    ib->Lock(0, 0, reinterpret_cast<void**>(&indices), 0);
    for (WORD i = 0; i < 9; i++) indices[i] = i;
    ib->Unlock();
    void* bytes = nullptr;
    filler->Lock(0, 0, &bytes, D3DLOCK_DISCARD);
    auto* f = static_cast<TLVertex*>(bytes);
    for (UINT i = 0; i < ring / sizeof(TLVertex); i++)
      f[i] = { 0.0f, 0.0f, 0.5f, 1.0f, 0xffffffffu };   // all at one point
    filler->Unlock();
    d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
    d->SetIndices(ib);
    // The first triangle twice, all three, the second alone (inside the
    // range of all three) and indexed: red and green three times, blue once.
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 3);
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 3, 1);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 3, 3, 3, 1);
    // The first written in place one row down: drawn from the new bytes.
    vb->Lock(0, 3 * sizeof(TLVertex), reinterpret_cast<void**>(&v), 0);
    triangle(v, 2.0f, 24.0f, 0xff202000u);
    vb->Unlock();
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
    // The third uploaded, the ring filled past its end, the third again
    // (three times in all).
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 6, 1);
    d->SetStreamSource(0, filler, 0, sizeof(TLVertex));
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, ring / sizeof(TLVertex) / 3);
    d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 6, 1);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetIndices(nullptr);
    filler->Release();
    ib->Release();
    vb->Release();
    return true;
  }

  // Indexed draws whose vertex range (MinVertexIndex, NumVertices) is
  // smaller than what their indices reach: Direct3D 9 drivers draw all, as
  // games rely on. A buffer written once, and one written every frame.
  bool sceneVertexRanges(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    IDirect3DIndexBuffer9* ib = nullptr;
    if (FAILED(d->CreateIndexBuffer(6 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr)))
      return false;
    WORD* indices = nullptr;
    ib->Lock(0, 0, reinterpret_cast<void**>(&indices), 0);
    for (WORD i = 0; i < 6; i++) indices[i] = i;
    ib->Unlock();
    d->SetIndices(ib);
    for (int buffer = 0; buffer < 2; buffer++) {
      IDirect3DVertexBuffer9* vb = nullptr;
      if (FAILED(d->CreateVertexBuffer(sizeof(TLVertex) * 6, D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE,
                                       D3DPOOL_MANAGED, &vb, nullptr)))
        return false;
      const float y = buffer * 24.0f;
      const DWORD c = buffer ? 0xff00ff00u : 0xffff8000u;
      // Written again and again by the second: DXUP streams it.
      for (int write = 0; write < (buffer ? 6 : 1); write++) {
        TLVertex* v = nullptr;
        vb->Lock(0, 0, reinterpret_cast<void**>(&v), 0);
        v[0] = { 2.0f, y + 2.0f, 0.5f, 1.0f, c };
        v[1] = { 28.0f, y + 2.0f, 0.5f, 1.0f, c };
        v[2] = { 2.0f, y + 20.0f, 0.5f, 1.0f, c };
        v[3] = { 34.0f, y + 2.0f, 0.5f, 1.0f, c | 0xff };
        v[4] = { 62.0f, y + 2.0f, 0.5f, 1.0f, c | 0xff };
        v[5] = { 34.0f, y + 20.0f, 0.5f, 1.0f, c | 0xff };
        vb->Unlock();
        d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
        // Earlier writes drawn too, with the right range.
        if (write + 1 < (buffer ? 6 : 1))
          d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 6, 0, 2);
      }
      d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 2);
      d->SetStreamSource(0, nullptr, 0, 0);
      vb->Release();
    }
    d->SetIndices(nullptr);
    ib->Release();
    return true;
  }

  // L16 keeps 16 bits: two texels 0x8000 and 0x80ff, the difference times
  // 200 (0 with 8 bits), and L16 read as (L, L, L, 1).
  bool sceneL16(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* psSource = R"(
sampler s : register(s0);
float4 main(float2 t : TEXCOORD0) : COLOR {
  float4 a = tex2D(s, float2(0.25, 0.5)), b = tex2D(s, float2(0.75, 0.5));
  return t.x < 0.5 ? float4((b.x - a.x) * 200.0, (b.y - a.y) * 200.0, (b.z - a.z) * 200.0, 1) : float4(a.xyz, a.w * 0.5);
})";
    const auto psCode = compile(psSource, "ps_2_0");
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DTexture9* texture = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps))
     || FAILED(d->CreateTexture(2, 1, 1, 0, D3DFMT_L16, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    D3DLOCKED_RECT locked = {};
    texture->LockRect(0, &locked, nullptr, 0);
    static_cast<WORD*>(locked.pBits)[0] = 0x8000;
    static_cast<WORD*>(locked.pBits)[1] = 0x80ff;
    texture->UnlockRect(0);
    struct V { float x, y, z, w, u, v; };
    const V quad[4] = { { 0, 0, 0.5f, 1, 0, 0 }, { float(kWidth), 0, 0.5f, 1, 1, 0 }, { 0, float(kHeight), 0.5f, 1, 0, 1 },
                        { float(kWidth), float(kHeight), 0.5f, 1, 1, 1 } };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetPixelShader(ps);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    texture->Release();
    ps->Release();
    return true;
  }

  // What shaders read from formats with fewer than four channels (missing
  // color channels read 1 in Direct3D 9, 0 in Direct3D 10+) and from
  // A2R10G10B10 (red in the high bits): one 8x8 cell per format, its left
  // half (x, y, z), its right half (w, the bits below 8 of x, 0).
  bool sceneFormatChannels(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* psSource = R"(
sampler s : register(s0);
float4 main(float2 t : TEXCOORD0) : COLOR {
  float4 v = tex2D(s, float2(0.5, 0.5));
  return t.x < 0.5 ? float4(v.xyz, 1) : float4(v.w, frac(v.x * 255.0), 0, 1);
})";
    const auto psCode = compile(psSource, "ps_2_0");
    IDirect3DPixelShader9* ps = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    auto half = [](float f) {
      uint32_t bits; std::memcpy(&bits, &f, 4);
      return WORD(((bits >> 16) & 0x8000) | (((bits >> 23) & 255) - 112) << 10 | ((bits >> 13) & 1023));
    };
    struct Cell { D3DFORMAT format; uint8_t bytes[8]; UINT size; };
    std::vector<Cell> cells;
    auto add = [&](D3DFORMAT format, const void* data, UINT size) {
      Cell c = { format, {}, size };
      std::memcpy(c.bytes, data, size);
      cells.push_back(c);
    };
    const WORD g16r16[2] = { 0x4000, 0xc123 };
    const DWORD a2r10 = (3u << 30) | (1000u << 20) | (512u << 10) | 37u;
    const DWORD a2b10 = (2u << 30) | (37u << 20) | (512u << 10) | 1000u;
    const BYTE v8u8[2] = { 64, 32 };
    const WORD v16u16[2] = { 0x2000, 0x4567 };
    const WORD r16f = half(0.25f), g16r16f[2] = { half(0.25f), half(0.625f) };
    const float r32f = 0.375f, g32r32f[2] = { 0.375f, 0.8125f };
    const WORD l16 = 0x80ff;
    const BYTE a8 = 0xc0, l8 = 0x60, a8l8[2] = { 0x60, 0xc0 };
    const WORD a16b16[4] = { 0x1234, 0x8000, 0xfedc, 0x4000 };
    add(D3DFMT_G16R16, g16r16, 4);
    add(D3DFMT_A2R10G10B10, &a2r10, 4);
    add(D3DFMT_A2B10G10R10, &a2b10, 4);
    add(D3DFMT_V8U8, v8u8, 2);
    add(D3DFMT_V16U16, v16u16, 4);
    add(D3DFMT_R16F, &r16f, 2);
    add(D3DFMT_G16R16F, g16r16f, 4);
    add(D3DFMT_R32F, &r32f, 4);
    add(D3DFMT_G32R32F, g32r32f, 8);
    add(D3DFMT_L16, &l16, 2);
    add(D3DFMT_A8, &a8, 1);
    add(D3DFMT_L8, &l8, 1);
    add(D3DFMT_A8L8, a8l8, 2);
    add(D3DFMT_A16B16G16R16, a16b16, 8);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetPixelShader(ps);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    struct V { float x, y, z, w, u, v; };
    for (size_t i = 0; i < cells.size(); i++) {
      IDirect3DTexture9* texture = nullptr;
      if (FAILED(d->CreateTexture(1, 1, 1, 0, cells[i].format, D3DPOOL_MANAGED, &texture, nullptr)))
        continue;
      D3DLOCKED_RECT locked = {};
      texture->LockRect(0, &locked, nullptr, 0);
      std::memcpy(locked.pBits, cells[i].bytes, cells[i].size);
      texture->UnlockRect(0);
      const float x = float(i % 8) * 8.0f, y = float(i / 8) * 8.0f;
      const V quad[4] = { { x, y, 0.5f, 1, 0, 0 }, { x + 8, y, 0.5f, 1, 1, 0 }, { x, y + 8, 0.5f, 1, 0, 1 },
                          { x + 8, y + 8, 0.5f, 1, 1, 1 } };
      d->SetTexture(0, texture);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    d->SetPixelShader(nullptr);
    ps->Release();
    return true;
  }

  // Vertex element types as a shader reads them (missing components
  // (0, 0, 0, 1)): one 8x8 cell
  // per type, left half (x, y, z), right half (w, 0, 0), as value * scale +
  // offset.
  bool sceneDeclTypes(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* vsSource = R"(
float4 scale : register(c0);
float4 offset : register(c1);
struct VO { float4 p : POSITION; float4 v : TEXCOORD0; float2 t : TEXCOORD1; };
VO main(float4 p : POSITION, float4 a : TEXCOORD0, float2 t : TEXCOORD1) {
  VO o; o.p = p; o.v = a * scale + offset; o.t = t; return o;
})";
    const char* psSource = R"(
float4 main(float4 v : TEXCOORD0, float2 t : TEXCOORD1) : COLOR {
  return t.x < 0.5 ? float4(v.xyz, 1) : float4(v.w, 0, 0, 1);
})";
    const auto vsCode = compile(vsSource, "vs_3_0");
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    auto half = [](float f) {
      uint32_t bits; std::memcpy(&bits, &f, 4);
      return WORD(((bits >> 16) & 0x8000) | (((bits >> 23) & 255) - 112) << 10 | ((bits >> 13) & 1023));
    };
    struct Type { BYTE type; uint8_t bytes[16]; float scale, offset; };
    std::vector<Type> types;
    auto add = [&](BYTE type, const void* data, UINT size, float scale, float offset) {
      Type t = { type, {}, scale, offset };
      std::memcpy(t.bytes, data, size);
      types.push_back(t);
    };
    const float f4[4] = { 0.25f, 0.5f, 0.75f, 0.875f };
    const DWORD color = 0x40c08020u;
    const BYTE ubyte4[4] = { 10, 200, 30, 150 };
    const SHORT short4[4] = { 100, -200, 300, -400 };
    const SHORT short4n[4] = { 16000, -16000, 32767, -32768 };
    const WORD ushort4n[4] = { 0x4000, 0xc000, 0xffff, 0x1234 };
    const DWORD udec3 = (2u << 30) | (37u << 20) | (512u << 10) | 1000u;
    const DWORD dec3n = (1u << 30) | ((uint32_t(-511) & 1023u) << 20) | (200u << 10) | (uint32_t(-300) & 1023u);
    const WORD f16[4] = { half(0.25f), half(0.5f), half(0.75f), half(0.875f) };
    add(D3DDECLTYPE_FLOAT1, f4, 4, 1.0f, 0.0f);
    add(D3DDECLTYPE_FLOAT2, f4, 8, 1.0f, 0.0f);
    add(D3DDECLTYPE_FLOAT3, f4, 12, 1.0f, 0.0f);
    add(D3DDECLTYPE_FLOAT4, f4, 16, 1.0f, 0.0f);
    add(D3DDECLTYPE_D3DCOLOR, &color, 4, 1.0f, 0.0f);
    add(D3DDECLTYPE_UBYTE4, ubyte4, 4, 1.0f / 255.0f, 0.0f);
    add(D3DDECLTYPE_SHORT2, short4, 4, 1.0f / 1024.0f, 0.5f);
    add(D3DDECLTYPE_SHORT4, short4, 8, 1.0f / 1024.0f, 0.5f);
    add(D3DDECLTYPE_UBYTE4N, ubyte4, 4, 1.0f, 0.0f);
    add(D3DDECLTYPE_SHORT2N, short4n, 4, 0.5f, 0.5f);
    add(D3DDECLTYPE_SHORT4N, short4n, 8, 0.5f, 0.5f);
    // USHORT2N, USHORT4N, UDEC3 and DEC3N: Windows' NVIDIA driver does not
    // draw them; DXUP's self-test checks them (self_test).
    (void)ushort4n; (void)udec3; (void)dec3n;
    add(D3DDECLTYPE_FLOAT16_2, f16, 4, 1.0f, 0.0f);
    add(D3DDECLTYPE_FLOAT16_4, f16, 8, 1.0f, 0.0f);
    struct V { float x, y, z, w, u, v; uint8_t a[16]; };
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    for (size_t i = 0; i < types.size(); i++) {
      const D3DVERTEXELEMENT9 elements[] = {
        { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
        { 0, 24, types[i].type, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END(),
      };
      IDirect3DVertexDeclaration9* decl = nullptr;
      if (FAILED(d->CreateVertexDeclaration(elements, &decl)))
        continue;
      // The cell in clip space (64x48 target).
      const float x0 = float(i % 8) * 8.0f, y0 = float(i / 8) * 8.0f;
      auto cx = [](float x) { return x / 32.0f - 1.0f; };
      auto cy = [](float y) { return 1.0f - y / 24.0f; };
      V quad[4] = { { cx(x0), cy(y0), 0.5f, 1, 0, 0 }, { cx(x0 + 8), cy(y0), 0.5f, 1, 1, 0 },
                    { cx(x0), cy(y0 + 8), 0.5f, 1, 0, 1 }, { cx(x0 + 8), cy(y0 + 8), 0.5f, 1, 1, 1 } };
      for (auto& v : quad)
        std::memcpy(v.a, types[i].bytes, 16);
      const float scale[4] = { types[i].scale, types[i].scale, types[i].scale, types[i].scale };
      const float offset[4] = { types[i].offset, types[i].offset, types[i].offset, types[i].offset };
      d->SetVertexShaderConstantF(0, scale, 1);
      d->SetVertexShaderConstantF(1, offset, 1);
      d->SetVertexDeclaration(decl);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
      d->SetVertexDeclaration(nullptr);
      decl->Release();
    }
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    ps->Release();
    vs->Release();
    return true;
  }

  // Two elements of a declaration on the same bytes (UE3: COLOR0 and
  // TEXCOORD1 at one offset, lightmap coordinates): both read them.
  bool sceneAliasedElements(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float4 a : TEXCOORD0; float4 b : TEXCOORD1; };
VO main(float4 p : POSITION, float4 c : COLOR0, float4 t : TEXCOORD1, float4 t2 : TEXCOORD2) {
  VO o; o.p = p; o.a = float4(c.xy, t.xy); o.b = float4(t2.xy, c.zw); return o;
})";
    const char* psSource = R"(
float4 main(float4 a : TEXCOORD0, float4 b : TEXCOORD1, float2 v : VPOS) : COLOR {
  return v.x < 32 ? float4(a.xyz, 1) : float4(a.w, b.xy, 1);
})";
    const auto vsCode = compile(vsSource, "vs_3_0");
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 0, 16, D3DDECLTYPE_FLOAT16_2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
      { 0, 16, D3DDECLTYPE_FLOAT16_2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
      { 0, 20, D3DDECLTYPE_FLOAT16_2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 3 },
      { 0, 20, D3DDECLTYPE_FLOAT16_2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (FAILED(d->CreateVertexDeclaration(elements, &decl)))
      return false;
    auto half = [](float f) {
      uint32_t bits; std::memcpy(&bits, &f, 4);
      return WORD(((bits >> 16) & 0x8000) | (((bits >> 23) & 255) - 112) << 10 | ((bits >> 13) & 1023));
    };
    struct V { float x, y, z, w; WORD c[2], t[2]; };
    V quad[4] = { { -1, 1, 0.5f, 1 }, { 1, 1, 0.5f, 1 }, { -1, -1, 0.5f, 1 }, { 1, -1, 0.5f, 1 } };
    for (auto& v : quad) { v.c[0] = half(0.25f); v.c[1] = half(0.75f); v.t[0] = half(0.5f); v.t[1] = half(0.375f); }
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetVertexDeclaration(decl);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetVertexDeclaration(nullptr);
    decl->Release(); ps->Release(); vs->Release();
    return true;
  }

  // Unreal Engine 3's occlusion tests: boxes with color writes off and a
  // depth test against an FP16 target's own depth buffer, many queries in a
  // row, the results read after Present without a flush. Each result is
  // shown as a bar.
  // Hand-made token streams: def literals that look like comment or end
  // tokens (the shader's length is found instruction by instruction), and
  // malformed or unusual flow control. A bar per shader shows whether the
  // runtime took it; the two valid ones also draw.
  bool sceneShaderTokens(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    constexpr DWORD kPs20 = 0xffff0200u, kPs30 = 0xffff0300u, kEnd = 0x0000ffffu;
    constexpr DWORD kOC0 = 0x800f0800u, kC0 = 0xa0e40000u, kB0 = 0xe0e40800u, kL0 = 0xa0e41000u, kL1 = 0xa0e41001u;
    constexpr DWORD kDefC0 = 0xa00f0000u, kDefC1 = 0xa00f0001u;
    constexpr DWORD kMov = 0x02000001u, kDef = 0x05000051u, kIf = 0x01000028u, kEndIf = 0x0000002bu, kRet = 0x0000001cu;
    constexpr DWORD kLabel = 0x0100001eu, kCall = 0x01000019u, kRep = 0x01000026u, kEndRep = 0x00000027u;
    const std::vector<std::vector<DWORD>> shaders = {
      // 0.99999988 is 0x3f7ffffe: a comment token's low half.
      { kPs20, kDef, kDefC0, 0x3f7ffffeu, 0x3f000000u, 0x3e800000u, 0x3f800000u, kMov, kOC0, kC0, kEnd },
      // A literal equal to the end token.
      { kPs20, kDef, kDefC1, 0x0000ffffu, 0xfffffffeu, 0x0000fffeu, 0x3f800000u,
        kDef, kDefC0, 0x3e800000u, 0x3f800000u, 0x3f000000u, 0x3f800000u, kMov, kOC0, kC0, kEnd },
      // if without its operand.
      { kPs30, kMov, kOC0, kC0, 0x00000028u, kEndIf, kEnd },
      // endif without if.
      { kPs30, kMov, kOC0, kC0, kEndIf, kEnd },
      // rep closed by endif.
      { kPs30, kMov, kOC0, kC0, kRep, 0xf0e40000u, kEndIf, kEnd },
      // A subroutine with a conditional ret.
      { kPs30, kMov, kOC0, kC0, kCall, kL0, kRet, kLabel, kL0, kIf, kB0, kRet, kEndIf, kRet, kEnd },
      // A call of a missing label.
      { kPs30, kMov, kOC0, kC0, kCall, kL1, kRet, kLabel, kL0, kRet, kEnd },
      // A plain subroutine.
      { kPs30, kMov, kOC0, kC0, kCall, kL0, kRet, kLabel, kL0, kRet, kEnd },
    };
    // The ps_2_0 constants: c0 drawn as it is.
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (size_t i = 0; i < shaders.size(); i++) {
      IDirect3DPixelShader9* ps = nullptr;
      const bool created = SUCCEEDED(d->CreatePixelShader(shaders[i].data(), &ps)) && ps;
      const float y = 2.0f + float(i) * 4.0f;
      const DWORD color = created ? 0xffffffffu : 0xff404040u;
      const TLVertex bar[4] = { { 2, y, 0.5f, 1, color }, { 20, y, 0.5f, 1, color },
                                { 2, y + 3, 0.5f, 1, color }, { 20, y + 3, 0.5f, 1, color } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, bar, sizeof(TLVertex));
      if (created && i < 2) {
        d->SetPixelShader(ps);
        const TLVertex quad[4] = { { 24, y, 0.5f, 1, 0 }, { 60, y, 0.5f, 1, 0 }, { 24, y + 3, 0.5f, 1, 0 }, { 60, y + 3, 0.5f, 1, 0 } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
        d->SetPixelShader(nullptr);
      }
      if (ps) ps->Release();
    }
    return true;
  }

  // A depth texture in a fixed-function stage compares with the third
  // coordinate (shadow map): left 0.3 against 0.5, right 0.7.
  bool sceneFfpShadow(IDirect3DDevice9* d) {
    IDirect3DTexture9* depth = nullptr;
    IDirect3DSurface9 *depthSurface = nullptr, *target = nullptr, *back = nullptr, *backDepth = nullptr;
    if (FAILED(d->CreateTexture(32, 32, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8, D3DPOOL_DEFAULT, &depth, nullptr))
     || FAILED(depth->GetSurfaceLevel(0, &depthSurface))
     || FAILED(d->CreateRenderTarget(32, 32, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &target, nullptr)))
      return false;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&backDepth);
    d->SetRenderTarget(0, target);
    d->SetDepthStencilSurface(depthSurface);
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 0.5f, 0);
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(backDepth);
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff404040u, 1.0f, 0);
    d->SetTexture(0, depth);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE3(0));
    struct V { float x, y, z, rhw, u, v, w; };
    for (int i = 0; i < 2; i++) {
      const float x0 = i ? 34.0f : 2.0f, x1 = x0 + 28.0f, ref = i ? 0.7f : 0.3f;
      const V v[4] = { { x0, 8, 0.5f, 1, 0, 0, ref }, { x1, 8, 0.5f, 1, 1, 0, ref },
                       { x0, 40, 0.5f, 1, 0, 1, ref }, { x1, 40, 0.5f, 1, 1, 1, ref } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    }
    d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    back->Release(); backDepth->Release(); target->Release(); depthSurface->Release(); depth->Release();
    return true;
  }

  // Fixed-function points with their own size (D3DFVF_PSIZE).
  bool scenePointSizes(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    struct V { float x, y, z, rhw, size; DWORD color; };
    const V points[3] = { { 10, 24, 0.5f, 1, 2, 0xffff0000u }, { 30, 24, 0.5f, 1, 8, 0xff00ff00u },
                          { 50, 24, 0.5f, 1, 14, 0xff0000ffu } };
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_PSIZE | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_POINTLIST, 3, points, sizeof(V));
    return true;
  }

  // ps_1_1 tex t# with D3DTTFF_PROJECTED: the coordinates divided by w
  // whatever the count (Windows' NVIDIA Direct3D 9), w 1 for three
  // coordinates. Top: projected, not; middle: four, three coordinates;
  // bottom: three coordinates, COUNT4 and COUNT2.
  bool scenePs1Projected(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto psCode = assemble("ps_1_1\n tex t0\n mov r0, t0\n");
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DTexture9* texture = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps))
     || FAILED(d->CreateTexture(2, 2, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    D3DLOCKED_RECT locked = {};
    if (SUCCEEDED(texture->LockRect(0, &locked, nullptr, 0))) {
      const DWORD texels[4] = { 0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffffffu };
      for (int y = 0; y < 2; y++)
        std::memcpy(static_cast<BYTE*>(locked.pBits) + y * locked.Pitch, texels + y * 2, 8);
      texture->UnlockRect(0);
    }
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetPixelShader(ps);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE4(0));
    struct V { float x, y, z, rhw, u, v, s, q; };
    // (0.25, 0.75) * 4 in x, y; z 2, w 4: projected by w -> texel (0, 1) blue,
    // by z -> (0.5, 1.5) clamped -> white; not projected -> (1, 3) -> white.
    // Three coordinates (1, 3, 4): by w -> white, by z -> blue.
    auto quad = [&](float x0, float x1, DWORD flags, float row) {
      d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, flags);
      const V v[4] = { { x0, row, 0.5f, 1, 1, 3, 2, 4 }, { x1, row, 0.5f, 1, 1, 3, 2, 4 },
                       { x0, row + 10, 0.5f, 1, 1, 3, 2, 4 }, { x1, row + 10, 0.5f, 1, 1, 3, 2, 4 } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    };
    quad(2, 30, D3DTTFF_COUNT4 | D3DTTFF_PROJECTED, 2);
    quad(34, 62, D3DTTFF_COUNT4, 2);
    quad(2, 30, D3DTTFF_COUNT3 | D3DTTFF_PROJECTED, 20);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE3(0));
    struct V3 { float x, y, z, rhw, u, v, s; };
    auto quad3 = [&](float x0, float x1, DWORD flags, float row) {
      d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, flags);
      const V3 v[4] = { { x0, row, 0.5f, 1, 1, 3, 4 }, { x1, row, 0.5f, 1, 1, 3, 4 },
                        { x0, row + 10, 0.5f, 1, 1, 3, 4 }, { x1, row + 10, 0.5f, 1, 1, 3, 4 } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V3));
    };
    quad3(34, 62, D3DTTFF_COUNT3 | D3DTTFF_PROJECTED, 20);
    quad3(2, 30, D3DTTFF_COUNT4 | D3DTTFF_PROJECTED, 34);
    quad3(34, 62, D3DTTFF_COUNT2 | D3DTTFF_PROJECTED, 34);
    d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    ps->Release();
    texture->Release();
    return true;
  }

  // YUY2 and UYVY surfaces (video) copied onto the back buffer: two pixels
  // share U and V; Y, U and V vary apart (BT.601 full range on Windows).
  // Top YUY2, bottom UYVY; 1:1, or stretched 3 times as wide (filtered
  // whatever the filter).
  bool yuvSurfaces(IDirect3DDevice9* d, bool stretch) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    IDirect3DSurface9* back = nullptr;
    if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)))
      return false;
    int half = 0;
    for (D3DFORMAT format : { D3DFMT_YUY2, D3DFMT_UYVY }) {
      IDirect3DSurface9* surface = nullptr;
      if (FAILED(d->CreateOffscreenPlainSurface(16, 8, format, D3DPOOL_DEFAULT, &surface, nullptr))) {
        half++;
        continue;
      }
      D3DLOCKED_RECT locked = {};
      if (SUCCEEDED(surface->LockRect(&locked, nullptr, 0))) {
        for (UINT y = 0; y < 8; y++) {
          BYTE* row = static_cast<BYTE*>(locked.pBits) + y * locked.Pitch;
          for (UINT pair = 0; pair < 8; pair++) {
            const BYTE y0 = BYTE(16 + pair * 28 + y * 3), y1 = BYTE(y0 + 9);
            const BYTE u = BYTE(40 + y * 22), v = BYTE(60 + ((y * 3) % 8) * 21);
            BYTE* p = row + pair * 4;
            if (format == D3DFMT_YUY2) { p[0] = y0; p[1] = u; p[2] = y1; p[3] = v; }
            else { p[0] = u; p[1] = y0; p[2] = v; p[3] = y1; }
          }
        }
        surface->UnlockRect();
      }
      const RECT dest = { 0, LONG(half * 24), stretch ? 48 : 16, LONG(half * 24 + 8) };
      d->StretchRect(surface, nullptr, back, &dest, D3DTEXF_POINT);
      surface->Release();
      half++;
    }
    back->Release();
    return true;
  }

  bool sceneYuvSurfaces(IDirect3DDevice9* d) { return yuvSurfaces(d, false); }
  bool sceneYuvStretch(IDirect3DDevice9* d) { return yuvSurfaces(d, true); }

  // Clear inside the scissor rectangle when the scissor test is on, and
  // rectangles with a count of 0 clear nothing.
  bool sceneClearRules(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    const RECT scissor = { 10, 8, 30, 24 };
    d->SetScissorRect(&scissor);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff00ff00u, 1.0f, 0);
    const D3DRECT partly = { 20, 16, 50, 40 };
    d->Clear(1, &partly, D3DCLEAR_TARGET, 0xff0000ffu, 1.0f, 0);
    d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    const D3DRECT ignored = { 40, 4, 60, 14 };
    d->Clear(0, &ignored, D3DCLEAR_TARGET, 0xffff0000u, 1.0f, 0);
    return true;
  }

  // MultiplyTransform: the given matrix times the current one. Bars: white
  // for that order, gray for the other, dark for neither.
  bool sceneMultiplyTransform(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    D3DMATRIX a = {}, b = {};
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 4; c++) {
        a.m[r][c] = float(r * 4 + c + 1);
        b.m[r][c] = float((r + 2) * (c + 1) % 7) - 3.0f;
      }
    auto product = [](const D3DMATRIX& x, const D3DMATRIX& y) {
      D3DMATRIX p = {};
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
          for (int k = 0; k < 4; k++)
            p.m[r][c] += x.m[r][k] * y.m[k][c];
      return p;
    };
    const D3DMATRIX ba = product(b, a), ab = product(a, b);
    int i = 0;
    for (D3DTRANSFORMSTATETYPE state : { D3DTS_WORLD, D3DTS_VIEW, D3DTS_PROJECTION, D3DTS_TEXTURE0 }) {
      D3DMATRIX result = {};
      d->SetTransform(state, &a);
      d->MultiplyTransform(state, &b);
      d->GetTransform(state, &result);
      const DWORD color = std::memcmp(&result, &ba, sizeof(result)) == 0 ? 0xffffffffu
                        : std::memcmp(&result, &ab, sizeof(result)) == 0 ? 0xff808080u : 0xff202020u;
      const D3DRECT bar = { 2, 2 + i * 4, 20, 5 + i * 4 };
      d->Clear(1, &bar, D3DCLEAR_TARGET, color, 1.0f, 0);
      i++;
    }
    return true;
  }

  // Reset while the application holds the back buffer or the automatic
  // depth buffer fails; holding the swap chain does not stop it. Bars:
  // white where Reset succeeded.
  bool sceneResetHeld(IDirect3DDevice9* d) {
    d->EndScene();
    IDirect3DSwapChain9* chain = nullptr;
    D3DPRESENT_PARAMETERS params = {};
    if (FAILED(d->GetSwapChain(0, &chain)) || FAILED(chain->GetPresentParameters(&params)))
      return false;
    HRESULT results[4] = {};
    IDirect3DSurface9* back = nullptr;
    d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back);
    D3DPRESENT_PARAMETERS p = params;
    results[0] = d->Reset(&p);              // back buffer and swap chain held
    if (back) back->Release();
    p = params;
    results[1] = d->Reset(&p);              // swap chain held
    chain->Release();
    IDirect3DSurface9* depth = nullptr;
    d->GetDepthStencilSurface(&depth);
    p = params;
    results[2] = d->Reset(&p);              // automatic depth buffer held
    if (depth) depth->Release();
    p = params;
    results[3] = d->Reset(&p);              // nothing held
    d->BeginScene();
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    for (int i = 0; i < 4; i++) {
      const D3DRECT bar = { 2, 2 + i * 4, 20, 5 + i * 4 };
      d->Clear(1, &bar, D3DCLEAR_TARGET, SUCCEEDED(results[i]) ? 0xffffffffu : 0xff404040u, 1.0f, 0);
    }
    return true;
  }

  bool sceneOcclusionBoxes(IDirect3DDevice9* d) {
    IDirect3DSurface9 *back = nullptr, *backDepth = nullptr, *target = nullptr, *depth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&backDepth);
    IDirect3DSurface9 *half = nullptr, *halfDepth = nullptr, *readback = nullptr;
    if (FAILED(d->CreateRenderTarget(kWidth, kHeight, D3DFMT_A16B16G16R16F, D3DMULTISAMPLE_NONE, 0, FALSE, &target, nullptr))
     || FAILED(d->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, &readback, nullptr))
     || FAILED(d->CreateDepthStencilSurface(kWidth, kHeight, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &depth, nullptr))
     || FAILED(d->CreateRenderTarget(kWidth / 2, kHeight / 2, D3DFMT_A16B16G16R16F, D3DMULTISAMPLE_NONE, 0, FALSE, &half, nullptr))
     || FAILED(d->CreateDepthStencilSurface(kWidth / 2, kHeight / 2, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &halfDepth,
                                           nullptr)))
      return false;
    // The game's shader: w of the FLOAT3 position read from the stream.
    const auto vsCode = assemble("vs_3_0\n dcl_position v0\n dcl_position o0\n mul r0, c1, v0.y\n"
      " mad r0, c0, v0.x, r0\n mad r0, c2, v0.z, r0\n mad o0, c3, v0.w, r0\n");
    const auto psCode = compile("float4 main() : COLOR { return float4(1, 0.5, 0.25, 1); }", "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (FAILED(d->CreateVertexDeclaration(elements, &decl)))
      return false;
    // The view-projection, its rows in c0-c3.
    const D3DMATRIX proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 100.0f);
    float columns[16];
    std::memcpy(columns, &proj, sizeof(columns));
    // The boxes: in front of the wall, behind it, beside it, around the
    // camera, through it, far away, partly outside the view.
    struct Box { float x, y, z, h; };
    const Box boxes[] = { { -1.5f, 0.5f, 3, 0.5f }, { -1.5f, -0.5f, 8, 0.6f }, { 1.5f, 0, 8, 0.7f }, { 0, 0, 0, 2 },
                          { -0.3f, 0.2f, 5, 1 }, { 3, 2, 30, 0.8f }, { 2.6f, -1.2f, 4, 1 } };
    const WORD indices[36] = { 0, 1, 2, 2, 1, 3, 4, 6, 5, 5, 6, 7, 0, 2, 4, 4, 2, 6,
                               1, 5, 3, 3, 5, 7, 0, 4, 1, 1, 4, 5, 2, 3, 6, 6, 3, 7 };
    std::vector<IDirect3DQuery9*> queries(2 * (sizeof(boxes) / sizeof(boxes[0])));
    for (auto& query : queries)
      if (FAILED(d->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query)))
        return false;
    std::vector<DWORD> results;
    // As the game polls the last frame's result before testing again:
    // without a flush first.
    auto poll = [&](IDirect3DQuery9* query) {
      DWORD pixels = 0;
      HRESULT hr = S_FALSE;
      for (int tries = 0; tries < 200 && (hr = query->GetData(&pixels, sizeof(pixels), 0)) == S_FALSE; tries++)
        Sleep(1);
      while (hr == S_FALSE)
        hr = query->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH);
      results.push_back(hr == S_OK ? pixels : ~0u);
    };
    const float wall[4][3] = { { -10, 10, 5 }, { 0, 10, 5 }, { -10, -10, 5 }, { 0, -10, 5 } };
    const float screen[4][3] = { { -1, 1, 0.5f }, { 1, 1, 0.5f }, { -1, -1, 0.5f }, { 1, -1, 0.5f } };
    const float identityRows[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    // Three frames: the queries tested in each, read in the next.
    for (int frame = 0; frame < 3; frame++) {
      if (frame) {
        d->EndScene();
        d->Present(nullptr, nullptr, nullptr, nullptr);
        d->BeginScene();
      }
      d->SetRenderTarget(0, target);
      d->SetDepthStencilSurface(depth);
      d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
      d->SetVertexDeclaration(decl);
      d->SetVertexShader(vs);
      d->SetPixelShader(ps);
      d->SetVertexShaderConstantF(0, columns, 4);
      d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
      d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
      d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
      d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
      d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      // The occluder: the left half at depth 5.
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, wall, 12);
      // A pass at half size with its own depth, then back: a quad over
      // everything without the depth test, as the game draws between.
      d->SetRenderTarget(0, half);
      d->SetDepthStencilSurface(halfDepth);
      d->SetVertexShaderConstantF(0, identityRows, 4);
      d->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, screen, 12);
      d->SetRenderTarget(0, target);
      d->SetDepthStencilSurface(depth);
      d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
      d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
      d->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, screen, 12);
      d->SetVertexShaderConstantF(0, columns, 4);
      d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
      d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
      d->SetRenderState(D3DRS_CULLMODE, D3DCULL_CW);
      size_t next = 0;
      for (int round = 0; round < 2; round++) {
        for (const Box& b : boxes) {
          const float o = round * 0.07f, h = b.h;
          float v[8][3];
          for (int i = 0; i < 8; i++) {
            v[i][0] = b.x + o + ((i & 1) ? h : -h);
            v[i][1] = b.y - o + ((i & 2) ? -h : h);
            v[i][2] = b.z + ((i & 4) ? h : -h);
          }
          IDirect3DQuery9* query = queries[next++];
          if (frame)
            poll(query);
          query->Issue(D3DISSUE_BEGIN);
          d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLELIST, 0, 8, 12, indices, D3DFMT_INDEX16, v, 12);
          // In the last frame the second round reads the target back while
          // the query runs (a submission in the middle).
          if (frame == 2 && round == 1)
            d->GetRenderTargetData(target, readback);
          query->Issue(D3DISSUE_END);
          // The last frame waits for each result right away.
          if (frame == 2) {
            DWORD pixels = 0;
            while (query->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH) == S_FALSE) {}
            results.push_back(pixels);
          }
        }
      }
      // The next pass.
      d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xf);
      d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      d->SetRenderTarget(0, back);
      d->SetDepthStencilSurface(backDepth);
    }
    for (auto* query : queries)
      query->Release();
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetVertexDeclaration(nullptr);
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (size_t i = 0; i < results.size(); i++) {
      const bool done = results[i] != ~0u;
      const float width = done ? float(results[i]) * kWidth / float(kWidth * kHeight) : 0.0f;
      const float y = float(i) + 3.0f;
      const DWORD color = done ? 0xffffffffu : 0xffff0000u;
      const TLVertex bar[4] = { { 0, y, 0.5f, 1, color }, { width + 1, y, 0.5f, 1, color },
                                { 0, y + 1, 0.5f, 1, color }, { width + 1, y + 1, 0.5f, 1, color } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, bar, sizeof(TLVertex));
    }
    decl->Release(); ps->Release(); vs->Release();
    target->Release(); depth->Release(); half->Release(); halfDepth->Release(); readback->Release();
    back->Release(); backDepth->Release();
    return true;
  }

  bool sceneInstancing(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; };
VO main(float2 p : POSITION, float4 offset : TEXCOORD1, float4 c : COLOR0) {
  VO o; o.p = float4(p * 0.2 + offset.xy, 0.5, 1); o.c = c; return o;
})";
    const char* psSource = "float4 main(float4 c : COLOR0) : COLOR { return c; }";
    const auto vsCode = compile(vsSource, "vs_3_0");
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 1, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },
      { 1, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    d->CreateVertexDeclaration(elements, &decl);
    const float shape[] = { -1, 1, 1, 1, -1, -1, 1, -1 };
    struct Instance { float x, y, z, w; DWORD c; };
    const Instance instances[] = { { -0.6f, 0.5f, 0, 0, 0xffff0000u }, { 0.0f, 0.0f, 0, 0, 0xff00ff00u },
                                   { 0.6f, -0.5f, 0, 0, 0xff0000ffu }, { -0.5f, -0.6f, 0, 0, 0xffffff00u } };
    const WORD indices[] = { 0, 1, 2, 1, 3, 2 };
    IDirect3DVertexBuffer9 *vb0 = nullptr, *vb1 = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    void* data;
    d->CreateVertexBuffer(sizeof(shape), 0, 0, D3DPOOL_MANAGED, &vb0, nullptr);
    vb0->Lock(0, 0, &data, 0); std::memcpy(data, shape, sizeof(shape)); vb0->Unlock();
    d->CreateVertexBuffer(sizeof(instances), 0, 0, D3DPOOL_MANAGED, &vb1, nullptr);
    vb1->Lock(0, 0, &data, 0); std::memcpy(data, instances, sizeof(instances)); vb1->Unlock();
    d->CreateIndexBuffer(sizeof(indices), 0, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr);
    ib->Lock(0, 0, &data, 0); std::memcpy(data, indices, sizeof(indices)); ib->Unlock();
    d->SetVertexDeclaration(decl);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetStreamSource(0, vb0, 0, 8);
    d->SetStreamSource(1, vb1, 0, sizeof(Instance));
    d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | 4);
    d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1);
    d->SetIndices(ib);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
    // Instances appended to a dynamic buffer draw by draw (StarCraft II's
    // particles): 3 instances, then 4 with every element used twice, then 2.
    IDirect3DVertexBuffer9* ring = nullptr;
    if (SUCCEEDED(d->CreateVertexBuffer(64 * sizeof(Instance), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &ring,
                                        nullptr))) {
      struct Draw { UINT count, divider; DWORD flags; };
      const Draw draws[3] = { { 3, 1, D3DLOCK_DISCARD }, { 4, 2, D3DLOCK_NOOVERWRITE }, { 2, 1, D3DLOCK_NOOVERWRITE } };
      UINT used = 0;
      for (int i = 0; i < 3; i++) {
        const UINT elements = (draws[i].count + draws[i].divider - 1) / draws[i].divider;
        Instance* written = nullptr;
        if (FAILED(ring->Lock(used * sizeof(Instance), elements * sizeof(Instance), reinterpret_cast<void**>(&written), draws[i].flags)))
          break;
        for (UINT e = 0; e < elements; e++) {
          const float x = -0.8f + 0.3f * float(e) + 0.1f * float(i), y = 0.8f - 0.25f * float(i);
          written[e] = { x, y, 0, 0, 0xff000000u | (0x40u << (8 * (e % 3))) | (0x30u * DWORD(i + 1)) };
        }
        ring->Unlock();
        d->SetStreamSource(1, ring, used * sizeof(Instance), sizeof(Instance));
        d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | draws[i].count);
        d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | draws[i].divider);
        d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
        used += elements;
      }
      d->SetStreamSource(1, nullptr, 0, 0);
      ring->Release();
    }
    d->SetStreamSourceFreq(0, 1);
    d->SetStreamSourceFreq(1, 1);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetStreamSource(1, nullptr, 0, 0);
    d->SetIndices(nullptr);
    ib->Release(); vb1->Release(); vb0->Release(); decl->Release(); ps->Release(); vs->Release();
    return true;
  }

  // A dynamic buffer discarded draw by draw (sprites, particle systems):
  // each draw shows what its lock wrote, also while draws recorded before
  // still read the buffer (DXUP's worker thread gives discarding locks new
  // memory). No-overwrite appends and plain locks between them; then a
  // managed buffer read back as written.
  bool sceneDiscardMany(IDirect3DDevice9* d) {
    struct P { float x, y, z, rhw; DWORD color; };
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    IDirect3DVertexBuffer9* vb = nullptr;
    if (FAILED(d->CreateVertexBuffer(16 * sizeof(P), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr)))
      return false;
    d->SetStreamSource(0, vb, 0, sizeof(P));
    bool ok = true;
    d->BeginScene();
    // 48 cells of 8x8 pixels, four to a discard.
    for (int cell = 0; cell < 48 && ok; cell++) {
      const DWORD color = 0xff000000u | (DWORD(cell * 5) << 16) | (DWORD(255 - cell * 5) << 8) | DWORD((cell * 37) & 255);
      const int slot = cell % 4;
      const DWORD flags = cell % 7 == 6 ? 0 : slot ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD;
      P* v = nullptr;
      if (FAILED(vb->Lock(slot * 4 * sizeof(P), 4 * sizeof(P), reinterpret_cast<void**>(&v), flags))) {
        ok = false;
        break;
      }
      const float x = float(cell % 8) * 8.0f, y = float(cell / 8) * 8.0f;
      v[0] = { x, y, 0.5f, 1, color };
      v[1] = { x + 8, y, 0.5f, 1, color };
      v[2] = { x, y + 8, 0.5f, 1, color };
      v[3] = { x + 8, y + 8, 0.5f, 1, color };
      vb->Unlock();
      d->DrawPrimitive(D3DPT_TRIANGLESTRIP, slot * 4, 2);
    }
    d->EndScene();
    d->SetStreamSource(0, nullptr, 0, 0);
    vb->Release();
    IDirect3DVertexBuffer9* managed = nullptr;
    if (ok && SUCCEEDED(d->CreateVertexBuffer(256, 0, 0, D3DPOOL_MANAGED, &managed, nullptr))) {
      uint8_t* bytes = nullptr;
      if (SUCCEEDED(managed->Lock(0, 0, reinterpret_cast<void**>(&bytes), 0))) {
        for (int i = 0; i < 256; i++)
          bytes[i] = uint8_t(i * 7);
        managed->Unlock();
      }
      if (SUCCEEDED(managed->Lock(64, 64, reinterpret_cast<void**>(&bytes), D3DLOCK_READONLY))) {
        for (int i = 0; i < 64 && ok; i++)
          ok = bytes[i] == uint8_t((i + 64) * 7);
        managed->Unlock();
      }
      managed->Release();
    }
    return ok;
  }

  bool sceneStateBlock(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->BeginStateBlock();
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
    IDirect3DStateBlock9* additive = nullptr;
    d->EndStateBlock(&additive);
    IDirect3DStateBlock9* saved = nullptr;
    d->CreateStateBlock(D3DSBT_ALL, &saved);
    additive->Apply();
    fullscreenTL(d, 0xff400000u);
    fullscreenTL(d, 0xff004000u);
    saved->Apply();
    const TLVertex tri[3] = {
      { 4.0f, 4.0f, 0.5f, 1.0f, 0xff0000ffu }, { 40.0f, 4.0f, 0.5f, 1.0f, 0xff0000ffu }, { 4.0f, 40.0f, 0.5f, 1.0f, 0xff0000ffu },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    additive->Release();
    saved->Release();
    return true;
  }

  // D3DRS_WRAPn (texture coordinates take the short way around the texture)
  // and D3DRS_MULTISAMPLEMASK on a multisampled target.
  bool sceneWrapAndMask(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(16, 16, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    D3DLOCKED_RECT rect;
    texture->LockRect(0, &rect, nullptr, 0);
    for (DWORD y = 0; y < 16; y++)
      for (DWORD x = 0; x < 16; x++)
        reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = 0xff000000u | x * 0x100000u | y * 0x1000u | 0x40u;
    texture->UnlockRect(0);
    d->SetTexture(0, texture);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    auto quad = [&](float x, float y) {
      const struct { float x, y, z, rhw, u, v; } v[4] = {
        { x, y, 0.5f, 1.0f, 0.89f, 0.12f }, { x + 14, y, 0.5f, 1.0f, 0.13f, 0.12f },
        { x, y + 14, 0.5f, 1.0f, 0.89f, 0.92f }, { x + 14, y + 14, 0.5f, 1.0f, 0.13f, 0.92f },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
    };
    const DWORD wraps[4] = { 0, D3DWRAP_U, D3DWRAP_V, D3DWRAP_U | D3DWRAP_V };
    for (int i = 0; i < 4; i++) {
      d->SetRenderState(D3DRS_WRAP0, wraps[i]);
      quad(float(i * 16), 0.0f);
    }
    d->SetRenderState(D3DRS_WRAP0, 0);
    d->SetTexture(0, nullptr);
    texture->Release();
    IDirect3DSurface9* back = nullptr;
    IDirect3DSurface9* target = nullptr;
    d->GetRenderTarget(0, &back);
    const DWORD masks[4] = { 0xffffffffu, 0x1u, 0x3u, 0x0u };
    for (int i = 0; i < 4 && SUCCEEDED(d->CreateRenderTarget(16, 16, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &target, nullptr)); i++) {
      IDirect3DSurface9* depth = nullptr;
      d->GetDepthStencilSurface(&depth);
      d->SetDepthStencilSurface(nullptr);
      d->SetRenderTarget(0, target);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      d->SetRenderState(D3DRS_MULTISAMPLEMASK, masks[i]);
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
      const struct { float x, y, z, rhw; DWORD color; } v[4] = {
        { 0, 0, 0.5f, 1.0f, 0xffffffffu }, { 16, 0, 0.5f, 1.0f, 0xffffffffu }, { 0, 16, 0.5f, 1.0f, 0xffffffffu }, { 16, 16, 0.5f, 1.0f, 0xffffffffu },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
      d->SetRenderState(D3DRS_MULTISAMPLEMASK, 0xffffffffu);
      d->SetRenderTarget(0, back);
      d->SetDepthStencilSurface(depth);
      if (depth) depth->Release();
      const RECT to = { i * 16, 24, i * 16 + 16, 40 };
      d->StretchRect(target, nullptr, back, &to, D3DTEXF_NONE);
      target->Release();
    }
    back->Release();
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    return true;
  }

  // AMD's alpha to coverage (point size 'A2M1', off with 'A2M0'): on
  // multisampled targets the alpha is the share of samples drawn and the
  // alpha test is off; NVIDIA's ('ATOC') has no effect on AMD.
  bool sceneAlphaToCoverage(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DSurface9* back = nullptr;
    IDirect3DSurface9* depth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetDepthStencilSurface(nullptr);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    d->SetRenderState(D3DRS_ALPHAREF, 0x80);
    d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATEREQUAL);
    IDirect3DPixelShader9* shader = nullptr;
    const DWORD code[] = { 0xffff0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0x800f0800, 0x90e40000, 0x0000ffff };   // dcl v0; mov oC0, v0
    d->CreatePixelShader(code, &shader);
    const DWORD on = MAKEFOURCC('A', '2', 'M', '1'), off = MAKEFOURCC('A', '2', 'M', '0');
    const D3DMULTISAMPLE_TYPE types[4] = { D3DMULTISAMPLE_NONE, D3DMULTISAMPLE_2_SAMPLES, D3DMULTISAMPLE_4_SAMPLES, D3DMULTISAMPLE_8_SAMPLES };
    for (int t = 0; t < 4; t++) {
      IDirect3DSurface9* target = nullptr;
      if (FAILED(d->CreateRenderTarget(64, 12, D3DFMT_X8R8G8B8, types[t], 0, FALSE, &target, nullptr)))
        continue;
      d->SetRenderTarget(0, target);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      // Six rows: on; on with the alpha test; off again with the test; on
      // and the point size set to a number; with a shader; ATOC.
      for (int row = 0; row < 6; row++) {
        d->SetRenderState(D3DRS_POINTSIZE, row == 2 || row == 5 ? off : on);
        if (row == 3) {
          const float size = 1.0f;
          d->SetRenderState(D3DRS_POINTSIZE, *reinterpret_cast<const DWORD*>(&size));
        }
        d->SetRenderState(D3DRS_ADAPTIVETESS_Y, row == 5 ? MAKEFOURCC('A', 'T', 'O', 'C') : 0);
        d->SetRenderState(D3DRS_ALPHATESTENABLE, row == 1 || row == 2 || row == 4 || row == 5);
        d->SetPixelShader(row == 4 ? shader : nullptr);
        for (int i = 0; i < 16; i++) {
          // (Direct3D 12's drivers dither alphas between two counts of
          // samples, Direct3D 9's do not: only those they agree on.)
          static const WORD drawn[4] = { 0xffff, 0x8181, 0x1111, 0x0 };
          if (!((drawn[t] >> i) & 1))
            continue;
          const DWORD color = (DWORD(i * 16 + 7) << 24) | 0xffffffu;
          const float x = float(i * 4) - 0.5f, y = float(row * 2) - 0.5f;
          const struct { float x, y, z, rhw; DWORD color; } v[4] = {
            { x, y, 0.5f, 1.0f, color }, { x + 4, y, 0.5f, 1.0f, color }, { x, y + 2, 0.5f, 1.0f, color }, { x + 4, y + 2, 0.5f, 1.0f, color },
          };
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
        }
      }
      d->SetPixelShader(nullptr);
      d->SetRenderState(D3DRS_POINTSIZE, off);
      d->SetRenderState(D3DRS_ADAPTIVETESS_Y, 0);
      d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
      const RECT to = { 0, t * 12, 64, t * 12 + 12 };
      d->StretchRect(target, nullptr, back, &to, D3DTEXF_NONE);
      d->SetRenderTarget(0, back);
      target->Release();
    }
    if (shader) shader->Release();
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(depth);
    if (depth) depth->Release();
    back->Release();
    return true;
  }

  // AMD's depth textures read as they are (DF24, DF16, and INTZ), and its
  // Fetch4 (sampler state 'GET4', off with 'GET1'): texld takes the texel
  // and those right of and below it, of formats with one channel.
  bool sceneFetch4(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const DWORD get4 = MAKEFOURCC('G', 'E', 'T', '4'), get1 = MAKEFOURCC('G', 'E', 'T', '1');
    IDirect3DPixelShader9* ps[2] = {};
    const auto two = compile("sampler2D s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2D(s, t); }", "ps_2_0");
    const auto three = compile("sampler2D s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR {"
                               " return tex2Dproj(s, float4(t * 0.5f, 0.5f, 0.5f)); }", "ps_3_0");
    if (two.empty() || three.empty() || FAILED(d->CreatePixelShader(two.data(), &ps[0])) || FAILED(d->CreatePixelShader(three.data(), &ps[1])))
      return false;
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    IDirect3DSurface9 *back = nullptr, *depth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    const D3DFORMAT formats[7] = { D3DFORMAT(MAKEFOURCC('D', 'F', '2', '4')), D3DFORMAT(MAKEFOURCC('D', 'F', '1', '6')),
                                   D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z')), D3DFMT_R32F, D3DFMT_L8, D3DFMT_L16, D3DFMT_A8R8G8B8 };
    IDirect3D9* api = nullptr;
    d->GetDirect3D(&api);
    for (int f = 0; f < 7; f++) {
      IDirect3DTexture9* texture = nullptr;
      if (f < 2 && FAILED(api->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, formats[f])))
        continue;   // (NVIDIA)
      if (f < 3) {
        IDirect3DSurface9 *level = nullptr, *color = nullptr;
        if (FAILED(d->CreateTexture(8, 8, 1, D3DUSAGE_DEPTHSTENCIL, formats[f], D3DPOOL_DEFAULT, &texture, nullptr)))
          continue;
        texture->GetSurfaceLevel(0, &level);
        d->CreateRenderTarget(8, 8, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &color, nullptr);
        d->SetRenderTarget(0, color);
        d->SetDepthStencilSurface(level);
        d->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
        d->SetRenderState(D3DRS_ZENABLE, TRUE);
        d->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
        d->SetFVF(D3DFVF_XYZRHW);
        for (int i = 0; i < 64; i++) {
          const float x = float(i % 8) - 0.5f, y = float(i / 8) - 0.5f, z = float((i * 37) % 64) / 64.0f;
          const float q[4][4] = { { x, y, z, 1 }, { x + 1, y, z, 1 }, { x, y + 1, z, 1 }, { x + 1, y + 1, z, 1 } };
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
        }
        d->SetRenderTarget(0, back);
        d->SetDepthStencilSurface(depth);
        d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
        level->Release();
        if (color) color->Release();
      } else {
        if (FAILED(d->CreateTexture(8, 8, 1, 0, formats[f], D3DPOOL_MANAGED, &texture, nullptr)))
          continue;
        D3DLOCKED_RECT rect;
        texture->LockRect(0, &rect, nullptr, 0);
        for (int i = 0; i < 64; i++) {
          BYTE* row = static_cast<BYTE*>(rect.pBits) + (i / 8) * rect.Pitch;
          const int value = (i * 37) % 64;
          if (f == 3) reinterpret_cast<float*>(row)[i % 8] = float(value) / 64.0f;
          else if (f == 4) row[i % 8] = BYTE(value * 4);
          else if (f == 5) reinterpret_cast<WORD*>(row)[i % 8] = WORD(value * 1024);
          else reinterpret_cast<DWORD*>(row)[i % 8] = 0xff000000u | DWORD(value * 4) * 0x10203u;
        }
        texture->UnlockRect(0);
      }
      d->SetRenderState(D3DRS_ZENABLE, FALSE);
      d->SetTexture(0, texture);
      d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
      d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
      // Rows: point sampled; Fetch4 with both shaders; a bias set after it
      // (still four); off.
      for (int row = 0; row < 5; row++) {
        d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, row == 0 || row == 4 ? get1 : get4);
        if (row == 3) d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
        const DWORD filter = row == 4 ? D3DTEXF_LINEAR : D3DTEXF_POINT;
        d->SetSamplerState(0, D3DSAMP_MINFILTER, filter);
        d->SetSamplerState(0, D3DSAMP_MAGFILTER, filter);
        d->SetPixelShader(ps[row == 2]);
        // (A pixel's texel away from the texels' edges.)
        const float x = float(f * 9) - 0.5f, y = float(row * 9) - 0.5f, o = 0.2f / 8.0f;
        const struct { float x, y, z, rhw, u, v; } v[4] = {
          { x, y, 0.5f, 1.0f, -o, -o }, { x + 8, y, 0.5f, 1.0f, 1.0f - o, -o }, { x, y + 8, 0.5f, 1.0f, -o, 1.0f - o },
          { x + 8, y + 8, 0.5f, 1.0f, 1.0f - o, 1.0f - o },
        };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
      }
      d->SetPixelShader(nullptr);
      d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, get1);
      d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    api->Release();
    back->Release();
    if (depth) depth->Release();
    for (auto* shader : ps) shader->Release();
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    return true;
  }

  // AMD's depth resolve ('RESZ', triggered by a point size): the average
  // of a pixel's depth samples in the depth texture of sampler 0.
  bool sceneDepthResolve(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3D9* api = nullptr;
    d->GetDirect3D(&api);
    const bool offered = SUCCEEDED(api->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE,
                                                          D3DFORMAT(MAKEFOURCC('R', 'E', 'S', 'Z'))));
    api->Release();
    if (!offered)
      return true;   // (NVIDIA)
    const auto code = compile("sampler2D s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2D(s, t).rrrr; }", "ps_2_0");
    IDirect3DPixelShader9* shader = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &shader)))
      return false;
    IDirect3DSurface9 *back = nullptr, *depth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    const D3DFORMAT intz = D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z')), df16 = D3DFORMAT(MAKEFOURCC('D', 'F', '1', '6'));
    const struct { D3DFORMAT depth, texture; D3DMULTISAMPLE_TYPE samples; } cases[4] = {
      { D3DFMT_D24S8, intz, D3DMULTISAMPLE_4_SAMPLES }, { D3DFMT_D24X8, intz, D3DMULTISAMPLE_2_SAMPLES },
      { D3DFMT_D16, df16, D3DMULTISAMPLE_8_SAMPLES }, { D3DFMT_D24S8, intz, D3DMULTISAMPLE_NONE },
    };
    for (int i = 0; i < 4; i++) {
      IDirect3DSurface9 *color = nullptr, *samples = nullptr;
      IDirect3DTexture9* texture = nullptr;
      if (SUCCEEDED(d->CreateRenderTarget(16, 16, D3DFMT_A8R8G8B8, cases[i].samples, 0, FALSE, &color, nullptr))
       && SUCCEEDED(d->CreateDepthStencilSurface(16, 16, cases[i].depth, cases[i].samples, 0, FALSE, &samples, nullptr))
       && SUCCEEDED(d->CreateTexture(16, 16, 1, D3DUSAGE_DEPTHSTENCIL, cases[i].texture, D3DPOOL_DEFAULT, &texture, nullptr))) {
        d->SetRenderTarget(0, color);
        d->SetDepthStencilSurface(samples);
        d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 0.9f, 0);
        d->SetRenderState(D3DRS_ZENABLE, TRUE);
        d->SetFVF(D3DFVF_XYZRHW);
        for (int k = 0; k < 9; k++) {
          // Samples of their own depths on the left, a slope on the right.
          d->SetRenderState(D3DRS_MULTISAMPLEMASK, k < 8 ? 1u << k : 0xffffffffu);
          const float x0 = k < 8 ? -1.0f : 8.0f, x1 = k < 8 ? 8.0f : 17.0f, z0 = k < 8 ? 0.1f * float(k + 1) : 0.05f, z1 = k < 8 ? z0 : 0.55f;
          const float q[4][4] = { { x0, -1, z0, 1 }, { x1, -1, z1, 1 }, { x0, 17, z0, 1 }, { x1, 17, z1, 1 } };
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
        }
        // As AMD describes it: the texture bound with a draw, then the code.
        d->SetTexture(0, texture);
        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        d->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
        const float point[4] = { 0, 0, 0, 1 };
        d->DrawPrimitiveUP(D3DPT_POINTLIST, 1, point, sizeof(point));
        d->SetRenderState(D3DRS_ZENABLE, TRUE);
        d->SetRenderState(D3DRS_COLORWRITEENABLE, 15);
        d->SetRenderState(D3DRS_POINTSIZE, 0x7fa05000);
        d->SetRenderState(D3DRS_POINTSIZE, 0);
        d->SetRenderTarget(0, back);
        d->SetDepthStencilSurface(depth);
        d->SetRenderState(D3DRS_ZENABLE, FALSE);
        d->SetPixelShader(shader);
        d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        const float x = float(i * 16) - 0.5f;
        const float q[4][6] = { { x, -0.5f, 0.5f, 1, 0, 0 }, { x + 16, -0.5f, 0.5f, 1, 1, 0 }, { x, 15.5f, 0.5f, 1, 0, 1 },
                                { x + 16, 15.5f, 0.5f, 1, 1, 1 } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
        d->SetPixelShader(nullptr);
        d->SetTexture(0, nullptr);
      }
      if (texture) texture->Release();
      if (samples) samples->Release();
      if (color) color->Release();
    }
    const float one = 1.0f;
    d->SetRenderState(D3DRS_POINTSIZE, *reinterpret_cast<const DWORD*>(&one));
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    back->Release();
    if (depth) depth->Release();
    shader->Release();
    return true;
  }

  // Whether the scenes run on an AMD GPU, whose driver offers other formats
  // than NVIDIA's.
  bool onAmd(IDirect3DDevice9* d) {
    IDirect3D9* d3d = nullptr;
    D3DADAPTER_IDENTIFIER9 id = {};
    if (SUCCEEDED(d->GetDirect3D(&d3d))) {
      d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &id);
      d3d->Release();
    }
    return id.VendorId == 0x1002;
  }

  // Texture formats as shaders read them: point sampled, with the sampler's
  // sRGB state (which only 8888 and DXT formats have), beyond the border,
  // and in a vertex shader. Compared at the colors a pixel shader makes of
  // them, so that alpha counts.
  bool sceneFormatReads(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto psCode = compile("sampler2D s : register(s0); float4 k : register(c0); float4 main(float2 t : TEXCOORD0) : COLOR {"
                                " const float4 c = tex2Dlod(s, float4(t, 0, 0)); return float4(k.x ? c.aaa : c.rgb, 1); }", "ps_3_0");
    const auto passCode = compile("float4 main(float4 c : COLOR0) : COLOR { return c; }", "ps_3_0");
    const auto vsCode = compile("sampler2D s : register(s0); float4 k : register(c0);"
                                "struct O { float4 p : POSITION; float4 c : COLOR0; };"
                                "O main(float4 p : POSITION, float2 t : TEXCOORD0) { O o; o.p = p;"
                                " const float4 c = tex2Dlod(s, float4(t, 0, 0)); o.c = float4(k.x ? c.aaa : c.rgb, 1); return o; }", "vs_3_0");
    const auto plainCode = compile("struct O { float4 p : POSITION; float2 t : TEXCOORD0; };"
                                   "O main(float4 p : POSITION, float2 t : TEXCOORD0) { O o; o.p = p; o.t = t; return o; }", "vs_3_0");
    IDirect3DPixelShader9 *ps = nullptr, *pass = nullptr;
    IDirect3DVertexShader9 *vs = nullptr, *plain = nullptr;
    if (psCode.empty() || passCode.empty() || vsCode.empty() || plainCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps))
     || FAILED(d->CreatePixelShader(passCode.data(), &pass)) || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreateVertexShader(plainCode.data(), &plain)))
      return false;
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    const struct { D3DFORMAT format; UINT bytes; } formats[11] = {
      { D3DFMT_L8, 1 }, { D3DFMT_A8L8, 2 }, { D3DFMT_A4L4, 1 }, { D3DFMT_A4R4G4B4, 2 }, { D3DFMT_X8B8G8R8, 4 }, { D3DFMT_X1R5G5B5, 2 },
      { D3DFMT_A1R5G5B5, 2 }, { D3DFMT_R5G6B5, 2 }, { D3DFMT_A8, 1 }, { D3DFMT_L16, 2 }, { D3DFMT_X8R8G8B8, 4 },
    };
    const bool amd = onAmd(d);
    for (int f = 0; f < 11; f++) {
      if (!amd && (f == 2 || f == 4))
        continue;   // no textures on NVIDIA
      IDirect3DTexture9* texture = nullptr;
      if (FAILED(d->CreateTexture(4, 4, 1, 0, formats[f].format, D3DPOOL_MANAGED, &texture, nullptr)))
        continue;
      D3DLOCKED_RECT rect;
      texture->LockRect(0, &rect, nullptr, 0);
      for (UINT y = 0; y < 4; y++)
        for (UINT x = 0; x < 4 * formats[f].bytes; x++)
          static_cast<BYTE*>(rect.pBits)[y * rect.Pitch + x] = BYTE(0x25 + x * 29 + y * 71);
      texture->UnlockRect(0);
      for (int way = 0; way < 4; way++) {
        // (The border of formats with alpha and luminance alone takes other
        // channels than Direct3D 12 can.)
        if (way == 2 && (f == 1 || f == 2))
          continue;
        // (sRGB reads of these on NVIDIA: Direct3D 12 has no such views.)
        if (!amd && way == 1 && (f == 0 || f == 1 || f == 3 || (f >= 5 && f <= 7)))
          continue;
        const DWORD stage = way == 3 ? DWORD(D3DVERTEXTEXTURESAMPLER0) : 0u;
        d->SetTexture(stage, texture);
        d->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        d->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        d->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, way == 1);
        d->SetSamplerState(stage, D3DSAMP_ADDRESSU, way == 2 ? D3DTADDRESS_BORDER : D3DTADDRESS_WRAP);
        d->SetSamplerState(stage, D3DSAMP_BORDERCOLOR, 0x40c08020u);
        d->SetVertexShader(way == 3 ? vs : plain);
        d->SetPixelShader(way == 3 ? pass : ps);
        for (int alpha = 0; alpha < 2; alpha++) {
          const float k[4] = { float(alpha), 0, 0, 0 };
          d->SetPixelShaderConstantF(0, k, 1);
          d->SetVertexShaderConstantF(0, k, 1);
          for (int texel = 0; texel < 4; texel++) {
            const float u = (float(texel) + 0.5f) / 4.0f + (way == 2 ? 1.0f : 0.0f), v = (float(texel) + 0.5f) / 4.0f;
            const float x0 = float(f * 5 + texel) * 2.0f / kWidth - 1.0f, y0 = 1.0f - float(way * 10 + alpha * 5) * 2.0f / kHeight;
            const float x1 = x0 + 2.0f / kWidth, y1 = y0 - 8.0f / kHeight;
            const float q[4][5] = { { x0, y0, 0.5f, u, v }, { x1, y0, 0.5f, u, v }, { x0, y1, 0.5f, u, v }, { x1, y1, 0.5f, u, v } };
            d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
          }
        }
        d->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, FALSE);
        d->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
        d->SetTexture(stage, nullptr);
      }
      texture->Release();
    }
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    ps->Release();
    pass->Release();
    vs->Release();
    plain->Release();
    return true;
  }

  // Stages without a texture whose colors do not need it: what their alpha
  // operations read there is the driver's (white, or 0 on AMD).
  bool sceneMissingTexture(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x40203040u, 1.0f, 0);
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    D3DLOCKED_RECT rect;
    texture->LockRect(0, &rect, nullptr, 0);
    for (int i = 0; i < 16; i++)
      reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + (i / 4) * rect.Pitch)[i % 4] = 0x90402010u;
    texture->UnlockRect(0);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0x60a0c0e0u);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1);
    const DWORD colorOps[4] = { D3DTOP_SELECTARG2, D3DTOP_BLENDTEXTUREALPHA, D3DTOP_BLENDTEXTUREALPHAPM, D3DTOP_MODULATE };
    const DWORD alphaOps[6] = { D3DTOP_SELECTARG1, D3DTOP_SELECTARG2, D3DTOP_MODULATE, D3DTOP_ADD, D3DTOP_DISABLE, D3DTOP_MODULATE2X };
    for (int stage = 0; stage < 2; stage++)
      for (int c = 0; c < 4; c++)
        for (int a = 0; a < 6; a++) {
          for (DWORD s = 0; s < 2; s++) {
            const bool tested = int(s) == stage;
            d->SetTexture(s, tested || int(s) > stage ? nullptr : texture);
            d->SetTextureStageState(s, D3DTSS_COLOROP, int(s) > stage ? DWORD(D3DTOP_DISABLE) : tested ? colorOps[c] : DWORD(D3DTOP_MODULATE));
            d->SetTextureStageState(s, D3DTSS_ALPHAOP, int(s) > stage ? DWORD(D3DTOP_DISABLE) : tested ? alphaOps[a] : DWORD(D3DTOP_SELECTARG1));
            d->SetTextureStageState(s, D3DTSS_COLORARG1, tested ? D3DTA_TFACTOR : D3DTA_TEXTURE);
            d->SetTextureStageState(s, D3DTSS_COLORARG2, D3DTA_CURRENT);
            d->SetTextureStageState(s, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            d->SetTextureStageState(s, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
          }
          const float x = float(a * 8) - 0.5f, y = float((stage * 4 + c) * 6) - 0.5f;
          const struct { float x, y, z, rhw; DWORD color; float u, v; } v[4] = {
            { x, y, 0.5f, 1.0f, 0x80ff8040u, 0, 0 }, { x + 7, y, 0.5f, 1.0f, 0x80ff8040u, 1, 0 },
            { x, y + 5, 0.5f, 1.0f, 0x80ff8040u, 0, 1 }, { x + 7, y + 5, 0.5f, 1.0f, 0x80ff8040u, 1, 1 },
          };
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
        }
    d->SetTexture(0, nullptr);
    d->SetTexture(1, nullptr);
    texture->Release();
    return true;
  }

  // Multisampled targets resolved with StretchRect, by format and sample
  // count: one sample of a pixel has another color (D3DRS_MULTISAMPLEMASK).
  // The drivers average 8-bit colors as light, not as the numbers stored.
  bool sceneResolveFormats(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DSurface9* back = nullptr;
    IDirect3DSurface9* depth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetDepthStencilSurface(nullptr);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    const D3DFORMAT formats[6] = { D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_A2R10G10B10, D3DFMT_R5G6B5, D3DFMT_A16B16G16R16F, D3DFMT_G16R16F };
    const D3DMULTISAMPLE_TYPE types[4] = { D3DMULTISAMPLE_2_SAMPLES, D3DMULTISAMPLE_4_SAMPLES, D3DMULTISAMPLE_8_SAMPLES, D3DMULTISAMPLE_NONMASKABLE };
    // (Nonmaskable quality 2: 8 samples on AMD and DXUP, 4 on NVIDIA.)
    const int typeCount = onAmd(d) ? 4 : 3;
    for (int f = 0; f < 6; f++) {
      for (int t = 0; t < typeCount; t++) {
        IDirect3DSurface9* target = nullptr;
        IDirect3DTexture9* resolved = nullptr;
        IDirect3DSurface9* level = nullptr;
        if (SUCCEEDED(d->CreateRenderTarget(8, 8, formats[f], types[t], t == 3 ? 2 : 0, FALSE, &target, nullptr))
         && SUCCEEDED(d->CreateTexture(8, 8, 1, D3DUSAGE_RENDERTARGET, formats[f], D3DPOOL_DEFAULT, &resolved, nullptr))) {
          resolved->GetSurfaceLevel(0, &level);
          d->SetTexture(0, nullptr);
          d->SetRenderTarget(0, target);
          d->Clear(0, nullptr, D3DCLEAR_TARGET, 0x20400080u, 1.0f, 0);
          d->SetRenderState(D3DRS_MULTISAMPLEMASK, 0x1);
          d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
          d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG2);
          d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
          d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG2);
          d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
          const struct { float x, y, z, rhw; DWORD color; } v[4] = {
            { -1, 2, 0.5f, 1.0f, 0xe0ff80c0u }, { 9, 2, 0.5f, 1.0f, 0xe0ff80c0u }, { -1, 9, 0.5f, 1.0f, 0xe0ff80c0u }, { 9, 9, 0.5f, 1.0f, 0xe0ff80c0u },
          };
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
          d->SetRenderState(D3DRS_MULTISAMPLEMASK, 0xffffffffu);
          d->StretchRect(target, nullptr, level, nullptr, D3DTEXF_NONE);
          d->SetRenderTarget(0, back);
          d->SetTexture(0, resolved);
          d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
          for (int alpha = 0; alpha < 2; alpha++) {
            // The colors, and beside them the alpha channel.
            d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
            d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE | (alpha ? D3DTA_ALPHAREPLICATE : 0u));
            d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
            d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
            const float x = float(f * 8) - 0.5f, y = float(t * 8 + (alpha ? 32 : 0)) - 0.5f, h = alpha ? 4.0f : 8.0f;
            const float yy = alpha ? 31.5f + float(t) * 4.0f : y;
            const struct { float x, y, z, rhw, u, v; } q[4] = {
              { x, yy, 0.5f, 1.0f, 0, 0 }, { x + 8, yy, 0.5f, 1.0f, 1, 0 }, { x, yy + h, 0.5f, 1.0f, 0, 1 }, { x + 8, yy + h, 0.5f, 1.0f, 1, 1 },
            };
            d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
          }
          d->SetTexture(0, nullptr);
        }
        if (level) level->Release();
        if (resolved) resolved->Release();
        if (target) target->Release();
      }
    }
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(depth);
    if (depth) depth->Release();
    back->Release();
    return true;
  }

  // Flat shading: a triangle has the colors of one of its vertices, which
  // differs by primitive type. Lists, strips and fans, indexed and not,
  // pre-transformed, transformed and lit by the fixed function, and drawn by
  // shaders of model 2 and 3; specular color, alpha and fog; back to Gouraud.
  bool sceneFlatShading(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; float4 s : COLOR1; float2 t : TEXCOORD0; };
VO main(float4 p : POSITION, float4 c : COLOR0, float4 s : COLOR1) {
  VO o; o.p = float4(p.x / 32 - 1, 1 - p.y / 24, 0.5, 1); o.c = c; o.s = s; o.t = p.xy / 64; return o; })";
    const char* psSource = R"(
float4 main(float4 c : COLOR0, float4 s : COLOR1, float2 t : TEXCOORD0) : COLOR { return float4(c.rg + s.rg, t.x, 1); })";
    IDirect3DVertexShader9* vs[2] = {};
    IDirect3DPixelShader9* ps[2] = {};
    for (int model = 0; model < 2; model++) {
      const auto vsCode = compile(vsSource, model ? "vs_3_0" : "vs_2_0");
      const auto psCode = compile(psSource, model ? "ps_3_0" : "ps_2_0");
      if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs[model]))
       || FAILED(d->CreatePixelShader(psCode.data(), &ps[model])))
        return false;
    }
    struct Vertex { float x, y, z, w; DWORD color, specular; };
    struct Plain { float x, y, z; DWORD color, specular; };
    const DWORD colors[6] = { 0xffff2010u, 0xff20ff30u, 0xff3040ffu, 0xfff0e010u, 0xffe020f0u, 0xff10e0f0u };
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_FLAT);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    int cell = 0;
    auto draw = [&](D3DPRIMITIVETYPE type, bool indexed, bool transformed) {
      // A cell of 8 x 8 pixels: a list of 2 triangles, a strip or a fan of 3.
      const float x = float(cell % 8 * 8) - 0.5f, y = float(cell / 8 * 8) - 0.5f;
      cell++;
      static const float list[6][2] = { { 0, 0 }, { 7, 0 }, { 0, 7 }, { 7, 1 }, { 7, 7 }, { 1, 7 } };
      static const float strip[5][2] = { { 0, 0 }, { 0, 7 }, { 4, 0 }, { 4, 7 }, { 7, 0 } };
      static const float fan[5][2] = { { 0, 0 }, { 7, 0 }, { 7, 4 }, { 4, 7 }, { 0, 7 } };
      const int count = type == D3DPT_TRIANGLELIST ? 6 : 5;
      Vertex v[6];
      Plain p[6];
      for (int i = 0; i < count; i++) {
        const float* at = type == D3DPT_TRIANGLELIST ? list[i] : type == D3DPT_TRIANGLESTRIP ? strip[i] : fan[i];
        const DWORD specular = 0xff000000u | (0x201008u * DWORD(i));
        v[i] = { x + at[0], y + at[1], 0.5f, 1.0f, colors[i], specular };
        p[i] = { x + at[0] + (transformed ? 0.0f : 0.5f), y + at[1] + (transformed ? 0.0f : 0.5f), 0.5f, colors[i], specular };
      }
      const UINT primitives = type == D3DPT_TRIANGLELIST ? 2 : 3;
      const WORD indices[6] = { 0, 1, 2, 3, 4, 5 };
      const void* data = transformed ? static_cast<const void*>(v) : p;
      const UINT stride = transformed ? sizeof(Vertex) : sizeof(Plain);
      if (indexed)
        d->DrawIndexedPrimitiveUP(type, 0, UINT(count), primitives, indices, D3DFMT_INDEX16, data, stride);
      else
        d->DrawPrimitiveUP(type, primitives, data, stride);
    };
    auto all = [&](bool transformed) {
      for (const D3DPRIMITIVETYPE type : { D3DPT_TRIANGLELIST, D3DPT_TRIANGLESTRIP, D3DPT_TRIANGLEFAN })
        for (const bool indexed : { false, true })
          draw(type, indexed, transformed);
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR);
    all(true);
    // Specular added, and fog from its alpha.
    d->SetRenderState(D3DRS_SPECULARENABLE, TRUE);
    draw(D3DPT_TRIANGLELIST, false, true);
    draw(D3DPT_TRIANGLEFAN, true, true);
    d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    // Transformed by the fixed function.
    D3DMATRIX world = identity(), view = identity(), projection = identity();
    projection._11 = 2.0f / 64; projection._22 = -2.0f / 48; projection._41 = -1.0f; projection._42 = 1.0f;
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &projection);
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_SPECULAR);
    all(false);
    // Drawn by shaders.
    for (int model = 0; model < 2; model++) {
      d->SetVertexShader(vs[model]);
      d->SetPixelShader(ps[model]);
      all(false);
    }
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    // A pixel shader over the fixed-function vertices, and Gouraud again.
    d->SetPixelShader(ps[0]);
    draw(D3DPT_TRIANGLELIST, false, false);
    d->SetPixelShader(nullptr);
    d->SetRenderState(D3DRS_SHADEMODE, D3DSHADE_GOURAUD);
    draw(D3DPT_TRIANGLESTRIP, false, false);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    for (int model = 0; model < 2; model++) {
      vs[model]->Release();
      ps[model]->Release();
    }
    return true;
  }

  // Pre-transformed vertices with a vertex shader set: Direct3D 9 skips it
  // (Crysis draws its fog and glow so). A shader that turns everything
  // upside down and colors it, over quads with such vertices from a
  // declaration and from a vertex format, with pixel shaders of model 2 and
  // 3 and without one, between quads the shader does draw.
  bool scenePretransformedShader(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const char* vs2Source = R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; float3 u : TEXCOORD1; };
VO main(float4 p : POSITION, float2 t : TEXCOORD0, float3 u : TEXCOORD1) {
  VO o; o.p = float4(p.x / 32 - 1, p.y / 24 - 1, 0.5, 1); o.c = float4(1, 0.5, 0, 1); o.t = 1 - t; o.u = u.zyx; return o; })";
    const char* ps2Source = "float4 main(float2 t : TEXCOORD0, float3 u : TEXCOORD1) : COLOR { return float4(t.x, t.y * u.y, u.z, 1); }";
    IDirect3DVertexShader9* vs[2] = {};
    IDirect3DPixelShader9* ps[2] = {};
    for (int model = 0; model < 2; model++) {
      const auto vsCode = compile(vs2Source, model ? "vs_3_0" : "vs_2_0");
      const auto psCode = compile(ps2Source, model ? "ps_3_0" : "ps_2_0");
      if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs[model]))
       || FAILED(d->CreatePixelShader(psCode.data(), &ps[model])))
        return false;
    }
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0 },
      { 0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
      { 0, 24, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 }, D3DDECL_END(),
    };
    D3DVERTEXELEMENT9 untransformed[4];
    std::copy(std::begin(elements), std::end(elements), untransformed);
    untransformed[0].Usage = D3DDECLUSAGE_POSITION;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DVertexDeclaration9* shaderDecl = nullptr;
    if (FAILED(d->CreateVertexDeclaration(elements, &decl)) || FAILED(d->CreateVertexDeclaration(untransformed, &shaderDecl)))
      return false;
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    struct Vertex { float x, y, z, w, t[2], u[3]; };
    // Cells of 16 x 16 pixels, slanted so that a turned one shows.
    auto quad = [&](int cell) {
      const float x = float(cell % 4 * 16) - 0.5f, y = float(cell / 4 * 16) - 0.5f;
      const Vertex v[4] = {
        { x + 1, y + 1, 0.5f, 1.0f, { 0, 0 }, { 0.2f, 0.9f, 0.1f } }, { x + 15, y + 1, 0.5f, 1.0f, { 1, 0 }, { 0.2f, 0.9f, 0.4f } },
        { x + 1, y + 7, 0.5f, 1.0f, { 0, 1 }, { 0.2f, 0.9f, 0.7f } }, { x + 15, y + 15, 0.5f, 1.0f, { 1, 1 }, { 0.2f, 0.9f, 1.0f } },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vertex));
    };
    int cell = 0;
    for (int model = 0; model < 2; model++) {
      d->SetVertexShader(vs[model]);
      d->SetPixelShader(ps[model]);
      d->SetVertexDeclaration(decl);
      quad(cell++);
      // The shader draws again once the declaration changes, and is left out
      // when it is set after it.
      d->SetVertexDeclaration(shaderDecl);
      quad(cell++);
      d->SetVertexShader(nullptr);
      d->SetVertexDeclaration(decl);
      d->SetVertexShader(vs[model]);
      quad(cell++);
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX2 | D3DFVF_TEXCOORDSIZE2(0) | D3DFVF_TEXCOORDSIZE3(1));
      quad(cell++);
    }
    // Without a pixel shader: the vertex color stage's default, white.
    d->SetPixelShader(nullptr);
    d->SetVertexShader(vs[0]);
    d->SetVertexDeclaration(decl);
    quad(cell++);
    IDirect3DVertexShader9* set = nullptr;
    d->GetVertexShader(&set);
    const bool same = set == vs[0];
    if (set) set->Release();
    d->SetVertexShader(nullptr);
    decl->Release(); shaderDecl->Release();
    for (int model = 0; model < 2; model++) {
      vs[model]->Release();
      ps[model]->Release();
    }
    return same;
  }

  bool sceneSm3Loops(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float2 t : TEXCOORD0; float4 n : NORMAL; };
VO main(float2 p : POSITION) { VO o; o.p = float4(p, 0.5, 1); o.t = p * 0.5 + 0.5; o.n = float4(p, -p); return o; }
)";
    const char* psSource = R"(
float4 k[16] : register(c0);
int count : register(i0);
float4 main(float2 t : TEXCOORD0, float4 n : NORMAL, float face : VFACE) : COLOR {
  float4 r = 0;
  for (int i = 0; i < count; i++) r += k[i] * (t.x + i * 0.05);
  [branch] if (t.y > 0.5) r.yz = n.xy * 0.5 + 0.5;
  return float4(frac(r.xyz), face > 0 ? 1 : 0.25);
})";
    const auto vsCode = compile(vsSource, "vs_3_0");
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    float k[16][4];
    for (int i = 0; i < 16; i++) { k[i][0] = 0.1f * i; k[i][1] = 0.05f * (16 - i); k[i][2] = 0.03f * i * i; k[i][3] = 1.0f; }
    const int count[4] = { 6, 0, 1, 0 };
    d->SetPixelShaderConstantF(0, &k[0][0], 16);
    d->SetPixelShaderConstantI(0, count, 1);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetFVF(D3DFVF_XYZ);
    struct P { float x, y, z; };
    const P quad[4] = { { -1, 1, 0 }, { 1, 1, 0 }, { -1, -1, 0 }, { 1, -1, 0 } };
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    d->CreateVertexDeclaration(elements, &decl);
    d->SetVertexDeclaration(decl);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(P));
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    decl->Release(); ps->Release(); vs->Release();
    return true;
  }

  bool scenePs14(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    const auto psCode = assemble("ps_1_4\ntexld r0, t0\ntexcrd r1.rgb, t0\nmul r0.rgb, r0, r1\nadd r0.rgb, r0, c0\nmov r0.a, c0.a\n");
    IDirect3DPixelShader9* ps = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    IDirect3DTexture9* texture = checkerTexture(d, 8);
    const float c0[4] = { 0.1f, 0.2f, 0.0f, 1.0f };
    d->SetPixelShaderConstantF(0, c0, 1);
    d->SetPixelShader(ps);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    struct TLTex { float x, y, z, rhw; float u, v; };
    const TLTex quad[4] = {
      { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { 63.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
      { -0.5f, 47.5f, 0.5f, 1.0f, 0.0f, 1.0f }, { 63.5f, 47.5f, 0.5f, 1.0f, 1.0f, 1.0f },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    texture->Release();
    ps->Release();
    return true;
  }

  bool sceneMipFilter(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* texture = checkerTexture(d, 32, D3DFMT_A8R8G8B8, 0);
    if (!texture) return false;
    D3DMATRIX world = identity(), view = translation(0.0f, -0.6f, 0.5f), proj = perspective(1.2f, 4.0f / 3.0f, 0.1f, 50.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    const TexVertex floor[4] = {
      { -4.0f, 0.0f, 0.0f, 0.0f, 0.0f }, { 4.0f, 0.0f, 0.0f, 8.0f, 0.0f },
      { -4.0f, 0.0f, 30.0f, 0.0f, 30.0f }, { 4.0f, 0.0f, 30.0f, 8.0f, 30.0f },
    };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, floor, sizeof(TexVertex));
    d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    texture->Release();
    return true;
  }

  // SetLOD: the most detailed level of a managed texture that is drawn with
  // (Crysis fills the small levels first and names the empty ones), together
  // with D3DSAMP_MAXMIPLEVEL and without a mip filter, changed while the
  // texture is bound. Textures of the default pool ignore it. Each level has
  // one color, each case a square; the last ones show what the calls return.
  bool sceneTextureLod(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const DWORD colors[6] = { 0xffff4040u, 0xff40ff40u, 0xff4040ffu, 0xffffff40u, 0xffff40ffu, 0xff40ffffu };
    IDirect3DTexture9* textures[3] = {};   // managed, system memory, default pool
    const D3DPOOL pools[3] = { D3DPOOL_MANAGED, D3DPOOL_SYSTEMMEM, D3DPOOL_DEFAULT };
    for (int i = 0; i < 3; i++) {
      if (FAILED(d->CreateTexture(32, 32, 0, 0, D3DFMT_A8R8G8B8, pools[i], &textures[i], nullptr)))
        return false;
      for (UINT level = 0; level < 6 && i < 2; level++) {
        D3DLOCKED_RECT rect;
        textures[i]->LockRect(level, &rect, nullptr, 0);
        for (UINT y = 0; y < 32u >> level; y++)
          for (UINT x = 0; x < 32u >> level; x++)
            reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = colors[level];
        textures[i]->UnlockRect(level);
      }
    }
    d->UpdateTexture(textures[1], textures[2]);
    int cell = 0;
    // Texels a pixel in each direction: 1 << minify.
    auto square = [&](int minify) {
      const float x = float(cell % 8 * 8) - 0.5f, y = float(cell / 8 * 8) - 0.5f, uv = float(8 << minify) / 32.0f;
      cell++;
      const struct { float x, y, z, rhw, u, v; } quad[4] = {
        { x, y, 0.5f, 1.0f, 0.0f, 0.0f }, { x + 8.0f, y, 0.5f, 1.0f, uv, 0.0f },
        { x, y + 8.0f, 0.5f, 1.0f, 0.0f, uv }, { x + 8.0f, y + 8.0f, 0.5f, 1.0f, uv, uv },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
    };
    auto show = [&](DWORD value) {
      const D3DRECT rect = { cell % 8 * 8, cell / 8 * 8, cell % 8 * 8 + 8, cell / 8 * 8 + 8 };
      cell++;
      d->Clear(1, &rect, D3DCLEAR_TARGET, 0xff000000u | value * 0x101010u, 1.0f, 0);
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    d->SetTexture(0, textures[0]);
    for (const DWORD mip : { DWORD(D3DTEXF_LINEAR), DWORD(D3DTEXF_NONE) }) {
      d->SetSamplerState(0, D3DSAMP_MIPFILTER, mip);
      for (const DWORD lod : { 0u, 1u, 3u, 9u }) {
        textures[0]->SetLOD(lod);
        for (const DWORD maxLevel : { 0u, 2u }) {
          d->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, maxLevel);
          square(0);
          square(2);
        }
      }
    }
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    d->SetSamplerState(0, D3DSAMP_MAXMIPLEVEL, 0);
    show(textures[0]->SetLOD(1));   // 5: the last level
    show(textures[0]->GetLOD());
    square(0);
    show(textures[2]->SetLOD(3));
    show(textures[2]->GetLOD());
    d->SetTexture(0, textures[2]);
    square(0);
    // Back to all levels.
    textures[0]->SetLOD(0);
    d->SetTexture(0, textures[0]);
    square(0);
    square(1);
    d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    for (IDirect3DTexture9* texture : textures)
      texture->Release();
    return true;
  }

  // Sampler states as Unreal Engine 3 sets them: anisotropic minification
  // with a point mip filter, LOD biases (one NaN). A floor at a flat angle
  // per quarter, each mip level one color: which levels the filter reads.
  bool sceneSamplerFilters(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(64, 64, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    const DWORD colors[7] = { 0xffff4040u, 0xff40ff40u, 0xff4040ffu, 0xffffff40u, 0xffff40ffu, 0xff40ffffu, 0xffffffffu };
    for (UINT level = 0; level < texture->GetLevelCount(); level++) {
      D3DLOCKED_RECT rect;
      texture->LockRect(level, &rect, nullptr, 0);
      const UINT s = (std::max)(1u, 64u >> level);
      for (UINT y = 0; y < s; y++)
        for (UINT x = 0; x < s; x++)
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = colors[level % 7];
      texture->UnlockRect(level);
    }
    D3DMATRIX world = identity(), view = translation(0.0f, -0.4f, 0.3f), proj = perspective(1.2f, 4.0f / 3.0f, 0.1f, 50.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetTexture(0, texture);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    const TexVertex floor[4] = {
      { -4.0f, 0.0f, 0.0f, 0.0f, 0.0f }, { 4.0f, 0.0f, 0.0f, 16.0f, 0.0f },
      { -4.0f, 0.0f, 30.0f, 0.0f, 60.0f }, { 4.0f, 0.0f, 30.0f, 16.0f, 60.0f },
    };
    struct Case { DWORD min, mag, mip, anisotropy; float bias; bool nan; };
    const Case cases[4] = {
      { D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_POINT, 16, 0.0f, false },
      { D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_LINEAR, 8, -1.0f, false },
      { D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_POINT, 1, 1.5f, false },
      { D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_POINT, 16, 0.0f, true },
    };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    for (int i = 0; i < 4; i++) {
      const D3DVIEWPORT9 viewport = { DWORD(i & 1) * kWidth / 2, DWORD(i >> 1) * kHeight / 2, kWidth / 2, kHeight / 2, 0.0f, 1.0f };
      d->SetViewport(&viewport);
      const Case& c = cases[i];
      d->SetSamplerState(0, D3DSAMP_MINFILTER, c.min);
      d->SetSamplerState(0, D3DSAMP_MAGFILTER, c.mag);
      d->SetSamplerState(0, D3DSAMP_MIPFILTER, c.mip);
      d->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, c.anisotropy);
      DWORD bias;
      std::memcpy(&bias, &c.bias, 4);
      d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, c.nan ? 0xffffffffu : bias);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, floor, sizeof(TexVertex));
    }
    const D3DVIEWPORT9 full = { 0, 0, kWidth, kHeight, 0.0f, 1.0f };
    d->SetViewport(&full);
    d->SetSamplerState(0, D3DSAMP_MIPMAPLODBIAS, 0);
    d->SetSamplerState(0, D3DSAMP_MAXANISOTROPY, 1);
    d->SetTexture(0, nullptr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    texture->Release();
    return true;
  }

  bool sceneClipPlanes(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    // Fixed function: planes in world space.
    D3DMATRIX world = identity(), view = translation(0.0f, 0.0f, 2.5f), proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 10.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    const float plane0[4] = { 1.0f, 0.3f, 0.0f, 0.2f };
    const float plane1[4] = { 0.0f, -1.0f, 0.0f, 0.6f };
    d->SetClipPlane(0, plane0);
    d->SetClipPlane(1, plane1);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0 | D3DCLIPPLANE1);
    struct V { float x, y, z; DWORD c; };
    const V quad[4] = { { -1.2f, 1.0f, 0.0f, 0xffff0000u }, { 1.2f, 1.0f, 0.0f, 0xff00ff00u },
                        { -1.2f, -1.0f, 0.0f, 0xff0000ffu }, { 1.2f, -1.0f, 0.0f, 0xffffffffu } };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    // Shaders: planes in clip space.
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; };
VO main(float3 p : POSITION, float4 c : COLOR0) { VO o; o.p = float4(p.xy * 0.4 + float2(0.4, -0.3), 0.3, 1); o.c = c.bgra; return o; })";
    const auto vsCode = compile(vsSource, "vs_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    if (vsCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs)))
      return false;
    const float plane2[4] = { -1.0f, 1.0f, 0.0f, 0.5f };
    d->SetClipPlane(0, plane2);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, D3DCLIPPLANE0);
    d->SetVertexShader(vs);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    d->SetVertexShader(nullptr);
    d->SetRenderState(D3DRS_CLIPPLANEENABLE, 0);
    vs->Release();
    return true;
  }

  // Depth textures: compared (D24S8, NVIDIA's shadow maps) and read (INTZ).
  bool sceneDepthTextures(IDirect3DDevice9* d) {
    IDirect3D9* d3d = nullptr;
    d->GetDirect3D(&d3d);
    const bool intz = SUCCEEDED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL,
                                                       D3DRTYPE_TEXTURE, D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z'))));
    d3d->Release();
    IDirect3DSurface9 *back = nullptr, *oldDepth = nullptr;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&oldDepth);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DTexture9* depthTextures[2] = {};
    const D3DFORMAT formats[2] = { D3DFMT_D24S8, D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z')) };
    for (int i = 0; i < (intz ? 2 : 1); i++) {
      if (FAILED(d->CreateTexture(32, 32, 1, D3DUSAGE_DEPTHSTENCIL, formats[i], D3DPOOL_DEFAULT, &depthTextures[i], nullptr)))
        return false;
      IDirect3DSurface9* depth = nullptr;
      depthTextures[i]->GetSurfaceLevel(0, &depth);
      d->SetDepthStencilSurface(depth);
      // Color writes off: the depth of a slanted triangle.
      IDirect3DSurface9* scratch = nullptr;
      d->CreateRenderTarget(32, 32, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &scratch, nullptr);
      d->SetRenderTarget(0, scratch);
      d->Clear(0, nullptr, D3DCLEAR_ZBUFFER | D3DCLEAR_TARGET, 0, 1.0f, 0);
      const TLVertex tri[3] = { { 0.0f, 0.0f, 0.2f, 1.0f, 0 }, { 32.0f, 0.0f, 0.5f, 1.0f, 0 }, { 0.0f, 32.0f, 0.8f, 1.0f, 0 } };
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
      depth->Release();
      scratch->Release();
    }
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(oldDepth);
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    // Shadow map: tex2Dproj compares the coordinate's z with the depth.
    const char* psShadow = R"(
sampler2D shadow : register(s0);
float4 main(float4 t : TEXCOORD0) : COLOR { return tex2Dproj(shadow, float4(t.xy, t.z, 1)); }
)";
    const char* psRead = R"(
sampler2D depth : register(s0);
float4 main(float4 t : TEXCOORD0) : COLOR { float4 v = tex2D(depth, t.xy); return float4(v.r, v.g * 0.5 + v.b * 0.5, v.a, 1); }
)";
    struct TLTex { float x, y, z, rhw; float u, v, r, q; };
    for (int i = 0; i < (intz ? 2 : 1); i++) {
      const auto code = compile(i == 0 ? psShadow : psRead, "ps_2_0");
      IDirect3DPixelShader9* ps = nullptr;
      if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &ps)))
        return false;
      d->SetPixelShader(ps);
      d->SetTexture(0, depthTextures[i]);
      d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      const float x0 = i * 32.0f - 0.5f;
      const TLTex quad[4] = {
        { x0, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f, 0.45f, 1.0f }, { x0 + 32.0f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f, 0.45f, 1.0f },
        { x0, 47.5f, 0.5f, 1.0f, 0.0f, 1.0f, 0.45f, 1.0f }, { x0 + 32.0f, 47.5f, 0.5f, 1.0f, 1.0f, 1.0f, 0.45f, 1.0f },
      };
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE4(0));
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
      d->SetPixelShader(nullptr);
      d->SetTexture(0, nullptr);
      ps->Release();
    }
    for (auto* t : depthTextures) if (t) t->Release();
    back->Release();
    if (oldDepth) oldDepth->Release();
    return true;
  }

  bool sceneSrgbAndTargets(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    // Two targets at once; sRGB writes to the second.
    IDirect3DTexture9* second = nullptr;
    if (FAILED(d->CreateTexture(kWidth, kHeight, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &second, nullptr)))
      return false;
    IDirect3DSurface9* surface = nullptr;
    second->GetSurfaceLevel(0, &surface);
    d->SetRenderTarget(1, surface);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
    const char* psSource = R"(
struct PO { float4 c0 : COLOR0; float4 c1 : COLOR1; };
PO main(float4 c : COLOR0) { PO o; o.c0 = c; o.c1 = c.gbra * 0.8; return o; }
)";
    const auto code = compile(psSource, "ps_2_0");
    IDirect3DPixelShader9* ps = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &ps)))
      return false;
    d->SetPixelShader(ps);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, TRUE);
    const TLVertex tri[3] = {
      { 4.0f, 4.0f, 0.5f, 1.0f, 0xffff0000u }, { 60.0f, 8.0f, 0.5f, 1.0f, 0xff00ff80u }, { 10.0f, 44.0f, 0.5f, 1.0f, 0xff4040ffu },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    const HRESULT drawn = d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    if (FAILED(drawn)) std::printf("  srgb draw failed 0x%08lx\n", drawn);
    d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
    d->SetPixelShader(nullptr);
    d->SetRenderTarget(1, nullptr);
    // The second target read with sRGB decoding onto the right half.
    d->SetTexture(0, second);
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, TRUE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    struct TLTex { float x, y, z, rhw; float u, v; };
    const TLTex quad[4] = {
      { 31.5f, -0.5f, 0.5f, 1.0f, 0.5f, 0.0f }, { 63.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
      { 31.5f, 47.5f, 0.5f, 1.0f, 0.5f, 1.0f }, { 63.5f, 47.5f, 0.5f, 1.0f, 1.0f, 1.0f },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    d->SetTexture(0, nullptr);
    ps->Release();
    surface->Release();
    second->Release();
    return true;
  }

  // ATI1 and ATI2 (BC4, BC5) filled as games fill them: height rows of the
  // width with the pitch the lock reports (the width, not a row of blocks:
  // Trine 2 wrote past DXUP's buffer with that), sampled onto the halves.
  bool sceneAtiLock(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    const D3DFORMAT formats[3] = { D3DFORMAT(MAKEFOURCC('A', 'T', 'I', '1')), D3DFORMAT(MAKEFOURCC('A', 'T', 'I', '2')),
                                   D3DFORMAT(MAKEFOURCC('A', 'T', 'I', '2')) };
    // The third third samples ATI2 in a pixel shader.
    const auto psCode = assemble("ps_2_0\ndcl t0.xy\ndcl_2d s0\ntexld r0, t0, s0\nmov oC0, r0\n");
    IDirect3DPixelShader9* ps = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    for (int i = 0; i < 3; i++) {
      IDirect3DTexture9* texture = nullptr;
      if (FAILED(d->CreateTexture(32, 32, 1, 0, formats[i], D3DPOOL_MANAGED, &texture, nullptr)))
        return false;
      D3DLOCKED_RECT rect = {};
      if (FAILED(texture->LockRect(0, &rect, nullptr, 0)) || rect.Pitch < 32) {
        texture->Release();
        return false;
      }
      // ATI1 holds half a byte per pixel: the first 16 rows are its blocks.
      const UINT rows = i == 0 ? 16 : 32;
      for (UINT y = 0; y < rows; y++)
        for (UINT x = 0; x < 32; x++)
          static_cast<BYTE*>(rect.pBits)[y * rect.Pitch + x] = BYTE((x * 37 + y * 11 + (x & 4) * 29) ^ (y * 5));
      texture->UnlockRect(0);
      d->SetTexture(0, texture);
      d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
      d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      struct TLTex { float x, y, z, rhw; float u, v; };
      const float x0 = float(i * kWidth / 3) - 0.5f, x1 = float((i + 1) * kWidth / 3) - 0.5f;
      const TLTex quad[4] = {
        { x0, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { x1, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
        { x0, float(kHeight) - 0.5f, 0.5f, 1.0f, 0.0f, 1.0f }, { x1, float(kHeight) - 0.5f, 0.5f, 1.0f, 1.0f, 1.0f },
      };
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
      d->SetPixelShader(i == 2 ? ps : nullptr);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
      d->SetPixelShader(nullptr);
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    ps->Release();
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    return true;
  }

  // d3d9.floatEmulation = strict (the float_specials child): mul and mad too.
  bool g_floatStrict = false;

  // 0 times infinity or NaN in dp3 of a pixel shader, and with
  // d3d9.floatEmulation = strict in mul and mad: 0 with Direct3D 9 drivers
  // (IEEE would give NaN, written as black). DXUP's default leaves mul and
  // mad IEEE, as Intel's driver and DXVK where the GPU lacks such a multiply.
  bool sceneFloatSpecials(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff336699u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    const char* sources[3] = {
      "ps_2_0\nmov r1, c1\nmov r2, c2\nmul r0, c0, r1\nadd r0, r0, r2\nmov oC0, r0\n",
      "ps_2_0\nmov r1, c1\nmov r2, c2\nmad r0, c0, r1, r2\nmov oC0, r0\n",
      "ps_2_0\nmov r1, c1\nmov r2, c2\ndp3 r0, c0, r1\nadd r0, r0, r2\nmov oC0, r0\n",
    };
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f }, specials[4] = { inf, nan, -inf, 1.0f }, half[4] = { 0.5f, 0.5f, 0.5f, 1.0f };
    d->SetPixelShaderConstantF(0, zero, 1);
    d->SetPixelShaderConstantF(1, specials, 1);
    d->SetPixelShaderConstantF(2, half, 1);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (int i = g_floatStrict ? 0 : 2; i < 3; i++) {
      const auto code = assemble(sources[i]);
      IDirect3DPixelShader9* ps = nullptr;
      if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &ps)))
        return false;
      d->SetPixelShader(ps);
      const float x0 = float(i * kWidth / 3) - 0.5f, x1 = float((i + 1) * kWidth / 3) - 0.5f;
      const TLVertex quad[4] = {
        { x0, -0.5f, 0.5f, 1.0f, 0xffffffffu }, { x1, -0.5f, 0.5f, 1.0f, 0xffffffffu },
        { x0, float(kHeight) - 0.5f, 0.5f, 1.0f, 0xffffffffu }, { x1, float(kHeight) - 0.5f, 0.5f, 1.0f, 0xffffffffu },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
      ps->Release();
    }
    d->SetPixelShader(nullptr);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    return true;
  }

  // Dot products with an infinite or NaN factor where the other is 0 give 0
  // on NVIDIA's Direct3D 9. DXUP emulates that only for draws whose
  // shaders read such a constant: the same shaders draw with finite
  // constants, then an infinite pixel shader constant, then a NaN vertex
  // shader constant reaching the pixel shader through a texture
  // coordinate, then finite constants again. Below, an infinite vertex
  // shader constant in c253 (the last group of four a shader can read),
  // then an infinite def constant a vertex shader reads relatively.
  // Every strip is gray (0.5); a draw that missed the switch gives NaN,
  // black.
  bool sceneFiniteSwitch(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff336699u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    const auto vsCode = assemble("vs_2_0\ndcl_position v0\nmov oPos, v0\nmov oT0, c4\n");
    const auto highVsCode = assemble("vs_2_0\ndcl_position v0\nmov oPos, v0\nmov oT0, c253\n");
    // Read relatively, so the def comes from the constant buffer as it is
    // (a literal read gives the largest float). The assembler takes no
    // infinity: 12345 is patched to it.
    auto defVsCode = assemble("vs_2_0\ndef c10, 12345, 1, 0, 1\ndcl_position v0\nmova a0.x, c11.x\nmov oPos, v0\n"
                              "mov oT0, c10[a0.x]\n");
    int patched = 0;
    for (DWORD& token : defVsCode) {
      if (token == 0x4640e400u) {
        token = 0x7f800000u;
        patched++;
      }
    }
    if (patched != 1) {
      std::printf("  finite_switch: def literal not found (%d)\n", patched);
      return false;
    }
    const auto constantCode = assemble("ps_2_0\nmov r1, c1\ndp3 r0, c0, r1\nmov oC0, r0\n");
    const auto varyingCode = assemble("ps_2_0\ndcl t0\ndp3 r0, t0, c0\nmov oC0, r0\n");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DVertexShader9* highVs = nullptr;
    IDirect3DVertexShader9* defVs = nullptr;
    IDirect3DPixelShader9* constantPs = nullptr;
    IDirect3DPixelShader9* varyingPs = nullptr;
    if (vsCode.empty() || highVsCode.empty() || defVsCode.empty() || constantCode.empty() || varyingCode.empty()
     || FAILED(d->CreateVertexShader(vsCode.data(), &vs)) || FAILED(d->CreateVertexShader(highVsCode.data(), &highVs))
     || FAILED(d->CreateVertexShader(defVsCode.data(), &defVs))
     || FAILED(d->CreatePixelShader(constantCode.data(), &constantPs))
     || FAILED(d->CreatePixelShader(varyingCode.data(), &varyingPs)))
      return false;
    d->SetVertexShader(vs);
    d->SetFVF(D3DFVF_XYZ);
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const float weights[4] = { 0.0f, 0.5f, 0.0f, 0.0f };
    const float ones[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    const float infinite[4] = { inf, 1.0f, 0.0f, 1.0f };
    const float nanCoord[4] = { nan, 1.0f, 0.0f, 1.0f };
    d->SetPixelShaderConstantF(0, weights, 1);
    struct Case { IDirect3DPixelShader9* ps; const float* c1; const float* c4; };
    const Case cases[4] = {
      { constantPs, ones, ones }, { constantPs, infinite, ones }, { varyingPs, infinite, nanCoord }, { constantPs, ones, ones },
    };
    for (int i = 0; i < 4; i++) {
      d->SetPixelShader(cases[i].ps);
      d->SetPixelShaderConstantF(1, cases[i].c1, 1);
      d->SetVertexShaderConstantF(4, cases[i].c4, 1);
      const float x0 = -0.95f + 0.5f * float(i), x1 = x0 + 0.4f;
      const float quad[12] = { x0, 0.8f, 0.5f, x1, 0.8f, 0.5f, x0, -0.4f, 0.5f, x1, -0.4f, 0.5f };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, 3 * sizeof(float));
    }
    d->SetVertexShader(highVs);
    d->SetPixelShader(varyingPs);
    d->SetVertexShaderConstantF(253, infinite, 1);
    const float strip[12] = { -0.95f, -0.45f, 0.5f, 0.95f, -0.45f, 0.5f, -0.95f, -0.65f, 0.5f, 0.95f, -0.65f, 0.5f };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, strip, 3 * sizeof(float));
    // Every constant the application set is finite again.
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    d->SetVertexShaderConstantF(253, ones, 1);
    d->SetVertexShaderConstantF(11, zero, 1);
    d->SetVertexShader(defVs);
    const float defStrip[12] = { -0.95f, -0.7f, 0.5f, 0.95f, -0.7f, 0.5f, -0.95f, -0.9f, 0.5f, 0.95f, -0.9f, 0.5f };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, defStrip, 3 * sizeof(float));
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    vs->Release();
    highVs->Release();
    defVs->Release();
    constantPs->Release();
    varyingPs->Release();
    return true;
  }

  // A def constant read relatively stays infinite, as Direct3D 9 has it: a
  // vertex shader compares the largest float with it (less than infinity:
  // red) and a NaN def (not less: no green). Red with alpha 1.
  bool sceneRelativeDef(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff336699u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    // The assembler takes no infinity or NaN: 12345 and 23456 are patched.
    auto vsCode = assemble("vs_2_0\ndef c10, 12345, 23456, 0, 1\ndcl_position v0\nmova a0.x, c11.x\nmov oPos, v0\n"
                           "mov r1, c12\nslt r0, r1, c10[a0.x]\nmov oD0, r0\n");
    int patched = 0;
    for (DWORD& token : vsCode) {
      if (token == 0x4640e400u || token == 0x46b74000u) {
        token = token == 0x4640e400u ? 0x7f800000u : 0x7fc00000u;
        patched++;
      }
    }
    const auto psCode = assemble("ps_2_0\ndcl v0\nmov oC0, v0\n");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (patched != 2 || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetFVF(D3DFVF_XYZ);
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    const float largest[4] = { FLT_MAX, -1.0f, 0.0f, 0.0f };
    d->SetVertexShaderConstantF(11, zero, 1);
    d->SetVertexShaderConstantF(12, largest, 1);
    const float quad[12] = { -0.8f, 0.8f, 0.5f, 0.8f, 0.8f, 0.5f, -0.8f, -0.8f, 0.5f, 0.8f, -0.8f, 0.5f };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, 3 * sizeof(float));
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    vs->Release();
    ps->Release();
    return true;
  }

  // A view-projection matrix whose z column is NaN (Mirror's Edge in some
  // frames), so every vertex gets a NaN depth. From the left: depth test
  // LESSEQUAL, depth test ALWAYS, depth test off, and finite depth.
  bool sceneNanDepth(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff203040u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    const auto vsCode = assemble("vs_3_0\ndcl_position v0\ndcl_position o0\ndcl_color o1\n"
                                 "mul r0, c1, v0.y\nmad r0, c0, v0.x, r0\nmad r0, c2, v0.z, r0\nmad o0, c3, v0.w, r0\nmov o1, c4\n");
    const auto psCode = assemble("ps_3_0\ndcl_color v0\nmov oC0, v0\n");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetFVF(D3DFVF_XYZ);
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float nanMatrix[16] = { 1, 0, nan, 0, 0, 1, nan, 0, 0, 0, nan, 0, 0, 0, nan, 1 };
    const float finiteMatrix[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
    struct Case { const float* matrix; BOOL depth; D3DCMPFUNC func; float color[4]; };
    const Case cases[4] = {
      { nanMatrix, TRUE, D3DCMP_LESSEQUAL, { 1.0f, 0.2f, 0.2f, 1.0f } },
      { nanMatrix, TRUE, D3DCMP_ALWAYS, { 0.2f, 1.0f, 0.2f, 1.0f } },
      { nanMatrix, FALSE, D3DCMP_LESSEQUAL, { 1.0f, 1.0f, 0.2f, 1.0f } },
      { finiteMatrix, TRUE, D3DCMP_LESSEQUAL, { 0.2f, 0.4f, 1.0f, 1.0f } },
    };
    for (int i = 0; i < 4; i++) {
      d->SetVertexShaderConstantF(0, cases[i].matrix, 4);
      d->SetVertexShaderConstantF(4, cases[i].color, 1);
      d->SetRenderState(D3DRS_ZENABLE, cases[i].depth);
      d->SetRenderState(D3DRS_ZFUNC, cases[i].func);
      // No vertex at x = 0: 0 times NaN is 0 for some drivers.
      const float x0 = -0.95f + 0.5f * float(i), x1 = x0 + 0.4f;
      const float quad[12] = { x0, 0.8f, 0.5f, x1, 0.8f, 0.5f, x0, -0.8f, 0.5f, x1, -0.8f, 0.5f };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, 3 * sizeof(float));
    }
    // NaN depth is written as 0: a white strip at depth 0.25 (test LESS)
    // stays hidden behind the first two quads, and shows over the last two.
    d->SetVertexShaderConstantF(0, finiteMatrix, 4);
    const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    d->SetVertexShaderConstantF(4, white, 1);
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
    const float strip[12] = { -0.95f, 0.3f, 0.25f, 0.95f, 0.3f, 0.25f, -0.95f, 0.0f, 0.25f, 0.95f, 0.0f, 0.25f };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, strip, 3 * sizeof(float));
    d->SetRenderState(D3DRS_ZENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    ps->Release();
    vs->Release();
    return true;
  }

  bool scenePointSprites(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* texture = checkerTexture(d, 8);
    if (!texture) return false;
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    // Fixed function: sprites of a state's size, scaled by distance.
    D3DMATRIX world = identity(), view = translation(0.0f, 0.0f, 2.0f), proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 10.0f);
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    const float size = 0.15f, a = 0.0f, b = 0.0f, c = 1.0f, minimum = 1.0f;
    d->SetRenderState(D3DRS_POINTSPRITEENABLE, TRUE);
    d->SetRenderState(D3DRS_POINTSCALEENABLE, TRUE);
    d->SetRenderState(D3DRS_POINTSIZE, *reinterpret_cast<const DWORD*>(&size));
    d->SetRenderState(D3DRS_POINTSIZE_MIN, *reinterpret_cast<const DWORD*>(&minimum));
    d->SetRenderState(D3DRS_POINTSCALE_A, *reinterpret_cast<const DWORD*>(&a));
    d->SetRenderState(D3DRS_POINTSCALE_B, *reinterpret_cast<const DWORD*>(&b));
    d->SetRenderState(D3DRS_POINTSCALE_C, *reinterpret_cast<const DWORD*>(&c));
    struct V { float x, y, z; DWORD c; };
    const V points[3] = { { -0.6f, 0.4f, 0.0f, 0xffffffffu }, { 0.0f, 0.0f, 1.0f, 0xffff8080u }, { 0.6f, -0.3f, -0.5f, 0xff80ff80u } };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_POINTLIST, 3, points, sizeof(V));
    d->SetRenderState(D3DRS_POINTSCALEENABLE, FALSE);
    // A vertex shader's size.
    const char* vsSource = R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; float size : PSIZE; float2 t : TEXCOORD0; };
VO main(float3 p : POSITION, float4 c : COLOR0) { VO o; o.p = float4(p.xy * 0.8 + float2(0.0, -0.5), 0.5, 1); o.c = c; o.size = 6 + p.x * 4; o.t = 0; return o; })";
    const auto vsCode = compile(vsSource, "vs_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    if (vsCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs)))
      return false;
    d->SetVertexShader(vs);
    d->DrawPrimitiveUP(D3DPT_POINTLIST, 3, points, sizeof(V));
    d->SetVertexShader(nullptr);
    d->SetRenderState(D3DRS_POINTSPRITEENABLE, FALSE);
    d->SetTexture(0, nullptr);
    vs->Release();
    texture->Release();
    return true;
  }

  struct TLTex1 { float x, y, z, rhw; float u, v; };

  void texturedRect(IDirect3DDevice9* d, float x0, float y0, float x1, float y1) {
    const TLTex1 quad[4] = {
      { x0 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { x1 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
      { x0 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 0.0f, 1.0f }, { x1 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 1.0f, 1.0f },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex1));
  }

  bool sceneMsaaResolve(IDirect3DDevice9* d) {
    IDirect3DSurface9 *msaa = nullptr, *back = nullptr;
    if (FAILED(d->CreateRenderTarget(kWidth, kHeight, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &msaa, nullptr)))
      return false;
    d->GetRenderTarget(0, &back);
    d->SetRenderTarget(0, msaa);
    d->SetDepthStencilSurface(nullptr);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000020u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, TRUE);
    const TLVertex tri[3] = {
      { 3.3f, 2.7f, 0.5f, 1.0f, 0xffffffffu }, { 60.1f, 13.9f, 0.5f, 1.0f, 0xffff4000u }, { 17.6f, 45.2f, 0.5f, 1.0f, 0xff00c0ffu },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    d->StretchRect(msaa, nullptr, back, nullptr, D3DTEXF_NONE);
    d->SetRenderTarget(0, back);
    back->Release();
    msaa->Release();
    return true;
  }

  // A render target generating its mipmaps, drawn into (a clear, a triangle
  // fan, a clear in another viewport) and then sampled at levels 0 to 4; a
  // multisampled target resolved into two parts of the back buffer.
  bool sceneAutogenTarget(IDirect3DDevice9* d) {
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(32, 32, 0, D3DUSAGE_RENDERTARGET | D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                &texture, nullptr)))
      return false;
    IDirect3DSurface9 *level = nullptr, *back = nullptr, *depth = nullptr;
    texture->GetSurfaceLevel(0, &level);
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetRenderTarget(0, level);
    d->SetDepthStencilSurface(nullptr);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xffff0000u, 1.0f, 0);
    const TLVertex fan[4] = {
      { -0.5f, -0.5f, 0.5f, 1.0f, 0xff00ff00u }, { 15.5f, -0.5f, 0.5f, 1.0f, 0xff00ff00u },
      { 15.5f, 31.5f, 0.5f, 1.0f, 0xff00ff00u }, { -0.5f, 31.5f, 0.5f, 1.0f, 0xff00ff00u },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLEFAN, 2, fan, sizeof(TLVertex));
    D3DVIEWPORT9 quarter = { 16, 16, 16, 16, 0.0f, 1.0f };
    d->SetViewport(&quarter);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff0000ffu, 1.0f, 0);
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(depth);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff202020u, 1.0f, 0);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    texturedRect(d, 0.0f, 0.0f, 32.0f, 32.0f);
    texturedRect(d, 36.0f, 0.0f, 44.0f, 8.0f);
    texturedRect(d, 48.0f, 0.0f, 52.0f, 4.0f);
    texturedRect(d, 56.0f, 0.0f, 58.0f, 2.0f);
    d->SetTexture(0, nullptr);
    IDirect3DSurface9* msaa = nullptr;
    if (SUCCEEDED(d->CreateRenderTarget(12, 12, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &msaa, nullptr))) {
      d->SetRenderTarget(0, msaa);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xffffff00u, 1.0f, 0);
      d->SetRenderTarget(0, back);
      const RECT a = { 36, 34, 48, 46 }, b = { 50, 34, 62, 46 };
      d->StretchRect(msaa, nullptr, back, &a, D3DTEXF_NONE);
      d->StretchRect(msaa, nullptr, back, &b, D3DTEXF_NONE);
      msaa->Release();
    }
    if (depth) depth->Release();
    back->Release();
    level->Release();
    texture->Release();
    return true;
  }

  void texturedRectUV(IDirect3DDevice9* d, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
    const TLTex1 quad[4] = {
      { x0 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, u0, v0 }, { x1 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, u1, v0 },
      { x0 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, u0, v1 }, { x1 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, u1, v1 },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex1));
  }

  void textureStageSampling(IDirect3DDevice9* d) {
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  }

  template<typename T>
  void fillLocked(const D3DLOCKED_RECT& r, UINT width, UINT rows, T value) {
    for (UINT y = 0; y < rows; y++)
      for (UINT x = 0; x < width; x++)
        reinterpret_cast<T*>(static_cast<BYTE*>(r.pBits) + y * r.Pitch)[x] = value;
  }

  // Locks of parts of textures between draws (each draw reads the texture
  // as it was then): 32-bit, X1R5G5B5 (converted for its alpha bit), DXT1
  // blocks, and a large texture whose locked part goes through a staging
  // copy (1 MB and more).
  bool scenePartialLocks(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    textureStageSampling(d);
    IDirect3DTexture9 *argb = nullptr, *x1 = nullptr, *dxt = nullptr, *large = nullptr;
    if (FAILED(d->CreateTexture(16, 16, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &argb, nullptr))
     || FAILED(d->CreateTexture(16, 16, 1, 0, D3DFMT_X1R5G5B5, D3DPOOL_MANAGED, &x1, nullptr))
     || FAILED(d->CreateTexture(16, 16, 1, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &dxt, nullptr))
     || FAILED(d->CreateTexture(1024, 512, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &large, nullptr)))
      return false;
    D3DLOCKED_RECT r;
    argb->LockRect(0, &r, nullptr, 0);
    fillLocked<DWORD>(r, 16, 16, 0xffff0000u);
    argb->UnlockRect(0);
    d->SetTexture(0, argb);
    texturedRect(d, 0.0f, 0.0f, 16.0f, 16.0f);
    const RECT middle = { 4, 4, 12, 12 };
    argb->LockRect(0, &r, &middle, 0);
    fillLocked<DWORD>(r, 8, 8, 0xff00ff00u);
    argb->UnlockRect(0);
    texturedRect(d, 16.0f, 0.0f, 32.0f, 16.0f);
    // Two locks before the next draw.
    const RECT bottom = { 0, 12, 16, 16 }, corner = { 12, 0, 16, 4 };
    argb->LockRect(0, &r, &bottom, 0);
    fillLocked<DWORD>(r, 16, 4, 0xff0000ffu);
    argb->UnlockRect(0);
    argb->LockRect(0, &r, &corner, 0);
    fillLocked<DWORD>(r, 4, 4, 0xffffffffu);
    argb->UnlockRect(0);
    texturedRect(d, 32.0f, 0.0f, 48.0f, 16.0f);

    x1->LockRect(0, &r, nullptr, 0);
    fillLocked<WORD>(r, 16, 16, WORD(0x7c00));
    x1->UnlockRect(0);
    d->SetTexture(0, x1);
    texturedRect(d, 48.0f, 0.0f, 64.0f, 16.0f);
    const RECT quarter = { 8, 8, 16, 16 };
    x1->LockRect(0, &r, &quarter, 0);
    fillLocked<WORD>(r, 8, 8, WORD(0x03e0));
    x1->UnlockRect(0);
    texturedRect(d, 48.0f, 16.0f, 64.0f, 32.0f);

    // DXT1 blocks of one color: both endpoints the color, indices 0.
    auto blocks = [](const D3DLOCKED_RECT& lr, UINT columns, UINT rows, WORD color) {
      for (UINT y = 0; y < rows; y++)
        for (UINT x = 0; x < columns; x++) {
          WORD* block = reinterpret_cast<WORD*>(static_cast<BYTE*>(lr.pBits) + y * lr.Pitch + x * 8);
          block[0] = block[1] = color;
          block[2] = block[3] = 0;
        }
    };
    dxt->LockRect(0, &r, nullptr, 0);
    blocks(r, 4, 4, WORD(0xf800));
    dxt->UnlockRect(0);
    d->SetTexture(0, dxt);
    texturedRect(d, 0.0f, 16.0f, 16.0f, 32.0f);
    const RECT blockRect = { 4, 8, 12, 16 };
    dxt->LockRect(0, &r, &blockRect, 0);
    blocks(r, 2, 2, WORD(0x001f));
    dxt->UnlockRect(0);
    texturedRect(d, 16.0f, 16.0f, 32.0f, 32.0f);

    large->LockRect(0, &r, nullptr, 0);
    fillLocked<DWORD>(r, 1024, 512, 0xffffff00u);
    large->UnlockRect(0);
    d->SetTexture(0, large);
    // Texels 500-515 x 240-271 one to one: across the locked part's edge.
    const float u0 = 500.0f / 1024.0f, u1 = 516.0f / 1024.0f, v0 = 240.0f / 512.0f, v1 = 272.0f / 512.0f;
    texturedRectUV(d, 32.0f, 16.0f, 48.0f, 48.0f, u0, v0, u1, v1);
    const RECT lower = { 0, 256, 1024, 512 };
    large->LockRect(0, &r, &lower, 0);
    fillLocked<DWORD>(r, 1024, 256, 0xff00ffffu);
    large->UnlockRect(0);
    texturedRectUV(d, 48.0f, 32.0f, 64.0f, 48.0f, u0, v0, u1, v1);
    d->SetTexture(0, nullptr);
    argb->Release();
    x1->Release();
    dxt->Release();
    large->Release();
    return true;
  }

  // UpdateTexture copies the source's dirty region: locks of level 0 (not
  // of sublevels, nor with D3DLOCK_NO_DIRTY_UPDATE), AddDirtyRect; nothing
  // when nothing changed since the last one. Each column shows the
  // destination's two levels after one UpdateTexture.
  bool sceneUpdateTextureDirty(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff202020u, 1.0f, 0);
    textureStageSampling(d);
    IDirect3DTexture9 *system = nullptr, *video = nullptr;
    if (FAILED(d->CreateTexture(16, 16, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &system, nullptr))
     || FAILED(d->CreateTexture(16, 16, 2, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &video, nullptr)))
      return false;
    D3DLOCKED_RECT r;
    system->LockRect(0, &r, nullptr, 0);
    fillLocked<DWORD>(r, 16, 16, 0xffff0000u);
    system->UnlockRect(0);
    system->LockRect(1, &r, nullptr, 0);
    fillLocked<DWORD>(r, 8, 8, 0xffffff00u);
    system->UnlockRect(1);
    d->SetTexture(0, video);
    auto show = [&](float x) {
      d->UpdateTexture(system, video);
      texturedRect(d, x, 0.0f, x + 16.0f, 16.0f);
      texturedRect(d, x, 20.0f, x + 8.0f, 28.0f);   // the second level
    };
    show(0.0f);
    const RECT topLeft = { 0, 0, 8, 8 }, bottomRight = { 8, 8, 16, 16 }, sublevel = { 4, 0, 8, 4 };
    system->LockRect(0, &r, &topLeft, 0);
    fillLocked<DWORD>(r, 8, 8, 0xff00ff00u);
    system->UnlockRect(0);
    system->LockRect(0, &r, &bottomRight, D3DLOCK_NO_DIRTY_UPDATE);
    fillLocked<DWORD>(r, 8, 8, 0xff0000ffu);
    system->UnlockRect(0);
    system->LockRect(1, &r, &sublevel, 0);
    fillLocked<DWORD>(r, 4, 4, 0xff00ffffu);
    system->UnlockRect(1);
    show(16.0f);
    system->AddDirtyRect(&bottomRight);
    show(32.0f);
    system->LockRect(0, &r, nullptr, D3DLOCK_NO_DIRTY_UPDATE);
    fillLocked<DWORD>(r, 16, 16, 0xffffffffu);
    system->UnlockRect(0);
    show(48.0f);
    // A volume's box, and AddDirtyBox.
    IDirect3DVolumeTexture9 *systemVolume = nullptr, *videoVolume = nullptr;
    if (SUCCEEDED(d->CreateVolumeTexture(8, 8, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &systemVolume, nullptr))
     && SUCCEEDED(d->CreateVolumeTexture(8, 8, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &videoVolume, nullptr))) {
      D3DLOCKED_BOX b;
      auto fillBox = [&](UINT w, UINT h, UINT depth, DWORD color) {
        for (UINT z = 0; z < depth; z++)
          for (UINT y = 0; y < h; y++)
            for (UINT x = 0; x < w; x++)
              reinterpret_cast<DWORD*>(static_cast<BYTE*>(b.pBits) + z * b.SlicePitch + y * b.RowPitch)[x] = color;
      };
      systemVolume->LockBox(0, &b, nullptr, 0);
      fillBox(8, 8, 4, 0xff800000u);
      systemVolume->UnlockBox(0);
      d->UpdateTexture(systemVolume, videoVolume);
      const D3DBOX part = { 0, 0, 4, 4, 1, 3 }, other = { 4, 4, 8, 8, 0, 4 };
      systemVolume->LockBox(0, &b, &part, 0);
      fillBox(4, 4, 2, 0xff008000u);
      systemVolume->UnlockBox(0);
      systemVolume->LockBox(0, &b, &other, D3DLOCK_NO_DIRTY_UPDATE);
      fillBox(4, 4, 4, 0xff000080u);
      systemVolume->UnlockBox(0);
      d->UpdateTexture(systemVolume, videoVolume);
      const D3DBOX lastSlice = { 4, 4, 8, 8, 3, 4 };
      systemVolume->AddDirtyBox(&lastSlice);
      d->UpdateTexture(systemVolume, videoVolume);
      // Each slice 8x8 one to one: w through the middle of slice z.
      d->SetTexture(0, videoVolume);
      struct TLTex3 { float x, y, z, rhw; float u, v, w; };
      for (UINT slice = 0; slice < 4; slice++) {
        const float x0 = 8.0f * slice, w = (slice + 0.5f) / 4.0f;
        const TLTex3 quad[4] = {
          { x0 - 0.5f, 31.5f, 0.5f, 1.0f, 0.0f, 0.0f, w }, { x0 + 7.5f, 31.5f, 0.5f, 1.0f, 1.0f, 0.0f, w },
          { x0 - 0.5f, 39.5f, 0.5f, 1.0f, 0.0f, 1.0f, w }, { x0 + 7.5f, 39.5f, 0.5f, 1.0f, 1.0f, 1.0f, w },
        };
        d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE3(0));
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex3));
      }
    }
    if (systemVolume) systemVolume->Release();
    if (videoVolume) videoVolume->Release();
    d->SetTexture(0, nullptr);
    system->Release();
    video->Release();
    return true;
  }

  // An automatically mipmapped target drawn into several times between
  // reads (bound to stage 0 again for each): its small levels follow each
  // round of drawing.
  bool sceneAutogenRedraw(IDirect3DDevice9* d) {
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(32, 32, 0, D3DUSAGE_RENDERTARGET | D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                &texture, nullptr)))
      return false;
    IDirect3DSurface9 *level = nullptr, *back = nullptr, *depth = nullptr;
    texture->GetSurfaceLevel(0, &level);
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    textureStageSampling(d);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    auto colored = [&](float x0, float y0, float x1, float y1, DWORD color) {
      const TLVertex quad[4] = {
        { x0 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, color }, { x1 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, color },
        { x0 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, color }, { x1 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, color },
      };
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
    };
    auto intoTexture = [&](std::initializer_list<std::pair<float, DWORD>> halves) {
      d->SetTexture(0, nullptr);
      d->SetRenderTarget(0, level);
      d->SetDepthStencilSurface(nullptr);
      d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_DISABLE);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xffff0000u, 1.0f, 0);
      for (const auto& half : halves)
        colored(half.first, 0.0f, half.first + 16.0f, 32.0f, half.second);
      d->SetRenderTarget(0, back);
      d->SetDepthStencilSurface(depth);
      d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
      d->SetTexture(0, texture);
    };
    d->SetRenderTarget(0, back);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff202020u, 1.0f, 0);
    intoTexture({ { 0.0f, 0xff00ff00u }, { 16.0f, 0xff0000ffu } });
    texturedRect(d, 0.0f, 0.0f, 8.0f, 8.0f);      // level 2
    texturedRect(d, 0.0f, 10.0f, 16.0f, 26.0f);   // level 1
    intoTexture({ { 0.0f, 0xffffff00u }, { 16.0f, 0xffffff00u } });
    texturedRect(d, 20.0f, 0.0f, 28.0f, 8.0f);
    texturedRect(d, 20.0f, 10.0f, 36.0f, 26.0f);
    intoTexture({ { 16.0f, 0xff00ffffu } });
    texturedRect(d, 40.0f, 0.0f, 48.0f, 8.0f);
    texturedRect(d, 40.0f, 10.0f, 56.0f, 26.0f);
    texturedRect(d, 0.0f, 28.0f, 4.0f, 32.0f);    // level 3
    d->SetTexture(0, nullptr);
    if (depth) depth->Release();
    back->Release();
    level->Release();
    texture->Release();
    return true;
  }

  // Dynamic index buffers drawn in parts, the same part again, appended
  // to (no-overwrite) and discarded with other indices at the same place:
  // each draw reads the indices as they are then (16 and 32 bits).
  bool sceneDynamicIndices(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    // Eight quads of four vertices each, 16 pixels apart.
    TLVertex vertices[32];
    const DWORD colors[8] = { 0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffff00u, 0xffff00ffu, 0xff00ffffu, 0xffffffffu,
                              0xff808080u };
    for (UINT q = 0; q < 8; q++) {
      const float x = float(q % 4) * 16.0f + 1.0f, y = float(q / 4) * 16.0f + 1.0f;
      vertices[q * 4 + 0] = { x - 0.5f, y - 0.5f, 0.5f, 1.0f, colors[q] };
      vertices[q * 4 + 1] = { x + 13.5f, y - 0.5f, 0.5f, 1.0f, colors[q] };
      vertices[q * 4 + 2] = { x - 0.5f, y + 13.5f, 0.5f, 1.0f, colors[q] };
      vertices[q * 4 + 3] = { x + 13.5f, y + 13.5f, 0.5f, 1.0f, colors[q] & 0xff7f7f7fu };
    }
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9 *ib16 = nullptr, *ib32 = nullptr;
    if (FAILED(d->CreateVertexBuffer(sizeof(vertices), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb, nullptr))
     || FAILED(d->CreateIndexBuffer(64 * sizeof(WORD), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT,
                                    &ib16, nullptr))
     || FAILED(d->CreateIndexBuffer(64 * sizeof(DWORD), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_DEFAULT,
                                    &ib32, nullptr)))
      return false;
    void* data = nullptr;
    vb->Lock(0, 0, &data, 0);
    std::memcpy(data, vertices, sizeof(vertices));
    vb->Unlock();
    auto quadIndices = [](UINT q, auto* out) {
      const UINT b = q * 4;
      const UINT order[6] = { b, b + 1, b + 2, b + 2, b + 1, b + 3 };
      for (UINT i = 0; i < 6; i++)
        out[i] = static_cast<std::remove_pointer_t<decltype(out)>>(order[i]);
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
    d->SetIndices(ib16);
    WORD* words = nullptr;
    ib16->Lock(0, 0, reinterpret_cast<void**>(&words), D3DLOCK_DISCARD);
    for (UINT q = 0; q < 4; q++)
      quadIndices(q, words + q * 6);
    ib16->Unlock();
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 0, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 6, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 6, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 0, 4);
    // Appended: quad 4 after the first four, then quad 3 from before.
    ib16->Lock(24 * sizeof(WORD), 6 * sizeof(WORD), reinterpret_cast<void**>(&words), D3DLOCK_NOOVERWRITE);
    quadIndices(4, words);
    ib16->Unlock();
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 24, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 18, 2);
    // Discarded: other quads where the first ones were.
    ib16->Lock(0, 0, reinterpret_cast<void**>(&words), D3DLOCK_DISCARD);
    quadIndices(5, words);
    quadIndices(6, words + 6);
    ib16->Unlock();
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 0, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 6, 2);
    DWORD* dwords = nullptr;
    ib32->Lock(0, 0, reinterpret_cast<void**>(&dwords), D3DLOCK_DISCARD);
    quadIndices(2, dwords);
    quadIndices(7, dwords + 6);
    ib32->Unlock();
    d->SetIndices(ib32);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 6, 2);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 32, 6, 2);
    d->SetIndices(nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    ib32->Release();
    ib16->Release();
    vb->Release();
    return true;
  }

  // Partial clears, blits (StretchRect, ColorFill) between draws that set
  // nothing again: their textures, samplers, shaders, constants, streams
  // and indices stay bound as the draws before them left them.
  bool sceneQuadBindings(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* checker = checkerTexture(d, 8);
    IDirect3DSurface9 *offscreen = nullptr, *back = nullptr;
    if (!checker || FAILED(d->CreateRenderTarget(16, 16, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &offscreen, nullptr)))
      return false;
    d->GetRenderTarget(0, &back);
    textureStageSampling(d);
    d->SetTexture(0, checker);
    texturedRect(d, 0.0f, 0.0f, 16.0f, 16.0f);
    const D3DRECT cleared = { 20, 0, 30, 10 };
    d->Clear(1, &cleared, D3DCLEAR_TARGET, 0xffff0000u, 1.0f, 0);
    texturedRect(d, 16.0f, 16.0f, 32.0f, 32.0f);
    d->ColorFill(offscreen, nullptr, 0xff00ff00u);
    const RECT linearTo = { 34, 0, 44, 10 };
    d->StretchRect(offscreen, nullptr, back, &linearTo, D3DTEXF_LINEAR);
    texturedRect(d, 32.0f, 16.0f, 48.0f, 32.0f);
    const RECT half = { 0, 0, 8, 16 };
    d->ColorFill(offscreen, &half, 0xff0000ffu);
    const RECT pointTo = { 46, 0, 62, 16 };
    d->StretchRect(offscreen, nullptr, back, &pointTo, D3DTEXF_POINT);
    texturedRect(d, 48.0f, 16.0f, 64.0f, 32.0f);
    d->SetTexture(0, nullptr);

    // Shaders with two streams and indices, drawn again after a partial
    // clear of part of what they drew.
    const auto vsCode = compile(kVs2, "vs_2_0");
    const auto psCode = compile(kPs2, "ps_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 1, 0, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
      { 1, 4, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    d->CreateVertexDeclaration(elements, &decl);
    const float positions[] = { -1.0f, 1.0f, 0.5f, 1.0f, 1.0f, 0.5f, -1.0f, -1.0f, 0.5f, 1.0f, -1.0f, 0.5f };
    struct Attr { DWORD color; float u, v; };
    const Attr attrs[] = { { 0xffffffffu, 0.0f, 0.0f }, { 0xffff8080u, 1.0f, 0.0f }, { 0xff80ff80u, 0.0f, 1.0f },
                           { 0xff8080ffu, 1.0f, 1.0f } };
    const WORD indices[] = { 0, 1, 2, 1, 3, 2 };
    IDirect3DVertexBuffer9 *vb0 = nullptr, *vb1 = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    void* data;
    d->CreateVertexBuffer(sizeof(positions), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb0, nullptr);
    vb0->Lock(0, 0, &data, 0); std::memcpy(data, positions, sizeof(positions)); vb0->Unlock();
    d->CreateVertexBuffer(sizeof(attrs), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb1, nullptr);
    vb1->Lock(0, 0, &data, 0); std::memcpy(data, attrs, sizeof(attrs)); vb1->Unlock();
    d->CreateIndexBuffer(sizeof(indices), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr);
    ib->Lock(0, 0, &data, 0); std::memcpy(data, indices, sizeof(indices)); ib->Unlock();
    // Into x 0-32, y 32-48.
    const float matrix[16] = { 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f / 3.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f,
                               -0.5f, -2.0f / 3.0f, 0.0f, 1.0f };
    const float tint[4] = { 1.0f, 0.9f, 0.8f, 1.0f };
    const float k[4] = { 0.1f, 0.0f, 0.2f, 0.0f };
    d->SetVertexShaderConstantF(0, matrix, 4);
    d->SetVertexShaderConstantF(4, tint, 1);
    d->SetPixelShaderConstantF(0, k, 1);
    d->SetVertexDeclaration(decl);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetStreamSource(0, vb0, 0, 12);
    d->SetStreamSource(1, vb1, 0, sizeof(Attr));
    d->SetIndices(ib);
    d->SetTexture(0, checker);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
    const D3DRECT overShader = { 8, 36, 24, 44 };
    d->Clear(1, &overShader, D3DCLEAR_TARGET, 0xff0000ffu, 1.0f, 0);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
    // And a part the second draw does not cover: shows the clear happened.
    const D3DRECT beside = { 36, 36, 44, 44 };
    d->Clear(1, &beside, D3DCLEAR_TARGET, 0xffff00ffu, 1.0f, 0);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetStreamSource(1, nullptr, 0, 0);
    d->SetIndices(nullptr);
    decl->Release(); vs->Release(); ps->Release(); vb0->Release(); vb1->Release(); ib->Release();
    offscreen->Release();
    back->Release();
    checker->Release();
    return true;
  }

  // Draws reading the texture they draw into, each pixel its own texel
  // (StarCraft II's depth of field blurs the scene in place): a float target
  // through a pixel shader, an 8-bit one through the fixed stages; both
  // then shown in the back buffer.
  bool sceneTargetFeedback(IDirect3DDevice9* d) {
    const char* psSource = R"(
sampler2D scene : register(s0);
float4 size : register(c0);
float4 main(float2 pos : VPOS) : COLOR {
  float4 c = tex2Dlod(scene, float4((pos + 0.5) * size.zw, 0, 0));
  return c * float4(0.5, 0.25, 2.0, 1.0) + float4(0.125, 0.25, 0.0625, -0.25);
})";
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DPixelShader9* ps = nullptr;
    if (psCode.empty() || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    IDirect3DTexture9 *hdr = nullptr, *ldr = nullptr;
    if (FAILED(d->CreateTexture(32, 32, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &hdr, nullptr))
     || FAILED(d->CreateTexture(32, 32, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &ldr, nullptr)))
      return false;
    IDirect3DSurface9 *hdrLevel = nullptr, *ldrLevel = nullptr, *back = nullptr, *depth = nullptr;
    hdr->GetSurfaceLevel(0, &hdrLevel);
    ldr->GetSurfaceLevel(0, &ldrLevel);
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetDepthStencilSurface(nullptr);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    const TLVertex tri[3] = {
      { 2.0f, 1.0f, 0.5f, 1.0f, 0xffffffffu }, { 30.0f, 6.0f, 0.5f, 1.0f, 0xffff4000u }, { 9.0f, 29.0f, 0.5f, 1.0f, 0x8000c0ffu },
    };
    const TLVertex full[4] = {
      { -0.5f, -0.5f, 0.5f, 1.0f, 0xffffffffu }, { 31.5f, -0.5f, 0.5f, 1.0f, 0xffffffffu },
      { -0.5f, 31.5f, 0.5f, 1.0f, 0xffffffffu }, { 31.5f, 31.5f, 0.5f, 1.0f, 0xffffffffu },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (IDirect3DSurface9* level : { hdrLevel, ldrLevel }) {
      d->SetRenderTarget(0, level);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff306090u, 1.0f, 0);
      d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    }
    // The float target reads itself through the shader. (A second such
    // draw reads what the first drew or not: Windows' NVIDIA driver gives
    // the texture before the first.)
    d->SetRenderTarget(0, hdrLevel);
    d->SetTexture(0, hdr);
    const float size[4] = { 32.0f, 32.0f, 1.0f / 32.0f, 1.0f / 32.0f };
    d->SetPixelShaderConstantF(0, size, 1);
    d->SetPixelShader(ps);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, full, sizeof(TLVertex));
    d->SetPixelShader(nullptr);
    // The 8-bit target reads itself through the fixed stages (texture
    // times the texture factor).
    d->SetRenderTarget(0, ldrLevel);
    d->SetTexture(0, ldr);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    const TLTex1 ffpQuad[4] = {
      { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { 31.5f, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
      { -0.5f, 31.5f, 0.5f, 1.0f, 0.0f, 1.0f }, { 31.5f, 31.5f, 0.5f, 1.0f, 1.0f, 1.0f },
    };
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0xff80c040u);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, ffpQuad, sizeof(TLTex1));
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_CURRENT);
    // Both in the back buffer.
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(depth);
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTexture(0, hdr);
    texturedRect(d, 0.0f, 0.0f, 32.0f, 32.0f);
    d->SetTexture(0, ldr);
    texturedRect(d, 32.0f, 0.0f, 64.0f, 32.0f);
    d->SetTexture(0, nullptr);
    if (depth) depth->Release();
    back->Release();
    ldrLevel->Release();
    hdrLevel->Release();
    ldr->Release();
    hdr->Release();
    ps->Release();
    return true;
  }

  // A vertex shader reading c[i] relatively, i per quad: constants set
  // (colours), never set (black) and set later past the first ones.
  bool sceneRelativeWindow(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff202020u, 1.0f, 0);
    const char* vsSource = R"(
float4 c[96] : register(c0);
struct VO { float4 p : POSITION; float4 col : COLOR0; };
VO main(float4 p : POSITION, float index : TEXCOORD0) { VO o; o.p = p; o.col = c[(int)index]; return o; })";
    const char* psSource = "float4 main(float4 col : COLOR0) : COLOR { return col; }";
    const auto vsCode = compile(vsSource, "vs_3_0");
    const auto psCode = compile(psSource, "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs))
     || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE1(0));
    struct V { float x, y, z, w, index; };
    auto quad = [&](int cell, float index) {
      const float x0 = -1.0f + 0.25f * float(cell % 8), y0 = 1.0f - 0.5f * float(cell / 8);
      const V v[4] = { { x0, y0, 0.5f, 1, index }, { x0 + 0.25f, y0, 0.5f, 1, index },
                       { x0, y0 - 0.5f, 0.5f, 1, index }, { x0 + 0.25f, y0 - 0.5f, 0.5f, 1, index } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
    };
    float colours[8][4];
    for (int i = 0; i < 8; i++) {
      colours[i][0] = float(i & 1);
      colours[i][1] = float((i >> 1) & 1);
      colours[i][2] = float((i >> 2) & 1) * 0.5f + 0.25f;
      colours[i][3] = 1.0f;
    }
    d->SetVertexShaderConstantF(0, &colours[0][0], 8);
    const float indices[8] = { 0, 3, 7, 8, 9, 31, 60, 95 };
    for (int i = 0; i < 8; i++)
      quad(i, indices[i]);
    const float late[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
    d->SetVertexShaderConstantF(60, late, 1);
    for (int i = 0; i < 8; i++)
      quad(8 + i, indices[i]);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    vs->Release();
    ps->Release();
    return true;
  }

  // Fixed-function stages whose operation takes a texture none is bound
  // to: one 8x16 cell per operation (stage 0, then stage 1 after a stage 0
  // adding the texture factor), blended by the result's alpha; a third row
  // of such stages 0 before a stage 1 adding the factor.
  bool sceneFfpNoTexture(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff204060u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0x60402010u);
    d->SetTexture(0, nullptr);
    d->SetTexture(1, nullptr);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    struct Op { D3DTEXTUREOP color; DWORD arg1, arg2; D3DTEXTUREOP alpha; DWORD alphaArg1, alphaArg2; };
    const Op ops[8] = {
      { D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_TEXTURE, D3DTA_DIFFUSE },   // the defaults
      { D3DTOP_ADD, D3DTA_TEXTURE, D3DTA_DIFFUSE, D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_DIFFUSE },
      { D3DTOP_SELECTARG2, D3DTA_TEXTURE, D3DTA_TFACTOR, D3DTOP_SELECTARG2, D3DTA_TEXTURE, D3DTA_TFACTOR },
      { D3DTOP_SELECTARG1, D3DTA_TEXTURE | D3DTA_COMPLEMENT, D3DTA_DIFFUSE, D3DTOP_ADD, D3DTA_DIFFUSE, D3DTA_TEXTURE },
      { D3DTOP_SUBTRACT, D3DTA_DIFFUSE, D3DTA_TEXTURE, D3DTOP_SELECTARG1, D3DTA_TFACTOR, D3DTA_TEXTURE },
      { D3DTOP_BLENDTEXTUREALPHA, D3DTA_TFACTOR, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTA_DIFFUSE },
      { D3DTOP_MODULATE2X, D3DTA_DIFFUSE, D3DTA_TFACTOR, D3DTOP_MODULATE, D3DTA_TEXTURE | D3DTA_ALPHAREPLICATE, D3DTA_DIFFUSE },
      { D3DTOP_ADDSIGNED, D3DTA_TEXTURE, D3DTA_DIFFUSE, D3DTOP_SUBTRACT, D3DTA_DIFFUSE, D3DTA_TEXTURE },
    };
    for (int row = 0; row < 2; row++) {
      const DWORD stage = DWORD(row);
      if (row == 1) {
        d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_ADD);
        d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
        d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
      }
      for (int i = 0; i < 8; i++) {
        const Op& op = ops[i];
        d->SetTextureStageState(stage, D3DTSS_COLOROP, op.color);
        d->SetTextureStageState(stage, D3DTSS_COLORARG1, op.arg1);
        d->SetTextureStageState(stage, D3DTSS_COLORARG2, row == 1 && op.arg2 == D3DTA_DIFFUSE ? D3DTA_CURRENT : op.arg2);
        d->SetTextureStageState(stage, D3DTSS_ALPHAOP, op.alpha);
        d->SetTextureStageState(stage, D3DTSS_ALPHAARG1, op.alphaArg1);
        d->SetTextureStageState(stage, D3DTSS_ALPHAARG2, op.alphaArg2);
        const float x0 = float(i * 8), x1 = x0 + 8.0f, y0 = float(row * 16), y1 = y0 + 16.0f;
        const TLVertex quad[4] = {
          { x0 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 0x80ff8040u }, { x1 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 0x80ff8040u },
          { x0 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 0xc040c0ffu }, { x1 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 0xc040c0ffu },
        };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
      }
      d->SetTextureStageState(stage, D3DTSS_COLOROP, row ? D3DTOP_DISABLE : D3DTOP_MODULATE);
    }
    // Third row: stage 0 without its texture, stage 1 adding the factor.
    struct Pair { D3DTEXTUREOP color; DWORD arg1, arg2; D3DTEXTUREOP alpha; DWORD alphaArg1, alphaArg2; bool second; };
    const Pair pairs[4] = {
      { D3DTOP_SUBTRACT, D3DTA_DIFFUSE, D3DTA_TEXTURE, D3DTOP_SELECTARG1, D3DTA_TFACTOR, D3DTA_DIFFUSE, true },
      { D3DTOP_ADD, D3DTA_DIFFUSE, D3DTA_TFACTOR, D3DTOP_SELECTARG1, D3DTA_TEXTURE, D3DTA_DIFFUSE, false },
      { D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTA_TEXTURE, D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_TFACTOR, true },
      { D3DTOP_MODULATE, D3DTA_TEXTURE, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTA_TEXTURE, true },
    };
    for (int i = 0; i < 4; i++) {
      const Pair& op = pairs[i];
      d->SetTextureStageState(0, D3DTSS_COLOROP, op.color);
      d->SetTextureStageState(0, D3DTSS_COLORARG1, op.arg1);
      d->SetTextureStageState(0, D3DTSS_COLORARG2, op.arg2);
      d->SetTextureStageState(0, D3DTSS_ALPHAOP, op.alpha);
      d->SetTextureStageState(0, D3DTSS_ALPHAARG1, op.alphaArg1);
      d->SetTextureStageState(0, D3DTSS_ALPHAARG2, op.alphaArg2);
      d->SetTextureStageState(1, D3DTSS_COLOROP, op.second ? D3DTOP_ADD : D3DTOP_DISABLE);
      d->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
      d->SetTextureStageState(1, D3DTSS_COLORARG2, D3DTA_TFACTOR);
      d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      d->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_CURRENT);
      const float x0 = float(i * 16), x1 = x0 + 16.0f, y0 = 32.0f, y1 = 48.0f;
      const TLVertex quad[4] = {
        { x0 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 0x80ff8040u }, { x1 - 0.5f, y0 - 0.5f, 0.5f, 1.0f, 0x80ff8040u },
        { x0 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 0xc040c0ffu }, { x1 - 0.5f, y1 - 0.5f, 0.5f, 1.0f, 0xc040c0ffu },
      };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
    }
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    return true;
  }

  // Textures of the formats that convert or compress, sampled side by side.
  bool sceneFormats(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    const D3DFORMAT formats[6] = { D3DFMT_L8, D3DFMT_A8L8, D3DFMT_R5G6B5, D3DFMT_A4R4G4B4, D3DFMT_DXT1, D3DFMT_A1R5G5B5 };
    for (int f = 0; f < 6; f++) {
      IDirect3DTexture9* texture = nullptr;
      if (FAILED(d->CreateTexture(8, 8, 1, 0, formats[f], D3DPOOL_MANAGED, &texture, nullptr)))
        return false;
      D3DLOCKED_RECT rect;
      texture->LockRect(0, &rect, nullptr, 0);
      BYTE* bits = static_cast<BYTE*>(rect.pBits);
      if (formats[f] == D3DFMT_DXT1) {
        // Four blocks: two colors each, a pattern of indices.
        for (int block = 0; block < 4; block++) {
          WORD* colors = reinterpret_cast<WORD*>(bits + (block / 2) * rect.Pitch + (block % 2) * 8);
          colors[0] = WORD(0xf800 >> (block * 2)) | 0x001f;
          colors[1] = WORD(0x07e0 + block * 3);
          *reinterpret_cast<DWORD*>(colors + 2) = 0x1b1b4e4eu ^ (block * 0x01010101u);
        }
      } else {
        for (UINT y = 0; y < 8; y++)
          for (UINT x = 0; x < 8; x++) {
            const UINT v = (x * 37 + y * 23) & 0xff;
            BYTE* p = bits + y * rect.Pitch;
            switch (formats[f]) {
              case D3DFMT_L8: p[x] = BYTE(v); break;
              case D3DFMT_A8L8: p[x * 2] = BYTE(v); p[x * 2 + 1] = BYTE(255 - v); break;
              default: reinterpret_cast<WORD*>(p)[x] = WORD(v * 257 ^ (y << 11)); break;
            }
          }
      }
      texture->UnlockRect(0);
      d->SetTexture(0, texture);
      const float x = float((f % 3) * 21), y = float((f / 3) * 24);
      texturedRect(d, x, y, x + 20.0f, y + 23.0f);
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    return true;
  }

  bool sceneUpdateTextureAndQuery(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    IDirect3DTexture9 *system = nullptr, *video = nullptr;
    if (FAILED(d->CreateTexture(16, 16, 2, 0, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &system, nullptr))
     || FAILED(d->CreateTexture(16, 16, 2, 0, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &video, nullptr)))
      return false;
    for (UINT level = 0; level < 2; level++) {
      D3DLOCKED_RECT rect;
      system->LockRect(level, &rect, nullptr, 0);
      const UINT size = 16 >> level;
      for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++)
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = level ? 0xff00ff00u : (0xff000000u | (x * 16 << 16) | (y * 16));
      system->UnlockRect(level);
    }
    d->UpdateTexture(system, video);
    d->SetTexture(0, video);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
    texturedRect(d, 0.0f, 0.0f, 32.0f, 32.0f);
    texturedRect(d, 40.0f, 0.0f, 48.0f, 8.0f);   // the second level
    d->SetTexture(0, nullptr);
    // An occlusion query: the pixels of a rectangle, shown as its width.
    IDirect3DQuery9* query = nullptr;
    if (FAILED(d->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query)))
      return false;
    query->Issue(D3DISSUE_BEGIN);
    const TLVertex quad[4] = {
      { 2.0f, 36.0f, 0.5f, 1.0f, 0xff404040u }, { 12.0f, 36.0f, 0.5f, 1.0f, 0xff404040u },
      { 2.0f, 44.0f, 0.5f, 1.0f, 0xff404040u }, { 12.0f, 44.0f, 0.5f, 1.0f, 0xff404040u },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLVertex));
    query->Issue(D3DISSUE_END);
    DWORD pixels = 0;
    while (query->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH) == S_FALSE) {}
    query->Release();
    const float width = float(pixels) / 8.0f;
    const TLVertex bar[4] = {
      { 20.0f, 40.0f, 0.5f, 1.0f, 0xffffff00u }, { 20.0f + width, 40.0f, 0.5f, 1.0f, 0xffffff00u },
      { 20.0f, 44.0f, 0.5f, 1.0f, 0xffffff00u }, { 20.0f + width, 44.0f, 0.5f, 1.0f, 0xffffff00u },
    };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, bar, sizeof(TLVertex));
    system->Release();
    video->Release();
    return pixels == 80;
  }

  bool sceneFixedFunctionExtras(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    D3DMATRIX view = translation(0.0f, 0.0f, 3.0f), proj = perspective(1.0f, 4.0f / 3.0f, 0.5f, 10.0f);
    d->SetTransform(D3DTS_VIEW, &view);
    d->SetTransform(D3DTS_PROJECTION, &proj);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    // Vertex blending between two world matrices by one weight.
    D3DMATRIX w0 = translation(-0.8f, 0.0f, 0.0f), w1 = rotationY(0.7f);
    w1._41 = 0.6f; w1._42 = 0.3f;
    d->SetTransform(D3DTS_WORLDMATRIX(0), &w0);
    d->SetTransform(D3DTS_WORLDMATRIX(1), &w1);
    d->SetRenderState(D3DRS_VERTEXBLEND, D3DVBF_1WEIGHTS);
    struct BV { float x, y, z, weight; DWORD c; };
    const BV strip[4] = { { -0.5f, 0.9f, 0.0f, 1.0f, 0xffff0000u }, { 0.5f, 0.9f, 0.0f, 0.7f, 0xff00ff00u },
                          { -0.5f, -0.1f, 0.0f, 0.3f, 0xff0000ffu }, { 0.5f, -0.1f, 0.0f, 0.0f, 0xffffffffu } };
    d->SetFVF(D3DFVF_XYZB1 | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, strip, sizeof(BV));
    d->SetRenderState(D3DRS_VERTEXBLEND, D3DVBF_DISABLE);
    D3DMATRIX world = identity();
    d->SetTransform(D3DTS_WORLD, &world);
    // A texture transform (scale, offset) and a bump-mapped stage.
    IDirect3DTexture9* base = checkerTexture(d, 8);
    IDirect3DTexture9* bump = nullptr;
    d->CreateTexture(8, 8, 1, 0, D3DFMT_V8U8, D3DPOOL_MANAGED, &bump, nullptr);
    D3DLOCKED_RECT rect;
    bump->LockRect(0, &rect, nullptr, 0);
    for (UINT y = 0; y < 8; y++)
      for (UINT x = 0; x < 8; x++) {
        signed char* p = reinterpret_cast<signed char*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch) + x * 2;
        p[0] = static_cast<signed char>((int(x) - 4) * 12);
        p[1] = static_cast<signed char>((int(y) - 4) * -9);
      }
    bump->UnlockRect(0);
    D3DMATRIX texMatrix = identity();
    texMatrix._11 = 2.0f; texMatrix._22 = 1.5f; texMatrix._31 = 0.25f;
    d->SetTransform(D3DTS_TEXTURE1, &texMatrix);
    d->SetTexture(0, bump);
    d->SetTexture(1, base);
    for (DWORD s = 0; s < 2; s++) {
      d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }
    const float m00 = 0.06f, m01 = 0.0f, m10 = 0.0f, m11 = 0.06f;
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_BUMPENVMAP);
    d->SetTextureStageState(0, D3DTSS_BUMPENVMAT00, *reinterpret_cast<const DWORD*>(&m00));
    d->SetTextureStageState(0, D3DTSS_BUMPENVMAT01, *reinterpret_cast<const DWORD*>(&m01));
    d->SetTextureStageState(0, D3DTSS_BUMPENVMAT10, *reinterpret_cast<const DWORD*>(&m10));
    d->SetTextureStageState(0, D3DTSS_BUMPENVMAT11, *reinterpret_cast<const DWORD*>(&m11));
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 0);
    d->SetTextureStageState(1, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
    struct TV { float x, y, z; float u, v; };
    const TV quad[4] = { { -1.2f, -0.2f, 0.0f, 0.0f, 0.0f }, { 1.2f, -0.2f, 0.0f, 1.0f, 0.0f },
                         { -1.2f, -1.1f, 0.0f, 0.0f, 1.0f }, { 1.2f, -1.1f, 0.0f, 1.0f, 1.0f } };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TV));
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
    d->SetTextureStageState(1, D3DTSS_TEXCOORDINDEX, 1);
    d->SetTexture(0, nullptr);
    d->SetTexture(1, nullptr);
    base->Release();
    bump->Release();
    return true;
  }

  bool sceneCubeVolumeShader(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DCubeTexture9* cube = nullptr;
    IDirect3DVolumeTexture9* volume = nullptr;
    if (FAILED(d->CreateCubeTexture(4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr))
     || FAILED(d->CreateVolumeTexture(4, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &volume, nullptr)))
      return false;
    for (UINT face = 0; face < 6; face++) {
      D3DLOCKED_RECT rect;
      cube->LockRect(D3DCUBEMAP_FACES(face), 0, &rect, nullptr, 0);
      for (UINT y = 0; y < 4; y++)
        for (UINT x = 0; x < 4; x++)
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = 0xff000000u | (face * 40 << 16) | (x * 60 << 8) | (y * 60);
      cube->UnlockRect(D3DCUBEMAP_FACES(face), 0);
    }
    D3DLOCKED_BOX box;
    volume->LockBox(0, &box, nullptr, 0);
    for (UINT z = 0; z < 4; z++)
      for (UINT y = 0; y < 4; y++)
        for (UINT x = 0; x < 4; x++)
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(box.pBits) + z * box.SlicePitch + y * box.RowPitch)[x] =
            0xff000000u | (x * 60 << 16) | (y * 60 << 8) | (z * 60);
    volume->UnlockBox(0);
    const char* psSource = R"(
samplerCUBE envmap : register(s0);
sampler3D field : register(s1);
float4 main(float2 t : TEXCOORD0) : COLOR {
  float3 dir = float3(t.x * 2 - 1, t.y * 2 - 1, 0.35);
  return lerp(texCUBE(envmap, dir), tex3D(field, float3(t, t.x * 0.7 + 0.1)), t.y > 0.5 ? 1 : 0);
})";
    const auto code = compile(psSource, "ps_2_0");
    IDirect3DPixelShader9* ps = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &ps)))
      return false;
    d->SetPixelShader(ps);
    d->SetTexture(0, cube);
    d->SetTexture(1, volume);
    for (DWORD s = 0; s < 2; s++) {
      d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    }
    texturedRect(d, 0.0f, 0.0f, float(kWidth), float(kHeight));
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    d->SetTexture(1, nullptr);
    ps->Release();
    cube->Release();
    volume->Release();
    return true;
  }

  // Objects the application released while bound: the device keeps them
  // until they are unbound (a texture and a vertex buffer drawn after their
  // release), then lets them go (textures of 1 MB created, bound, released
  // and unbound frame by frame must not pile up).
  double privateBytes() {
    PROCESS_MEMORY_COUNTERS_EX counters = {};
    counters.cb = sizeof(counters);
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    return double(counters.PrivateUsage);
  }

  bool sceneReleasedBound(IDirect3DDevice9* d) {
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    struct V { float x, y, z, w, u, v; };
    const V tiny[4] = { { 0, 0, 0.5f, 1, 0, 0 }, { 4, 0, 0.5f, 1, 1, 0 }, { 0, 4, 0.5f, 1, 0, 1 }, { 4, 4, 0.5f, 1, 1, 1 } };
    // The memory of the second 300 frames against the first: allocators
    // keep some (a plateau), released textures that stay grow without end.
    double settled = 0.0;
    for (int frame = 0; frame < 600; frame++) {
      if (frame == 300)
        settled = privateBytes();
      IDirect3DTexture9* big = nullptr;
      if (FAILED(d->CreateTexture(512, 512, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &big, nullptr)))
        return false;
      d->SetTexture(0, big);
      big->Release();
      d->BeginScene();
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, tiny, sizeof(V));
      d->EndScene();
      d->SetTexture(0, nullptr);
      d->Present(nullptr, nullptr, nullptr, nullptr);
    }
    const double grown = (privateBytes() - settled) / (1024.0 * 1024.0);
    if (grown > 64.0) {
      std::printf("  released_bound: private bytes grew by %.0f MB over another 300 textures of 1 MB\n", grown);
      return false;
    }
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
    IDirect3DTexture9* texture = checkerTexture(d, 16);
    IDirect3DVertexBuffer9* vb = nullptr;
    if (!texture || FAILED(d->CreateVertexBuffer(sizeof(V) * 4, D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_TEX1,
                                                 D3DPOOL_MANAGED, &vb, nullptr)))
      return false;
    V* v = nullptr;
    vb->Lock(0, 0, reinterpret_cast<void**>(&v), 0);
    const V quad[4] = { { 16, 16, 0.5f, 1, 0, 0 }, { 112, 16, 0.5f, 1, 1, 0 }, { 16, 112, 0.5f, 1, 0, 1 }, { 112, 112, 0.5f, 1, 1, 1 } };
    std::memcpy(v, quad, sizeof(quad));
    vb->Unlock();
    d->SetTexture(0, texture);
    d->SetStreamSource(0, vb, 0, sizeof(V));
    texture->Release();
    vb->Release();
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
    d->SetTexture(0, nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    return true;
  }

  // Memory textures take while their levels are locked, filled and
  // uploaded (private bytes: address space in a 32-bit process, where
  // Overlord II ran out of it). Megabytes 32-bit / 64-bit:
  // - 48 MB of DXT5: the application's copy takes the size of its blocks,
  //   not a row of blocks per pixel row (four times the memory). Windows
  //   85-89 / 111-118, DXUP 101 / 252, 247 / 397 with the rows.
  // - 128 MB of A8R8G8B8: levels written once keep no CPU-visible staging
  //   copy. Windows 134 / 271, DXUP 198 / 395, 253 / 387 with the copies
  //   (in 64-bit the buffers kept for reuse take as much).
  bool sceneTextureMemory(IDirect3DDevice9* d) {
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    struct V { float x, y, z, w, u, v; };
    const V tiny[4] = { { 0, 0, 0.5f, 1, 0, 0 }, { 4, 0, 0.5f, 1, 1, 0 }, { 0, 4, 0.5f, 1, 0, 1 }, { 4, 4, 0.5f, 1, 1, 1 } };
    // Opaque DXT5 blocks of one colour: alpha 255, colour 0 a green.
    const uint8_t block[16] = { 255, 255, 0, 0, 0, 0, 0, 0, 0xe0, 0x07, 0, 0, 0, 0, 0, 0 };
    const bool smallSpace = sizeof(void*) == 4;
    const struct {
      D3DFORMAT format;
      int count;            // 1024x1024 with mips
      int dataMb;
      double limitMb;
      const char* name;
    } passes[] = {
      // 64-bit: DXUP's upload memory as well (the run before this one
      // varies it by some 40 MB).
      { D3DFMT_DXT5, 36, 48, smallSpace ? 160.0 : 380.0, "DXT5" },
      { D3DFMT_A8R8G8B8, 24, 128, smallSpace ? 225.0 : 520.0, "A8R8G8B8" },
    };
    // Kept to the end: memory one pass gave back must not lower the next.
    std::vector<IDirect3DTexture9*> textures;
    IDirect3DTexture9* last[2] = {};
    bool ok = true;
    for (int p = 0; p < 2 && ok; p++) {
      const double before = privateBytes();
      for (int i = 0; i < passes[p].count && ok; i++) {
        IDirect3DTexture9* texture = nullptr;
        if (FAILED(d->CreateTexture(1024, 1024, 0, 0, passes[p].format, D3DPOOL_MANAGED, &texture, nullptr))) {
          ok = false;
          break;
        }
        textures.push_back(texture);
        for (UINT level = 0; level < texture->GetLevelCount(); level++) {
          D3DSURFACE_DESC desc;
          D3DLOCKED_RECT locked;
          texture->GetLevelDesc(level, &desc);
          if (FAILED(texture->LockRect(level, &locked, nullptr, 0))) {
            ok = false;
            break;
          }
          auto* bits = static_cast<uint8_t*>(locked.pBits);
          if (passes[p].format == D3DFMT_DXT5) {
            for (UINT y = 0; y < (desc.Height + 3) / 4; y++)
              for (UINT x = 0; x < (desc.Width + 3) / 4; x++)
                std::memcpy(bits + y * locked.Pitch + x * 16, block, 16);
          } else {
            for (UINT y = 0; y < desc.Height; y++)
              for (UINT x = 0; x < desc.Width; x++)
                reinterpret_cast<uint32_t*>(bits + y * locked.Pitch)[x] = 0xff3060c0u;
          }
          texture->UnlockRect(level);
        }
        // Drawn: uploaded.
        d->SetTexture(0, texture);
        d->BeginScene();
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, tiny, sizeof(V));
        d->EndScene();
      }
      d->SetTexture(0, nullptr);
      d->Present(nullptr, nullptr, nullptr, nullptr);
      const double grown = (privateBytes() - before) / (1024.0 * 1024.0);
      if (ok && grown > passes[p].limitMb) {
        std::printf("  texture_memory: private bytes grew by %.0f MB for %d MB of %s textures\n", grown, passes[p].dataMb,
                    passes[p].name);
        ok = false;
      }
      last[p] = textures.empty() ? nullptr : textures.back();
    }
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
    if (ok) {
      const V quad[4] = { { 16, 16, 0.5f, 1, 0, 0 }, { 112, 16, 0.5f, 1, 1, 0 }, { 16, 112, 0.5f, 1, 0, 1 }, { 112, 112, 0.5f, 1, 1, 1 } };
      const V inner[4] = { { 48, 48, 0.5f, 1, 0, 0 }, { 80, 48, 0.5f, 1, 1, 0 }, { 48, 80, 0.5f, 1, 0, 1 }, { 80, 80, 0.5f, 1, 1, 1 } };
      d->BeginScene();
      d->SetTexture(0, last[0]);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
      d->SetTexture(0, last[1]);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, inner, sizeof(V));
      d->EndScene();
      d->SetTexture(0, nullptr);
    }
    for (IDirect3DTexture9* texture : textures)
      texture->Release();
    return ok;
  }

  // Managed textures locked again after they were drawn: in a 32-bit
  // process DXUP lets their copies go once uploaded and reads them back
  // from the GPU then. Read-only locks see what was written, partial
  // writes keep the rest of the level.
  bool sceneRelockedManaged(IDirect3DDevice9* d) {
    struct Case { D3DFORMAT format; UINT size; UINT blockBytes; };   // blockBytes 0: 4 bytes a texel
    const Case cases[] = { { D3DFMT_A8R8G8B8, 128, 0 }, { D3DFMT_DXT1, 256, 8 }, { D3DFMT_DXT5, 128, 16 } };
    auto bytesOf = [](const Case& c, UINT level, UINT& rows, UINT& rowBytes) {
      const UINT s = (std::max)(1u, c.size >> level);
      rows = c.blockBytes ? (s + 3) / 4 : s;
      rowBytes = c.blockBytes ? (s + 3) / 4 * c.blockBytes : s * 4;
    };
    auto pattern = [](UINT seed, UINT row, UINT column) {
      uint32_t v = seed * 2654435761u ^ row * 40503u ^ column * 2246822519u;
      v ^= v >> 13;
      v *= 0x5bd1e995u;
      return uint8_t(v >> 24);
    };
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    struct V { float x, y, z, w, u, v; };
    const V tiny[4] = { { 0, 0, 0.5f, 1, 0, 0 }, { 4, 0, 0.5f, 1, 1, 0 }, { 0, 4, 0.5f, 1, 0, 1 }, { 4, 4, 0.5f, 1, 1, 1 } };
    IDirect3DTexture9* textures[3] = {};
    bool ok = true;
    for (int i = 0; i < 3 && ok; i++) {
      const Case& c = cases[i];
      if (FAILED(d->CreateTexture(c.size, c.size, 2, 0, c.format, D3DPOOL_MANAGED, &textures[i], nullptr)))
        return false;
      for (UINT level = 0; level < 2; level++) {
        D3DLOCKED_RECT locked;
        UINT rows, rowBytes;
        bytesOf(c, level, rows, rowBytes);
        if (FAILED(textures[i]->LockRect(level, &locked, nullptr, 0)))
          return false;
        for (UINT y = 0; y < rows; y++)
          for (UINT x = 0; x < rowBytes; x++)
            static_cast<uint8_t*>(locked.pBits)[y * locked.Pitch + x] = pattern(i * 2 + level, y, x);
        textures[i]->UnlockRect(level);
      }
      // Drawn: uploaded (and the copies gone in a 32-bit process).
      d->SetTexture(0, textures[i]);
      d->BeginScene();
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, tiny, sizeof(V));
      d->EndScene();
    }
    d->SetTexture(0, nullptr);
    d->Present(nullptr, nullptr, nullptr, nullptr);
    for (int i = 0; i < 3 && ok; i++) {
      const Case& c = cases[i];
      // Level 1 read-only, level 0 partly written: the rest stays.
      for (UINT level = 0; level < 2 && ok; level++) {
        D3DLOCKED_RECT locked;
        UINT rows, rowBytes;
        bytesOf(c, level, rows, rowBytes);
        if (FAILED(textures[i]->LockRect(level, &locked, nullptr, level ? D3DLOCK_READONLY : 0)))
          return false;
        for (UINT y = 0; y < rows && ok; y++)
          for (UINT x = 0; x < rowBytes && ok; x++)
            if (static_cast<uint8_t*>(locked.pBits)[y * locked.Pitch + x] != pattern(i * 2 + level, y, x)) {
              std::printf("  relocked_managed: format %u level %u differs at row %u byte %u\n", unsigned(c.format), level, y, x);
              ok = false;
            }
        if (level == 0 && c.format == D3DFMT_A8R8G8B8)
          for (UINT y = 8; y < 24; y++)
            for (UINT x = 8; x < 24; x++)
              reinterpret_cast<DWORD*>(static_cast<uint8_t*>(locked.pBits) + y * locked.Pitch)[x] = 0xff40c040u;
        textures[i]->UnlockRect(level);
      }
    }
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
    if (ok) {
      // The A8R8G8B8 texture's top-left 32x32 texels, one a pixel.
      const V quad[4] = { { -0.5f, -0.5f, 0.5f, 1, 0, 0 }, { 31.5f, -0.5f, 0.5f, 1, 0.25f, 0 },
                          { -0.5f, 31.5f, 0.5f, 1, 0, 0.25f }, { 31.5f, 31.5f, 0.5f, 1, 0.25f, 0.25f } };
      d->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
      d->SetTexture(0, textures[0]);
      d->BeginScene();
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
      d->EndScene();
      d->SetTexture(0, nullptr);
    }
    for (IDirect3DTexture9* texture : textures)
      if (texture) texture->Release();
    return ok;
  }

  // A managed vertex buffer locked again after it was drawn: in a 32-bit
  // process DXUP lets its copy go once all of it is on the GPU and reads it
  // back then. A read-only lock sees the vertices, a partial write moves
  // one quad and keeps the others.
  bool sceneRelockedVertexBuffer(IDirect3DDevice9* d) {
    struct V { float x, y, z, w; DWORD color; };
    // 64x48 one-pixel quads as triangle lists: 18432 vertices, 368 KB.
    const UINT quads = kWidth * kHeight, vertices = quads * 6;
    IDirect3DVertexBuffer9* vb = nullptr;
    if (FAILED(d->CreateVertexBuffer(vertices * sizeof(V), D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE,
                                     D3DPOOL_MANAGED, &vb, nullptr)))
      return false;
    auto quad = [](V* v, float x, float y, DWORD color) {
      const V corners[6] = { { x, y, 0.5f, 1, color }, { x + 1, y, 0.5f, 1, color }, { x, y + 1, 0.5f, 1, color },
                             { x + 1, y, 0.5f, 1, color }, { x + 1, y + 1, 0.5f, 1, color }, { x, y + 1, 0.5f, 1, color } };
      std::memcpy(v, corners, sizeof(corners));
    };
    auto colorOf = [](UINT i) { return 0xff000000u | (i * 2654435761u >> 8); };
    V* v = nullptr;
    if (FAILED(vb->Lock(0, 0, reinterpret_cast<void**>(&v), 0)))
      return false;
    for (UINT i = 0; i < quads; i++)
      quad(v + i * 6, float(i % kWidth) - 0.5f, float(i / kWidth) - 0.5f, colorOf(i));
    vb->Unlock();
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->SetStreamSource(0, vb, 0, sizeof(V));
    d->BeginScene();
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, quads * 2);
    d->EndScene();
    d->Present(nullptr, nullptr, nullptr, nullptr);
    bool ok = true;
    if (FAILED(vb->Lock(0, 0, reinterpret_cast<void**>(&v), D3DLOCK_READONLY)))
      return false;
    for (UINT i = 0; i < quads && ok; i++)
      if (v[i * 6 + 4].color != colorOf(i) || v[i * 6 + 4].x != float(i % kWidth) + 0.5f) {
        std::printf("  relocked_vertex_buffer: quad %u reads 0x%08lx at %.1f\n", i, v[i * 6 + 4].color, v[i * 6 + 4].x);
        ok = false;
      }
    vb->Unlock();
    // Quad 100 (row 1, column 36) becomes white: the rest stays.
    if (FAILED(vb->Lock(100 * 6 * sizeof(V), 6 * sizeof(V), reinterpret_cast<void**>(&v), 0)))
      return false;
    quad(v, float(100 % kWidth) - 0.5f, float(100 / kWidth) - 0.5f, 0xffffffffu);
    vb->Unlock();
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
    d->BeginScene();
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, quads * 2);
    d->EndScene();
    d->SetStreamSource(0, nullptr, 0, 0);
    vb->Release();
    return ok;
  }

  // Two dynamic streams of one draw where the second range no longer fits
  // into the rest of DXUP's vertex ring (8 MB, filled by degenerate draws
  // first): the ring wraps before the draw's first upload (a wrap between
  // them discarded the first stream's positions).
  bool sceneRingWrap(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    const D3DMATRIX world = identity();
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &world);
    d->SetTransform(D3DTS_PROJECTION, &world);
    const UINT ring = 8u << 20;
    IDirect3DVertexBuffer9* filler = nullptr;
    if (FAILED(d->CreateVertexBuffer(ring, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &filler, nullptr)))
      return false;
    void* bytes = nullptr;
    if (FAILED(filler->Lock(0, 0, &bytes, D3DLOCK_DISCARD)))
      return false;
    std::memset(bytes, 0, ring);   // every vertex at the origin
    filler->Unlock();
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    d->SetStreamSource(0, filler, 0, 16);
    // All of the ring, then all but 1536 bytes of it.
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, ring / 16 / 3);
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 174730);
    // 20 quads: positions (1440 bytes) and colors (480 bytes) in two buffers.
    IDirect3DVertexBuffer9 *positions = nullptr, *colors = nullptr;
    if (FAILED(d->CreateVertexBuffer(120 * 12, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &positions, nullptr))
     || FAILED(d->CreateVertexBuffer(120 * 4, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &colors, nullptr)))
      return false;
    float* p = nullptr;
    DWORD* c = nullptr;
    positions->Lock(0, 0, reinterpret_cast<void**>(&p), D3DLOCK_DISCARD);
    colors->Lock(0, 0, reinterpret_cast<void**>(&c), D3DLOCK_DISCARD);
    for (int q = 0; q < 20; q++) {
      const float x0 = -1.0f + 0.4f * (q % 5), y0 = -1.0f + 0.5f * (q / 5), x1 = x0 + 0.35f, y1 = y0 + 0.4f;
      const float corners[6][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
      for (int i = 0; i < 6; i++) {
        p[(q * 6 + i) * 3 + 0] = corners[i][0];
        p[(q * 6 + i) * 3 + 1] = corners[i][1];
        p[(q * 6 + i) * 3 + 2] = 0.5f;
        c[q * 6 + i] = 0xff000000u | (q * 12u << 16) | ((255 - q * 12u) << 8) | (i * 40u);
      }
    }
    positions->Unlock();
    colors->Unlock();
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
      { 1, 0, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },
      D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    if (FAILED(d->CreateVertexDeclaration(elements, &decl)))
      return false;
    d->SetVertexDeclaration(decl);
    d->SetStreamSource(0, positions, 0, 12);
    d->SetStreamSource(1, colors, 0, 4);
    d->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 40);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetStreamSource(1, nullptr, 0, 0);
    d->SetVertexDeclaration(nullptr);
    decl->Release();
    positions->Release();
    colors->Release();
    filler->Release();
    return true;
  }

  // Strips with 16-bit indices through vertex 65535: Direct3D 9 draws it,
  // D3D11 would cut the strip there. A static index buffer, and indices
  // from application memory.
  bool sceneStripIndex65535(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    const UINT count = 65536;
    std::vector<TLVertex> vertices(count, TLVertex{ 0.0f, 0.0f, 0.5f, 1.0f, 0xffffffffu });
    auto corners = [&](float x) {
      vertices[0] = { x + 2.0f, 2.0f, 0.5f, 1.0f, 0xffff0000u };
      vertices[1] = { x + 28.0f, 2.0f, 0.5f, 1.0f, 0xff00ff00u };
      vertices[65535] = { x + 2.0f, 40.0f, 0.5f, 1.0f, 0xff0000ffu };
      vertices[2] = { x + 28.0f, 40.0f, 0.5f, 1.0f, 0xffffff00u };
      vertices[3] = { x + 16.0f, 46.0f, 0.5f, 1.0f, 0xffff00ffu };
    };
    const WORD indices[5] = { 0, 1, 65535, 2, 3 };
    corners(0.0f);
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    if (FAILED(d->CreateVertexBuffer(count * sizeof(TLVertex), D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE,
                                     D3DPOOL_MANAGED, &vb, nullptr))
     || FAILED(d->CreateIndexBuffer(sizeof(indices), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr)))
      return false;
    void* data = nullptr;
    vb->Lock(0, 0, &data, 0);
    std::memcpy(data, vertices.data(), count * sizeof(TLVertex));
    vb->Unlock();
    ib->Lock(0, 0, &data, 0);
    std::memcpy(data, indices, sizeof(indices));
    ib->Unlock();
    d->SetStreamSource(0, vb, 0, sizeof(TLVertex));
    d->SetIndices(ib);
    d->DrawIndexedPrimitive(D3DPT_TRIANGLESTRIP, 0, 0, count, 0, 3);
    d->SetStreamSource(0, nullptr, 0, 0);
    d->SetIndices(nullptr);
    corners(32.0f);
    d->DrawIndexedPrimitiveUP(D3DPT_TRIANGLESTRIP, 0, count, 3, indices, D3DFMT_INDEX16, vertices.data(), sizeof(TLVertex));
    vb->Release();
    ib->Release();
    return true;
  }

  // A vertex shader's fog with the fixed-function pixel stage: Direct3D 9
  // ignores D3DRS_FOGVERTEXMODE (and range fog) then and blends by oFog.
  // The left half draws with the fixed-function vertex stage's linear fog
  // first, the right half with the shader (and range fog on).
  bool sceneShaderFogFixedPixels(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const D3DMATRIX world = identity();
    d->SetTransform(D3DTS_WORLD, &world);
    d->SetTransform(D3DTS_VIEW, &world);
    d->SetTransform(D3DTS_PROJECTION, &world);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, TRUE);
    d->SetRenderState(D3DRS_FOGCOLOR, 0xff20e040u);
    d->SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_LINEAR);
    d->SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_NONE);
    const float start = 0.0f, end = 2.0f;
    d->SetRenderState(D3DRS_FOGSTART, *reinterpret_cast<const DWORD*>(&start));
    d->SetRenderState(D3DRS_FOGEND, *reinterpret_cast<const DWORD*>(&end));
    struct V { float x, y, z; DWORD c; };
    const V left[4] = { { -1.0f, 1.0f, 0.2f, 0xffff0000u }, { 0.0f, 1.0f, 0.4f, 0xffff0000u },
                        { -1.0f, -1.0f, 0.6f, 0xff0000ffu }, { 0.0f, -1.0f, 0.8f, 0xff0000ffu } };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, left, sizeof(V));
    const auto code = compile(R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; float f : FOG; };
VO main(float4 p : POSITION, float4 c : COLOR0) { VO o; o.p = p; o.c = c; o.f = p.x * 0.8 + 0.1 + p.y * 0.05; return o; }
)", "vs_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    if (code.empty() || FAILED(d->CreateVertexShader(code.data(), &vs)))
      return false;
    d->SetVertexShader(vs);
    d->SetRenderState(D3DRS_RANGEFOGENABLE, TRUE);
    const V right[4] = { { 0.0f, 1.0f, 0.5f, 0xffff0000u }, { 1.0f, 1.0f, 0.5f, 0xffff8000u },
                         { 0.0f, -1.0f, 0.5f, 0xff0000ffu }, { 1.0f, -1.0f, 0.5f, 0xff00ffffu } };
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, right, sizeof(V));
    d->SetVertexShader(nullptr);
    d->SetRenderState(D3DRS_FOGENABLE, FALSE);
    d->SetRenderState(D3DRS_RANGEFOGENABLE, FALSE);
    vs->Release();
    return true;
  }

  // The alpha test and fog of the render states, switched between draws of
  // the same shaders (each pixel shader has variants without them): a row
  // per shader model and one that kills pixels itself, a column per state.
  // A second quad behind shows whether rejected pixels wrote depth.
  bool sceneStateVariants(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    d->SetRenderState(D3DRS_FOGCOLOR, 0xff2040e0u);
    d->SetRenderState(D3DRS_FOGVERTEXMODE, D3DFOG_NONE);
    d->SetRenderState(D3DRS_FOGTABLEMODE, D3DFOG_NONE);
    d->SetRenderState(D3DRS_ALPHAREF, 128);
    const auto vs2 = compile(R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; float f : FOG; };
VO main(float4 p : POSITION, float4 c : COLOR0) { VO o; o.p = p; o.c = c; o.f = 0.4; return o; }
)", "vs_2_0");
    const auto vs3 = compile(R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; };
VO main(float4 p : POSITION, float4 c : COLOR0) { VO o; o.p = p; o.c = c; return o; }
)", "vs_3_0");
    const char* plain = "float4 main(float4 c : COLOR0) : COLOR { return c; }";
    const std::vector<DWORD> ps[4] = {
      assemble("ps_1_1\nmov r0, v0\n"), compile(plain, "ps_2_0"), compile(plain, "ps_3_0"),
      compile("float4 main(float4 c : COLOR0) : COLOR { clip(c.r - 0.3); return c; }", "ps_2_0"),
    };
    IDirect3DVertexShader9* vertex[2] = {};
    if (vs2.empty() || vs3.empty() || FAILED(d->CreateVertexShader(vs2.data(), &vertex[0]))
     || FAILED(d->CreateVertexShader(vs3.data(), &vertex[1])))
      return false;
    struct V { float x, y, z; DWORD c; };
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
    // Alpha function (0: test off) and fog of each column: on and off in turn.
    const struct { DWORD function; BOOL fog; } states[] = {
      { 0, FALSE }, { D3DCMP_GREATER, FALSE }, { 0, FALSE }, { 0, TRUE }, { D3DCMP_LESS, TRUE }, { D3DCMP_ALWAYS, FALSE },
      { D3DCMP_NEVER, FALSE }, { D3DCMP_GREATEREQUAL, TRUE }, { 0, FALSE }, { D3DCMP_NOTEQUAL, FALSE },
    };
    constexpr int kColumns = int(sizeof(states) / sizeof(states[0]));
    for (int row = 0; row < 4; row++) {
      IDirect3DPixelShader9* pixel = nullptr;
      if (ps[row].empty() || FAILED(d->CreatePixelShader(ps[row].data(), &pixel)))
        continue;   // without d3dx9_43.dll no ps_1_1: on both sides
      d->SetVertexShader(vertex[row == 2]);
      d->SetPixelShader(pixel);
      for (int column = 0; column < kColumns; column++) {
        d->SetRenderState(D3DRS_ALPHATESTENABLE, states[column].function != 0);
        if (states[column].function)
          d->SetRenderState(D3DRS_ALPHAFUNC, states[column].function);
        d->SetRenderState(D3DRS_FOGENABLE, states[column].fog);
        const float x0 = -1.0f + 2.0f * float(column) / kColumns, x1 = x0 + 1.8f / kColumns;
        const float y0 = 1.0f - 0.5f * float(row), y1 = y0 - 0.45f;
        const V front[4] = { { x0, y0, 0.3f, 0x00ff8020u }, { x1, y0, 0.3f, 0x4020ff80u },
                             { x0, y1, 0.3f, 0xc0ff8020u }, { x1, y1, 0.3f, 0xff20ff80u } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, front, sizeof(V));
        d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        d->SetRenderState(D3DRS_FOGENABLE, FALSE);
        const V back[4] = { { x0, y0, 0.6f, 0xffffffffu }, { x1, y0, 0.6f, 0xffffffffu },
                            { x0, y1, 0.6f, 0xffa0a0a0u }, { x1, y1, 0.6f, 0xffa0a0a0u } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, back, sizeof(V));
      }
      d->SetPixelShader(nullptr);
      pixel->Release();
    }
    d->SetVertexShader(nullptr);
    vertex[0]->Release();
    vertex[1]->Release();
    d->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_ALWAYS);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    return true;
  }

  // An INTZ texture bound as the depth buffer, depth writes off, and read
  // by the draw it tests (soft particles): NVIDIA's and AMD's Direct3D 9
  // sample what it holds.
  bool sceneDepthReadWhileBound(IDirect3DDevice9* d) {
    IDirect3D9* d3d = nullptr;
    d->GetDirect3D(&d3d);
    const D3DFORMAT intzFormat = D3DFORMAT(MAKEFOURCC('I', 'N', 'T', 'Z'));
    const bool intz = SUCCEEDED(d3d->CheckDeviceFormat(0, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_DEPTHSTENCIL,
                                                       D3DRTYPE_TEXTURE, intzFormat));
    d3d->Release();
    if (!intz)
      return true;
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(kWidth, kHeight, 1, D3DUSAGE_DEPTHSTENCIL, intzFormat, D3DPOOL_DEFAULT, &texture, nullptr)))
      return false;
    IDirect3DSurface9 *depth = nullptr, *oldDepth = nullptr;
    texture->GetSurfaceLevel(0, &depth);
    d->GetDepthStencilSurface(&oldDepth);
    d->SetDepthStencilSurface(depth);
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
    const TLVertex tri[3] = { { 0.0f, 0.0f, 0.2f, 1.0f, 0xffff0000u }, { 64.0f, 0.0f, 0.5f, 1.0f, 0xffff0000u },
                              { 0.0f, 48.0f, 0.8f, 1.0f, 0xffff0000u } };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(TLVertex));
    // Depth writes off: a quad at 0.45 shows the depth it reads where it
    // passes the test against the same texture.
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    const auto code = compile(R"(
sampler2D depth : register(s0);
float4 main(float2 t : TEXCOORD0) : COLOR { float v = tex2D(depth, t).r; return float4(v, frac(v * 16.0), 0.5, 1); }
)", "ps_2_0");
    IDirect3DPixelShader9* ps = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &ps)))
      return false;
    d->SetPixelShader(ps);
    d->SetTexture(0, texture);
    d->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    d->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    struct TLTex { float x, y, z, rhw; float u, v; };
    const TLTex quad[4] = {
      { -0.5f, -0.5f, 0.45f, 1.0f, 0.0f, 0.0f }, { kWidth - 0.5f, -0.5f, 0.45f, 1.0f, 1.0f, 0.0f },
      { -0.5f, kHeight - 0.5f, 0.45f, 1.0f, 0.0f, 1.0f }, { kWidth - 0.5f, kHeight - 0.5f, 0.45f, 1.0f, 1.0f, 1.0f },
    };
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(TLTex));
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    d->SetDepthStencilSurface(oldDepth);
    ps->Release();
    depth->Release();
    if (oldDepth) oldDepth->Release();
    texture->Release();
    return true;
  }

  // The depth bias scales with the depth buffer's format: a draw on D24S8
  // after one on D16 with the same render states (green only where the
  // bias, 1/10000, did not push it behind the red quad 1/20000 behind).
  bool sceneDepthBiasFormats(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
    auto quad = [&](float x0, float x1, float z, DWORD color) {
      const TLVertex v[4] = { { x0, -0.5f, z, 1.0f, color }, { x1, -0.5f, z, 1.0f, color },
                              { x0, kHeight - 0.5f, z, 1.0f, color }, { x1, kHeight - 0.5f, z, 1.0f, color } };
      d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(TLVertex));
    };
    quad(-0.5f, 31.5f, 0.50005f, 0xffff0000u);
    IDirect3DSurface9 *d16 = nullptr, *oldDepth = nullptr;
    if (FAILED(d->CreateDepthStencilSurface(kWidth, kHeight, D3DFMT_D16, D3DMULTISAMPLE_NONE, 0, FALSE, &d16, nullptr)))
      return false;
    d->GetDepthStencilSurface(&oldDepth);
    d->SetDepthStencilSurface(d16);
    d->Clear(0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    const float bias = 0.0001f;
    d->SetRenderState(D3DRS_DEPTHBIAS, *reinterpret_cast<const DWORD*>(&bias));
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_NEVER);
    quad(-0.5f, kWidth - 0.5f, 0.5f, 0xffffffffu);
    d->SetDepthStencilSurface(oldDepth);
    d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
    quad(-0.5f, kWidth - 0.5f, 0.5f, 0xff00ff00u);
    const float zero = 0.0f;
    d->SetRenderState(D3DRS_DEPTHBIAS, *reinterpret_cast<const DWORD*>(&zero));
    d16->Release();
    if (oldDepth) oldDepth->Release();
    return true;
  }

  // D3DTOP_MODULATEALPHA_ADDCOLOR to MODULATEINVCOLOR_ADDALPHA (18-21) as
  // colour operations (top), and as alpha operations of stage 0 (middle)
  // and 1 (bottom): Windows' NVIDIA Direct3D 9 keeps the current alpha.
  bool sceneFfpAddOps(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0x00000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0x60c08040u);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    for (int row = 0; row < 3; row++) {
      for (int i = 0; i < 4; i++) {
        const DWORD op = D3DTOP_MODULATEALPHA_ADDCOLOR + i;
        d->SetTextureStageState(0, D3DTSS_COLOROP, row ? D3DTOP_SELECTARG2 : op);
        d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
        d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        d->SetTextureStageState(0, D3DTSS_ALPHAOP, row == 1 ? op : D3DTOP_SELECTARG1);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
        d->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        if (row == 2) {
          d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
          d->SetTextureStageState(1, D3DTSS_COLORARG1, D3DTA_CURRENT);
          d->SetTextureStageState(1, D3DTSS_ALPHAOP, op);
          d->SetTextureStageState(1, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
          d->SetTextureStageState(1, D3DTSS_ALPHAARG2, D3DTA_TFACTOR | D3DTA_COMPLEMENT);
        }
        const float x0 = i * 16.0f - 0.5f, y0 = row * 16.0f - 0.5f;
        const TLVertex v[4] = { { x0, y0, 0.5f, 1.0f, 0x80ff2000u }, { x0 + 16.0f, y0, 0.5f, 1.0f, 0x4010ff40u },
                                { x0, y0 + 16.0f, 0.5f, 1.0f, 0xff4020ffu }, { x0 + 16.0f, y0 + 16.0f, 0.5f, 1.0f, 0x20ffffffu } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(TLVertex));
      }
    }
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    return true;
  }

  // Results as 4x4 squares, 16 to a row (up to 192): white yes, gray no.
  // One square differing is more than the pixels scenes may differ by.
  void drawBits(IDirect3DDevice9* d, const std::vector<bool>& bits) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    for (size_t i = 0; i < bits.size(); i++) {
      const LONG x = 4 * LONG(i % 16), y = 4 * LONG(i / 16);
      const D3DRECT r = { x, y, x + 4, y + 4 };
      d->Clear(1, &r, D3DCLEAR_TARGET, bits[i] ? 0xffffffffu : 0xff404040u, 1.0f, 0);
    }
  }

  // ---- Rules found by comparing random states with Windows' drivers ----

  // Cells of 4x4 pixels, 16 to a row (up to 192), each a small question.
  void cellViewport(IDirect3DDevice9* d, int cell, float minZ = 0.0f, float maxZ = 1.0f) {
    const D3DVIEWPORT9 v = { DWORD(cell % 16) * 4, DWORD(cell / 16) * 4, 4, 4, minZ, maxZ };
    d->SetViewport(&v);
  }

  void setFloat(IDirect3DDevice9* d, D3DRENDERSTATETYPE state, float value) {
    DWORD bits;
    std::memcpy(&bits, &value, 4);
    d->SetRenderState(state, bits);
  }

  // Only the color of one argument, as it is.
  void showArgument(IDirect3DDevice9* d, DWORD argument) {
    d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, argument);
    d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(0, D3DTSS_ALPHAARG1, argument);
    d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
    d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
  }

  // Lines and wireframe triangles are one pixel wide (DXUP drew them as
  // rectangles 1.4 pixels wide), into multisampled targets too when
  // D3DRS_MULTISAMPLEANTIALIAS is off (on, they are smooth).
  bool sceneLineWidth(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    const auto lines = [&] {
      TLVertex v[16];
      for (int i = 0; i < 8; i++) {
        const float angle = 0.21f + float(i) * 0.39f;
        v[i * 2] = { 16.3f, 12.4f, 0.5f, 1.0f, 0xffffffffu };
        v[i * 2 + 1] = { 16.3f + 11.0f * std::cos(angle), 12.4f + 11.0f * std::sin(angle), 0.5f, 1.0f, 0xff40ff80u };
      }
      d->DrawPrimitiveUP(D3DPT_LINELIST, 8, v, sizeof(TLVertex));
      const TLVertex triangle[3] = { { 2.2f, 26.1f, 0.5f, 1.0f, 0xffff8040u }, { 29.6f, 31.7f, 0.5f, 1.0f, 0xffff8040u }, { 9.4f, 45.3f, 0.5f, 1.0f, 0xffff8040u } };
      d->SetRenderState(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
      d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(TLVertex));
      d->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
      d->DrawPrimitiveUP(D3DPT_LINESTRIP, 2, triangle, sizeof(TLVertex));
    };
    lines();
    IDirect3DSurface9 *samples = nullptr, *back = nullptr;
    if (SUCCEEDED(d->CreateRenderTarget(kWidth / 2, kHeight, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &samples, nullptr))
     && SUCCEEDED(d->GetRenderTarget(0, &back))) {
      IDirect3DSurface9* depth = nullptr;
      d->GetDepthStencilSurface(&depth);
      d->SetDepthStencilSurface(nullptr);
      d->SetRenderTarget(0, samples);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      d->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, FALSE);
      lines();
      d->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, TRUE);
      d->SetRenderTarget(0, back);
      d->SetDepthStencilSurface(depth);
      const RECT right = { LONG(kWidth / 2), 0, LONG(kWidth), LONG(kHeight) };
      d->StretchRect(samples, nullptr, back, &right, D3DTEXF_NONE);
      if (depth) depth->Release();
    }
    if (samples) samples->Release();
    if (back) back->Release();
    return samples != nullptr;
  }

  // Clears of a part (viewport, scissor, rectangles) reach every bound
  // target; sRGB writing counts for the first only on AMD, for all on NVIDIA,
  // in clears and draws; and 16-bit targets keep the upper bits of a clear's
  // color.
  bool sceneClearTargets(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto code = compile("struct O { float4 a : COLOR0; float4 b : COLOR1; }; O main() { O o; o.a = o.b = float4(0.2, 0.5, 0.8, 1); return o; }", "ps_2_0");
    IDirect3DPixelShader9* shader = nullptr;
    IDirect3DSurface9 *back = nullptr, *depth = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &shader)))
      return false;
    d->GetRenderTarget(0, &back);
    d->GetDepthStencilSurface(&depth);
    d->SetDepthStencilSurface(nullptr);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    int column = 0;
    const auto show = [&](IDirect3DTexture9* texture) {
      IDirect3DSurface9* surface = nullptr;
      texture->GetSurfaceLevel(0, &surface);
      const RECT to = { (column % 4) * 16, (column / 4) * 16, (column % 4) * 16 + 16, (column / 4) * 16 + 16 };
      d->StretchRect(surface, nullptr, back, &to, D3DTEXF_NONE);
      surface->Release();
      column++;
    };
    IDirect3DTexture9* targets[2] = {};
    IDirect3DSurface9* surfaces[2] = {};
    for (int i = 0; i < 2; i++) {
      if (FAILED(d->CreateTexture(16, 16, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &targets[i], nullptr)))
        return false;
      targets[i]->GetSurfaceLevel(0, &surfaces[i]);
    }
    for (DWORD srgb = 0; srgb < 2; srgb++) {
      d->SetRenderTarget(0, surfaces[0]);
      d->SetRenderTarget(1, surfaces[1]);
      d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff203040u, 1.0f, 0);
      d->SetRenderState(D3DRS_SRGBWRITEENABLE, srgb);
      const D3DRECT rects[2] = { { 1, 1, 5, 6 }, { 7, 2, 11, 5 } };
      d->Clear(2, rects, D3DCLEAR_TARGET, 0xff804020u, 1.0f, 0);
      const D3DVIEWPORT9 part = { 2, 8, 6, 5, 0.0f, 1.0f }, whole = { 0, 0, 16, 16, 0.0f, 1.0f };
      d->SetViewport(&part);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff40a060u, 1.0f, 0);
      d->SetViewport(&whole);
      const RECT scissor = { 9, 7, 13, 11 };
      d->SetScissorRect(&scissor);
      d->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff6080e0u, 1.0f, 0);
      d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
      d->SetPixelShader(shader);
      d->SetFVF(D3DFVF_XYZRHW);
      const float v[4][4] = { { 9.5f, 12.5f, 0.5f, 1 }, { 15.5f, 12.5f, 0.5f, 1 }, { 9.5f, 15.5f, 0.5f, 1 }, { 15.5f, 15.5f, 0.5f, 1 } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, 16);
      d->SetPixelShader(nullptr);
      d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
      d->SetRenderTarget(1, nullptr);
      show(targets[0]);
      show(targets[1]);
    }
    for (D3DFORMAT format : { D3DFMT_R5G6B5, D3DFMT_A1R5G5B5, D3DFMT_X1R5G5B5 }) {
      IDirect3DTexture9* sixteen = nullptr;
      if ((format == D3DFMT_A1R5G5B5 && !onAmd(d))   // no target on NVIDIA
       || FAILED(d->CreateTexture(16, 16, 1, D3DUSAGE_RENDERTARGET, format, D3DPOOL_DEFAULT, &sixteen, nullptr))) {
        column++;
        continue;
      }
      IDirect3DSurface9* surface = nullptr;
      sixteen->GetSurfaceLevel(0, &surface);
      d->SetRenderTarget(0, surface);
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff4cc05cu, 1.0f, 0);
      const D3DRECT rect = { 0, 0, 16, 5 };
      d->Clear(1, &rect, D3DCLEAR_TARGET, 0xffc05cdcu, 1.0f, 0);
      const RECT fill = { 0, 10, 16, 16 };
      d->ColorFill(surface, &fill, 0xff5cdc4cu);
      surface->Release();
      show(sixteen);
      sixteen->Release();
    }
    d->SetRenderTarget(0, back);
    d->SetDepthStencilSurface(depth);
    for (int i = 0; i < 2; i++) {
      surfaces[i]->Release();
      targets[i]->Release();
    }
    shader->Release();
    if (depth) depth->Release();
    back->Release();
    return true;
  }

  // The specular color the texture stages see: with lighting its alpha is the
  // material source's, without D3DRS_SPECULARENABLE the vertex's color stays.
  bool sceneSpecularColor(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const D3DMATRIX one = identity();
    for (D3DTRANSFORMSTATETYPE t : { D3DTS_WORLD, D3DTS_VIEW, D3DTS_PROJECTION })
      d->SetTransform(t, &one);
    D3DMATERIAL9 material = { { 0.5f, 0.4f, 0.3f, 0.2f }, { 0.1f, 0.2f, 0.3f, 0.6f }, { 0.7f, 0.6f, 0.5f, 0.9f }, { 0.05f, 0.1f, 0.15f, 0.35f }, 4.0f };
    d->SetMaterial(&material);
    D3DLIGHT9 light = {};
    light.Type = D3DLIGHT_DIRECTIONAL;
    light.Diffuse = light.Specular = { 0.5f, 0.5f, 0.5f, 0.5f };
    light.Direction = { 0.0f, 0.0f, 1.0f };
    d->SetLight(0, &light);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_AMBIENT, 0x20202020u);
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0xffffffffu);
    struct Full { float p[3], n[3]; DWORD c, s; };
    struct Part { float p[3], n[3]; DWORD c; };
    int cell = 0;
    for (int part = 0; part < 2; part++)
      for (int lit = 0; lit < 3; lit++)
        for (DWORD enable = 0; enable < 2; enable++)
          for (DWORD source = 0; source < 3; source++)
            for (DWORD op : { DWORD(D3DTOP_SELECTARG1), DWORD(D3DTOP_MODULATEALPHA_ADDCOLOR) }) {   // color, color + alpha
              Full v[4];
              Part w[4];
              for (int i = 0; i < 4; i++) {
                v[i] = { { i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f, 0.5f }, { 0, 0, -1 }, 0x40302010u, 0x80604020u };
                std::memcpy(&w[i], &v[i], sizeof(Part));
              }
              d->SetRenderState(D3DRS_LIGHTING, lit > 0);
              d->LightEnable(0, lit == 2);
              d->SetRenderState(D3DRS_SPECULARENABLE, enable);
              d->SetRenderState(D3DRS_SPECULARMATERIALSOURCE, source);
              showArgument(d, D3DTA_SPECULAR);
              d->SetTextureStageState(0, D3DTSS_COLOROP, op);
              d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
              cellViewport(d, cell++);
              d->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | (part ? 0 : D3DFVF_SPECULAR));
              d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, part ? static_cast<const void*>(w) : v, part ? sizeof(Part) : sizeof(Full));
            }
    // The stages' result plus the specular color is clamped as a whole.
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_SPECULARENABLE, TRUE);
    d->SetRenderState(D3DRS_TEXTUREFACTOR, 0xd0c0a0f0u);
    d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    d->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_TFACTOR);
    d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_SPECULAR);
    for (DWORD op : { DWORD(D3DTOP_SUBTRACT), DWORD(D3DTOP_ADDSIGNED), DWORD(D3DTOP_ADDSIGNED2X), DWORD(D3DTOP_ADD) }) {
      struct { float p[3]; DWORD c, s; } v[4];
      for (int i = 0; i < 4; i++)
        v[i] = { { i & 1 ? 1.0f : -1.0f, i & 2 ? 1.0f : -1.0f, 0.5f }, 0x40103050u, 0x80a0f0c0u };
      d->SetTextureStageState(0, D3DTSS_COLOROP, op);
      cellViewport(d, cell++);
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
    }
    return true;
  }

  // Table fog takes w where the projection matrix gives a range of w, else
  // the depth (in the viewport's range): transformed vertices and vertex
  // shaders too. (An infinitely far plane gives no range.)
  bool sceneFogDepth(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto vsCode = compile("float4 k : register(c0); struct O { float4 p : POSITION; float4 c : COLOR0; };"
                                "O main(float4 p : POSITION, float4 c : COLOR0) { O o; o.p = float4(p.xy * k.y, k.x * k.y, k.y); o.c = c; return o; }", "vs_2_0");
    const auto psCode = compile("float4 main(float4 c : COLOR0) : COLOR { return c; }", "ps_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs)) || FAILED(d->CreatePixelShader(psCode.data(), &ps)))
      return false;
    const float k[4] = { 0.25f, 2.0f, 0.0f, 0.0f };
    d->SetVertexShaderConstantF(0, k, 1);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    d->SetRenderState(D3DRS_FOGENABLE, TRUE);
    d->SetRenderState(D3DRS_FOGCOLOR, 0);
    setFloat(d, D3DRS_FOGSTART, 0.0f);
    setFloat(d, D3DRS_FOGEND, 4.0f);
    setFloat(d, D3DRS_FOGDENSITY, 0.5f);
    showArgument(d, D3DTA_DIFFUSE);
    int cell = 0;
    for (int projection = 0; projection < 5; projection++) {
      D3DMATRIX p = {};
      p._11 = p._22 = 1.0f;
      float eye = 2.0f, size = 2.0f;
      if (projection == 0) { p._33 = 0.5f; p._44 = 1.0f; eye = 0.5f; size = 1.0f; }                       // orthographic
      else if (projection == 1) { p._33 = 1.25f; p._43 = -2.0f; p._34 = 1.0f; }                           // perspective
      else if (projection == 2) { p._33 = 1.0f; p._43 = -1.5f; p._34 = 1.0f; }                            // infinitely far
      else if (projection == 3) { p._33 = -0.75f; p._43 = 2.0f; p._34 = 1.0f; }                           // reversed
      else { p._33 = 0.5f; p._44 = 2.0f; p._11 = p._22 = 2.0f; eye = 1.0f; size = 1.0f; }                 // w 2
      d->SetTransform(D3DTS_PROJECTION, &p);
      for (int kind = 0; kind < 3; kind++)
        for (int shader = 0; shader < 2; shader++)
          for (DWORD mode : { DWORD(D3DFOG_EXP), DWORD(D3DFOG_EXP2), DWORD(D3DFOG_LINEAR) })
            for (int range = 0; range < 2; range++) {
              struct { float x, y, z; DWORD c; } v[4];
              TLVertex t[4];
              const float x0 = float(cell % 16) * 4 - 0.5f, y0 = float(cell / 16) * 4 - 0.5f;
              for (int i = 0; i < 4; i++) {
                v[i] = { i & 1 ? size : -size, i & 2 ? size : -size, eye, 0xffffffffu };
                t[i] = { i & 1 ? x0 + 4 : x0, i & 2 ? y0 + 4 : y0, 0.25f, 0.5f, 0xffffffffu };
              }
              // (Transformed vertices' own depth, whatever the range: not so here.)
              cellViewport(d, cell++, range && kind != 1 ? 0.5f : 0.0f);
              d->SetRenderState(D3DRS_FOGTABLEMODE, mode);
              d->SetVertexShader(kind == 2 ? vs : nullptr);
              d->SetPixelShader(shader ? ps : nullptr);
              d->SetFVF((kind == 1 ? D3DFVF_XYZRHW : D3DFVF_XYZ) | D3DFVF_DIFFUSE);
              d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, kind == 1 ? static_cast<const void*>(t) : v, kind == 1 ? sizeof(t[0]) : sizeof(v[0]));
            }
    }
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    vs->Release();
    ps->Release();
    return true;
  }

  // The depth of transformed vertices is kept within the viewport's range,
  // not clipped: a HUD at 0.5 drawn after a weapon into depths 0 to 0.1 stays.
  bool sceneTransformedDepth(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 0.45f, 0);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
    d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    int cell = 0;
    const float ranges[4][2] = { { 0.0f, 1.0f }, { 0.0f, 0.1f }, { 0.5f, 1.0f }, { 0.3f, 0.3f } };
    for (const auto& range : ranges)
      for (DWORD func : { DWORD(D3DCMP_ALWAYS), DWORD(D3DCMP_LESS), DWORD(D3DCMP_GREATER) })
        for (float z : { -0.3f, 0.05f, 0.2f, 0.5f, 0.95f, 1.4f }) {
          const float x0 = float(cell % 16) * 4 - 0.5f, y0 = float(cell / 16) * 4 - 0.5f;
          TLVertex t[4];
          for (int i = 0; i < 4; i++)
            t[i] = { i & 1 ? x0 + 4 : x0, i & 2 ? y0 + 4 : y0, z, 1.0f, 0xff40c0ffu };
          cellViewport(d, cell++, range[0], range[1]);
          d->SetRenderState(D3DRS_ZFUNC, func);
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, t, sizeof(TLVertex));
        }
    return true;
  }

  // The minification filter counts without a mip filter too: point beside
  // linear, textures drawn smaller and larger.
  bool sceneFilterWithoutMips(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DTexture9* texture = nullptr;
    if (FAILED(d->CreateTexture(64, 64, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr)))
      return false;
    D3DLOCKED_RECT rect;
    texture->LockRect(0, &rect, nullptr, 0);
    for (int y = 0; y < 64; y++)
      for (int x = 0; x < 64; x++)
        reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = 0xff000000u | (x * 4) << 16 | (y * 4) << 8 | ((x ^ y) & 1 ? 0xf0u : 0x10u);
    texture->UnlockRect(0);
    d->SetTexture(0, texture);
    showArgument(d, D3DTA_TEXTURE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    const float scales[4] = { 0.31f, 0.83f, 1.27f, 1.9f };
    for (int i = 0; i < 16; i++) {
      d->SetSamplerState(0, D3DSAMP_MAGFILTER, i & 4 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
      d->SetSamplerState(0, D3DSAMP_MINFILTER, i & 8 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
      const float x = float(i % 4) * 16 - 0.5f, y = float(i / 4) * 12 - 0.5f, u = 16 * scales[i % 4] / 64, w = 12 * scales[i % 4] / 64;
      const float v[4][6] = { { x, y, 0.5f, 1, 0.1f, 0.1f }, { x + 16, y, 0.5f, 1, 0.1f + u, 0.1f }, { x, y + 12, 0.5f, 1, 0.1f, 0.1f + w }, { x + 16, y + 12, 0.5f, 1, 0.1f + u, 0.1f + w } };
      d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, 24);
    }
    d->SetTexture(0, nullptr);
    texture->Release();
    return true;
  }

  // Texture coordinates of the fixed vertex stage: components neither given
  // nor made are 0, a transform keeps as many as it counts, projected ones
  // have the last in w; transformed vertices pass their own sets on, whatever
  // the stages generate (a HUD after reflections); sphere maps. Into pixel
  // shaders (first half: xy, second: zw), and a second scene through the
  // fixed pixel stages.
  bool coordinateCells(IDirect3DDevice9* d, bool fixedPixels) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    IDirect3DPixelShader9* shaders[2] = {};
    IDirect3DTexture9* ramp = nullptr;
    if (fixedPixels) {
      if (FAILED(d->CreateTexture(256, 256, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &ramp, nullptr)))
        return false;
      D3DLOCKED_RECT rect;
      ramp->LockRect(0, &rect, nullptr, 0);
      for (DWORD y = 0; y < 256; y++)
        for (DWORD x = 0; x < 256; x++)
          reinterpret_cast<DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] = 0xff000000u | x << 16 | y << 8;
      ramp->UnlockRect(0);
      d->SetTexture(0, ramp);
      showArgument(d, D3DTA_TEXTURE);
      for (D3DSAMPLERSTATETYPE s : { D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV })
        d->SetSamplerState(0, s, D3DTADDRESS_CLAMP);
    } else {
      const char* const sources[2] = { "float4 main(float4 t : TEXCOORD0) : COLOR { return float4(t.xy * 0.4 + 0.3, 0, 1); }",
                                       "float4 main(float4 t : TEXCOORD0) : COLOR { return float4(t.zw * 0.4 + 0.3, 1, 1); }" };
      for (int i = 0; i < 2; i++) {
        const auto code = compile(sources[i], "ps_2_0");
        if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &shaders[i])))
          return false;
      }
    }
    const D3DMATRIX one = identity();
    for (D3DTRANSFORMSTATETYPE t : { D3DTS_WORLD, D3DTS_VIEW, D3DTS_PROJECTION })
      d->SetTransform(t, &one);
    D3DMATRIX m = identity();
    m._31 = 0.1f; m._32 = 0.2f; m._41 = 0.05f; m._42 = 0.06f; m._43 = 0.7f; m._34 = 0.1f; m._44 = 0.9f;
    d->SetTransform(D3DTS_TEXTURE0, &m);
    d->SetRenderState(D3DRS_LIGHTING, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    int cell = 0;
    const DWORD sizes[4] = { D3DFVF_TEXCOORDSIZE1(0), D3DFVF_TEXCOORDSIZE2(0), D3DFVF_TEXCOORDSIZE3(0), D3DFVF_TEXCOORDSIZE4(0) };
    const auto draw = [&](bool transformed, int size, DWORD flags, DWORD index) {
      for (int half = 0; half < (fixedPixels ? 1 : 2); half++) {
        const float x0 = float(cell % 16) * 4 - 0.5f, y0 = float(cell / 16) * 4 - 0.5f;
        std::vector<float> v;
        for (int i = 0; i < 4; i++) {
          const float x = i & 1 ? 1.0f : -1.0f, y = i & 2 ? 1.0f : -1.0f;
          if (transformed)
            for (float f : { x0 + (x + 1) * 2, y0 + (y + 1) * 2, 0.5f, 1.0f }) v.push_back(f);
          else
            for (float f : { x, y, 0.5f, 0.6f, 0.0f, 0.8f }) v.push_back(f);
          for (int c = 0; c < size; c++) v.push_back(0.2f + float(c) * 0.15f);
        }
        cellViewport(d, cell++);
        d->SetPixelShader(fixedPixels ? nullptr : shaders[half]);
        d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, flags);
        d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, index);
        d->SetFVF((transformed ? D3DFVF_XYZRHW : D3DFVF_XYZ | D3DFVF_NORMAL) | D3DFVF_TEX1 | sizes[size - 1]);
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v.data(), UINT(v.size()));
      }
    };
    const DWORD P = D3DTTFF_PROJECTED;
    for (int size = 1; size <= 4; size++)
      for (DWORD flags : { DWORD(D3DTTFF_DISABLE), DWORD(D3DTTFF_COUNT2), DWORD(D3DTTFF_COUNT3), DWORD(D3DTTFF_COUNT4), D3DTTFF_COUNT2 | P, D3DTTFF_COUNT3 | P, D3DTTFF_COUNT4 | P }) {
        // (A single coordinate transformed has q 0 here: no result.)
        if (size > 1 || !(flags & P))
          draw(false, size, flags, 0);
        if (size == 3)
          draw(true, size, flags, 0);
      }
    for (DWORD index : { DWORD(D3DTSS_TCI_CAMERASPACENORMAL), DWORD(D3DTSS_TCI_CAMERASPACEPOSITION), DWORD(D3DTSS_TCI_CAMERASPACEREFLECTIONVECTOR), DWORD(D3DTSS_TCI_SPHEREMAP) }) {
      draw(false, 2, D3DTTFF_DISABLE, index);
      draw(false, 2, D3DTTFF_COUNT3, index);
      draw(true, 2, D3DTTFF_DISABLE, index);
      draw(true, 2, D3DTTFF_COUNT2, index);
    }
    d->SetPixelShader(nullptr);
    d->SetTexture(0, nullptr);
    for (auto* shader : shaders)
      if (shader) shader->Release();
    if (ramp) ramp->Release();
    return true;
  }
  bool sceneCoordinatesShader(IDirect3DDevice9* d) { return coordinateCells(d, false); }
  bool sceneCoordinatesFixed(IDirect3DDevice9* d) { return coordinateCells(d, true); }

  // D3DSAMP_SRGBTEXTURE of volume textures (color tables), by format.
  bool sceneSrgbVolume(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto code = compile("sampler3D s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex3D(s, float3(t, 0.5)); }", "ps_2_0");
    IDirect3DPixelShader9* shader = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &shader)))
      return false;
    d->SetPixelShader(shader);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    int cell = 0;
    for (D3DFORMAT format : { D3DFMT_A8R8G8B8, D3DFMT_X8R8G8B8, D3DFMT_DXT1, D3DFMT_DXT5, D3DFMT_L8 }) {
      IDirect3DVolumeTexture9* texture = nullptr;
      if (FAILED(d->CreateVolumeTexture(4, 4, 4, 1, 0, format, D3DPOOL_MANAGED, &texture, nullptr))) {
        cell += 2;
        continue;
      }
      const bool block = format == D3DFMT_DXT1 || format == D3DFMT_DXT5;
      const UINT row = format == D3DFMT_DXT1 ? 8 : block || format != D3DFMT_L8 ? 16 : 4;
      D3DLOCKED_BOX box;
      texture->LockBox(0, &box, nullptr, 0);
      for (UINT z = 0; z < 4; z++)
        for (UINT y = 0; y < (block ? 1u : 4u); y++)
          for (UINT x = 0; x < row; x++)
            static_cast<BYTE*>(box.pBits)[z * box.SlicePitch + y * box.RowPitch + x] = block ? BYTE(x % 8 < 4 ? 0x5a : 0) : BYTE(0x30 + x * 4);
      texture->UnlockBox(0);
      d->SetTexture(0, texture);
      for (DWORD srgb = 0; srgb < (format == D3DFMT_L8 && !onAmd(d) ? 1u : 2u); srgb++) {
        d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, srgb);
        const float x = float(cell % 16) * 4 - 0.5f, y = float(cell / 16) * 4 - 0.5f;
        const float v[4][6] = { { x, y, 0.5f, 1, 0, 0 }, { x + 4, y, 0.5f, 1, 1, 0 }, { x, y + 4, 0.5f, 1, 0, 1 }, { x + 4, y + 4, 0.5f, 1, 1, 1 } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, 24);
        cell++;
      }
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    d->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    d->SetPixelShader(nullptr);
    shader->Release();
    return true;
  }

  // D3DSAMP_BORDERCOLOR as shaders read it, by the texture's format (those
  // DXUP's views read from other channels), the texture changed alone.
  bool sceneBorderFormats(IDirect3DDevice9* d) {
    d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    const auto code = compile("sampler2D s : register(s0); float4 k : register(c0); float4 main(float2 t : TEXCOORD0) : COLOR { float4 c = tex2D(s, t); return k.x > 0 ? c.aaaa : c; }", "ps_2_0");
    IDirect3DPixelShader9* shader = nullptr;
    if (code.empty() || FAILED(d->CreatePixelShader(code.data(), &shader)))
      return false;
    d->SetPixelShader(shader);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
    d->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_BORDER);
    d->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_BORDER);
    d->SetSamplerState(0, D3DSAMP_BORDERCOLOR, 0xc0402080u);
    int cell = 0;
    for (D3DFORMAT format : { D3DFMT_A8R8G8B8, D3DFMT_A8L8, D3DFMT_L8, D3DFMT_A8, D3DFMT_A2R10G10B10, D3DFMT_R5G6B5, D3DFMT_A1R5G5B5,
                              D3DFMT_G16R16, D3DFMT_DXT1, D3DFMT_DXT5, D3DFMT_A8L8, D3DFMT_A8R8G8B8 }) {
      IDirect3DTexture9* texture = nullptr;
      if (FAILED(d->CreateTexture(4, 4, 1, 0, format, D3DPOOL_MANAGED, &texture, nullptr))) {
        cell += 2;
        continue;
      }
      D3DLOCKED_RECT rect;
      texture->LockRect(0, &rect, nullptr, 0);
      std::memset(rect.pBits, 0x5a, size_t(rect.Pitch) * (format == D3DFMT_DXT1 || format == D3DFMT_DXT5 ? 1 : 4));
      texture->UnlockRect(0);
      d->SetTexture(0, texture);
      for (int alpha = 0; alpha < 2; alpha++, cell++) {
        const float k[4] = { float(alpha), 0, 0, 0 };
        d->SetPixelShaderConstantF(0, k, 1);
        const float x = float(cell % 16) * 4 - 0.5f, y = float(cell / 16) * 4 - 0.5f;
        const float v[4][6] = { { x, y, 0.5f, 1, 1.5f, 1.5f }, { x + 4, y, 0.5f, 1, 2, 1.5f }, { x, y + 4, 0.5f, 1, 1.5f, 2 }, { x + 4, y + 4, 0.5f, 1, 2, 2 } };
        d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, 24);
      }
      d->SetTexture(0, nullptr);
      texture->Release();
    }
    d->SetPixelShader(nullptr);
    shader->Release();
    return true;
  }

  // What each state block type holds: stage and sampler states (of stage
  // and sampler 1) in pixel, vertex and ALL blocks; lights of any index,
  // those that exist (captured again by Capture, never made by Apply); and
  // no reference of the application's (as bindings: the block keeps what
  // it holds alive).
  bool sceneStateBlockContents(IDirect3DDevice9* d) {
    std::vector<bool> bits;
    for (D3DSTATEBLOCKTYPE type : { D3DSBT_PIXELSTATE, D3DSBT_VERTEXSTATE, D3DSBT_ALL }) {
      for (DWORD t = 1; t <= 32; t++) {
        IDirect3DStateBlock9* block = nullptr;
        DWORD value = 0;
        d->SetTextureStageState(1, D3DTEXTURESTAGESTATETYPE(t), 5);
        if (FAILED(d->CreateStateBlock(type, &block)))
          return false;
        d->SetTextureStageState(1, D3DTEXTURESTAGESTATETYPE(t), 6);
        block->Apply();
        block->Release();
        d->GetTextureStageState(1, D3DTEXTURESTAGESTATETYPE(t), &value);
        bits.push_back(value == 5);
      }
      for (DWORD s = D3DSAMP_ADDRESSU; s <= D3DSAMP_DMAPOFFSET; s++) {
        IDirect3DStateBlock9* block = nullptr;
        DWORD value = 0;
        d->SetSamplerState(1, D3DSAMPLERSTATETYPE(s), 2);
        if (FAILED(d->CreateStateBlock(type, &block)))
          return false;
        d->SetSamplerState(1, D3DSAMPLERSTATETYPE(s), 3);
        block->Apply();
        block->Release();
        d->GetSamplerState(1, D3DSAMPLERSTATETYPE(s), &value);
        bits.push_back(value == 2);
      }
    }
    D3DLIGHT9 light = {}, got = {};
    light.Type = D3DLIGHT_DIRECTIONAL;
    light.Direction.z = 1.0f;
    light.Diffuse.r = 0.25f;
    d->SetLight(10, &light);
    BOOL enabled = FALSE;
    bits.push_back(FAILED(d->GetLight(3, &got)));
    bits.push_back(FAILED(d->GetLightEnable(3, &enabled)));
    for (D3DSTATEBLOCKTYPE type : { D3DSBT_ALL, D3DSBT_VERTEXSTATE, D3DSBT_PIXELSTATE }) {
      IDirect3DStateBlock9* block = nullptr;
      if (FAILED(d->CreateStateBlock(type, &block)))
        return false;
      light.Diffuse.r = 0.5f;
      d->SetLight(10, &light);
      d->SetLight(20 + type, &light);   // made after the block
      block->Capture();
      light.Diffuse.r = 0.75f;
      d->SetLight(10, &light);
      d->SetLight(20 + type, &light);
      block->Apply();
      block->Release();
      d->GetLight(10, &got);
      bits.push_back(got.Diffuse.r == 0.5f);
      d->GetLight(20 + type, &got);
      bits.push_back(got.Diffuse.r == 0.5f);
      bits.push_back(FAILED(d->GetLight(3, &got)));
      light.Diffuse.r = 0.25f;
      d->SetLight(10, &light);
    }
    IDirect3DTexture9* texture = nullptr;
    IDirect3DVertexBuffer9* vb = nullptr;
    if (FAILED(d->CreateTexture(4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr))
     || FAILED(d->CreateVertexBuffer(64, 0, 0, D3DPOOL_MANAGED, &vb, nullptr)))
      return false;
    auto refs = [](IUnknown* object) { object->AddRef(); return object->Release(); };
    d->SetTexture(0, texture);
    d->SetStreamSource(0, vb, 0, 16);
    IDirect3DStateBlock9 *all = nullptr, *recorded = nullptr;
    d->CreateStateBlock(D3DSBT_ALL, &all);
    d->BeginStateBlock();
    d->SetTexture(1, texture);
    d->SetStreamSource(1, vb, 0, 16);
    d->EndStateBlock(&recorded);
    d->SetTexture(0, nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    bits.push_back(refs(texture) == 1);
    bits.push_back(refs(vb) == 1);
    // Released by the application, kept by the blocks: Apply binds it.
    d->SetTexture(0, texture);
    all->Capture();
    d->SetTexture(0, nullptr);
    texture->Release();
    vb->Release();
    all->Apply();
    IDirect3DBaseTexture9* bound = nullptr;
    d->GetTexture(0, &bound);
    bits.push_back(bound != nullptr && refs(bound) == 1);
    if (bound) bound->Release();
    d->SetTexture(0, nullptr);
    d->SetStreamSource(0, nullptr, 0, 0);
    recorded->Apply();
    d->GetTexture(1, &bound);
    bits.push_back(bound != nullptr);
    if (bound) bound->Release();
    d->SetTexture(1, nullptr);
    d->SetStreamSource(1, nullptr, 0, 0);
    all->Release();
    recorded->Release();
    drawBits(d, bits);
    return true;
  }

  // Shader constants, streams and clip planes of state blocks: all registers
  // come back from blocks for all, vertex and pixel states, also after a
  // Capture, and recorded blocks set the registers they hold (runs, single
  // ones, the last) and no others. Windows' Direct3D 9 gives registers 128
  // and up the values of 0 and up when it applies a block for all, vertex or
  // pixel states; either is right here.
  bool sceneStateBlockConstants(IDirect3DDevice9* d) {
    std::vector<bool> bits;
    constexpr UINT kVs = 256, kPs = 224;
    struct Constants {
      float vs[kVs][4], ps[kPs][4];
      int vsInts[16][4], psInts[16][4];
      BOOL vsBools[16], psBools[16];
    };
    auto fill = [](Constants& c, int seed) {
      for (UINT i = 0; i < kVs * 4; i++) c.vs[i / 4][i % 4] = float(seed * 2000 + int(i));
      for (UINT i = 0; i < kPs * 4; i++) c.ps[i / 4][i % 4] = float(seed * 2000 - int(i));
      for (UINT i = 0; i < 64; i++) {
        c.vsInts[i / 4][i % 4] = seed * 100 + int(i);
        c.psInts[i / 4][i % 4] = seed * 100 - int(i);
      }
      for (UINT i = 0; i < 16; i++) {
        c.vsBools[i] = (int(i) + seed) % 3 == 0;
        c.psBools[i] = (int(i) + seed) % 5 < 2;
      }
    };
    auto set = [&](const Constants& c) {
      d->SetVertexShaderConstantF(0, c.vs[0], kVs);
      d->SetPixelShaderConstantF(0, c.ps[0], kPs);
      d->SetVertexShaderConstantI(0, c.vsInts[0], 16);
      d->SetPixelShaderConstantI(0, c.psInts[0], 16);
      d->SetVertexShaderConstantB(0, c.vsBools, 16);
      d->SetPixelShaderConstantB(0, c.psBools, 16);
    };
    auto sameFloats = [](const float (*got)[4], const float (*expected)[4], UINT count) {
      for (UINT i = 0; i < count; i++) {
        if (std::memcmp(got[i], expected[i], 16) && (i < 128 || std::memcmp(got[i], expected[i - 128], 16)))
          return false;
      }
      return true;
    };
    auto same = [&](const Constants& vertex, const Constants& pixel) {
      Constants got = {};
      d->GetVertexShaderConstantF(0, got.vs[0], kVs);
      d->GetPixelShaderConstantF(0, got.ps[0], kPs);
      d->GetVertexShaderConstantI(0, got.vsInts[0], 16);
      d->GetPixelShaderConstantI(0, got.psInts[0], 16);
      d->GetVertexShaderConstantB(0, got.vsBools, 16);
      d->GetPixelShaderConstantB(0, got.psBools, 16);
      bits.push_back(sameFloats(got.vs, vertex.vs, kVs));
      bits.push_back(!std::memcmp(got.vsInts, vertex.vsInts, sizeof(got.vsInts)));
      bits.push_back(!std::memcmp(got.vsBools, vertex.vsBools, sizeof(got.vsBools)));
      bits.push_back(sameFloats(got.ps, pixel.ps, kPs));
      bits.push_back(!std::memcmp(got.psInts, pixel.psInts, sizeof(got.psInts)));
      bits.push_back(!std::memcmp(got.psBools, pixel.psBools, sizeof(got.psBools)));
    };
    static Constants a, b, c;
    fill(a, 1);
    fill(b, 2);
    fill(c, 3);
    for (D3DSTATEBLOCKTYPE type : { D3DSBT_ALL, D3DSBT_VERTEXSTATE, D3DSBT_PIXELSTATE }) {
      IDirect3DStateBlock9* block = nullptr;
      set(a);
      if (FAILED(d->CreateStateBlock(type, &block)))
        return false;
      set(b);
      block->Apply();
      same(type == D3DSBT_PIXELSTATE ? b : a, type == D3DSBT_VERTEXSTATE ? b : a);
      set(c);
      block->Capture();
      set(b);
      block->Apply();
      same(type == D3DSBT_PIXELSTATE ? b : c, type == D3DSBT_VERTEXSTATE ? b : c);
      block->Release();
    }

    // Recorded: registers 0, 30-33, 64, 95-96 and the last.
    const struct { UINT first, count; } runs[] = { { 0, 1 }, { 30, 4 }, { 64, 1 }, { 95, 2 } };
    Constants mixed = b;
    d->BeginStateBlock();
    for (const auto& run : runs) {
      d->SetVertexShaderConstantF(run.first, a.vs[run.first], run.count);
      d->SetPixelShaderConstantF(run.first, a.ps[run.first], run.count);
      std::memcpy(mixed.vs[run.first], a.vs[run.first], size_t(run.count) * 16);
      std::memcpy(mixed.ps[run.first], a.ps[run.first], size_t(run.count) * 16);
    }
    d->SetVertexShaderConstantF(kVs - 1, a.vs[kVs - 1], 1);
    d->SetPixelShaderConstantF(kPs - 1, a.ps[kPs - 1], 1);
    std::memcpy(mixed.vs[kVs - 1], a.vs[kVs - 1], 16);
    std::memcpy(mixed.ps[kPs - 1], a.ps[kPs - 1], 16);
    d->SetVertexShaderConstantI(3, a.vsInts[3], 2);
    d->SetPixelShaderConstantI(15, a.psInts[15], 1);
    std::memcpy(mixed.vsInts[3], a.vsInts[3], 32);
    std::memcpy(mixed.psInts[15], a.psInts[15], 16);
    d->SetVertexShaderConstantB(1, a.vsBools + 1, 1);
    d->SetPixelShaderConstantB(14, a.psBools + 14, 2);
    mixed.vsBools[1] = a.vsBools[1];
    mixed.psBools[14] = a.psBools[14];
    mixed.psBools[15] = a.psBools[15];
    const float plane[4] = { 1, 2, 3, 4 }, other[4] = { 5, 6, 7, 8 };
    d->SetClipPlane(1, plane);
    d->SetStreamSourceFreq(2, D3DSTREAMSOURCE_INSTANCEDATA | 3u);
    IDirect3DStateBlock9* recorded = nullptr;
    if (FAILED(d->EndStateBlock(&recorded)))
      return false;
    set(b);
    d->SetClipPlane(0, other);
    d->SetClipPlane(1, other);
    recorded->Apply();
    same(mixed, mixed);
    float got[4] = {};
    d->GetClipPlane(0, got);
    bits.push_back(!std::memcmp(got, other, 16));
    d->GetClipPlane(1, got);
    bits.push_back(!std::memcmp(got, plane, 16));
    UINT frequency = 0;
    d->GetStreamSourceFreq(2, &frequency);
    bits.push_back(frequency == (D3DSTREAMSOURCE_INSTANCEDATA | 3u));
    d->SetStreamSourceFreq(2, 1);
    recorded->Release();
    set(Constants{});
    drawBits(d, bits);
    return true;
  }

  // Constant ranges past the registers fail, also when start + count wraps
  // around (while recording a state block, too).
  bool sceneConstantRanges(IDirect3DDevice9* d) {
    const BOOL bools[2] = { TRUE, TRUE };
    const int ints[8] = {};
    const float floats[8] = {};
    std::vector<bool> bits;
    for (int recording = 0; recording < 2; recording++) {
      if (recording)
        d->BeginStateBlock();
      bits.push_back(FAILED(d->SetVertexShaderConstantB(UINT_MAX, bools, 2)));
      bits.push_back(FAILED(d->SetPixelShaderConstantB(15, bools, 2)));
      bits.push_back(FAILED(d->SetPixelShaderConstantI(UINT_MAX, ints, 2)));
      bits.push_back(FAILED(d->SetVertexShaderConstantF(UINT_MAX - 1, floats, 2)));
      bits.push_back(SUCCEEDED(d->SetPixelShaderConstantB(14, bools, 2)));
      if (recording) {
        IDirect3DStateBlock9* block = nullptr;
        d->EndStateBlock(&block);
        if (block) block->Release();
      }
    }
    drawBits(d, bits);
    return true;
  }

  // GetDC of an A8R8G8B8 surface: what GDI draws gets alpha 0 (Windows'
  // DC draws into the surface), untouched texels keep theirs.
  bool sceneGetDcAlpha(IDirect3DDevice9* d) {
    IDirect3DSurface9* surface = nullptr;
    if (FAILED(d->CreateOffscreenPlainSurface(8, 8, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &surface, nullptr)))
      return false;
    D3DLOCKED_RECT locked = {};
    surface->LockRect(&locked, nullptr, 0);
    for (int y = 0; y < 8; y++)
      for (int x = 0; x < 8; x++)
        reinterpret_cast<DWORD*>(static_cast<BYTE*>(locked.pBits) + y * locked.Pitch)[x] = 0x5500ff00u;
    surface->UnlockRect();
    HDC dc = nullptr;
    if (SUCCEEDED(surface->GetDC(&dc))) {
      const RECT r = { 0, 0, 4, 4 };
      HBRUSH brush = CreateSolidBrush(RGB(255, 0, 0));
      FillRect(dc, &r, brush);
      DeleteObject(brush);
      surface->ReleaseDC(dc);
    }
    surface->LockRect(&locked, nullptr, D3DLOCK_READONLY);
    const DWORD drawn = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(locked.pBits) + locked.Pitch)[1];
    const DWORD kept = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(locked.pBits) + 6 * locked.Pitch)[6];
    surface->UnlockRect();
    surface->Release();
    d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    const D3DRECT a = { 4, 4, 20, 20 }, b = { 24, 4, 40, 20 };
    d->Clear(1, &a, D3DCLEAR_TARGET, drawn, 1.0f, 0);
    d->Clear(1, &b, D3DCLEAR_TARGET, kept, 1.0f, 0);
    return true;
  }

  // Reset keeps the implicit swap chain: the same object, still working.
  bool sceneResetSameChain(IDirect3DDevice9* d) {
    d->EndScene();
    IDirect3DSwapChain9 *before = nullptr, *after = nullptr;
    D3DPRESENT_PARAMETERS params = {}, again = {};
    if (FAILED(d->GetSwapChain(0, &before)) || FAILED(before->GetPresentParameters(&params)))
      return false;
    D3DPRESENT_PARAMETERS p = params;
    const HRESULT reset = d->Reset(&p);
    d->GetSwapChain(0, &after);
    const HRESULT kept = before->GetPresentParameters(&again);
    const bool same = before == after;
    if (after) after->Release();
    before->Release();
    d->BeginScene();
    drawBits(d, { SUCCEEDED(reset), same, SUCCEEDED(kept) && again.BackBufferWidth == params.BackBufferWidth });
    return true;
  }

  const Scene kScenes[] = {
    { "msaa_resolve", sceneMsaaResolve, 80 },   // edge coverage: NVIDIA's 4x pattern differs
    { "formats", sceneFormats },
    { "update_texture_query", sceneUpdateTextureAndQuery },
    { "ffp_extras", sceneFixedFunctionExtras, 3 },
    { "cube_volume_shader", sceneCubeVolumeShader },
    { "point_sprites", scenePointSprites },
    { "float_specials", sceneFloatSpecials },
    { "finite_switch", sceneFiniteSwitch },
    { "relative_def", sceneRelativeDef },
    { "ati_lock", sceneAtiLock },
    { "nan_depth", sceneNanDepth },
    { "clip_planes", sceneClipPlanes },
    { "depth_textures", sceneDepthTextures },
    { "srgb_targets", sceneSrgbAndTargets, 3 },
    { "clear", sceneClear },
    { "transformed", sceneTransformed },
    { "textured", sceneTextured },
    { "lit", sceneLit, 3 },
    { "shaders", sceneShaders },
    { "blend_alphatest", sceneBlendAlphaTest },
    { "depth_stencil", sceneDepthStencil },
    { "render_to_texture", sceneRenderToTexture },
    { "fog", sceneFog, 3 },
    { "dynamic_buffer", sceneDynamicBuffer },
    { "dynamic_redraw", sceneDynamicRedraw },
    { "instancing", sceneInstancing },
    { "vertex_ranges", sceneVertexRanges },
    { "l16", sceneL16 },
    { "format_channels", sceneFormatChannels },
    { "decl_types", sceneDeclTypes },
    { "aliased_elements", sceneAliasedElements },
    { "occlusion_boxes", sceneOcclusionBoxes },
    { "shader_tokens", sceneShaderTokens },
    { "reset_held", sceneResetHeld },
    { "multiply_transform", sceneMultiplyTransform },
    { "clear_rules", sceneClearRules },
    { "yuv_surfaces", sceneYuvSurfaces },
    { "yuv_stretch", sceneYuvStretch, 20 },   // Windows' video processor maps the source a little narrower
    { "ps1_projected", scenePs1Projected },
    { "point_sizes", scenePointSizes },
    { "ffp_shadow", sceneFfpShadow },
    { "state_block", sceneStateBlock },
    { "sm3_loops", sceneSm3Loops },
    { "pretransformed_shader", scenePretransformedShader },
    { "flat_shading", sceneFlatShading },
    { "wrap_and_mask", sceneWrapAndMask },
    { "resolve_formats", sceneResolveFormats },
    { "alpha_to_coverage", sceneAlphaToCoverage },
    { "fetch4", sceneFetch4 },
    { "missing_texture", sceneMissingTexture },
    { "format_reads", sceneFormatReads },
    { "depth_resolve", sceneDepthResolve },
    { "ps_1_4", scenePs14 },
    { "mip_filter", sceneMipFilter, 6 },
    { "sampler_filters", sceneSamplerFilters, 6 },
    { "texture_lod", sceneTextureLod },
    { "autogen_target", sceneAutogenTarget },
    { "autogen_redraw", sceneAutogenRedraw },
    { "partial_locks", scenePartialLocks },
    { "update_texture_dirty", sceneUpdateTextureDirty },
    { "quad_bindings", sceneQuadBindings },
    { "dynamic_indices", sceneDynamicIndices },
    { "target_feedback", sceneTargetFeedback },
    { "ffp_no_texture", sceneFfpNoTexture },
    { "relative_window", sceneRelativeWindow },
    { "released_bound", sceneReleasedBound },
    { "texture_memory", sceneTextureMemory },
    { "relocked_managed", sceneRelockedManaged },
    { "relocked_vertex_buffer", sceneRelockedVertexBuffer },
    { "ring_wrap", sceneRingWrap },
    { "strip_index_65535", sceneStripIndex65535 },
    { "shader_fog_ffp_pixels", sceneShaderFogFixedPixels },
    { "state_variants", sceneStateVariants, 2 },
    { "depth_read_bound", sceneDepthReadWhileBound },
    { "depth_bias_formats", sceneDepthBiasFormats },
    { "ffp_add_ops", sceneFfpAddOps, 3 },
    { "state_block_contents", sceneStateBlockContents },
    { "getdc_alpha", sceneGetDcAlpha },
    { "line_width", sceneLineWidth, 8 },
    { "clear_targets", sceneClearTargets },
    { "specular_color", sceneSpecularColor },
    { "fog_depth", sceneFogDepth, 3 },
    { "transformed_depth", sceneTransformedDepth },
    { "filter_without_mips", sceneFilterWithoutMips, 3 },
    { "coordinates_shader", sceneCoordinatesShader },
    { "coordinates_fixed", sceneCoordinatesFixed },
    { "srgb_volume", sceneSrgbVolume },
    { "border_formats", sceneBorderFormats },
    { "reset_same_chain", sceneResetSameChain },
    { "constant_ranges", sceneConstantRanges },
    { "shaders_mt", sceneShaders, 2, D3DCREATE_MULTITHREADED },
    { "instancing_mt", sceneInstancing, 2, D3DCREATE_MULTITHREADED },
    { "textured_mt", sceneTextured, 2, D3DCREATE_MULTITHREADED },
    { "dynamic_redraw_mt", sceneDynamicRedraw, 2, D3DCREATE_MULTITHREADED },
    { "discard_many", sceneDiscardMany },
    { "discard_many_mt", sceneDiscardMany, 2, D3DCREATE_MULTITHREADED },
    { "state_block_contents_mt", sceneStateBlockContents, 2, D3DCREATE_MULTITHREADED },
    { "state_block_constants", sceneStateBlockConstants },
    { "state_block_constants_mt", sceneStateBlockConstants, 2, D3DCREATE_MULTITHREADED },
  };

  // ---- Present with rectangles ----

  // What a window shows after Presents of parts of the picture and into parts
  // of the window (the rest stays), per swap effect: the results and points of
  // each picture, for a comparison with Windows. partsMs: 50 parts in a row.
  bool presentRects(Runtime& runtime, std::vector<DWORD>& seen, double& partsMs, std::string& error) {
    constexpr int kWide = 1280, kHigh = 960;
    WNDCLASSA wc = {};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "D3D9PresentRects";
    RegisterClassA(&wc);
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) { error = "Direct3DCreate9 failed"; return false; }
    for (const D3DSWAPEFFECT effect : { D3DSWAPEFFECT_COPY, D3DSWAPEFFECT_DISCARD, D3DSWAPEFFECT_FLIP }) {
      HWND window = CreateWindowExA(0, wc.lpszClassName, "d3d9 present", WS_POPUP | WS_VISIBLE, 0, 0, kWide, kHigh, nullptr, nullptr, wc.hInstance, nullptr);
      D3DPRESENT_PARAMETERS pp = {};
      pp.Windowed = TRUE;
      pp.SwapEffect = effect;
      pp.BackBufferFormat = D3DFMT_X8R8G8B8;
      pp.BackBufferWidth = kWide / 4;
      pp.BackBufferHeight = kHigh / 4;
      pp.hDeviceWindow = window;
      pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
      IDirect3DDevice9* d = nullptr;
      if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d))) {
        DestroyWindow(window);
        d3d->Release();
        error = "CreateDevice failed";
        return false;
      }
      HDC windowDc = GetDC(window);
      HDC memory = CreateCompatibleDC(windowDc);
      BITMAPINFO info = {};
      info.bmiHeader.biSize = sizeof(info.bmiHeader);
      info.bmiHeader.biWidth = kWide;
      info.bmiHeader.biHeight = -kHigh;
      info.bmiHeader.biPlanes = 1;
      info.bmiHeader.biBitCount = 32;
      void* bits = nullptr;
      HBITMAP bitmap = CreateDIBSection(windowDc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
      HGDIOBJ old = SelectObject(memory, bitmap);
      const auto note = [&](HRESULT hr) {
        seen.push_back(DWORD(hr));
        Sleep(120);
        PrintWindow(window, memory, PW_CLIENTONLY | 2 /* PW_RENDERFULLCONTENT */);
        GdiFlush();
        // No edges at these points, and not the top right, where overlays draw.
        for (int y = 40; y < kHigh; y += 80)
          for (int x = 40; x < kWide; x += 80)
            if (x < 560 || y > 480)
              seen.push_back(static_cast<const DWORD*>(bits)[y * kWide + x] & 0xffffff);
      };
      // Four fields of the picture in colours of their own.
      const auto picture = [&](DWORD seed) {
        for (LONG i = 0; i < 4; i++) {
          const D3DRECT field = { (i & 1) * kWide / 8, (i >> 1) * kHigh / 8, ((i & 1) + 1) * kWide / 8, ((i >> 1) + 1) * kHigh / 8 };
          d->Clear(1, &field, D3DCLEAR_TARGET, 0xff000000u | (seed * 0x102030u + DWORD(i) * 0x353555u), 1.0f, 0);
        }
      };
      if (effect == D3DSWAPEFFECT_FLIP) {
        const RECT part = { 0, 0, 40, 40 };
        picture(1);
        seen.push_back(DWORD(d->Present(&part, nullptr, nullptr, nullptr)));
        seen.push_back(DWORD(d->Present(nullptr, &part, nullptr, nullptr)));
        seen.push_back(DWORD(d->Present(nullptr, nullptr, nullptr, nullptr)));
      } else {
        const RECT middle = { 160, 320, 800, 800 }, lower = { 0, 560, 480, 880 }, beyond = { 1040, 720, 1520, 1200 };
        const RECT inner = { 80, 60, 240, 180 };
        // Black around the first picture. Windows shows nothing of the first
        // Presents into a new window, until it was painted and captured.
        picture(1);
        for (int i = 0; i < 40; i++) {
          MSG message;
          while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE))
            DispatchMessageA(&message);
          d->Present(nullptr, &middle, nullptr, nullptr);
          Sleep(50);
          PrintWindow(window, memory, PW_CLIENTONLY | 2);
          GdiFlush();
          if (static_cast<const DWORD*>(bits)[600 * kWide + 300] & 0xffffff)
            break;
        }
        note(d->Present(nullptr, &middle, nullptr, nullptr));
        picture(2);
        note(d->Present(nullptr, nullptr, nullptr, nullptr));
        if (effect == D3DSWAPEFFECT_COPY) {
          // Changed parts of the picture, as programs repaint what changed;
          // also after a device that only showed whole ones.
          for (LONG i = 0; i < 3; i++) {
            const D3DRECT changed = { 20 + i * 60, 100 + i * 40, 60 + i * 60, 140 + i * 40 };
            const RECT from = { changed.x1, changed.y1, changed.x2, changed.y2 };
            const RECT to = { from.left * 4, from.top * 4, from.right * 4, from.bottom * 4 };
            d->Clear(1, &changed, D3DCLEAR_TARGET, 0xffc0ff00u >> i, 1.0f, 0);
            note(d->Present(&from, &to, nullptr, nullptr));
          }
        }
        picture(3);
        note(d->Present(&inner, &lower, nullptr, nullptr));
        picture(4);
        note(d->Present(nullptr, &beyond, nullptr, nullptr));
        note(d->Present(&inner, nullptr, nullptr, nullptr));
        LARGE_INTEGER frequency, start, end;
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);
        for (LONG i = 0; i < 50; i++) {
          const RECT from = { i * 5, 100, i * 5 + 32, 132 }, to = { i * 20 + 10, 400, i * 20 + 138, 528 };
          d->Present(&from, &to, nullptr, nullptr);
        }
        QueryPerformanceCounter(&end);
        partsMs = (std::max)(partsMs, double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart));
        note(D3D_OK);
      }
      SelectObject(memory, old);
      DeleteObject(bitmap);
      DeleteDC(memory);
      ReleaseDC(window, windowDc);
      d->Release();
      DestroyWindow(window);
    }
    d3d->Release();
    return true;
  }

  // ---- Running ----

  // (What reportCrash names.)
  const char *g_running = nullptr, *g_runningOn = "";
  const Runtime* g_windowsRuntime = nullptr;

  bool run(Runtime& runtime, const Scene& scene, std::vector<DWORD>& pixels, std::string& error) {
    g_running = scene.name;
    g_runningOn = runtime.name;
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) { error = "Direct3DCreate9 failed"; return false; }
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | scene.createFlags, &pp, &device);
    // (Windows' own fails now and then on a busy PC; DXUP's may not.)
    for (int attempt = 0; attempt < 10 && FAILED(hr) && &runtime == g_windowsRuntime; attempt++) {
      Sleep(200);
      hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                             D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE | scene.createFlags, &pp, &device);
    }
    if (FAILED(hr)) {
      char text[80];
      std::snprintf(text, sizeof(text), "CreateDevice failed (%s, 0x%08lx)", runtime.name, static_cast<unsigned long>(hr));
      error = text;
      d3d->Release();
      DestroyWindow(window);
      return false;
    }
    TRACE("[%s] device created\n", runtime.name);
    std::atomic<bool> stop{ false };
    std::thread other;
    if (scene.createFlags & D3DCREATE_MULTITHREADED) {
      other = std::thread([&] {
        for (DWORD i = 0; !stop.load(); i++) {
          device->SetSamplerState(15, D3DSAMP_MAXANISOTROPY, 1 + (i & 7));
          device->SetRenderState(D3DRS_POINTSIZE_MAX, i & 1 ? 0x42800000u : 0x43000000u);
          DWORD value = 0;
          device->GetRenderState(D3DRS_ZENABLE, &value);
          device->GetSamplerState(0, D3DSAMP_MINFILTER, &value);
        }
      });
    }
    device->BeginScene();
    const bool drawn = scene.draw(device);
    device->EndScene();
    stop = true;
    if (other.joinable())
      other.join();
    TRACE("[%s] drawn\n", runtime.name);
    bool ok = drawn;
    if (!drawn)
      error = "scene failed";
    IDirect3DSurface9 *back = nullptr, *copy = nullptr;
    if (ok && SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
     && SUCCEEDED(device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr))
     && SUCCEEDED(device->GetRenderTargetData(back, copy))) {
      D3DLOCKED_RECT rect;
      copy->LockRect(&rect, nullptr, D3DLOCK_READONLY);
      pixels.resize(kWidth * kHeight);
      for (UINT y = 0; y < kHeight; y++)
        std::memcpy(&pixels[y * kWidth], static_cast<BYTE*>(rect.pBits) + y * rect.Pitch, kWidth * 4);
      copy->UnlockRect();
    } else if (ok) {
      ok = false;
      error = "readback failed";
    }
    TRACE("[%s] read back\n", runtime.name);
    device->Present(nullptr, nullptr, nullptr, nullptr);
    TRACE("[%s] presented\n", runtime.name);
    if (copy) copy->Release();
    TRACE("[%s] copy released\n", runtime.name);
    if (back) back->Release();
    TRACE("[%s] back buffer released\n", runtime.name);
    const ULONG remaining = device->Release();
    if (remaining)
      std::printf("  (%s: device still referenced %lu times)\n", runtime.name, remaining);
    TRACE("[%s] released\n", runtime.name);
    d3d->Release();
    DestroyWindow(window);
    return ok;
  }

  void writeImage(const char* path, const std::vector<DWORD>& pixels) {
    FILE* file = nullptr;
    if (fopen_s(&file, path, "wb") != 0 || !file)
      return;
    std::fprintf(file, "P6\n%u %u\n255\n", kWidth, kHeight);
    for (DWORD p : pixels) {
      const unsigned char rgb[3] = { BYTE(p >> 16), BYTE(p >> 8), BYTE(p) };
      std::fwrite(rgb, 1, 3, file);
    }
    std::fclose(file);
  }

  // Bench parts (DXUP_BENCH_MASK): 1 constants, 2 textures, 4 blend state,
  // 8 a dynamic vertex buffer locked per draw, 64 a partial clear every 50
  // draws (the draw after it binds again what the clear's quad changed).
  int benchMask() {
    char value[16] = {};
    return GetEnvironmentVariableA("DXUP_BENCH_MASK", value, sizeof(value)) ? std::atoi(value) : 7;
  }

  int bench(Runtime& runtime, int frames, int draws) {
    const int mask = benchMask();
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* d = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d)))
      return 1;
    const auto vsCode = compile(kVs2, "vs_2_0");
    const auto psCode = compile(kPs2, "ps_2_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    d->CreateVertexShader(vsCode.data(), &vs);
    d->CreatePixelShader(psCode.data(), &ps);
    IDirect3DTexture9* textures[2] = { checkerTexture(d, 8), checkerTexture(d, 16) };
    struct V { float x, y, z; DWORD c; float u, v; };
    IDirect3DVertexBuffer9* vb = nullptr;
    d->CreateVertexBuffer(sizeof(V) * 4, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb, nullptr);
    V* v = nullptr;
    vb->Lock(0, 0, reinterpret_cast<void**>(&v), 0);
    v[0] = { -0.05f, 0.05f, 0.5f, 0xffffffffu, 0, 0 }; v[1] = { 0.05f, 0.05f, 0.5f, 0xffffffffu, 1, 0 };
    v[2] = { -0.05f, -0.05f, 0.5f, 0xffffffffu, 0, 1 }; v[3] = { 0.05f, -0.05f, 0.5f, 0xffffffffu, 1, 1 };
    V quadData[4];
    std::memcpy(quadData, v, sizeof(quadData));
    vb->Unlock();
    v = quadData;
    IDirect3DVertexBuffer9* dynamicVb = nullptr;
    d->CreateVertexBuffer(sizeof(V) * 4 * 1024, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &dynamicVb, nullptr);
    const D3DVERTEXELEMENT9 elements[] = {
      { 0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0 }, { 0, 12, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0 },
      { 0, 16, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0 }, D3DDECL_END(),
    };
    IDirect3DVertexDeclaration9* decl = nullptr;
    d->CreateVertexDeclaration(elements, &decl);
    d->SetVertexDeclaration(decl);
    d->SetVertexShader(vs);
    d->SetPixelShader(ps);
    d->SetStreamSource(0, vb, 0, sizeof(V));
    // Mask 16, a game's scene (StarCraft II): per draw 8 vertex and 2 pixel
    // constant registers, 3 of 6 textures, indexed; every 16 draws another
    // of 4 shader pairs and blending on or off.
    IDirect3DIndexBuffer9* ib = nullptr;
    IDirect3DVertexShader9* sceneVs[4] = {};
    IDirect3DPixelShader9* scenePs[4] = {};
    IDirect3DTexture9* sceneTextures[6] = {};
    if (mask & 16) {
      d->CreateIndexBuffer(12, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, nullptr);
      WORD* indices = nullptr;
      ib->Lock(0, 0, reinterpret_cast<void**>(&indices), 0);
      const WORD quad[6] = { 0, 1, 2, 2, 1, 3 };
      std::memcpy(indices, quad, sizeof(quad));
      ib->Unlock();
      for (int k = 0; k < 4; k++) {
        const std::string vsSource = "float4x4 world : register(c0);\nfloat4x4 viewProj : register(c4);\n"
          "struct VO { float4 p : POSITION; float4 c : COLOR0; float2 t : TEXCOORD0; };\n"
          "VO main(float3 p : POSITION, float4 c : COLOR0, float2 t : TEXCOORD0) {\n"
          "  VO o; o.p = mul(mul(float4(p, 1), world), viewProj); o.c = c * " + std::to_string(k + 1) + ".0 / 4.0; o.t = t; return o;\n}\n";
        const std::string psSource = "sampler2D a : register(s0);\nsampler2D b : register(s1);\nsampler2D c : register(s2);\n"
          "float4 k[2] : register(c0);\n"
          "float4 main(float4 col : COLOR0, float2 t : TEXCOORD0) : COLOR {\n"
          "  return (tex2D(a, t) * tex2D(b, t * " + std::to_string(k + 2) + ".0) + tex2D(c, t) * k[1]) * col + k[0];\n}\n";
        const auto vsCode16 = compile(vsSource.c_str(), "vs_2_0");
        const auto psCode16 = compile(psSource.c_str(), "ps_2_0");
        d->CreateVertexShader(vsCode16.data(), &sceneVs[k]);
        d->CreatePixelShader(psCode16.data(), &scenePs[k]);
      }
      for (int k = 0; k < 6; k++)
        sceneTextures[k] = checkerTexture(d, 8u << (k % 3));
    }
    double best = 1e30, total = 0, issueBest = 1e30, issueTotal = 0;
    for (int f = 0; f < frames; f++) {
      LARGE_INTEGER t0, t1, issued, freq;
      QueryPerformanceCounter(&t0);
      d->BeginScene();
      d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
      for (int i = 0; i < draws; i++) {
        D3DMATRIX m = translation(float(i % 17) * 0.1f - 0.8f, float(i % 13) * 0.1f - 0.6f, 0.0f);
        // Typical per-draw work: constants, a texture, a state.
        D3DMATRIX t = { m._11, m._21, m._31, m._41, m._12, m._22, m._32, m._42, m._13, m._23, m._33, m._43, m._14, m._24, m._34, m._44 };
        if ((mask & 64) && i % 50 == 25) {
          const D3DRECT corner = { 0, 0, 4, 4 };
          d->Clear(1, &corner, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
        }
        if (mask & 16) {
          if (i % 16 == 0) {
            const int pair = (i / 16) & 3;
            d->SetVertexShader(sceneVs[pair]);
            d->SetPixelShader(scenePs[pair]);
            d->SetRenderState(D3DRS_ALPHABLENDENABLE, (i / 16) & 1);
          }
          const D3DMATRIX identityMatrix = identity();
          float vsConstants[32];
          std::memcpy(vsConstants, &t._11, 64);
          std::memcpy(vsConstants + 16, &identityMatrix._11, 64);
          const float psConstants[8] = { 0.1f, 0.0f, 0.0f, 0.0f, 1.0f, float(i & 3) / 3.0f, 0.5f, 1.0f };
          if (!(mask & 32)) {   // 32: the constants once only
            d->SetVertexShaderConstantF(0, vsConstants, 8);
            d->SetPixelShaderConstantF(0, psConstants, 2);
          } else if (i == 0) {
            d->SetVertexShaderConstantF(0, vsConstants, 8);
            d->SetPixelShaderConstantF(0, psConstants, 2);
          }
          for (DWORD s = 0; s < 3; s++)
            d->SetTexture(s, sceneTextures[(i + s * 2) % 6]);
          d->SetStreamSource(0, vb, 0, sizeof(V));
          d->SetIndices(ib);
          d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
          continue;
        }
        if (mask & 1) {
          d->SetVertexShaderConstantF(0, &t._11, 4);
          const float tint[4] = { 1.0f, float(i & 7) / 7.0f, 0.5f, 1.0f };
          d->SetVertexShaderConstantF(4, tint, 1);
        }
        if (mask & 2) d->SetTexture(0, textures[i & 1]);
        if (mask & 4) d->SetRenderState(D3DRS_ALPHABLENDENABLE, (i & 3) == 0);
        if (mask & 8) {
          // A dynamic buffer appended per draw, discarded when full.
          const UINT slot = UINT(i) % 1024;
          V* dv = nullptr;
          dynamicVb->Lock(slot * 4 * sizeof(V), 4 * sizeof(V), reinterpret_cast<void**>(&dv), slot ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD);
          std::memcpy(dv, v, 4 * sizeof(V));
          dynamicVb->Unlock();
          d->SetStreamSource(0, dynamicVb, 0, sizeof(V));
          d->DrawPrimitive(D3DPT_TRIANGLESTRIP, slot * 4, 2);
          continue;
        }
        d->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
      }
      d->EndScene();
      // The calls alone (what a game's thread spends), then the frame with
      // Present (flip-model presents may wait for the display).
      QueryPerformanceCounter(&issued);
      d->Present(nullptr, nullptr, nullptr, nullptr);
      QueryPerformanceCounter(&t1);
      QueryPerformanceFrequency(&freq);
      const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);
      const double issue = double(issued.QuadPart - t0.QuadPart) * 1000.0 / double(freq.QuadPart);
      if (f >= 10) {
        best = (std::min)(best, ms);
        total += ms;
        issueBest = (std::min)(issueBest, issue);
        issueTotal += issue;
      }
    }
    const double avg = total / (std::max)(1, frames - 10);
    const double issueAvg = issueTotal / (std::max)(1, frames - 10);
    std::printf("%s: %d draws per frame, calls %.0f ns per draw (avg %.0f), frame %.3f ms avg, %.3f best\n", runtime.name, draws,
                issueBest * 1e6 / draws, issueAvg * 1e6 / draws, avg, best);
    for (DWORD s = 0; s < 3; s++)
      d->SetTexture(s, nullptr);
    d->SetIndices(nullptr);
    d->SetVertexShader(nullptr);
    d->SetPixelShader(nullptr);
    for (int k = 0; k < 4; k++) {
      if (sceneVs[k]) sceneVs[k]->Release();
      if (scenePs[k]) scenePs[k]->Release();
    }
    for (auto* texture : sceneTextures)
      if (texture) texture->Release();
    if (ib) ib->Release();
    dynamicVb->Release();
    decl->Release(); vb->Release(); textures[0]->Release(); textures[1]->Release(); ps->Release(); vs->Release();
    d->Release();
    d3d->Release();
    DestroyWindow(window);
    return 0;
  }

  // A benchmark option: the environment variable's value, empty when unset.
  std::string benchOption(const char* name) {
    char value[64] = {};
    const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
    return length && length < sizeof(value) ? std::string(value) : std::string();
  }

  // ---- GPU time of a game's pixel shaders on Windows' Direct3D 9 and DXUP ----

  // Pixel shaders 2.0-3.0 of a d3d9_variants.bin (dxup_pso_cache next to a
  // game), each drawn full screen at 1920x1080 into a half-float target with
  // a vertex shader writing every input it reads, textures of its sampler
  // types and constants in [0, 1]: --bench-shaders FILE [COUNT].
  struct BenchShader {
    uint64_t hash = 0;         // as trace9 and d3d9_shader_test --dump-record name it
    std::vector<DWORD> tokens;
    std::string vs;            // HLSL source
    uint8_t samplers[16] = {}; // 0 none, 2 2D, 3 cube, 4 volume
    UINT outputs = 1;          // render targets written
  };

  std::vector<BenchShader> benchShaderList(const char* path) {
    std::vector<BenchShader> list;
    FILE* f = nullptr;
    if (fopen_s(&f, path, "rb") != 0 || !f)
      return list;
    uint32_t header[2] = {}, head[2];
    if (std::fread(header, sizeof(header), 1, f) != 1) {
      std::fclose(f);
      return list;
    }
    static const char* kUsages[14] = { "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                                       "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE" };
    while (std::fread(head, sizeof(head), 1, f) == 1 && head[1] <= (4u << 20)) {
      std::vector<uint8_t> data(head[1]);
      if (std::fread(data.data(), 1, data.size(), f) != data.size())
        break;
      if (head[0] != 1 || data.size() < 12)
        continue;
      BenchShader s;
      std::memcpy(&s.hash, data.data(), 8);
      s.tokens.resize((data.size() - 8) / 4);
      std::memcpy(s.tokens.data(), data.data() + 8, s.tokens.size() * 4);
      const DWORD version = s.tokens[0];
      if ((version >> 16) != 0xffff || ((version >> 8) & 0xff) < 2)
        continue;
      const bool sm3 = ((version >> 8) & 0xff) >= 3;
      std::string outputs;
      bool ok = true;
      for (size_t i = 1; i < s.tokens.size() && ok;) {
        const DWORD token = s.tokens[i];
        const DWORD opcode = token & 0xffff;
        if (opcode == 0xffff)
          break;
        if (opcode == 0xfffe) {   // comment
          i += 1 + ((token >> 16) & 0x7fff);
          continue;
        }
        const DWORD length = (token >> 24) & 0xf;
        if (opcode == 31 && i + 2 < s.tokens.size()) {   // dcl
          const DWORD usage = s.tokens[i + 1], reg = s.tokens[i + 2];
          const DWORD type = ((reg >> 28) & 7) | ((reg >> 8) & 0x18);
          const DWORD index = reg & 0x7ff;
          if (type == 10 && index < 16)   // sampler
            s.samplers[index] = uint8_t((usage >> 27) & 0xf);
          else if (type == 1 && sm3) {    // input
            const DWORD u = usage & 0x1f, n = (usage >> 16) & 0xf;
            if (u >= 14) { ok = false; break; }
            char line[96];
            sprintf_s(line, "  float4 o%u : %s%u;\n", index, kUsages[u], n);
            outputs += line;
          }
        }
        if (length) {
          // Writes to oC1-oC3 need targets.
          if (opcode != 31 && opcode != 81 && opcode != 47 && i + 1 < s.tokens.size()) {
            const DWORD dst = s.tokens[i + 1];
            const DWORD type = ((dst >> 28) & 7) | ((dst >> 8) & 0x18);
            if (type == 8)
              s.outputs = (std::max)(s.outputs, UINT((dst & 0x7ff) + 1));
          }
          i += 1 + length;
        } else {
          i++;
        }
      }
      if (!ok)
        continue;
      if (!sm3) {
        outputs = "  float4 c0 : COLOR0;\n  float4 c1 : COLOR1;\n";
        for (int t = 0; t < 8; t++)
          outputs += "  float4 t" + std::to_string(t) + " : TEXCOORD" + std::to_string(t) + ";\n";
      }
      s.vs = "struct VO {\n  float4 position : POSITION;\n" + outputs + "};\n"
             "VO main(float4 p : POSITION) {\n  VO o = (VO)0;\n  o.position = p;\n";
      // Every output a different function of the position.
      std::string body;
      size_t at = 0;
      int n = 0;
      while ((at = outputs.find("float4 ", at)) != std::string::npos) {
        at += 7;
        const size_t end = outputs.find(' ', at);
        const std::string name = outputs.substr(at, end - at);
        char line[160];
        sprintf_s(line, "  o.%s = float4(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5, %0.2f, 1) * %0.2f + %0.2f;\n", name.c_str(),
                  0.25 + 0.05 * n, 0.8 + 0.1 * (n % 3), 0.05 * (n % 4));
        body += line;
        n++;
      }
      s.vs += body + "  return o;\n}\n";
      list.push_back(std::move(s));
    }
    std::fclose(f);
    return list;
  }

  // ms per full-screen draw of each shader (negative: not drawn).
  std::vector<double> benchShaderTimes(Runtime& runtime, const std::vector<BenchShader>& shaders) {
    std::vector<double> times(shaders.size(), -1.0);
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* d = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d))) {
      if (d3d) d3d->Release();
      DestroyWindow(window);
      return times;
    }
    // DXUP_BENCH_SIZE=N: N x N pixels (small: what a draw costs besides its pixels).
    const std::string size = benchOption("DXUP_BENCH_SIZE");
    const UINT width = size.empty() ? 1920 : UINT(std::atoi(size.c_str())), height = size.empty() ? 1080 : width;
    IDirect3DSurface9* targets[4] = {};
    for (auto& t : targets)
      d->CreateRenderTarget(width, height, D3DFMT_A16B16G16R16F, D3DMULTISAMPLE_NONE, 0, FALSE, &t, nullptr);
    // Textures of noise, with mips.
    uint32_t seed = 12345;
    auto noise = [&]() { seed = seed * 1664525u + 1013904223u; return seed; };
    IDirect3DTexture9* flat = nullptr;
    IDirect3DCubeTexture9* cube = nullptr;
    IDirect3DVolumeTexture9* volume = nullptr;
    d->CreateTexture(512, 512, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &flat, nullptr);
    d->CreateCubeTexture(128, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &cube, nullptr);
    d->CreateVolumeTexture(32, 32, 32, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &volume, nullptr);
    for (UINT level = 0; flat && level < flat->GetLevelCount(); level++) {
      D3DLOCKED_RECT r;
      D3DSURFACE_DESC desc;
      flat->GetLevelDesc(level, &desc);
      if (SUCCEEDED(flat->LockRect(level, &r, nullptr, 0))) {
        for (UINT y = 0; y < desc.Height; y++)
          for (UINT x = 0; x < desc.Width; x++)
            reinterpret_cast<DWORD*>(static_cast<BYTE*>(r.pBits) + y * r.Pitch)[x] = noise();
        flat->UnlockRect(level);
      }
    }
    for (UINT face = 0; cube && face < 6; face++)
      for (UINT level = 0; level < cube->GetLevelCount(); level++) {
        D3DLOCKED_RECT r;
        D3DSURFACE_DESC desc;
        cube->GetLevelDesc(level, &desc);
        if (SUCCEEDED(cube->LockRect(D3DCUBEMAP_FACES(face), level, &r, nullptr, 0))) {
          for (UINT y = 0; y < desc.Height; y++)
            for (UINT x = 0; x < desc.Width; x++)
              reinterpret_cast<DWORD*>(static_cast<BYTE*>(r.pBits) + y * r.Pitch)[x] = noise();
          cube->UnlockRect(D3DCUBEMAP_FACES(face), level);
        }
      }
    for (UINT level = 0; volume && level < volume->GetLevelCount(); level++) {
      D3DLOCKED_BOX b;
      D3DVOLUME_DESC desc;
      volume->GetLevelDesc(level, &desc);
      if (SUCCEEDED(volume->LockBox(level, &b, nullptr, 0))) {
        for (UINT z = 0; z < desc.Depth; z++)
          for (UINT y = 0; y < desc.Height; y++)
            for (UINT x = 0; x < desc.Width; x++)
              reinterpret_cast<DWORD*>(static_cast<BYTE*>(b.pBits) + z * b.SlicePitch + y * b.RowPitch)[x] = noise();
        volume->UnlockBox(level);
      }
    }
    std::vector<float> constants(224 * 4);
    for (float& c : constants)
      c = float(noise() % 1000) / 1000.0f;
    const int loops[16 * 4] = { 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0,
                                4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0, 4, 0, 1, 0 };
    const float quad[4][4] = { { -1, 1, 0.5f, 1 }, { 1, 1, 0.5f, 1 }, { -1, -1, 0.5f, 1 }, { 1, -1, 0.5f, 1 } };
    IDirect3DQuery9* event = nullptr;
    d->CreateQuery(D3DQUERYTYPE_EVENT, &event);
    d->SetFVF(D3DFVF_XYZW);
    d->SetRenderState(D3DRS_ZENABLE, FALSE);
    d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    d->SetPixelShaderConstantF(0, constants.data(), 224);
    d->SetVertexShaderConstantF(0, constants.data(), 224);
    d->SetPixelShaderConstantI(0, loops, 16);
    for (DWORD s = 0; s < 16; s++) {
      d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
      d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
      d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    }
    auto wait = [&](IDirect3DQuery9* q, void* data, DWORD size) {
      const ULONGLONG start = GetTickCount64();
      while (GetTickCount64() - start < 5000) {
        const HRESULT hr = q->GetData(data, size, D3DGETDATA_FLUSH);
        if (hr == S_OK) return true;
        if (FAILED(hr)) return false;
      }
      return false;
    };
    {
      // Half a second of full-screen clears first: the GPU at its clocks.
      d->SetRenderTarget(0, targets[0]);
      const ULONGLONG start = GetTickCount64();
      BOOL done = FALSE;
      while (GetTickCount64() - start < 500) {
        for (int i = 0; i < 20; i++)
          d->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_ARGB(255, i, 0, 0), 1.0f, 0);
        event->Issue(D3DISSUE_END);
        wait(event, &done, sizeof(done));
      }
    }
    for (size_t n = 0; n < shaders.size(); n++) {
      const BenchShader& s = shaders[n];
      const auto vsCode = compile(s.vs.c_str(), (s.tokens[0] >> 8 & 0xff) >= 3 ? "vs_3_0" : "vs_2_0");
      IDirect3DVertexShader9* vs = nullptr;
      IDirect3DPixelShader9* ps = nullptr;
      if (vsCode.empty() || FAILED(d->CreateVertexShader(vsCode.data(), &vs)) || FAILED(d->CreatePixelShader(s.tokens.data(), &ps))) {
        if (!benchOption("DXUP_BENCH_CHECK").empty())
          std::printf("%s shader %zu: %s\n", runtime.name, n, vsCode.empty() ? "vertex shader not compiled" : "shader not created");
        if (vs) vs->Release();
        continue;
      }
      d->SetVertexShader(vs);
      d->SetPixelShader(ps);
      // Added up: Windows' NVIDIA D3D9 leaves out draws that repeat the one
      // before without blending.
      d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
      d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
      d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
      for (DWORD t = 0; t < 4; t++)
        d->SetRenderTarget(t, t < s.outputs ? targets[t] : nullptr);
      for (DWORD i = 0; i < 16; i++) {
        IDirect3DBaseTexture9* texture = s.samplers[i] == 3 ? static_cast<IDirect3DBaseTexture9*>(cube)
          : s.samplers[i] == 4 ? static_cast<IDirect3DBaseTexture9*>(volume)
          : s.samplers[i] ? static_cast<IDirect3DBaseTexture9*>(flat) : nullptr;
        d->SetTexture(i, texture);
      }
      // Wall time until an event after the draws completes (Windows' D3D9
      // writes timestamps before the draws before them finish): the GPU is
      // idle first, and enough draws that their submission does not count.
      double best = 1e30;
      LARGE_INTEGER hz;
      QueryPerformanceFrequency(&hz);
      for (int round = 0; round < 3; round++) {
        d->BeginScene();
        for (int i = 0; i < 2; i++)
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
        d->EndScene();
        BOOL done = FALSE;
        event->Issue(D3DISSUE_END);
        wait(event, &done, sizeof(done));
        LARGE_INTEGER t0, t1;
        QueryPerformanceCounter(&t0);
        d->BeginScene();
        constexpr int kDraws = 200;
        for (int i = 0; i < kDraws; i++)
          d->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(quad[0]));
        d->EndScene();
        event->Issue(D3DISSUE_END);
        if (wait(event, &done, sizeof(done)) && round) {
          QueryPerformanceCounter(&t1);
          best = (std::min)(best, double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(hz.QuadPart) / kDraws);
        }
      }
      if (best < 1e30)
        times[n] = best;
      if (!benchOption("DXUP_BENCH_CHECK").empty() && n < 3) {
        // What the draws wrote: the target's centre and corner.
        IDirect3DSurface9* copy = nullptr;
        if (SUCCEEDED(d->CreateOffscreenPlainSurface(width, height, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, &copy, nullptr))
         && SUCCEEDED(d->GetRenderTargetData(targets[0], copy))) {
          D3DLOCKED_RECT r;
          if (SUCCEEDED(copy->LockRect(&r, nullptr, D3DLOCK_READONLY))) {
            const WORD* centre = reinterpret_cast<const WORD*>(static_cast<const BYTE*>(r.pBits) + (height / 2) * r.Pitch) + (width / 2) * 4;
            const WORD* corner = static_cast<const WORD*>(r.pBits);
            std::printf("%s shader %zu: centre %04x %04x %04x %04x corner %04x %04x %04x %04x\n", runtime.name, n, centre[0], centre[1],
                        centre[2], centre[3], corner[0], corner[1], corner[2], corner[3]);
            copy->UnlockRect();
          }
        }
        if (copy) copy->Release();
      }
      d->SetVertexShader(nullptr);
      d->SetPixelShader(nullptr);
      vs->Release();
      ps->Release();
    }
    for (DWORD i = 0; i < 16; i++)
      d->SetTexture(i, nullptr);
    d->SetRenderTarget(0, nullptr);
    if (event)
      event->Release();
    for (auto* t : targets)
      if (t) t->Release();
    if (flat) flat->Release();
    if (cube) cube->Release();
    if (volume) volume->Release();
    d->Release();
    d3d->Release();
    DestroyWindow(window);
    return times;
  }

  int benchShaderFile(Runtime& windows, Runtime& dxup, const char* path, size_t limit) {
    // No screen saver or display off meanwhile: Windows' D3D9 then draws nothing.
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    std::vector<BenchShader> shaders = benchShaderList(path);
    if (limit && shaders.size() > limit)
      shaders.resize(limit);
    std::printf("%zu pixel shaders (2.0-3.0) in %s\n", shaders.size(), path);
    // DXUP_BENCH_DXUP_FIRST: DXUP measured first (the GPU's clocks change as it warms).
    const bool dxupFirst = !benchOption("DXUP_BENCH_DXUP_FIRST").empty();
    const std::vector<double> b0 = dxupFirst ? benchShaderTimes(dxup, shaders) : std::vector<double>();
    const std::vector<double> a = !benchOption("DXUP_BENCH_DXUP_ONLY").empty() ? std::vector<double>(shaders.size(), -1.0)
                                                                      : benchShaderTimes(windows, shaders);
    const std::vector<double> b = dxupFirst ? b0 : benchShaderTimes(dxup, shaders);
    struct Row { size_t n; double windows, dxup; };
    std::vector<Row> rows;
    double totalA = 0.0, totalB = 0.0;
    // DXUP_BENCH_DXUP_ONLY (Windows' D3D9 needs the display on): DXUP's times.
    if (!benchOption("DXUP_BENCH_DXUP_ONLY").empty()) {
      double total = 0.0;
      for (size_t n = 0; n < shaders.size(); n++) {
        if (b[n] <= 0.0)
          continue;
        total += b[n];
        std::printf("  shader %4zu (%5zu tokens, %016llX): DXUP %.4f ms\n", n, shaders[n].tokens.size(),
                    static_cast<unsigned long long>(shaders[n].hash), b[n]);
      }
      std::printf("DXUP total %.3f ms\n", total);
      return 0;
    }
    for (size_t n = 0; n < shaders.size(); n++) {
      if (a[n] <= 0.0 || b[n] <= 0.0)
        continue;
      rows.push_back({ n, a[n], b[n] });
      totalA += a[n];
      totalB += b[n];
    }
    std::sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.dxup - x.windows > y.dxup - y.windows; });
    for (size_t i = 0; i < rows.size() && i < 20; i++) {
      std::printf("  shader %4zu (%5zu tokens, %016llX): Windows %.4f ms, DXUP %.4f ms (%+.0f %%)\n", rows[i].n,
                  shaders[rows[i].n].tokens.size(), static_cast<unsigned long long>(shaders[rows[i].n].hash), rows[i].windows,
                  rows[i].dxup,
                  (rows[i].dxup / rows[i].windows - 1.0) * 100.0);
    }
    std::printf("%zu drawn on both, 1920x1080 each: Windows %.3f ms, DXUP %.3f ms (%+.1f %%)\n", rows.size(), totalA, totalB,
                totalA > 0 ? (totalB / totalA - 1.0) * 100.0 : 0.0);
    return 0;
  }

  // dxup.conf d3d11.msaaForce: the back buffer and the depth buffer made
  // with the device are a swap chain's size, so they get forced samples (on
  // DXUP's D3D11, the swap chain comes only at the first Present). A white
  // triangle on black: its edge has partly covered pixels with forced
  // multisampling, none without. With alphaGradient, a quad over the whole
  // target that the alpha test cuts along a diagonal instead: partly covered
  // pixels only when the test runs per sample (d3d11.sgssaa). Returns how many
  // (first frame, before any Present), or -1.
  int forcedMsaaEdgePixels(Runtime& runtime, bool alphaGradient = false) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return -1;
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.EnableAutoDepthStencil = TRUE;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      d3d->Release();
      DestroyWindow(window);
      return -1;
    }
    struct V { float x, y, z, rhw; DWORD color; };
    const V triangle[3] = {
      { 0.0f, 0.0f, 0.5f, 1.0f, 0xffffffffu }, { float(kWidth), 0.0f, 0.5f, 1.0f, 0xffffffffu },
      { 0.0f, float(kHeight), 0.5f, 1.0f, 0xffffffffu },
    };
    device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff000000u, 1.0f, 0);
    device->BeginScene();
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    if (alphaGradient) {
      const V quad[4] = {
        { 0.0f, 0.0f, 0.5f, 1.0f, 0x00ffffffu }, { float(kWidth), 0.0f, 0.5f, 1.0f, 0x92ffffffu },
        { 0.0f, float(kHeight), 0.5f, 1.0f, 0x6dffffffu }, { float(kWidth), float(kHeight), 0.5f, 1.0f, 0xffffffffu },
      };
      device->SetRenderState(D3DRS_ALPHATESTENABLE, TRUE);
      device->SetRenderState(D3DRS_ALPHAREF, 128);
      device->SetRenderState(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
      device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
    } else {
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(V));
    }
    device->EndScene();
    int partial = -1;
    IDirect3DSurface9 *back = nullptr, *copy = nullptr;
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
     && SUCCEEDED(device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr))
     && SUCCEEDED(device->GetRenderTargetData(back, copy))) {
      D3DLOCKED_RECT rect;
      copy->LockRect(&rect, nullptr, D3DLOCK_READONLY);
      partial = 0;
      for (UINT y = 0; y < kHeight; y++)
        for (UINT x = 0; x < kWidth; x++) {
          const DWORD red = (reinterpret_cast<const DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] >> 16) & 255;
          partial += red > 16 && red < 240;
        }
      copy->UnlockRect();
    }
    if (copy) copy->Release();
    if (back) back->Release();
    device->Present(nullptr, nullptr, nullptr, nullptr);
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return partial;
  }

  // d3d11.msaaSamples raises what the application asked for. A triangle on a
  // target with 2 samples: pixels a quarter covered exist only with more.
  // Returns how many, or -1.
  int raisedMsaaPixels(Runtime& runtime) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return -1;
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    int count = -1;
    IDirect3DSurface9 *target = nullptr, *resolved = nullptr, *copy = nullptr;
    if (SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))
     && SUCCEEDED(device->CreateRenderTarget(kWidth, kHeight, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_2_SAMPLES, 0, FALSE, &target, nullptr))
     && SUCCEEDED(device->CreateRenderTarget(kWidth, kHeight, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, nullptr))
     && SUCCEEDED(device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr))) {
      struct V { float x, y, z, rhw; DWORD color; };
      const V triangle[3] = {
        { 0.0f, 0.0f, 0.5f, 1.0f, 0xffffffffu }, { float(kWidth), 0.0f, 0.5f, 1.0f, 0xffffffffu },
        { 0.0f, float(kHeight), 0.5f, 1.0f, 0xffffffffu },
      };
      device->SetRenderTarget(0, target);
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      device->BeginScene();
      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, TRUE);
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(V));
      device->EndScene();
      device->StretchRect(target, nullptr, resolved, nullptr, D3DTEXF_NONE);
      if (SUCCEEDED(device->GetRenderTargetData(resolved, copy))) {
        D3DLOCKED_RECT rect;
        copy->LockRect(&rect, nullptr, D3DLOCK_READONLY);
        count = 0;
        for (UINT y = 0; y < kHeight; y++)
          for (UINT x = 0; x < kWidth; x++) {
            const DWORD red = (reinterpret_cast<const DWORD*>(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch)[x] >> 16) & 255;
            // (Averaged as light: 137, 188 and 225 for one to three of four.)
            count += (red > 16 && red < 180) || (red > 196 && red < 240);
          }
        copy->UnlockRect();
      }
    }
    if (copy) copy->Release();
    if (resolved) resolved->Release();
    if (target) target->Release();
    if (device) device->Release();
    d3d->Release();
    DestroyWindow(window);
    return count;
  }

  // A vertex shader new to DXUP (nonce in its code), drawn with a user clip
  // plane (a variant its creation does not compile ahead) right after its
  // creation. DXUP records the shaders and variants draws use and compiles
  // them from the device's creation on in a later run. Returns 0, or -1.
  int variantChild(Runtime& runtime, unsigned nonce) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return -1;
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      d3d->Release();
      DestroyWindow(window);
      return -1;
    }
    char source[512];
    std::snprintf(source, sizeof(source), R"(
struct VO { float4 p : POSITION; float4 c : COLOR0; };
VO main(float3 p : POSITION, float4 c : COLOR0) { VO o; o.p = float4(p.xy, 0.5, 1) + float4(%u.0e-9, 0, 0, 0); o.c = c; return o; })",
      nonce);
    const auto code = compile(source, "vs_2_0");
    // What DXUP compiles ahead from earlier runs is done by now; the draw
    // follows the shader's creation at once.
    Sleep(1500);
    IDirect3DVertexShader9* vs = nullptr;
    int result = -1;
    if (!code.empty() && SUCCEEDED(device->CreateVertexShader(code.data(), &vs))) {
      struct V { float x, y, z; DWORD color; };
      const V triangle[3] = { { -1.0f, -1.0f, 0.5f, 0xffffffffu }, { -1.0f, 1.0f, 0.5f, 0xffffffffu }, { 1.0f, -1.0f, 0.5f, 0xffffffffu } };
      const float plane[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      device->BeginScene();
      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetClipPlane(0, plane);
      device->SetRenderState(D3DRS_CLIPPLANEENABLE, 1);
      device->SetVertexShader(vs);
      device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(V));
      device->EndScene();
      device->Present(nullptr, nullptr, nullptr, nullptr);
      device->SetVertexShader(nullptr);
      vs->Release();
      result = 0;
    }
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return result;
  }

  // With saved frames on (dxup_frame_dump.txt): a draw without vertex
  // declaration, a texture Direct3D 9 does not allow (generated mipmaps in
  // system memory), and a draw of application vertices larger than DXUP's
  // ring (drawn: the ring grows).
  int droppedChild(Runtime& runtime) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return -1;
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      d3d->Release();
      DestroyWindow(window);
      return -1;
    }
    IDirect3DTexture9* texture = nullptr;
    const HRESULT textureHr = device->CreateTexture(64, 64, 0, D3DUSAGE_AUTOGENMIPMAP, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM,
                                                    &texture, nullptr);
    if (texture) texture->Release();
    struct V { float x, y, z; DWORD color; };
    // 10 MB of degenerate triangles, then one over the whole target.
    std::vector<V> big((size_t(10) << 20) / sizeof(V) / 3 * 3);
    for (auto& v : big) v = { 0.0f, 0.0f, 0.5f, 0xffffffffu };
    const V cover[3] = { { -1.0f, -1.0f, 0.5f, 0xffffffffu }, { -1.0f, 3.0f, 0.5f, 0xffffffffu }, { 3.0f, -1.0f, 0.5f, 0xffffffffu } };
    std::copy(cover, cover + 3, big.end() - 3);
    DWORD center = 0;
    for (int frame = 0; frame < 2; frame++) {
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      device->BeginScene();
      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetVertexDeclaration(nullptr);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, cover, sizeof(V));
      device->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(big.size() / 3), big.data(), sizeof(V));
      device->EndScene();
      if (frame == 1) {
        IDirect3DSurface9* backBuffer = nullptr;
        IDirect3DSurface9* copy = nullptr;
        if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))
         && SUCCEEDED(device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr))
         && SUCCEEDED(device->GetRenderTargetData(backBuffer, copy))) {
          D3DLOCKED_RECT locked = {};
          if (SUCCEEDED(copy->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
            center = static_cast<const DWORD*>(locked.pBits)[(kHeight / 2) * (locked.Pitch / 4) + kWidth / 2];
            copy->UnlockRect();
          }
        }
        if (copy) copy->Release();
        if (backBuffer) backBuffer->Release();
      }
      device->Present(nullptr, nullptr, nullptr, nullptr);
    }
    // Frames whose occlusion queries all see nothing (degenerate triangles),
    // each read in the next frame: the glitch report names it.
    std::vector<IDirect3DQuery9*> queries(20);
    for (auto& query : queries)
      device->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query);
    const V nothing[3] = { { 0.0f, 0.0f, 0.5f, 0xffffffffu }, { 0.0f, 0.0f, 0.5f, 0xffffffffu }, { 0.0f, 0.0f, 0.5f, 0xffffffffu } };
    for (int frame = 0; frame < 35; frame++) {
      device->BeginScene();
      for (auto* query : queries) {
        if (!query) continue;
        if (frame) {
          DWORD pixels = 0;
          while (query->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH) == S_FALSE) {}
        }
        query->Issue(D3DISSUE_BEGIN);
        device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, nothing, sizeof(V));
        query->Issue(D3DISSUE_END);
      }
      device->EndScene();
      device->Present(nullptr, nullptr, nullptr, nullptr);
    }
    for (auto* query : queries)
      if (query) query->Release();
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return SUCCEEDED(textureHr) ? 2 : (center & 0xffffff) == 0xffffff ? 0 : 1;
  }

  // Full screen on a scaled monitor: the process becomes per-monitor DPI
  // aware (as with Windows' d3d9.dll) and the window covers the monitor in
  // pixels. 0 ok, 1 not DPI aware, 2 window not the monitor's size, 3 the
  // monitor is not scaled, 4 no device. The window covers the screen for a
  // moment: run on request only.
  int dpiFullscreenChild(Runtime& runtime) {
    HMONITOR monitor = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW info = {};
    info.cbSize = sizeof(info);
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    GetMonitorInfoW(monitor, &info);
    EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
    if (LONG(mode.dmPelsWidth) == info.rcMonitor.right - info.rcMonitor.left)
      return 3;
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return 4;
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = FALSE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = mode.dmPelsWidth;
    pp.BackBufferHeight = mode.dmPelsHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      d3d->Release();
      DestroyWindow(window);
      return 4;
    }
    RECT rect = {};
    GetWindowRect(window, &rect);
    const bool aware = GetAwarenessFromDpiAwarenessContext(GetThreadDpiAwarenessContext()) == DPI_AWARENESS_PER_MONITOR_AWARE;
    const bool covers = rect.right - rect.left == LONG(mode.dmPelsWidth) && rect.bottom - rect.top == LONG(mode.dmPelsHeight);
    std::printf("window %ldx%ld, monitor %lux%lu pixels, per-monitor aware %d\n", rect.right - rect.left, rect.bottom - rect.top,
      mode.dmPelsWidth, mode.dmPelsHeight, int(aware));
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return !aware ? 1 : !covers ? 2 : 0;
  }

  // Full screen and back: the window gets its style (frame, caption) back on
  // Reset to windowed and when the device goes; it stays where it is, as
  // with Windows' D3D9. 0 ok, 1 not back after Reset, 2 not back after
  // Release, 3 no device. Covers the screen for a moment (no mode change):
  // run on request only.
  int windowRestore(Runtime& runtime) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    if (!d3d) return 3;
    HWND window = createWindow();
    // Visibility and Windows' topmost flag aside (its Release leaves both).
    const LONG style = GetWindowLongW(window, GWL_STYLE) & ~WS_VISIBLE;
    const LONG exStyle = GetWindowLongW(window, GWL_EXSTYLE) & ~WS_EX_TOPMOST;
    auto restored = [&] {
      return (GetWindowLongW(window, GWL_STYLE) & ~WS_VISIBLE) == style
          && (GetWindowLongW(window, GWL_EXSTYLE) & ~WS_EX_TOPMOST) == exStyle;
    };
    D3DDISPLAYMODE mode = {};
    d3d->GetAdapterDisplayMode(D3DADAPTER_DEFAULT, &mode);
    D3DPRESENT_PARAMETERS windowed = {};
    windowed.Windowed = TRUE;
    windowed.SwapEffect = D3DSWAPEFFECT_DISCARD;
    windowed.BackBufferWidth = kWidth;
    windowed.BackBufferHeight = kHeight;
    windowed.BackBufferFormat = D3DFMT_X8R8G8B8;
    windowed.hDeviceWindow = window;
    D3DPRESENT_PARAMETERS full = windowed;
    full.Windowed = FALSE;
    full.BackBufferWidth = mode.Width;
    full.BackBufferHeight = mode.Height;
    full.FullScreen_RefreshRateInHz = mode.RefreshRate;
    IDirect3DDevice9* device = nullptr;
    D3DPRESENT_PARAMETERS p = windowed;
    if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &p, &device))) {
      d3d->Release();
      DestroyWindow(window);
      return 3;
    }
    p = full;
    device->Reset(&p);
    p = windowed;
    device->Reset(&p);
    const bool afterReset = restored();
    p = full;
    device->Reset(&p);
    device->Release();
    const bool afterRelease = restored();
    d3d->Release();
    DestroyWindow(window);
    return !afterReset ? 1 : !afterRelease ? 2 : 0;
  }

  // Scenes whose picture is NVIDIA's Direct3D 9 driver's where drivers
  // differ (DXUP keeps it on every GPU): on other GPUs Windows' runtime is
  // not the reference for them, a difference is reported and skipped.
  bool nvidiaModelled(const char* scene) {
    static const char* const kScenes[] = { "srgb_targets", "fog", "yuv_surfaces", "yuv_stretch", "ps1_projected",
                                           "sampler_filters", "ffp_no_texture" };
    for (const char* name : kScenes)
      if (std::strcmp(scene, name) == 0)
        return true;
    return false;
  }

  // Runs this program with the arguments; its exit code (-1: not started).
  // A device on the D3D12 backend itself (d3d9.backend = d3d12only has no way
  // back): 1 none, 3 a query that does not finish without a Present, 4 a
  // failed Present.
  bool sameBytes(const uint8_t* memory, const uint8_t* expected, size_t size) {
    __try {
      return std::memcmp(memory, expected, size) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      return false;
    }
  }

  // A level loading: textures and targets made, drawn and let go of, and
  // nothing presented meanwhile. What they took goes back at once, not at
  // the next Present. Returns the megabytes 80 rounds left behind (capped).
  int loadingChild(const Runtime& dxup) {
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    IDirect3DQuery9* query = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))
     || FAILED(device->CreateQuery(D3DQUERYTYPE_EVENT, &query)))
      return 255;
    // The process's memory and what it has on the GPU (Windows' dxgi.dll:
    // DXUP's may lie beside the test).
    IDXGIAdapter3* adapter = nullptr;
    wchar_t system[MAX_PATH] = {};
    GetSystemDirectoryW(system, MAX_PATH);
    if (HMODULE dxgi = LoadLibraryW((std::wstring(system) + L"\\dxgi.dll").c_str())) {
      using CreateFactory = HRESULT (WINAPI*)(REFIID, void**);
      auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
      IDXGIFactory1* factory = nullptr;
      IDXGIAdapter1* first = nullptr;
      if (create && SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        if (SUCCEEDED(factory->EnumAdapters1(0, &first))) {
          first->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter));
          first->Release();
        }
        factory->Release();
      }
    }
    auto megabytes = [&] {
      PROCESS_MEMORY_COUNTERS_EX counters = {};
      counters.cb = sizeof(counters);
      K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
      DXGI_QUERY_VIDEO_MEMORY_INFO video = {};
      if (adapter)
        adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &video);
      return int((std::max)(uint64_t(counters.PrivateUsage), uint64_t(video.CurrentUsage)) >> 20);
    };
    int before = 0;
    for (int round = 0; round < 100; round++) {
      if (round == 20)
        before = megabytes();
      IDirect3DTexture9 *texture = nullptr, *target = nullptr;
      IDirect3DVertexBuffer9* buffer = nullptr;
      void* memory = nullptr;
      if (FAILED(device->CreateTexture(1024, 1024, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr))
       || FAILED(device->CreateTexture(1024, 1024, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &target, nullptr))
       || FAILED(device->CreateVertexBuffer(1u << 20, 0, 0, D3DPOOL_MANAGED, &buffer, nullptr)) || FAILED(buffer->Lock(0, 0, &memory, 0)))
        return 254;
      std::memset(memory, 0, 1u << 20);
      buffer->Unlock();
      D3DLOCKED_RECT rect;
      if (FAILED(texture->LockRect(0, &rect, nullptr, 0)))
        return 254;
      for (int y = 0; y < 1024; y++)
        std::memset(static_cast<BYTE*>(rect.pBits) + y * rect.Pitch, round, 4096);
      texture->UnlockRect(0);
      device->BeginScene();
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      for (IDirect3DTexture9* bound : { texture, target }) {
        device->SetTexture(0, bound);
        device->SetStreamSource(0, buffer, 0, sizeof(TLVertex));
        device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 3);
      }
      device->EndScene();
      device->SetTexture(0, nullptr);
      device->SetStreamSource(0, nullptr, 0, 0);
      texture->Release();
      target->Release();
      buffer->Release();
      query->Issue(D3DISSUE_END);
      BOOL done = FALSE;
      while (query->GetData(&done, sizeof(done), D3DGETDATA_FLUSH) == S_FALSE)
        Sleep(0);
    }
    const int left = megabytes() - before;
    if (adapter) adapter->Release();
    query->Release();
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return (std::max)(0, (std::min)(left, 253));
  }

  // Reads what a lock of a managed vertex buffer gave after its unlock and
  // after draws from it: against the rules, but Direct3D 9 keeps the memory
  // where it is, and Crysis does so (its terrain's surface types; other
  // bytes there crash it). 0: what was written, 1: something else.
  // Hundreds of small textures made, written by locks, drawn and dropped
  // while frames are on their way (the gradients and glyphs of game
  // interfaces): each shows its own texels. 0 when all do; the first that
  // does not is printed. --small-textures [windows]
  int smallTexturesChild(const Runtime& runtime, int frames) {
    constexpr UINT kTiles = 16, kTile = 32, kSize = kTiles * kTile, kRing = 3;
    struct V { float x, y, z, rhw, u, v; };
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(kSize, kSize);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kSize;
    pp.BackBufferHeight = kSize;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
          D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED, &pp, &device)))
      return 2;
    IDirect3DSurface9* target = nullptr;
    IDirect3DSurface9* copies[kRing] = {};
    if (FAILED(device->CreateRenderTarget(kSize, kSize, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &target, nullptr)))
      return 2;
    for (auto& copy : copies) {
      if (FAILED(device->CreateOffscreenPlainSurface(kSize, kSize, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr)))
        return 2;
    }
    struct Live {
      IDirect3DTexture9*    texture = nullptr;
      std::vector<uint32_t> shown;
      uint32_t              made = 0;
      const char*           how = "";
    };
    std::vector<Live> live(kTiles * kTiles);
    std::vector<uint32_t> expected[kRing];
    std::vector<std::pair<uint32_t, const char*>> origin[kRing];
    uint32_t state = 0x2545f491u, made = 0;
    const auto random = [&] { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; };
    const auto replace = [&](Live& slot) {
      if (slot.texture)
        slot.texture->Release();
      slot.texture = nullptr;
      const UINT kind = random() % 8, size = kind == 0 ? 16 : 32;
      const bool dynamic = random() % 4 == 0;
      if (FAILED(device->CreateTexture(size, size, 1, dynamic ? D3DUSAGE_DYNAMIC : 0, D3DFMT_A8R8G8B8,
            dynamic ? D3DPOOL_DEFAULT : D3DPOOL_MANAGED, &slot.texture, nullptr)))
        return false;
      std::vector<uint32_t> pixels(size_t(size) * size);
      const uint32_t look = random() % 4, color = random();
      for (UINT y = 0; y < size; y++) {
        for (UINT x = 0; x < size; x++) {
          const float dx = (float(x) + 0.5f) / float(size) * 2.0f - 1.0f, dy = (float(y) + 0.5f) / float(size) * 2.0f - 1.0f;
          const float r = std::sqrt(dx * dx + dy * dy);
          pixels[size_t(y) * size + x] = look == 0 ? color : look == 1 ? ((x == 7 && y == 28) ? color : 0u)
            : look == 2 ? (r >= 1.0f ? 0u : uint32_t((1.0f - r) * 179.0f) << 24) : random();
        }
      }
      // Whole, in two parts, or whole and then a corner again.
      const UINT way = random() % 3;
      const auto write = [&](UINT left, UINT top, UINT right, UINT bottom, bool whole) {
        const RECT rect = { LONG(left), LONG(top), LONG(right), LONG(bottom) };
        D3DLOCKED_RECT locked = {};
        if (FAILED(slot.texture->LockRect(0, &locked, whole ? nullptr : &rect, 0)))
          return false;
        for (UINT y = top; y < bottom; y++)
          std::memcpy(static_cast<uint8_t*>(locked.pBits) + size_t(y - top) * locked.Pitch, pixels.data() + size_t(y) * size + left, size_t(right - left) * 4);
        return SUCCEEDED(slot.texture->UnlockRect(0));
      };
      bool ok = way == 1 ? write(0, 0, size, size / 2, false) && write(0, size / 2, size, size, false) : write(0, 0, size, size, true);
      if (ok && way == 2) {
        for (UINT y = size - 4; y < size; y++)
          for (UINT x = 0; x < 8; x++)
            pixels[size_t(y) * size + x] = color;
        if (random() % 2) {
          device->SetTexture(0, slot.texture);   // uploaded before the corner changes
          device->SetTexture(0, nullptr);
        }
        ok = write(0, size - 4, 8, size, false);
      }
      slot.shown.resize(size_t(kTile) * kTile);
      for (UINT y = 0; y < kTile; y++)
        for (UINT x = 0; x < kTile; x++)
          slot.shown[size_t(y) * kTile + x] = pixels[size_t(y * size / kTile) * size + x * size / kTile];
      slot.made = ++made;
      slot.how = way == 0 ? "one lock" : way == 1 ? "two locks" : "a lock and a corner's";
      return ok;
    };
    for (auto& slot : live)
      if (!replace(slot))
        return 2;
    size_t wrongTiles = 0, wrongTexels = 0;
    for (int frame = 0; frame < frames + int(kRing); frame++) {
      const int ring = frame % int(kRing);
      if (frame >= int(kRing)) {
        D3DLOCKED_RECT locked = {};
        if (FAILED(copies[ring]->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
          return 2;
        for (UINT tile = 0; tile < kTiles * kTiles; tile++) {
          size_t wrong = 0;
          UINT x0 = kTile, y0 = kTile, x1 = 0, y1 = 0;
          uint32_t shown = 0;
          for (UINT y = 0; y < kTile; y++) {
            const UINT row = tile / kTiles * kTile + y, column = tile % kTiles * kTile;
            const auto* got = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(locked.pBits) + size_t(row) * locked.Pitch) + column;
            const uint32_t* want = expected[ring].data() + size_t(row) * kSize + column;
            for (UINT x = 0; x < kTile; x++) {
              if (got[x] == want[x])
                continue;
              wrong++;
              shown = got[x];
              x0 = (std::min)(x0, x); x1 = (std::max)(x1, x); y0 = (std::min)(y0, y); y1 = (std::max)(y1, y);
            }
          }
          if (!wrong)
            continue;
          wrongTexels += wrong;
          if (!wrongTiles++)
            std::printf("frame %d, texture %u by %s: %zu texels wrong in %u,%u..%u,%u, one is 0x%08x\n", frame - int(kRing), origin[ring][tile].first,
              origin[ring][tile].second, wrong, x0, y0, x1, y1, shown);
        }
        copies[ring]->UnlockRect();
      }
      if (frame >= frames)
        continue;
      for (int i = 0; i < 48; i++)
        if (!replace(live[random() % live.size()]))
          return 2;
      device->SetRenderTarget(0, target);
      device->BeginScene();
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
      device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
      device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
      device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
      expected[ring].resize(size_t(kSize) * kSize);
      origin[ring].resize(live.size());
      for (UINT tile = 0; tile < kTiles * kTiles; tile++) {
        const float x = float(tile % kTiles * kTile) - 0.5f, y = float(tile / kTiles * kTile) - 0.5f, s = float(kTile);
        const V quad[4] = { { x, y, 0.5f, 1, 0, 0 }, { x + s, y, 0.5f, 1, 1, 0 }, { x, y + s, 0.5f, 1, 0, 1 }, { x + s, y + s, 0.5f, 1, 1, 1 } };
        device->SetTexture(0, live[tile].texture);
        device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(V));
        for (UINT row = 0; row < kTile; row++)
          std::memcpy(expected[ring].data() + size_t(tile / kTiles * kTile + row) * kSize + tile % kTiles * kTile,
            live[tile].shown.data() + size_t(row) * kTile, kTile * sizeof(uint32_t));
        origin[ring][tile] = { live[tile].made, live[tile].how };
      }
      device->SetTexture(0, nullptr);
      device->EndScene();
      if (FAILED(device->GetRenderTargetData(target, copies[ring])))
        return 2;
      device->Present(nullptr, nullptr, nullptr, nullptr);
    }
    std::printf("%s: %u small textures, %zu pictures wrong (%zu texels)\n", runtime.name, made, wrongTiles, wrongTexels);
    for (auto& slot : live)
      if (slot.texture)
        slot.texture->Release();
    for (auto* copy : copies)
      copy->Release();
    target->Release();
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return wrongTiles ? 1 : 0;
  }

  int unlockedReadChild(const Runtime& dxup) {
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 2;
    constexpr UINT kVertices = 12288, kSize = kVertices * sizeof(TLVertex);   // 240 KB
    std::vector<TLVertex> vertices(kVertices);
    for (UINT i = 0; i < kVertices; i++)
      vertices[i] = { float(i % 64), float(i / 64 % 48), 0.5f, 1.0f, 0xff000000u | i * 2654435u };
    IDirect3DVertexBuffer9* buffers[4] = {};
    void* memory[4] = {};
    int wrong = 0;
    for (int i = 0; i < 4 && !wrong; i++) {
      if (FAILED(device->CreateVertexBuffer(kSize, D3DUSAGE_WRITEONLY, D3DFVF_XYZRHW | D3DFVF_DIFFUSE, D3DPOOL_MANAGED, &buffers[i], nullptr))
       || FAILED(buffers[i]->Lock(0, 0, &memory[i], 0)))
        return 2;
      std::memcpy(memory[i], vertices.data(), kSize);
      buffers[i]->Unlock();
    }
    std::vector<std::vector<uint8_t>> others;
    for (int frame = 0; frame < 6; frame++) {
      device->BeginScene();
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
      for (auto* buffer : buffers) {
        device->SetStreamSource(0, buffer, 0, sizeof(TLVertex));
        device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, kVertices / 3);
      }
      device->EndScene();
      device->Present(nullptr, nullptr, nullptr, nullptr);
      // Memory that was let go gets other contents.
      for (int i = 0; i < 4; i++)
        others.emplace_back(kSize, uint8_t(0xcd));
      for (void* bytes : memory)
        wrong += !sameBytes(static_cast<const uint8_t*>(bytes), reinterpret_cast<const uint8_t*>(vertices.data()), kSize);
    }
    for (auto* buffer : buffers)
      buffer->Release();
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return wrong ? 1 : 0;
  }

  // Frames of thousands of draws, so that DXUP starts its worker thread
  // while the program runs (d3d9.workerThread auto): each frame's picture is
  // checked, with what may be under way at the change: a buffer locked over
  // Present, an occlusion query read in the next frame, locks of a dynamic
  // buffer. 0: every picture right, else 10 and more.
  int workerSwitchChild(const Runtime& dxup) {
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 10;
    // Cells of 2x2 pixels; the last one is drawn from the buffer held over
    // Present, the others many times over from the dynamic one.
    constexpr int kColumns = kWidth / 2, kCells = kColumns * (kHeight / 2), kDraws = 24000, kFrames = 220;
    auto colorOf = [](int frame, int draw) { return 0xff000000u | (uint32_t(frame) * 7919u + uint32_t(draw) * 104729u) % 0xffffffu; };
    auto quad = [](TLVertex* v, int cell, uint32_t color) {
      const float x = float(cell % kColumns * 2) - 0.5f, y = float(cell / kColumns * 2) - 0.5f;
      v[0] = { x, y, 0.5f, 1.0f, color };
      v[1] = { x + 2.0f, y, 0.5f, 1.0f, color };
      v[2] = { x, y + 2.0f, 0.5f, 1.0f, color };
      v[3] = { x + 2.0f, y + 2.0f, 0.5f, 1.0f, color };
    };
    IDirect3DVertexBuffer9* dynamic = nullptr;
    IDirect3DVertexBuffer9* held = nullptr;
    IDirect3DQuery9* query = nullptr;
    IDirect3DSurface9* back = nullptr;
    IDirect3DSurface9* copy = nullptr;
    constexpr DWORD kFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;
    if (FAILED(device->CreateVertexBuffer(kDraws * 4 * sizeof(TLVertex), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_DEFAULT, &dynamic, nullptr))
     || FAILED(device->CreateVertexBuffer(4 * sizeof(TLVertex), D3DUSAGE_WRITEONLY, kFvf, D3DPOOL_MANAGED, &held, nullptr))
     || FAILED(device->CreateQuery(D3DQUERYTYPE_OCCLUSION, &query))
     || FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
     || FAILED(device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr)))
      return 11;
    TLVertex* heldMemory = nullptr;
    if (FAILED(held->Lock(0, 0, reinterpret_cast<void**>(&heldMemory), 0)))
      return 12;
    int code = 0;
    for (int frame = 0; frame < kFrames && !code; frame++) {
      if (frame) {
        DWORD pixels = 0;
        const ULONGLONG start = GetTickCount64();
        HRESULT hr;
        while ((hr = query->GetData(&pixels, sizeof(pixels), D3DGETDATA_FLUSH)) == S_FALSE && GetTickCount64() - start < 5000)
          ;
        if (hr != S_OK || pixels != 4)
          code = 13;
      }
      quad(heldMemory, kCells - 1, colorOf(frame, kDraws));
      held->Unlock();
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
      device->BeginScene();
      device->SetFVF(kFvf);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetStreamSource(0, dynamic, 0, sizeof(TLVertex));
      for (int part = 0; part < 4; part++) {
        constexpr int kPart = kDraws / 4;
        TLVertex* v = nullptr;
        if (FAILED(dynamic->Lock(UINT(part * kPart * 4 * sizeof(TLVertex)), kPart * 4 * sizeof(TLVertex), reinterpret_cast<void**>(&v),
                                 part ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD))) {
          code = 14;
          break;
        }
        for (int i = 0; i < kPart; i++)
          quad(v + i * 4, (part * kPart + i) % (kCells - 1), colorOf(frame, part * kPart + i));
        dynamic->Unlock();
        for (int i = 0; i < kPart; i++)
          device->DrawPrimitive(D3DPT_TRIANGLESTRIP, UINT((part * kPart + i) * 4), 2);
      }
      device->SetStreamSource(0, held, 0, sizeof(TLVertex));
      query->Issue(D3DISSUE_BEGIN);
      device->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
      query->Issue(D3DISSUE_END);
      device->EndScene();
      // Every picture around the frames where the worker may start (after
      // each 64), and now and then.
      if (!code && (frame % 64 >= 60 || frame % 64 < 5 || frame % 16 == 0)) {
        D3DLOCKED_RECT locked = {};
        if (FAILED(device->GetRenderTargetData(back, copy)) || FAILED(copy->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
          code = 15;
        } else {
          for (int y = 0; y < kHeight && !code; y++)
            for (int x = 0; x < kWidth; x++) {
              const int cell = y / 2 * kColumns + x / 2;
              const int draw = cell == kCells - 1 ? kDraws : (kDraws - 1 - cell) / (kCells - 1) * (kCells - 1) + cell;
              const uint32_t pixel = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(locked.pBits) + y * locked.Pitch)[x];
              if ((pixel & 0xffffffu) != (colorOf(frame, draw) & 0xffffffu)) {
                std::printf("  frame %d, pixel %d,%d: %06x instead of %06x\n", frame, x, y, pixel & 0xffffffu, colorOf(frame, draw) & 0xffffffu);
                code = 16;
                break;
              }
            }
          copy->UnlockRect();
        }
      }
      // Open over Present, where the worker starts.
      if (FAILED(held->Lock(0, 0, reinterpret_cast<void**>(&heldMemory), 0)))
        code = 12;
      device->Present(nullptr, nullptr, nullptr, nullptr);
      // (Very short frames never start it.)
      Sleep(3);
    }
    held->Unlock();
    copy->Release();
    back->Release();
    query->Release();
    held->Release();
    dynamic->Release();
    const ULONG references = device->Release();
    d3d->Release();
    DestroyWindow(window);
    return code ? code : references ? 17 : 0;
  }

  int directChild(const Runtime& dxup) {
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    int code = 0;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      code = 1;
    } else {
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030, 1.0f, 0);
      for (D3DQUERYTYPE type : { D3DQUERYTYPE_EVENT, D3DQUERYTYPE_OCCLUSION }) {
        IDirect3DQuery9* query = nullptr;
        if (FAILED(device->CreateQuery(type, &query)))
          continue;
        if (type == D3DQUERYTYPE_OCCLUSION)
          query->Issue(D3DISSUE_BEGIN);
        query->Issue(D3DISSUE_END);
        uint64_t result = 0;
        const DWORD size = type == D3DQUERYTYPE_EVENT ? sizeof(BOOL) : sizeof(DWORD);
        const ULONGLONG start = GetTickCount64();
        HRESULT hr = S_FALSE;
        while ((hr = query->GetData(&result, size, D3DGETDATA_FLUSH)) == S_FALSE && GetTickCount64() - start < 5000)
          Sleep(1);
        if (hr != S_OK)
          code = 3;
        query->Release();
      }
      if (!code && FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        code = 4;
    }
    if (device) device->Release();
    if (d3d) d3d->Release();
    DestroyWindow(window);
    return code;
  }

  void raiseCaught(DWORD code) {
    __try {
      RaiseException(code, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
  }

  // An exception of the process, with a device (see the scene exception_trace).
  int exceptionChild(Runtime& runtime, DWORD code) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 1;
    raiseCaught(code);
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return 0;
  }

  std::string readLogs(const std::wstring& dir, const wchar_t* pattern = L"logdxup*.log") {
    std::string log;
    WIN32_FIND_DATAW found = {};
    HANDLE find = FindFirstFileW((dir + pattern).c_str(), &found);
    if (find == INVALID_HANDLE_VALUE)
      return log;
    do {
      if (FILE* file = _wfsopen((dir + found.cFileName).c_str(), L"rb", _SH_DENYNO)) {
        char chunk[4096];
        for (size_t read; (read = std::fread(chunk, 1, sizeof(chunk), file)) > 0;)
          log.append(chunk, read);
        std::fclose(file);
      }
    } while (FindNextFileW(find, &found));
    FindClose(find);
    return log;
  }

  // Glitch reports (dxup_frame_dump.txt next to the DLLs): a triangle that goes
  // black for one frame is seen as a flicker, the frame is saved and the log
  // lists the calls. check false: only the frames. Returns 0 or the failed check.
  int glitchChild(Runtime& runtime, const std::wstring& dir, bool check = true) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(320, 180);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = 320;
    pp.BackBufferHeight = 180;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 2;
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetRenderState(D3DRS_ZENABLE, FALSE);
    device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
    struct V { float x, y, z, rhw; DWORD color; };
    for (int frame = 1; frame <= 40; frame++) {
      const DWORD color = frame == 20 ? 0xff000000u : 0xffffffffu;
      const V triangle[3] = {
        { 0.0f, 0.0f, 0.5f, 1.0f, color }, { 160.0f, 0.0f, 0.5f, 1.0f, color }, { 0.0f, 180.0f, 0.5f, 1.0f, color },
      };
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff808080u, 1.0f, 0);
      device->BeginScene();
      // As many calls as a game frame has at least (fewer count as video).
      for (int draw = 0; draw < 12; draw++)
        device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(V));
      device->EndScene();
      if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        return 3;
      Sleep(5);
    }
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    if (!check)
      return 0;
    if (GetFileAttributesW((dir + L"dxup_glitch_20.bmp").c_str()) == INVALID_FILE_ATTRIBUTES
     || GetFileAttributesW((dir + L"dxup_glitch_20_before.bmp").c_str()) == INVALID_FILE_ATTRIBUTES)
      return 4;
    const std::string log = readLogs(dir);
    if (log.find("glitch 1: present 20, 1 frame") == std::string::npos)
      return 5;
    return log.find("glitch 1: the frame before (present 19) has 14 calls") == std::string::npos ? 6 : 0;
  }

  // What reaches the window at Present: a client area of 320x240, a back
  // buffer of the size given, red on the left and blue on the right. Taken
  // from the compositor. dumpWidth: the width of DXUP's picture before it is
  // scaled (needs dxup_frame_dump.txt). Returns 0 or the failed check.
  // dxgi.maxFrameRate = 50: how far apart Present returns (with either limiter
  // the application is held to the rate, a frame at most ahead).
  int frameLimiterChild(Runtime& runtime) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(320, 240);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = 320;
    pp.BackBufferHeight = 240;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 20;
    LARGE_INTEGER frequency, first = {}, last = {};
    QueryPerformanceFrequency(&frequency);
    for (int frame = 0; frame < 70; frame++) {
      device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
      if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        return 21;
      if (frame == 10)
        QueryPerformanceCounter(&first);
      QueryPerformanceCounter(&last);
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&message);
    }
    const double ms = double(last.QuadPart - first.QuadPart) * 1000.0 / double(frequency.QuadPart) / 59.0;
    std::printf("  Present every %.2f ms\n", ms);
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    return ms > 19.0 && ms < 21.5 ? 0 : 22;
  }

  int presentChild(Runtime& runtime, const std::wstring& dir, UINT backWidth, UINT backHeight, UINT dumpWidth, bool overlay) {
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(320, 240);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = backWidth;
    pp.BackBufferHeight = backHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 20;
    for (int frame = 0; frame < 70; frame++) {
      const D3DRECT left = { 0, 0, LONG(backWidth / 2), LONG(backHeight) };
      const D3DRECT right = { LONG(backWidth / 2), 0, LONG(backWidth), LONG(backHeight) };
      device->Clear(1, &left, D3DCLEAR_TARGET, 0xffff0000u, 1.0f, 0);
      device->Clear(1, &right, D3DCLEAR_TARGET, 0xff0000ffu, 1.0f, 0);
      if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        return 21;
      Sleep(3);
      MSG message;
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        DispatchMessageW(&message);
    }
    Sleep(200);
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = 320;
    info.bmiHeader.biHeight = -240;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC screen = GetDC(nullptr);
    HDC memory = CreateCompatibleDC(screen);
    HBITMAP bitmap = CreateDIBSection(screen, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(memory, bitmap);
    // PW_CLIENTONLY | PW_RENDERFULLCONTENT
    const bool taken = PrintWindow(window, memory, 3) != FALSE;
    GdiFlush();
    int result = 0;
    // By share of pixels of that hue: the driver's own overlay may lie over
    // the small window, darker and with text (Radeon's metrics do).
    const auto* pixels = static_cast<const DWORD*>(bits);
    auto share = [&](int left, int top, int right, int bottom, int channel) {
      int matching = 0;
      for (int y = top; y < bottom; y++)
        for (int x = left; x < right; x++) {
          const DWORD color = pixels[y * 320 + x];
          const int values[3] = { int((color >> 16) & 255), int((color >> 8) & 255), int(color & 255) };
          matching += values[channel] > 60 && values[channel] > 2 * values[(channel + 1) % 3] && values[channel] > 2 * values[(channel + 2) % 3];
        }
      return matching;
    };
    const int reds = taken ? share(10, 40, 150, 200, 0) : 0, blues = taken ? share(170, 40, 310, 200, 2) : 0;
    // Its green digits at the top right corner of the window's buffer.
    const int digits = taken ? share(190, 8, 312, 32, 1) : 0;
    const int enough = 140 * 160 * 6 / 10;
    if (!taken)
      result = 22;
    else if (reds < enough)
      result = 23;
    else if (blues < enough)
      result = 24;
    else if (overlay ? digits < 20 : digits > 0)
      result = 25;
    if (result && taken) {
      std::printf("window: %d of %d red on the left, %d blue on the right, %d digit pixels\n", reds, 140 * 160, blues, digits);
      // To look at.
      if (FILE* file = _wfopen((dir + L"present_capture.bmp").c_str(), L"wb")) {
        BITMAPFILEHEADER header = {};
        header.bfType = 0x4d42;
        header.bfOffBits = sizeof(header) + sizeof(info.bmiHeader);
        header.bfSize = header.bfOffBits + 320 * 240 * 4;
        std::fwrite(&header, sizeof(header), 1, file);
        std::fwrite(&info.bmiHeader, sizeof(info.bmiHeader), 1, file);
        std::fwrite(bits, 4, 320 * 240, file);
        std::fclose(file);
      }
    }
    SelectObject(memory, old);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(nullptr, screen);
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    if (!result && dumpWidth) {
      LONG width = 0;
      if (FILE* file = _wfopen((dir + L"dxup_frame_60.bmp").c_str(), L"rb")) {
        std::fseek(file, 18, SEEK_SET);
        if (std::fread(&width, sizeof(width), 1, file) != 1)
          width = 0;
        std::fclose(file);
      }
      if (UINT(width) != dumpWidth) {
        std::printf("dumped width %ld, expected %u\n", width, dumpWidth);
        result = 26;
      }
    }
    return result;
  }

  // A 4x4 matrix inverted (Gauss-Jordan in doubles); false when singular.
  bool invertMatrix(const float* m, float* out) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 8; c++)
        a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    for (int col = 0; col < 4; col++) {
      int pivot = col;
      for (int r = col + 1; r < 4; r++)
        if (std::fabs(a[r][col]) > std::fabs(a[pivot][col]))
          pivot = r;
      if (std::fabs(a[pivot][col]) < 1e-12)
        return false;
      for (int c = 0; c < 8; c++)
        std::swap(a[col][c], a[pivot][c]);
      const double inv = 1.0 / a[col][col];
      for (int c = 0; c < 8; c++)
        a[col][c] *= inv;
      for (int r = 0; r < 4; r++) {
        if (r == col)
          continue;
        const double f = a[r][col];
        for (int c = 0; c < 8; c++)
          a[r][c] -= f * a[col][c];
      }
    }
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 4; c++)
        out[r * 4 + c] = float(a[r][c + 4]);
    return true;
  }

  // Motion vectors of moving objects on Direct3D 9 (DXUP's own upscaler,
  // d3d11.upscalerInject): a camera turning in place over a floor with
  // pillars and a weapon fixed to the camera, from static vertex buffers
  // (constants in DXUP's ring, as in games). The 40th upscaled frame's
  // motion (dxup_upscaler_dump.bin) against the real one: the scene's from
  // the camera, none for the weapon. Returns 0 or the failed check.
  // With a path in `picture` the camera comes to rest instead, a sky is drawn
  // in four scissored tiles, and the scene's picture after 260 frames is
  // written there (256 x 256, X8R8G8B8).
  int upscalerMotionChild(Runtime& runtime, const std::wstring& dir, bool userPointers, const char* picture = nullptr) {
    const std::wstring marker = dir + L"dxup_upscaler_dump.txt", dumpPath = dir + L"dxup_upscaler_dump.bin";
    const std::wstring profile = dir + L"dxup_upscaler_inject.txt";
    DeleteFileW(dumpPath.c_str());
    DeleteFileW(profile.c_str());
    DeleteFileW((dir + L"dxup_upscaler.txt").c_str());
    if (FILE* file = picture ? nullptr : _wfopen(marker.c_str(), L"w")) {
      std::fputs("120\n", file);
      std::fclose(file);
    }
    struct Cleanup {
      std::wstring a, b;
      ~Cleanup() { DeleteFileW(a.c_str()); DeleteFileW(b.c_str()); }
    } cleanup{ marker, profile };
    const UINT size = 256;
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(size, size);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = size;
    pp.BackBufferHeight = size;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 30;
    const auto vsCode = compile("row_major float4x4 viewProj : register(c8);\n"
      "struct Out { float4 position : POSITION; float3 world : TEXCOORD0; };\n"
      "Out main(float3 world : POSITION) { Out o; o.world = world; o.position = mul(float4(world, 1.0f), viewProj); return o; }\n", "vs_3_0");
    const auto psCode = compile("float4 main(float3 world : TEXCOORD0) : COLOR {\n"
      "  float a = 0.5f + 0.5f * sin(world.x * 0.9f + world.y * 0.7f) * sin(world.z * 1.1f);\n"
      "  float b = 0.5f + 0.5f * sin(world.x * 0.37f + world.z * 0.61f + world.y * 0.9f);\n"
      "  return float4(a, b, 1.0f - a * 0.5f, 1.0f);\n}\n", "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DTexture9* scene = nullptr;
    IDirect3DSurface9 *sceneSurface = nullptr, *depth = nullptr, *back = nullptr;
    IDirect3DVertexBuffer9 *worldBuffer = nullptr, *weaponBuffer = nullptr;
    struct Position { float x, y, z; };
    std::vector<Position> world;
    const float floorCorners[6][2] = { { -25, -25 }, { -25, 25 }, { 25, 25 }, { -25, -25 }, { 25, 25 }, { 25, -25 } };
    for (const auto& corner : floorCorners)
      world.push_back({ corner[0], 0.0f, corner[1] });
    const Position cube[8] = { { -1, 0, -1 }, { 1, 0, -1 }, { 1, 0, 1 }, { -1, 0, 1 }, { -1, 6, -1 }, { 1, 6, -1 }, { 1, 6, 1 }, { -1, 6, 1 } };
    const int faces[24] = { 0, 1, 5, 4,  1, 2, 6, 5,  2, 3, 7, 6,  3, 0, 4, 7,  4, 5, 6, 7,  1, 0, 3, 2 };
    const int quad[6] = { 0, 1, 2, 0, 2, 3 };
    for (int pillar = 1; pillar <= 8; pillar++) {
      const float angle = float(pillar) * 0.785f, radius = 6.0f + float(pillar % 3) * 3.0f;
      for (int i = 0; i < 36; i++) {
        const Position& corner = cube[faces[(i / 6) * 4 + quad[i % 6]]];
        world.push_back({ std::sin(angle) * radius + corner.x, corner.y, std::cos(angle) * radius + corner.z });
      }
    }
    // The weapon in view space (x right, y up, at z = 2).
    const float weaponRect[4] = { 0.25f, -0.95f, 0.85f, -0.35f };
    const Position weapon[6] = { { weaponRect[0], weaponRect[1], 2.0f }, { weaponRect[0], weaponRect[3], 2.0f },
                                 { weaponRect[2], weaponRect[3], 2.0f }, { weaponRect[0], weaponRect[1], 2.0f },
                                 { weaponRect[2], weaponRect[3], 2.0f }, { weaponRect[2], weaponRect[1], 2.0f } };
    void* data = nullptr;
    if (vsCode.empty() || psCode.empty() || FAILED(device->CreateVertexShader(vsCode.data(), &vs)) || FAILED(device->CreatePixelShader(psCode.data(), &ps))
     || FAILED(device->CreateTexture(size, size, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &scene, nullptr))
     || FAILED(scene->GetSurfaceLevel(0, &sceneSurface))
     || FAILED(device->CreateDepthStencilSurface(size, size, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &depth, nullptr))
     || FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
     || FAILED(device->CreateVertexBuffer(UINT(world.size() * sizeof(Position)), D3DUSAGE_WRITEONLY, D3DFVF_XYZ, D3DPOOL_MANAGED, &worldBuffer, nullptr))
     || FAILED(device->CreateVertexBuffer(UINT(sizeof(weapon)), D3DUSAGE_WRITEONLY, D3DFVF_XYZ, D3DPOOL_MANAGED, &weaponBuffer, nullptr)))
      return 31;
    if (FAILED(worldBuffer->Lock(0, 0, &data, 0)))
      return 31;
    std::memcpy(data, world.data(), world.size() * sizeof(Position));
    worldBuffer->Unlock();
    if (FAILED(weaponBuffer->Lock(0, 0, &data, 0)))
      return 31;
    std::memcpy(data, weapon, sizeof(weapon));
    weaponBuffer->Unlock();
    auto multiply = [](const float* a, const float* b, float* out) {
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
          out[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    };
    const float nearPlane = 0.5f, farPlane = 200.0f, focal = 1.0f / std::tan(0.6f);
    const float proj[16] = { focal, 0, 0, 0, 0, focal, 0, 0, 0, 0, farPlane / (farPlane - nearPlane), 1,
                             0, 0, -nearPlane * farPlane / (farPlane - nearPlane), 0 };
    constexpr float kTurn = 0.02f;
    auto viewProjAt = [&](float frame, float* viewProj) {
      const float yaw = kTurn * frame, pitch = 0.45f;
      const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
      const float right[3] = { cy, 0.0f, -sy };
      const float forward[3] = { sy * cp, -sp, cy * cp };
      const float up[3] = { forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
                            forward[0] * right[1] - forward[1] * right[0] };
      const float eye[3] = { 0.0f, 3.0f, 0.0f };
      auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
      const float view[16] = { right[0], up[0], forward[0], 0, right[1], up[1], forward[1], 0,
                               right[2], up[2], forward[2], 0, -dot3(eye, right), -dot3(eye, up), -dot3(eye, forward), 1 };
      multiply(view, proj, viewProj);
    };
    struct Screen { float x, y, z, rhw, u, v; };
    const float extent = float(size) - 0.5f;
    const Screen fullscreen[4] = { { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { extent, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
                                   { -0.5f, extent, 0.5f, 1.0f, 0.0f, 1.0f }, { extent, extent, 0.5f, 1.0f, 1.0f, 1.0f } };
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    // The pre-transformed quad: 1.5 pixels a frame to the right, back every 40.
    auto movingLeft = [](uint32_t frame) { return 30.0f + 1.5f * float(frame % 40); };
    // (48 frames more, cleared to red: what the scene leaves out at the
    // picture's edges would show it.)
    bool dumped = false;
    uint32_t after = 0;
    double edges[4] = {}, beside = 0.0;
    IDirect3DSurface9* read = nullptr;
    if (FAILED(device->CreateOffscreenPlainSurface(size, size, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &read, nullptr)))
      return 31;
    for (uint32_t frame = 0; frame < (picture ? 260u : 900u) && after < 48; frame++) {
      after += dumped;
      float viewProj[16];
      viewProjAt(float(picture ? (std::min)(frame, 80u) : frame), viewProj);
      device->SetRenderTarget(0, sceneSurface);
      device->SetDepthStencilSurface(depth);
      device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, dumped || picture ? 0xffff0000u : 0xff334d80u, 1.0f, 0);
      device->BeginScene();
      device->SetRenderState(D3DRS_ZENABLE, TRUE);
      device->SetVertexShader(vs);
      device->SetPixelShader(ps);
      device->SetTexture(0, nullptr);
      device->SetFVF(D3DFVF_XYZ);
      device->SetVertexShaderConstantF(8, viewProj, 4);
      device->SetStreamSource(0, worldBuffer, 0, sizeof(Position));
      for (int i = 0; i < 12; i++) {
        if (userPointers)
          device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(world.size() / 3), world.data(), sizeof(Position));
        else
          device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, UINT(world.size() / 3));
      }
      device->SetVertexShaderConstantF(8, proj, 4);
      device->SetStreamSource(0, weaponBuffer, 0, sizeof(Position));
      if (userPointers)
        device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 2, weapon, sizeof(Position));
      else
        device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 2);
      if (userPointers) {
        // A pre-transformed quad (screen positions the CPU moves) in front,
        // and the frame's number in the depth of the top left 8 x 8 pixels.
        struct Colored { float x, y, z, rhw; DWORD color; };
        const float left = movingLeft(frame), top = 150.0f;
        const Colored moving[4] = { { left, top, 0.2f, 1.0f, 0xffe0c040u }, { left + 40.0f, top, 0.2f, 1.0f, 0xffe0c040u },
                                    { left, top + 40.0f, 0.2f, 1.0f, 0xffe0c040u }, { left + 40.0f, top + 40.0f, 0.2f, 1.0f, 0xffe0c040u } };
        const float mz = 0.001f + float(frame) / 1000.0f;
        const Colored marker[4] = { { -0.5f, -0.5f, mz, 1.0f, 0xff000000u }, { 7.5f, -0.5f, mz, 1.0f, 0xff000000u },
                                    { -0.5f, 7.5f, mz, 1.0f, 0xff000000u }, { 7.5f, 7.5f, mz, 1.0f, 0xff000000u } };
        device->SetVertexShader(nullptr);
        device->SetPixelShader(nullptr);
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, moving, sizeof(Colored));
        device->SetRenderState(D3DRS_ZFUNC, D3DCMP_ALWAYS);
        device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, marker, sizeof(Colored));
        device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
      }
      if (picture) {
        // The sky behind it all, in tiles that meet at odd pixels (a seam
        // shows red).
        struct Colored { float x, y, z, rhw; DWORD color; };
        const Colored sky[4] = { { -0.5f, -0.5f, 1.0f, 1.0f, 0xff3060a0u }, { extent, -0.5f, 1.0f, 1.0f, 0xff3060a0u },
                                 { -0.5f, extent, 1.0f, 1.0f, 0xff80b0e0u }, { extent, extent, 1.0f, 1.0f, 0xff80b0e0u } };
        device->SetVertexShader(nullptr);
        device->SetPixelShader(nullptr);
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
        for (int tile = 0; tile < 4; tile++) {
          const LONG tx[3] = { 0, 105, LONG(size) }, ty[3] = { 0, 35, LONG(size) };
          const RECT rect = { tx[tile & 1], ty[tile >> 1], tx[(tile & 1) + 1], ty[(tile >> 1) + 1] };
          device->SetScissorRect(&rect);
          device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, sky, sizeof(Colored));
        }
        device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
      }
      // The interface: the scene onto the back buffer.
      device->SetRenderTarget(0, back);
      device->SetDepthStencilSurface(nullptr);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetVertexShader(nullptr);
      device->SetPixelShader(nullptr);
      device->SetTexture(0, scene);
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
      device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, fullscreen, sizeof(Screen));
      device->EndScene();
      if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        return 32;
      if (picture) {
        D3DLOCKED_RECT locked = {};
        if (frame + 1 < 260)
          continue;
        FILE* file = std::fopen(picture, "wb");
        if (!file || FAILED(device->GetRenderTargetData(sceneSurface, read)) || FAILED(read->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
          return 42;
        for (UINT y = 0; y < size; y++)
          std::fwrite(static_cast<const uint8_t*>(locked.pBits) + size_t(y) * locked.Pitch, 4, size, file);
        std::fclose(file);
        read->UnlockRect();
        continue;
      }
      if ((frame & 15) == 0)
        dumped = GetFileAttributesW(dumpPath.c_str()) != INVALID_FILE_ATTRIBUTES;
      // The outermost columns and rows against the ones beside them, at every
      // jitter. (A camera that turns brings no history there.)
      if (after > 40) {
        D3DLOCKED_RECT locked = {};
        if (FAILED(device->GetRenderTargetData(sceneSurface, read)) || FAILED(read->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
          return 41;
        const auto difference = [&](UINT x0, UINT y0, UINT x1, UINT y1) {
          const uint8_t* a = static_cast<const uint8_t*>(locked.pBits) + size_t(y0) * locked.Pitch + x0 * 4;
          const uint8_t* b = static_cast<const uint8_t*>(locked.pBits) + size_t(y1) * locked.Pitch + x1 * 4;
          return (std::abs(a[0] - b[0]) + std::abs(a[1] - b[1]) + std::abs(a[2] - b[2])) / 3.0 / (size / 2) / 8.0;
        };
        // (The floor fills the lower half; the first row is the sky's, but
        // for pillars.)
        for (UINT i = size / 2; i < size; i++) {
          const UINT x = i - size / 4;
          edges[0] += difference(0, i, 1, i);
          edges[1] += difference(size - 1, i, size - 2, i);
          edges[2] += difference(x, 0, x, 1);
          edges[3] += difference(x, size - 1, x, size - 2);
          beside += (difference(1, i, 2, i) + difference(size - 2, i, size - 3, i) + difference(x, size - 2, x, size - 3)) / 3.0;
        }
        read->UnlockRect();
      }
    }
    if (picture) {
      for (IUnknown* object : std::initializer_list<IUnknown*>{ read, worldBuffer, weaponBuffer, back, depth, sceneSurface, scene, ps, vs, device, d3d })
        object->Release();
      DestroyWindow(window);
      return 0;
    }
    std::printf("upscaler edges: first column %.1f, last column %.1f, first row %.1f, last row %.1f from the next, others %.1f\n",
      edges[0], edges[1], edges[2], edges[3], beside);
    const bool edgesWhole = beside > 0.0 && (std::max)({ edges[0], edges[1], edges[2], edges[3] }) < 2.0 * beside + 1.5;
    read->Release();
    worldBuffer->Release();
    weaponBuffer->Release();
    back->Release();
    depth->Release();
    sceneSurface->Release();
    scene->Release();
    ps->Release();
    vs->Release();
    device->Release();
    d3d->Release();
    DestroyWindow(window);
    Sleep(200);
    FILE* file = _wfopen(dumpPath.c_str(), L"rb");
    if (!file) {
      std::printf("upscaler motion: no dxup_upscaler_dump.bin (DXUP did not upscale)\n");
      return 33;
    }
    uint32_t header[4] = {};
    uint64_t dumpFrame = 0;
    float jitter[2] = {};
    std::vector<uint16_t> motion;
    std::vector<float> depthValues;
    bool readOk = std::fread(header, sizeof(header), 1, file) == 1 && std::fread(&dumpFrame, sizeof(dumpFrame), 1, file) == 1
      && std::fread(jitter, sizeof(jitter), 1, file) == 1 && header[0] == 0x44555844u && header[1] == 2u
      && header[2] == size && header[3] == size;
    if (readOk) {
      motion.resize(size_t(size) * size * 2);
      depthValues.resize(size_t(size) * size);
      readOk = std::fread(motion.data(), 2, motion.size(), file) == motion.size()
            && std::fread(depthValues.data(), 4, depthValues.size(), file) == depthValues.size();
    }
    std::fclose(file);
    DeleteFileW(dumpPath.c_str());
    if (!readOk)
      return 34;
    auto halfToFloat = [](uint16_t h) {
      const uint32_t exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
      const float value = exponent ? std::ldexp(float(mantissa + 1024), int(exponent) - 25) : std::ldexp(float(mantissa), -24);
      return (h & 0x8000) ? -value : value;
    };
    float current[16], previous[16], inverse[16];
    viewProjAt(100.0f, current);
    viewProjAt(99.0f, previous);
    if (!invertMatrix(current, inverse))
      return 35;
    const float weaponLeft = (weaponRect[0] * focal / 2.0f * 0.5f + 0.5f) * size + 2.0f;
    const float weaponRight = (weaponRect[2] * focal / 2.0f * 0.5f + 0.5f) * size - 2.0f;
    const float weaponTop = (0.5f - weaponRect[3] * focal / 2.0f * 0.5f) * size + 2.0f;
    const float weaponBottom = (0.5f - weaponRect[1] * focal / 2.0f * 0.5f) * size - 2.0f;
    double sceneError = 0.0, weaponError = 0.0, sceneMotion = 0.0, movingError = 0.0;
    uint32_t sceneCount = 0, weaponCount = 0, movingCount = 0;
    // The frame the dump shows (the marker's depth) and where the quad was.
    const uint32_t shownFrame = uint32_t((depthValues[size_t(2) * size + 2] - 0.001f) * 1000.0f + 0.5f);
    const float movingNow = movingLeft(shownFrame), movingMotion = movingLeft(shownFrame - 1) - movingNow;
    for (uint32_t y = 2; y + 2 < size; y++) {
      for (uint32_t x = 2; x + 2 < size; x++) {
        const size_t i = size_t(y) * size + x;
        const float mx = halfToFloat(motion[i * 2]), my = halfToFloat(motion[i * 2 + 1]);
        const float px = float(x) + 0.5f, py = float(y) + 0.5f;
        const bool inWeapon = px >= weaponLeft && px <= weaponRight && py >= weaponTop && py <= weaponBottom;
        const bool nearWeapon = px >= weaponLeft - 6.0f && px <= weaponRight + 6.0f && py >= weaponTop - 6.0f && py <= weaponBottom + 6.0f;
        if (inWeapon) {
          weaponError += std::sqrt(double(mx) * mx + double(my) * my);
          weaponCount++;
          continue;
        }
        if (nearWeapon)
          continue;
        if (userPointers) {
          if (x < 12 && y < 12)
            continue;
          // The quad's pixels (pre-transformed: D3D9 pixel centres at whole
          // coordinates, so it covers left + 0.5 to left + 40.5), jitter off.
          const float qx = px - jitter[0], qy = py - jitter[1];
          const float qLeft = movingNow + 0.5f, qTop = 150.5f;
          if (qx >= qLeft - 4.0f && qx <= qLeft + 44.0f && qy >= qTop - 4.0f && qy <= qTop + 44.0f) {
            if (qx >= qLeft + 2.0f && qx <= qLeft + 38.0f && qy >= qTop + 2.0f && qy <= qTop + 38.0f) {
              movingError += std::sqrt(double(mx - movingMotion) * (mx - movingMotion) + double(my) * my);
              movingCount++;
            }
            continue;
          }
        }
        const float ndc[4] = { px / size * 2.0f - 1.0f, 1.0f - py / size * 2.0f, depthValues[i], 1.0f };
        float point[4] = {}, before[4] = {};
        for (int c = 0; c < 4; c++)
          for (int r = 0; r < 4; r++)
            point[c] += ndc[r] * inverse[r * 4 + c];
        for (int c = 0; c < 4; c++)
          for (int r = 0; r < 4; r++)
            before[c] += point[r] * previous[r * 4 + c];
        if (before[3] <= 1e-6f)
          continue;
        const float bx = (before[0] / before[3] * 0.5f + 0.5f) * size;
        const float by = (0.5f - before[1] / before[3] * 0.5f) * size;
        const float ex = bx - px, ey = by - py;
        sceneError += std::sqrt(double(mx - ex) * (mx - ex) + double(my - ey) * (my - ey));
        sceneMotion += std::sqrt(double(ex) * ex + double(ey) * ey);
        sceneCount++;
      }
    }
    if (!sceneCount || !weaponCount || (userPointers && !movingCount))
      return 36;
    sceneError /= sceneCount;
    weaponError /= weaponCount;
    sceneMotion /= sceneCount;
    if (userPointers) {
      movingError /= movingCount;
      std::printf("upscaler motion: frame %u, pre-transformed quad moving %.2f px, %.3f px error\n", shownFrame, movingMotion,
        movingError);
      if (movingError > 0.1)
        return 39;
    }
    std::printf("upscaler motion: frame %llu, scene %.3f px error (motion %.2f px), camera-fixed object %.3f px error\n",
      static_cast<unsigned long long>(dumpFrame), sceneError, sceneMotion, weaponError);
    if (sceneError > 0.1 || sceneMotion < 1.0)
      return 37;
    if (weaponError > 0.1)
      return 38;
    return edgesWhole ? 0 : 40;
  }

  // d3d11.upscalerInject on Direct3D 9: a turning camera over a floor with
  // pillars (View, Proj and ViewProj in c0-c11), then an interface pass onto
  // the back buffer. DXUP finds ViewProj by reprojection and keeps it; while
  // the camera stands still it upscales without motion, and jittered frames
  // differ (with the upscalers next to the DLLs). Returns 0 or the failed check.
  int upscalerInjectChild(Runtime& runtime, const std::wstring& dir) {
    const std::wstring profile = dir + L"dxup_upscaler_inject.txt";
    DeleteFileW(profile.c_str());
    DeleteFileW((dir + L"dxup_upscaler.txt").c_str());
    const UINT size = 128;
    IDirect3D9* d3d = runtime.create(D3D_SDK_VERSION);
    HWND window = createWindow(size, size);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = size;
    pp.BackBufferHeight = size;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (!d3d || FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device)))
      return 30;
    const auto vsCode = compile("row_major float4x4 view : register(c0); row_major float4x4 proj : register(c4);\n"
      "row_major float4x4 viewProj : register(c8);\n"
      "struct Out { float4 position : POSITION; float3 world : TEXCOORD0; };\n"
      "Out main(float3 world : POSITION) { Out o; o.world = world; o.position = mul(float4(world, 1.0f), viewProj); return o; }\n", "vs_3_0");
    const auto psCode = compile("float4 main(float3 world : TEXCOORD0) : COLOR {\n"
      "  float a = 0.5f + 0.5f * sin(world.x * 0.9f + world.y * 0.7f) * sin(world.z * 1.1f);\n"
      "  float b = 0.5f + 0.5f * sin(world.x * 0.37f + world.z * 0.61f + world.y * 0.9f);\n"
      "  return float4(a, b, 1.0f - a * 0.5f, 1.0f);\n}\n", "ps_3_0");
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DTexture9* scene = nullptr;
    IDirect3DSurface9 *sceneSurface = nullptr, *depth = nullptr, *back = nullptr, *reads[2] = {};
    if (vsCode.empty() || psCode.empty() || FAILED(device->CreateVertexShader(vsCode.data(), &vs)) || FAILED(device->CreatePixelShader(psCode.data(), &ps))
     || FAILED(device->CreateTexture(size, size, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &scene, nullptr))
     || FAILED(scene->GetSurfaceLevel(0, &sceneSurface))
     || FAILED(device->CreateDepthStencilSurface(size, size, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &depth, nullptr))
     || FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back))
     || FAILED(device->CreateOffscreenPlainSurface(size, size, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &reads[0], nullptr))
     || FAILED(device->CreateOffscreenPlainSurface(size, size, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &reads[1], nullptr)))
      return 31;
    // The floor and pillars around the camera (only the real camera matrix
    // fits every surface).
    struct Position { float x, y, z; };
    std::vector<Position> world;
    const float floorCorners[6][2] = { { -25, -25 }, { -25, 25 }, { 25, 25 }, { -25, -25 }, { 25, 25 }, { 25, -25 } };
    for (const auto& corner : floorCorners)
      world.push_back({ corner[0], 0.0f, corner[1] });
    const Position cube[8] = { { -1, 0, -1 }, { 1, 0, -1 }, { 1, 0, 1 }, { -1, 0, 1 }, { -1, 6, -1 }, { 1, 6, -1 }, { 1, 6, 1 }, { -1, 6, 1 } };
    const int faces[24] = { 0, 1, 5, 4,  1, 2, 6, 5,  2, 3, 7, 6,  3, 0, 4, 7,  4, 5, 6, 7,  1, 0, 3, 2 };
    const int quad[6] = { 0, 1, 2, 0, 2, 3 };
    for (int pillar = 1; pillar <= 8; pillar++) {
      const float angle = float(pillar) * 0.785f, radius = 6.0f + float(pillar % 3) * 3.0f;
      for (int i = 0; i < 36; i++) {
        const Position& corner = cube[faces[(i / 6) * 4 + quad[i % 6]]];
        world.push_back({ std::sin(angle) * radius + corner.x, corner.y, std::cos(angle) * radius + corner.z });
      }
    }
    auto multiply = [](const float* a, const float* b, float* out) {
      for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++)
          out[r * 4 + c] = a[r * 4] * b[c] + a[r * 4 + 1] * b[4 + c] + a[r * 4 + 2] * b[8 + c] + a[r * 4 + 3] * b[12 + c];
    };
    const float nearPlane = 0.5f, farPlane = 200.0f, focal = 1.0f / std::tan(0.6f);
    const float proj[16] = { focal, 0, 0, 0, 0, focal, 0, 0, 0, 0, farPlane / (farPlane - nearPlane), 1,
                             0, 0, -nearPlane * farPlane / (farPlane - nearPlane), 0 };
    struct Screen { float x, y, z, rhw, u, v; };
    const float extent = float(size) - 0.5f;
    const Screen fullscreen[4] = { { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { extent, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f },
                                   { -0.5f, extent, 0.5f, 1.0f, 0.0f, 1.0f }, { extent, extent, 0.5f, 1.0f, 1.0f, 1.0f } };
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    constexpr uint32_t kStill = 150;
    uint32_t foundAt = 0;
    for (uint32_t step = 0; step < 480 + kStill; step++) {
      const uint32_t frame = step > kStill ? step - kStill : 0;
      const float yaw = 0.025f * float(frame), pitch = 0.5f;
      const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
      const float right[3] = { cy, 0.0f, -sy };
      const float forward[3] = { sy * cp, -sp, cy * cp };
      const float up[3] = { forward[1] * right[2] - forward[2] * right[1], forward[2] * right[0] - forward[0] * right[2],
                            forward[0] * right[1] - forward[1] * right[0] };
      const float eye[3] = { 2.0f * std::sin(0.02f * float(frame)), 3.0f, 2.0f * std::cos(0.02f * float(frame)) };
      auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
      const float view[16] = { right[0], up[0], forward[0], 0, right[1], up[1], forward[1], 0,
                               right[2], up[2], forward[2], 0, -dot3(eye, right), -dot3(eye, up), -dot3(eye, forward), 1 };
      float viewProj[16];
      multiply(view, proj, viewProj);
      device->SetRenderTarget(0, sceneSurface);
      device->SetDepthStencilSurface(depth);
      device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff334d80u, 1.0f, 0);
      device->BeginScene();
      device->SetRenderState(D3DRS_ZENABLE, TRUE);
      device->SetVertexShader(vs);
      device->SetPixelShader(ps);
      device->SetVertexShaderConstantF(0, view, 4);
      device->SetVertexShaderConstantF(4, proj, 4);
      device->SetVertexShaderConstantF(8, viewProj, 4);
      device->SetTexture(0, nullptr);
      device->SetFVF(D3DFVF_XYZ);
      // In a few draws, as a scene has many.
      for (int i = 0; i < 12; i++)
        device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, UINT(world.size() / 3), world.data(), sizeof(Position));
      // The interface: the scene onto the back buffer.
      device->SetRenderTarget(0, back);
      device->SetDepthStencilSurface(nullptr);
      device->SetRenderState(D3DRS_ZENABLE, FALSE);
      device->SetVertexShader(nullptr);
      device->SetPixelShader(nullptr);
      device->SetTexture(0, scene);
      device->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
      device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, fullscreen, sizeof(Screen));
      device->EndScene();
      if (step == 120 || step == 121)
        device->GetRenderTargetData(back, reads[step - 120]);
      if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)))
        return 32;
      // (The camera entry in DXUP's dxup_upscaler.txt.)
      bool cameraSaved = false;
      if (!foundAt) {
        if (FILE* cache = _wfopen((dir + L"dxup_upscaler.txt").c_str(), L"r")) {
          char line[256];
          unsigned a = 0, b = 0, c = 0;
          while (!cameraSaved && std::fgets(line, sizeof(line), cache))
            cameraSaved = std::sscanf(line, "camera %u %u %u", &a, &b, &c) == 3;
          std::fclose(cache);
        }
      }
      if (!foundAt && cameraSaved)
        foundAt = step;
    }
    uint32_t stillChanges = 0;
    D3DLOCKED_RECT first = {}, second = {};
    if (SUCCEEDED(reads[0]->LockRect(&first, nullptr, D3DLOCK_READONLY))) {
      if (SUCCEEDED(reads[1]->LockRect(&second, nullptr, D3DLOCK_READONLY))) {
        for (UINT y = 0; y < size; y++) {
          const auto* a = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(first.pBits) + y * first.Pitch);
          const auto* b = reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(second.pBits) + y * second.Pitch);
          for (UINT x = 0; x < size; x++)
            stillChanges += a[x] != b[x] ? 1u : 0u;
        }
        reads[1]->UnlockRect();
      }
      reads[0]->UnlockRect();
    }
    for (IUnknown* object : std::initializer_list<IUnknown*>{ reads[1], reads[0], back, depth, sceneSurface, scene, ps, vs, device, d3d })
      object->Release();
    DestroyWindow(window);
    // What DXUP learnt: the camera entry of dxup_upscaler.txt.
    FILE* file = _wfopen((dir + L"dxup_upscaler.txt").c_str(), L"r");
    if (!file)
      return 40;
    unsigned slot = 99, offset = 99, layout = 99;
    int read = 0;
    char line[256];
    while (read != 3 && std::fgets(line, sizeof(line), file))
      read = std::sscanf(line, "camera %u %u %u", &slot, &offset, &layout);
    std::fclose(file);
    DeleteFileW(profile.c_str());
    DeleteFileW((dir + L"dxup_upscaler.txt").c_str());
    std::printf("upscaler inject: camera cb%u+%u layout %u, found %u frames after it moved; %u pixels changed while "
      "it stood still\n", slot, offset, layout, foundAt > kStill ? foundAt - kStill : 0, stillChanges);
    if (read != 3 || offset != 128 || layout != 0)
      return 41;
    if (foundAt <= kStill || foundAt > kStill + 240)
      return 42;
    if (!stillChanges && sizeof(void*) == 8 && GetFileAttributesW((dir + L"dxup_upscalers").c_str()) != INVALID_FILE_ATTRIBUTES)
      return 43;
    return 0;
  }

  int runSelf(const char* arguments, DWORD timeout = 60000, const wchar_t* other = nullptr) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (other)
      wcscpy_s(exe, other);
    std::wstring command = L"\"" + std::wstring(exe) + L"\" ";
    for (const char* c = arguments; *c; c++)
      command += wchar_t(*c);
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
      return -1;
    WaitForSingleObject(pi.hProcess, timeout);
    DWORD code = DWORD(-1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
  }

}

// Anisotropic filtering the display driver forces on Direct3D 9 and 11 (AMD's
// UMD AnisoDegree, set in its control panel), 0 when none: it applies to
// Windows' runtime, not to Direct3D 12 underneath DXUP.
static int driverAnisotropy() {
  const wchar_t* const kClass = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";
  int degree = 0;
  for (int index = 0; index < 16 && !degree; index++) {
    wchar_t key[256];
    swprintf(key, 256, L"%s\\%04d\\UMD", kClass, index);
    wchar_t text[16] = {};
    DWORD size = sizeof(text) - sizeof(wchar_t), type = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"AnisoDegree", RRF_RT_ANY, &type, text, &size) != ERROR_SUCCESS)
      continue;
    if (type == REG_DWORD)
      degree = int(*reinterpret_cast<DWORD*>(text));
    else if (type == REG_SZ || type == REG_BINARY)
      degree = _wtoi(text);
  }
  return degree > 1 ? (std::min)(degree, 16) : 0;
}

// Where a crash happened (modules and offsets), printed before the program
// ends: children of the test run without a debugger.
static LONG WINAPI reportCrash(EXCEPTION_POINTERS* info) {
  static volatile LONG reported = 0;
  if (InterlockedExchange(&reported, 1))
    return EXCEPTION_CONTINUE_SEARCH;
  auto print = [](const char* what, DWORD64 address) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(uintptr_t(address)), &module))
      GetModuleFileNameA(module, path, MAX_PATH);
    const char* name = std::strrchr(path, '\\');
    std::printf("  %s %s+0x%llx\n", what, name ? name + 1 : path,
                static_cast<unsigned long long>(address - (module ? DWORD64(reinterpret_cast<uintptr_t>(module)) : 0)));
  };
  const EXCEPTION_RECORD& record = *info->ExceptionRecord;
  std::printf("CRASH 0x%08lx in thread %lu%s%s", record.ExceptionCode, GetCurrentThreadId(),
              record.NumberParameters >= 2 ? (record.ExceptionInformation[0] ? ", writing " : ", reading ") : "",
              record.NumberParameters >= 2 ? "" : "\n");
  if (record.NumberParameters >= 2)
    std::printf("0x%llx\n", static_cast<unsigned long long>(record.ExceptionInformation[1]));
  if (g_running)
    std::printf("  scene %s (%s)\n", g_running, g_runningOn);
  print("at", DWORD64(reinterpret_cast<uintptr_t>(record.ExceptionAddress)));
#ifdef _M_X64
  CONTEXT context = *info->ContextRecord;
  for (int frame = 0; frame < 32 && context.Rip; frame++) {
    DWORD64 base = 0, established = 0;
    void* handler = nullptr;
    if (PRUNTIME_FUNCTION function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler, &established, nullptr);
    } else {   // A leaf.
      context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp);
      context.Rsp += 8;
    }
    if (context.Rip)
      print("from", context.Rip);
  }
#endif
  return EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char** argv) {
  SetUnhandledExceptionFilter(reportCrash);
  // DXUP_HEADLESS: no window of the tests comes to the front (util_headless.h).
  dxup::headless::installForThisThread();
  setvbuf(stdout, nullptr, _IONBF, 0);
  // Windows' runtime is the reference: DXUP filters as the driver makes it
  // (DXUP_CONFIG, inherited by the children; their dxup.conf stays below it).
  if (!GetEnvironmentVariableA("DXUP_CONFIG", nullptr, 0)) {
    if (const int degree = driverAnisotropy()) {
      char setting[64];
      std::snprintf(setting, sizeof(setting), "d3d11.samplerAnisotropy = %d", degree);
      SetEnvironmentVariableA("DXUP_CONFIG", setting);
      std::printf("note: the display driver forces %dx anisotropic filtering on Windows' Direct3D 9 - DXUP too (DXUP_CONFIG)\n", degree);
    }
  }
  bool dumpImages = false, memory = false;
  const char* filter = nullptr;
  int benchFrames = 0, benchDraws = 0;
  const char* benchShadersPath = nullptr;
  size_t benchShadersLimit = 0;
  bool childLoading = false, childLimiter = false, childDirect = false, childRaisedMsaa = false, childForcedMsaa = false, childSgssaa = false, childGlitch = false, childTrace = false, childInject = false, childMotion = false, childMotionUp = false, identifier = false, childDpi = false, childFloatStrict = false, childDropped = false, childUnlockedRead = false, childWorkerSwitch = false, smallTexturesOnWindows = false;
  int childSmallTextures = 0;
  const char* childPicture = nullptr;
  int childRounds = 1;
  bool childSelfTest = false, dxupOnly = false, childWorker = false, childPresent = false;
  DWORD childException = 0;
  UINT presentBack[2] = {}, presentDump = 0;
  bool presentOverlay = false;
  unsigned variantNonce = 0;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--dump") == 0) dumpImages = true;
    else if (std::strcmp(argv[i], "--trace") == 0) g_trace = true;
    else if (std::strcmp(argv[i], "--memory") == 0) memory = true;
    else if (std::strcmp(argv[i], "--forced-msaa-child") == 0) childForcedMsaa = true;
    else if (std::strcmp(argv[i], "--direct-child") == 0) childDirect = true;
    else if (std::strcmp(argv[i], "--unlocked-read-child") == 0) childUnlockedRead = true;
    else if (std::strcmp(argv[i], "--small-textures") == 0) {
      childSmallTextures = 200;
      if (i + 1 < argc && std::isdigit(static_cast<unsigned char>(argv[i + 1][0]))) childSmallTextures = std::atoi(argv[++i]);
      if (i + 1 < argc && std::strcmp(argv[i + 1], "windows") == 0) { smallTexturesOnWindows = true; i++; }
    }
    else if (std::strcmp(argv[i], "--loading-child") == 0) childLoading = true;
    else if (std::strcmp(argv[i], "--worker-switch-child") == 0) childWorkerSwitch = true;
    else if (std::strcmp(argv[i], "--raised-msaa-child") == 0) childRaisedMsaa = true;
    else if (std::strcmp(argv[i], "--sgssaa-child") == 0) childSgssaa = true;
    else if (std::strcmp(argv[i], "--glitch-child") == 0) childGlitch = true;
    else if (std::strcmp(argv[i], "--trace-child") == 0) childTrace = true;
    else if (std::strcmp(argv[i], "--exception-child") == 0 && i + 1 < argc) childException = DWORD(std::strtoul(argv[++i], nullptr, 10));
    else if (std::strcmp(argv[i], "--upscaler-inject-child") == 0) childInject = true;
    else if (std::strcmp(argv[i], "--upscaler-motion-child") == 0) {
      childMotion = true;
      childMotionUp = i + 1 < argc && std::strcmp(argv[i + 1], "up") == 0;
    }
    else if (std::strcmp(argv[i], "--upscaler-picture-child") == 0 && i + 1 < argc) {
      childMotion = true;
      childPicture = argv[++i];
    }
    else if (std::strcmp(argv[i], "--frame-limiter-child") == 0) childLimiter = true;
    else if (std::strcmp(argv[i], "--present-child") == 0 && i + 4 < argc) {
      childPresent = true;
      presentBack[0] = UINT(std::atoi(argv[i + 1]));
      presentBack[1] = UINT(std::atoi(argv[i + 2]));
      presentDump = UINT(std::atoi(argv[i + 3]));
      presentOverlay = std::atoi(argv[i + 4]) != 0;
      i += 4;
    }
    else if (std::strcmp(argv[i], "--identifier") == 0) identifier = true;
    else if (std::strcmp(argv[i], "--dpi-child") == 0) childDpi = true;
    else if (std::strcmp(argv[i], "--float-strict-child") == 0) childFloatStrict = true;
    else if (std::strcmp(argv[i], "--dropped-child") == 0) childDropped = true;
    else if (std::strcmp(argv[i], "--selftest-child") == 0) childSelfTest = true;
    else if (std::strcmp(argv[i], "--dxup-only") == 0) dxupOnly = true;
    else if (std::strcmp(argv[i], "--worker-child") == 0) childWorker = true;
    else if (std::strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) childRounds = std::atoi(argv[++i]);
    else if (std::strcmp(argv[i], "--variant-child") == 0 && i + 1 < argc) variantNonce = unsigned(std::strtoul(argv[++i], nullptr, 10));
    else if (std::strcmp(argv[i], "--bench") == 0 && i + 2 < argc) { benchFrames = std::atoi(argv[i + 1]); benchDraws = std::atoi(argv[i + 2]); i += 2; }
    else if (std::strcmp(argv[i], "--bench-shaders") == 0 && i + 1 < argc) {
      benchShadersPath = argv[++i];
      if (i + 1 < argc && std::isdigit(static_cast<unsigned char>(argv[i + 1][0]))) benchShadersLimit = std::strtoul(argv[++i], nullptr, 10);
    }
    else filter = argv[i];
  }

  wchar_t systemDir[MAX_PATH];
  GetSystemDirectoryW(systemDir, MAX_PATH);
  Runtime windows = { "Windows" };
  g_windowsRuntime = &windows;
  windows.module = LoadLibraryW((std::wstring(systemDir) + L"\\d3d9.dll").c_str());
  Runtime dxup = { "DXUP" };
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring dir = exe;
  dir = dir.substr(0, dir.find_last_of(L'\\') + 1);
  dxup.module = LoadLibraryW((dir + L"dxup_d3d9.dll").c_str());
  for (Runtime* r : { &windows, &dxup })
    r->create = r->module ? reinterpret_cast<CreateFunction>(GetProcAddress(r->module, "Direct3DCreate9")) : nullptr;
  if (!windows.create || !dxup.create) {
    std::printf("FAIL: d3d9.dll (Windows %s, DXUP %s)\n", windows.create ? "ok" : "missing", dxup.create ? "ok" : "missing");
    return 1;
  }

  if (childForcedMsaa) {
    const int partial = forcedMsaaEdgePixels(dxup);
    std::printf("%d\n", partial);
    return partial < 0 ? 255 : (std::min)(partial, 254);
  }

  if (childSgssaa) {
    const int partial = forcedMsaaEdgePixels(dxup, true);
    return partial < 0 ? 255 : (std::min)(partial, 254);
  }
  if (childGlitch)
    return glitchChild(dxup, dir);
  if (childTrace)
    return glitchChild(dxup, dir, false);
  if (childException)
    return exceptionChild(dxup, childException);
  if (childPresent)
    return presentChild(dxup, dir, presentBack[0], presentBack[1], presentDump, presentOverlay);
  if (childInject)
    return upscalerInjectChild(dxup, dir);
  if (childMotion)
    return upscalerMotionChild(dxup, dir, childMotionUp, childPicture);
  if (childLimiter)
    return frameLimiterChild(dxup);

  if (childDpi)
    return dpiFullscreenChild(dxup);
  if (childDropped)
    return droppedChild(dxup);
  if (childDirect)
    return directChild(dxup);
  if (childLoading)
    return loadingChild(dxup);
  if (childUnlockedRead)
    return unlockedReadChild(dxup);
  if (childSmallTextures)
    return smallTexturesChild(smallTexturesOnWindows ? windows : dxup, childSmallTextures);
  if (childWorkerSwitch)
    return workerSwitchChild(dxup);
  if (childRaisedMsaa) {
    const int pixels = raisedMsaaPixels(dxup);
    return pixels < 0 ? 255 : (std::min)(pixels, 254);
  }
  // A device with diagnostics on runs DXUP's self-test.
  if (childSelfTest) {
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    const HRESULT hr = d3d ? d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING,
                                               &pp, &device) : E_FAIL;
    if (device) device->Release();
    if (d3d) d3d->Release();
    DestroyWindow(window);
    return SUCCEEDED(hr) ? 0 : 1;
  }

  // float_specials with d3d9.floatEmulation = strict (dxup.conf beside the
  // DLLs): 0 matching, 1 differing, 2 failed.
  if (childFloatStrict) {
    g_floatStrict = true;
    for (const Scene& scene : kScenes) {
      if (std::strcmp(scene.name, "float_specials") != 0)
        continue;
      std::vector<DWORD> reference, result;
      std::string error;
      if (!run(windows, scene, reference, error) || !run(dxup, scene, result, error))
        return 2;
      int differing = 0;
      for (size_t i = 0; i < reference.size(); i++)
        differing += reference[i] != result[i];
      std::printf("%d pixels differ\n", differing);
      return differing <= int(reference.size() / 200) ? 0 : 1;
    }
    return 2;
  }

  if (variantNonce)
    return variantChild(dxup, variantNonce) == 0 ? 0 : 1;

  // The GPU of Windows' runtime: the reference of nvidiaModelled scenes on
  // NVIDIA's only.
  bool windowsIsNvidia = true;
  if (IDirect3D9* d3d = windows.create(D3D_SDK_VERSION)) {
    D3DADAPTER_IDENTIFIER9 id = {};
    if (SUCCEEDED(d3d->GetAdapterIdentifier(0, 0, &id)))
      windowsIsNvidia = id.VendorId == 0x10DE;
    d3d->Release();
  }

  // Every scene with d3d9.workerThread = true (dxup.conf beside the DLLs):
  // the number of scenes not as Windows draws them.
  if (childWorker) {
    int failing = 0;
    for (int round = 0; round < childRounds; round++)
    for (const Scene& scene : kScenes) {
      if (filter && !std::strstr(scene.name, filter))
        continue;
      std::vector<DWORD> reference, result;
      std::string error;
      // (With --dxup-only: crashes and hangs alone.)
      if (dxupOnly) {
        if (!run(dxup, scene, result, error)) {
          std::printf("FAIL %-20s %s\n", scene.name, error.c_str());
          failing++;
        }
        continue;
      }
      if (!run(windows, scene, reference, error) || !run(dxup, scene, result, error)) {
        std::printf("FAIL %-20s %s\n", scene.name, error.c_str());
        failing++;
        continue;
      }
      int differing = 0;
      for (size_t i = 0; i < reference.size(); i++) {
        int worst = 0;
        for (int c = 0; c < 32; c += 8)
          worst = (std::max)(worst, std::abs(int((reference[i] >> c) & 255) - int((result[i] >> c) & 255)));
        differing += worst > scene.tolerance;
      }
      if (differing > int(reference.size() / 200) && (windowsIsNvidia || !nvidiaModelled(scene.name))) {
        std::printf("FAIL %-20s %d pixels differ with the worker thread\n", scene.name, differing);
        failing++;
      }
    }
    return (std::min)(failing, 254);
  }

  // The first adapter as each runtime describes it (dxgi.spoofVendor).
  if (identifier) {
    for (Runtime* r : { &windows, &dxup }) {
      IDirect3D9* d3d = r->create(D3D_SDK_VERSION);
      D3DADAPTER_IDENTIFIER9 id = {};
      if (d3d && SUCCEEDED(d3d->GetAdapterIdentifier(0, 0, &id)))
        std::printf("%-8s %04lx:%04lx %s (%s %u.%u.%u.%u)\n", r->name, id.VendorId, id.DeviceId, id.Description, id.Driver,
          unsigned(HIWORD(id.DriverVersion.HighPart)), unsigned(LOWORD(id.DriverVersion.HighPart)),
          unsigned(HIWORD(id.DriverVersion.LowPart)), unsigned(LOWORD(id.DriverVersion.LowPart)));
      if (d3d)
        d3d->Release();
    }
    return 0;
  }

  if (benchShadersPath)
    return benchShaderFile(windows, dxup, benchShadersPath, benchShadersLimit);

  if (benchFrames) {
    bench(dxup, benchFrames, benchDraws);
    bench(windows, benchFrames, benchDraws);
    return 0;
  }

  int passed = 0, failed = 0, skipped = 0;
  for (const Scene& scene : kScenes) {
    if (filter && !std::strstr(scene.name, filter))
      continue;
    std::vector<DWORD> reference, result;
    std::string error;
    // Without Windows' D3D9 (no display): DXUP's picture only, to look at.
    if (dxupOnly) {
      const bool ran = run(dxup, scene, result, error);
      std::printf("%s %-20s DXUP only%s%s\n", ran ? "ran " : "FAIL", scene.name, ran ? "" : ": ", ran ? "" : error.c_str());
      if (ran)
        writeImage((std::string(scene.name) + "_dxup.ppm").c_str(), result);
      ran ? passed++ : failed++;
      continue;
    }
    if (!run(windows, scene, reference, error)) {
      std::printf("FAIL %-20s Windows: %s\n", scene.name, error.c_str());
      failed++;
      continue;
    }
    auto addressSpace = [] {
      MEMORYSTATUSEX status = { sizeof(status) };
      GlobalMemoryStatusEx(&status);
      return int64_t((status.ullTotalVirtual - status.ullAvailVirtual) >> 20);
    };
    const int64_t beforeDxup = addressSpace();
    const bool dxupRan = run(dxup, scene, result, error);
    if (memory)
      std::printf("  [DXUP run: %+lld MB]", (long long)(addressSpace() - beforeDxup));
    if (!dxupRan) {
      std::printf("FAIL %-20s DXUP: %s\n", scene.name, error.c_str());
      failed++;
      continue;
    }
    int worst = 0, worstIndex = 0, differing = 0;
    for (size_t i = 0; i < reference.size(); i++) {
      int d = 0;
      for (int c = 0; c < 32; c += 8)
        d = (std::max)(d, std::abs(int((reference[i] >> c) & 255) - int((result[i] >> c) & 255)));
      if (d > scene.tolerance) differing++;
      if (d > worst) { worst = d; worstIndex = int(i); }
    }
    // A few edge pixels may differ by rasterization; most must match.
    const bool ok = differing <= int(reference.size() / 200);
    const bool skip = !ok && !windowsIsNvidia && nvidiaModelled(scene.name);
    std::printf("%s %-20s max difference %3d, %4d pixels beyond %d", ok ? "ok  " : skip ? "skip" : "FAIL", scene.name, worst,
                differing, scene.tolerance);
    if (worst)
      std::printf("  (worst at %d,%d: Windows %08lx, DXUP %08lx)", worstIndex % kWidth, worstIndex / kWidth,
                  reference[worstIndex], result[worstIndex]);
    if (memory) {
      // Address space in use: devices must give theirs back.
      MEMORYSTATUSEX status = { sizeof(status) };
      GlobalMemoryStatusEx(&status);
      std::printf("  [%llu MB address space]", (status.ullTotalVirtual - status.ullAvailVirtual) >> 20);
    }
    if (skip)
      std::printf("  (DXUP draws it as NVIDIA's Direct3D 9; this GPU's driver differs)");
    std::printf("\n");
    if (!ok || dumpImages) {
      writeImage((std::string(scene.name) + "_windows.ppm").c_str(), reference);
      writeImage((std::string(scene.name) + "_dxup.ppm").c_str(), result);
    }
    ok ? passed++ : skip ? skipped++ : failed++;
  }
  // DXUP_D3D9_BACKEND beats dxup.conf: d3d12only runs every scene on the
  // D3D12 backend itself, with no way back to DXUP's d3d11.dll.
  char backendChoice[16] = {};
  GetEnvironmentVariableA("DXUP_D3D9_BACKEND", backendChoice, sizeof(backendChoice));
  const std::wstring conf = dir + L"dxup.conf";
  auto runWith = [&](const char* settings, const char* arguments, DWORD timeout = 60000) {
    int code = -1;
    if (FILE* f = _wfopen(conf.c_str(), L"w")) {
      std::fputs(settings, f);
      std::fclose(f);
      code = runSelf(arguments, timeout);
      DeleteFileW(conf.c_str());
    }
    return code;
  };
  // As a large address aware program: a copy of this one with the flag set
  // (DXUP saves memory in a process of 2 GB).
  auto runLarge = [&](const char* arguments, DWORD timeout = 60000) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const std::wstring copy = dir + L"d3d9_test_app_large.exe";
    int code = -1;
    if (CopyFileW(self, copy.c_str(), FALSE)) {
      if (FILE* f = _wfopen(copy.c_str(), L"r+b")) {
        LONG header = 0;
        WORD flags = 0;
        std::fseek(f, 60, SEEK_SET);
        std::fread(&header, sizeof(header), 1, f);
        std::fseek(f, header + 22, SEEK_SET);   // IMAGE_FILE_HEADER::Characteristics
        std::fread(&flags, sizeof(flags), 1, f);
        flags |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
        std::fseek(f, header + 22, SEEK_SET);
        std::fwrite(&flags, sizeof(flags), 1, f);
        std::fclose(f);
        code = runSelf(arguments, timeout, copy.c_str());
      }
      DeleteFileW(copy.c_str());
    }
    return code;
  };
  if (!filter || std::strstr("unlocked_read", filter)) {
    const int code = runLarge("--unlocked-read-child");
    std::printf("%s %-20s code %d\n", code == 0 ? "ok  " : "FAIL", "unlocked_read", code);
    code == 0 ? passed++ : failed++;
  }
  if (!filter || std::strstr("small_textures", filter)) {
    const int code = runSelf("--small-textures 60");
    std::printf("%s %-20s code %d\n", code == 0 ? "ok  " : "FAIL", "small_textures", code);
    code == 0 ? passed++ : failed++;
  }
  // (Through d3d11.dll the buffers keep nothing: no parts there.)
  if ((!filter || std::strstr("present_rects", filter)) && _stricmp(backendChoice, "d3d11") != 0) {
    std::vector<DWORD> reference, result;
    double windowsMs = 0.0, partsMs = 0.0;
    std::string error;
    bool ok = true;
    size_t differing = SIZE_MAX, first = SIZE_MAX;
    // Again when they differ: under load a capture of the window can lag a
    // picture behind. Each picture has to match once.
    constexpr size_t kPicture = 139;   // the result and the points of one (the last ones: results only)
    std::vector<bool> matched;
    for (int attempt = 0; attempt < 5 && ok && differing; attempt++) {
      reference.clear();
      result.clear();
      windowsMs = partsMs = 0.0;
      ok = presentRects(windows, reference, windowsMs, error) && presentRects(dxup, result, partsMs, error)
        && reference.size() == result.size();
      matched.resize((reference.size() + kPicture - 1) / kPicture);
      differing = 0;
      first = SIZE_MAX;
      for (size_t picture = 0; ok && picture < matched.size(); picture++) {
        size_t wrong = 0, wrongFirst = SIZE_MAX;
        for (size_t i = picture * kPicture; i < (std::min)(reference.size(), (picture + 1) * kPicture); i++) {
          int worst = 0;
          for (int c = 0; c < 32; c += 8)
            worst = (std::max)(worst, std::abs(int((reference[i] >> c) & 255) - int((result[i] >> c) & 255)));
          if (worst > 6) {
            wrong++;
            wrongFirst = (std::min)(wrongFirst, i);
          }
        }
        matched[picture] = matched[picture] || !wrong;
        if (!matched[picture]) {
          differing += wrong;
          first = (std::min)(first, wrongFirst);
        }
      }
    }
    // (A busy PC holds up both.)
    ok = ok && !differing && (partsMs < 100.0 || partsMs < windowsMs);
    std::printf("%s %-20s %zu of %zu points and results differ (first %zd: 0x%08lx, Windows 0x%08lx), 50 parts %.1f ms (Windows %.1f)%s%s\n",
                ok ? "ok  " : "FAIL", "present_rects", differing, reference.size(), differing ? ptrdiff_t(first) : ptrdiff_t(-1),
                differing ? result[first] : 0ul, differing ? reference[first] : 0ul, partsMs, windowsMs, error.empty() ? "" : ": ", error.c_str());
    ok ? passed++ : failed++;
  }
  // The worker thread starts by itself once draws take long (its log line),
  // and stays off when told so.
  if (!filter || std::strstr("loading_memory", filter)) {
    const int without = runWith("d3d9.workerThread = false\n", "--loading-child");
    const int with = runWith("d3d9.workerThread = true\n", "--loading-child");
    // (80 rounds make 720 MB.)
    const bool ok = without <= 100 && with <= 100;
    std::printf("%s %-20s %d MB left behind, %d with the worker thread\n", ok ? "ok  " : "FAIL", "loading_memory", without, with);
    ok ? passed++ : failed++;
  }
  if (!filter || std::strstr("worker_switch", filter)) {
    const std::wstring marker = dir + L"dxup_info_log.txt";
    const std::wstring log = dir + L"logdxup_dxup_d3d9.log";
    auto runLogged = [&](const char* settings, bool& started) {
      int code = -1;
      started = false;
      if (FILE* f = _wfopen(marker.c_str(), L"w"))
        std::fclose(f);
      DeleteFileW(log.c_str());
      if (FILE* f = _wfopen(conf.c_str(), L"w")) {
        std::fputs(settings, f);
        std::fclose(f);
        code = runLarge("--worker-switch-child", 120000);
        DeleteFileW(conf.c_str());
      }
      DeleteFileW(marker.c_str());
      if (FILE* l = _wfopen(log.c_str(), L"r")) {
        char line[2048];
        while (std::fgets(line, sizeof(line), l))
          started |= std::strstr(line, "worker thread (its draws take long)") != nullptr;
        std::fclose(l);
      }
      return code;
    };
    bool startedAuto = false, startedOff = false;
    const int automatic = runLogged("d3d9.workerThread = auto\n", startedAuto);
    const int off = runLogged("d3d9.workerThread = false\n", startedOff);
    // (Never by itself with fewer than 8 processors.)
    const bool expected = std::thread::hardware_concurrency() >= 8;
    const bool ok = automatic == 0 && off == 0 && startedAuto == expected && !startedOff;
    std::printf("%s %-20s auto %d (started %d), off %d (started %d)\n", ok ? "ok  " : "FAIL", "worker_switch", automatic, startedAuto, off, startedOff);
    ok ? passed++ : failed++;
  }
  // Direct3D 9 on the D3D12 backend itself (d3d9.backend, children with
  // dxup.conf). A device that falls back to DXUP's d3d11.dll fails here.
  if ((!filter || std::strstr("direct_backend", filter)) && !backendChoice[0]) {
    const int direct = runWith("d3d9.backend = d3d12only\n", "--direct-child");
    const int worker = runWith("d3d9.backend = d3d12only\nd3d9.workerThread = true\n", "--direct-child");
    // No Direct3D 12 device (DXUP_FAIL_D3D12): no device when no way back is
    // allowed, one by way of d3d11.dll otherwise.
    SetEnvironmentVariableA("DXUP_FAIL_D3D12", "1");
    const int refused = runWith("d3d9.backend = d3d12only\n", "--direct-child");
    const int fellBack = runWith("d3d9.backend = d3d12\n", "--direct-child");
    SetEnvironmentVariableA("DXUP_FAIL_D3D12", nullptr);
    // d3d11.msaaSamples alone stays on the D3D12 backend.
    const int asked = runWith("d3d9.backend = d3d12only\n", "--raised-msaa-child");
    const int raised = runWith("d3d9.backend = d3d12only\nd3d11.msaaSamples = 4\n", "--raised-msaa-child");
    const int forced = runWith("d3d9.backend = d3d12only\nd3d11.msaaSamples = 4\nd3d11.msaaForce = true\n", "--forced-msaa-child");
    const int forcedWorker = runWith("d3d9.backend = d3d12only\nd3d9.workerThread = true\nd3d11.msaaSamples = 4\nd3d11.msaaForce = true\n", "--forced-msaa-child");
    const int scenes = runWith("d3d9.backend = d3d12only\n", "--worker-child", 600000);
    const int sceneWorker = runWith("d3d9.backend = d3d12only\nd3d9.workerThread = true\n", "--worker-child", 600000);
    const bool ok = direct == 0 && worker == 0 && refused == 1 && fellBack == 0 && asked == 0 && raised > 0 && raised < 255
      && forced >= 40 && forced < 255 && forcedWorker >= 40 && forcedWorker < 255 && scenes == 0 && sceneWorker == 0;
    std::printf("%s %-20s device %d, with worker %d, without D3D12 %d (way back %d), samples raised %d (asked %d), forced %d (with worker %d), scenes differing %d, with worker %d\n",
                ok ? "ok  " : "FAIL", "direct_backend", direct, worker, refused, fellBack, raised, asked, forced, forcedWorker, scenes, sceneWorker);
    ok ? passed++ : failed++;
  }
  // What the swap chains of both ways do besides drawing: alpha tests per
  // sample, glitch reports, scaling at Present, the frame rate overlay, the
  // injected upscaler.
  for (const char* prefix : { "", "d3d9.backend = d3d12only\n" }) {
    // DXUP_D3D9_BACKEND beats the child's dxup.conf: the way it names alone.
    if (prefix[0] && backendChoice[0])
      continue;
    // The default way is D3D12 itself (d3d9.backend = d3d12), unless
    // DXUP_D3D9_BACKEND = d3d11.
    const bool onDirect = prefix[0] || _stricmp(backendChoice, "d3d11") != 0;
    const std::string label = prefix[0] ? "direct" : "default";
    auto settings = [&](const char* more) { return std::string(prefix) + more; };
    auto wantScene = [&](const char* name) { return !filter || std::strstr(name, filter); };
    auto report = [&](const char* name, bool ok, const std::string& detail) {
      std::printf("%s %-20s %s: %s\n", ok ? "ok  " : "FAIL", name, label.c_str(), detail.c_str());
      ok ? passed++ : failed++;
    };
    if (wantScene("forced_sgssaa")) {
      const std::string force = settings("d3d11.msaaSamples = 4\nd3d11.msaaForce = true\n");
      const int full = runWith((force + "d3d11.sgssaa = true\n").c_str(), "--sgssaa-child");
      const int alpha = runWith((force + "d3d11.sgssaa = alpha\n").c_str(), "--sgssaa-child");
      const int off = runWith(force.c_str(), "--sgssaa-child");
      // Without: pixels on the seam of the quad's triangles, which test alpha apart.
      report("forced_sgssaa", full >= 30 && full < 255 && alpha >= 30 && alpha < 255 && off >= 0 && off < 20,
        "alpha test edge pixels " + std::to_string(full) + ", alpha only " + std::to_string(alpha) + ", without " + std::to_string(off));
    }
    auto removeImages = [&] {
      WIN32_FIND_DATAW found = {};
      for (const wchar_t* pattern : { L"dxup_frame_*.bmp", L"dxup_glitch_*.bmp", L"dxup_call_*.bmp" }) {
        HANDLE find = FindFirstFileW((dir + pattern).c_str(), &found);
        if (find == INVALID_HANDLE_VALUE)
          continue;
        do
          DeleteFileW((dir + found.cFileName).c_str());
        while (FindNextFileW(find, &found));
        FindClose(find);
      }
    };
    auto withMarker = [&](const wchar_t* name, const std::function<int()>& run) {
      if (FILE* f = _wfopen((dir + name).c_str(), L"w"))
        std::fclose(f);
      const int code = run();
      DeleteFileW((dir + name).c_str());
      return code;
    };
    if (wantScene("glitch_report")) {
      removeImages();
      DeleteFileW((dir + L"logdxup_dxgi.log").c_str());
      const int code = withMarker(L"dxup_frame_dump.txt", [&] { return runWith(settings("").c_str(), "--glitch-child"); });
      removeImages();
      report("glitch_report", code == 0, "code " + std::to_string(code));
    }
    // dxup_exception_trace.txt ("Record a problem" in DXUP Manager): the
    // exception's code is new in each run, as the logs stay.
    if (wantScene("exception_trace")) {
      const DWORD code = 0xE0000000u | (GetTickCount() & 0xFFFFFFu);
      char arguments[64], expected[64];
      std::snprintf(arguments, sizeof(arguments), "--exception-child %lu", code);
      std::snprintf(expected, sizeof(expected), "exception trace: 0x%08lX", code);
      const int result = withMarker(L"dxup_exception_trace.txt", [&] { return runWith(settings("").c_str(), arguments); });
      const bool traced = readLogs(dir).find(expected) != std::string::npos;
      report("exception_trace", result == 0 && traced, "code " + std::to_string(result) + (traced ? ", in the log" : ", not in the log"));
    }
    // The draw trace: two frames' calls in the log, with the pixel of
    // dxup_probe_pixel.txt and images of the calls dxup_dump_calls.txt lists.
    if (wantScene("draw_trace")) {
      removeImages();
      if (FILE* f = _wfopen((dir + L"dxup_dump_calls.txt").c_str(), L"w")) {
        std::fputs("1 2 3 4 5 6 7 8\n", f);
        std::fclose(f);
      }
      if (FILE* f = _wfopen((dir + L"dxup_probe_pixel.txt").c_str(), L"w")) {
        std::fputs("960 540\n", f);
        std::fclose(f);
      }
      const int code = withMarker(L"dxup_trace_go.txt", [&] { return runWith(settings("").c_str(), "--trace-child"); });
      DeleteFileW((dir + L"dxup_dump_calls.txt").c_str());
      DeleteFileW((dir + L"dxup_probe_pixel.txt").c_str());
      // The direct way writes only this log; d3d11.dll's may be from before.
      const std::string log = onDirect ? readLogs(dir, L"logdxup_dxup_d3d9.log") : readLogs(dir);
      const bool traced = log.find("draw trace: #") != std::string::npos;
      const bool probed = log.find(" probe(") != std::string::npos;
      WIN32_FIND_DATAW found = {};
      HANDLE image = FindFirstFileW((dir + L"dxup_call_*_rt0.bmp").c_str(), &found);
      const bool dumped = image != INVALID_HANDLE_VALUE;
      if (dumped)
        FindClose(image);
      removeImages();
      // Passes over one target without depth, with their constants.
      bool finalPass = true;
      if (onDirect) {
        withMarker(L"dxup_final_pass_trace.txt", [&] { return runWith(settings("").c_str(), "--trace-child"); });
        finalPass = readLogs(dir, L"logdxup_dxup_d3d9.log").find("final pass: Draw") != std::string::npos;
      }
      report("draw_trace", code == 0 && traced && probed && dumped && finalPass, "code " + std::to_string(code) + ", calls " + (traced ? "yes" : "no")
        + ", pixel " + (probed ? "yes" : "no") + ", images " + (dumped ? "yes" : "no") + ", final passes " + (finalPass ? "yes" : "no"));
    }
    if (wantScene("present_scaling")) {
      auto scaled = [&](const char* more, const char* arguments) {
        removeImages();
        const int code = withMarker(L"dxup_frame_dump.txt", [&] { return runWith(settings(more).c_str(), arguments); });
        removeImages();
        return code;
      };
      const int render = scaled("dxgi.renderScale = 0.5\n", onDirect ? "--present-child 320 240 160 0" : "--present-child 320 240 0 0");
      const int spatial = scaled("dxgi.upscale = spatial\n", onDirect ? "--present-child 160 120 160 0" : "--present-child 160 120 0 0");
      const int copied = scaled("dxgi.directBackBuffer = false\n", "--present-child 320 240 320 0");
      const int plain = scaled("", "--present-child 320 240 320 0");
      report("present_scaling", !render && !spatial && !copied && !plain, "renderScale " + std::to_string(render) + ", upscale " + std::to_string(spatial)
        + ", through a copy " + std::to_string(copied) + ", direct " + std::to_string(plain));
    }
    // dxgi.hdr and dxgi.sdrGamma, the monitor taken as one in HDR: the
    // picture and the frame rate display through real HDR10 buffers.
    if (wantScene("hdr_output")) {
      SetEnvironmentVariableA("DXUP_TEST_FORCE_HDR", "1");
      const auto run = [&](const char* more) {
        removeImages();
        return runWith(settings(more).c_str(), "--present-child 320 240 0 0");
      };
      for (const wchar_t* name : { L"logdxup_dxup_d3d9.log", L"logdxup_dxgi.log", L"logdxup.log" })
        DeleteFileW((dir + name).c_str());
      const int hdr = run("dxgi.hdr = true\n");
      const std::string log = onDirect ? readLogs(dir, L"logdxup_dxup_d3d9.log") : readLogs(dir);
      const bool hdr10 = log.find("HDR output: HDR10 (white 200, peak 500 nits), hr=0x00000000") != std::string::npos;
      const int scaled = run("dxgi.hdr = true\ndxgi.renderScale = 0.5\n");
      const int sharpened = run("dxgi.hdr = true\ndxgi.sharpen = 0.5\n");
      const int gamma = run("dxgi.sdrGamma = 2.2\n");
      const int digits = withMarker(L"dxup_show_fps_overlay.txt", [&] {
        return runWith(settings("dxgi.hdr = true\n").c_str(), "--present-child 320 240 0 1");
      });
      SetEnvironmentVariableA("DXUP_TEST_FORCE_HDR", nullptr);
      removeImages();
      report("hdr_output", !hdr && hdr10 && !scaled && !sharpened && !gamma && !digits, "code " + std::to_string(hdr) + (hdr10 ? "" : " (not HDR10)")
        + ", scaled " + std::to_string(scaled) + ", sharpened " + std::to_string(sharpened) + ", sdrGamma " + std::to_string(gamma)
        + ", frame rate display " + std::to_string(digits));
    }
    if (wantScene("frame_limiter")) {
      const int latency = runWith(settings("dxgi.maxFrameRate = 50\ndxgi.frameLimiter = latency\n").c_str(), "--frame-limiter-child");
      const int smooth = runWith(settings("dxgi.maxFrameRate = 50\ndxgi.frameLimiter = smooth\n").c_str(), "--frame-limiter-child");
      report("frame_limiter", !latency && !smooth, "latency " + std::to_string(latency) + ", smooth " + std::to_string(smooth));
    }
    if (wantScene("fps_overlay")) {
      const int shown = withMarker(L"dxup_show_fps_overlay.txt", [&] { return runWith(settings("").c_str(), "--present-child 320 240 0 1"); });
      const int scaledShown = withMarker(L"dxup_show_fps_overlay.txt", [&] {
        return runWith(settings("dxgi.renderScale = 0.5\n").c_str(), "--present-child 320 240 0 1");
      });
      report("fps_overlay", !shown && !scaledShown, "code " + std::to_string(shown) + ", scaled " + std::to_string(scaledShown));
    }
    if (wantScene("upscaler_inject")) {
      const int code = runWith(settings("d3d11.upscaler = fsr\nd3d11.upscalerInject = true\n").c_str(), "--upscaler-inject-child", 180000);
      report("upscaler_inject", code == 0, "code " + std::to_string(code));
    }
    // DXUP's own upscaler with motion vectors of moving objects (the weapon).
    if (wantScene("upscaler_motion_objects")) {
      const int code = runWith(settings("d3d11.upscaler = dxup\nd3d11.upscalerInject = true\n").c_str(), "--upscaler-motion-child", 180000);
      report("upscaler_motion_objects", code == 0, "code " + std::to_string(code));
    }
    // The scene drawn smaller inside its target (d3d11.upscalerQuality): near
    // the picture at its whole size, at the edges and at tiles' seams too.
    // (Not with d3d12only: the Direct3D 11 layer's work.)
    if (wantScene("upscaler_render_size") && !prefix[0] && _stricmp(backendChoice, "d3d12only") != 0) {
      char temp[MAX_PATH] = {};
      GetTempPathA(MAX_PATH, temp);
      const std::string path = std::string(temp) + "dxup_d3d9_render_size.bin";
      const auto picture = [&](const char* more, std::vector<uint8_t>& out) {
        DeleteFileA(path.c_str());
        for (const wchar_t* name : { L"logdxup_dxup_d3d9.log", L"logdxup_dxgi.log", L"logdxup.log" })
          DeleteFileW((dir + name).c_str());
        const int code = runWith(settings(more).c_str(), ("--upscaler-picture-child \"" + path + "\"").c_str(), 180000);
        out.assign(256 * 256 * 4, 0);
        FILE* file = std::fopen(path.c_str(), "rb");
        const bool read = file && std::fread(out.data(), 1, out.size(), file) == out.size();
        if (file)
          std::fclose(file);
        DeleteFileA(path.c_str());
        return code ? code : read ? 0 : 43;
      };
      std::vector<uint8_t> whole, scaled;
      int code = picture("", whole);
      std::string detail = "code " + std::to_string(code);
      bool ok = code == 0;
      for (const char* quality : { "quality", "balanced", "performance" }) {
        if (!ok)
          break;
        code = picture((std::string("d3d11.upscaler = dxup\nd3d11.upscalerInject = true\nd3d11.upscalerQuality = ") + quality + "\n").c_str(), scaled);
        const bool smaller = readLogs(dir).find("inside its targets") != std::string::npos;
        // All of it, and the outermost two rows and columns and the seams.
        double sum = 0.0, lines = 0.0;
        uint32_t count = 0;
        for (uint32_t y = 0; y < 256; y++) {
          for (uint32_t x = 0; x < 256; x++) {
            const size_t i = (size_t(y) * 256 + x) * 4;
            const double d = (std::abs(whole[i] - scaled[i]) + std::abs(whole[i + 1] - scaled[i + 1]) + std::abs(whole[i + 2] - scaled[i + 2])) / 3.0;
            sum += d;
            if (x < 2 || x > 253 || y < 2 || y > 253 || (y < 40 && (x == 104 || x == 105)) || y == 34 || y == 35) {
              lines += d;
              count++;
            }
          }
        }
        sum /= 256.0 * 256.0;
        lines /= count;
        char text[160];
        std::snprintf(text, sizeof(text), ", %s %s%.1f off (edges and seams %.1f)", quality, code ? ("code " + std::to_string(code) + " ").c_str() : "", sum, lines);
        detail += std::string(text) + (smaller ? "" : ", not drawn smaller");
        ok = code == 0 && smaller && sum < 6.0 && lines < 1.5 * sum + 1.0;
        if (const char* keep = std::getenv("DXUP_KEEP_PICTURES")) {
          for (const auto& p : { std::make_pair("whole", &whole), std::make_pair(quality, &scaled) }) {
            if (FILE* file = std::fopen((std::string(keep) + "\\d3d9_" + p.first + ".bgra").c_str(), "wb")) {
              std::fwrite(p.second->data(), 1, p.second->size(), file);
              std::fclose(file);
            }
          }
        }
      }
      report("upscaler_render_size", ok, detail);
    }
    // The same from user pointers (DXUP's vertex ring, last frame's vertices
    // drawn too) and a pre-transformed quad the CPU moves.
    if (wantScene("upscaler_motion_up")) {
      const int code = runWith(settings("d3d11.upscaler = dxup\nd3d11.upscalerInject = true\n").c_str(), "--upscaler-motion-child up", 180000);
      report("upscaler_motion_up", code == 0, "code " + std::to_string(code));
    }
  }
  // Forced multisampling (dxup.conf next to DXUP's DLLs, in a child).
  if (!filter || std::strstr("forced_msaa", filter)) {
    int with = -1, without = -1;
    if (FILE* f = _wfopen(conf.c_str(), L"w")) {
      std::fputs("d3d11.msaaSamples = 4\nd3d11.msaaForce = true\n", f);
      std::fclose(f);
      with = runSelf("--forced-msaa-child");
      DeleteFileW(conf.c_str());
      without = runSelf("--forced-msaa-child");
    }
    // The triangle's edge crosses about 80 pixels.
    const bool ok = with >= 40 && with < 255 && without == 0;
    std::printf("%s %-20s edge pixels partly covered: %d forced, %d without\n", ok ? "ok  " : "FAIL", "forced_msaa", with,
                without);
    ok ? passed++ : failed++;
  }
  // Shader variants draws needed are compiled ahead in a later run: the
  // info log names the variants draws compiled (children, as two runs).
  if (!filter || std::strstr("shader_warmup", filter)) {
    const std::wstring marker = dir + L"dxup_info_log.txt";
    const std::wstring log = dir + L"logdxup_dxup_d3d9.log";
    // Draws that compiled or waited for a vertex shader's variant.
    auto compiledAtDraws = [&] {
      int count = 0;
      if (FILE* f = _wfopen(log.c_str(), L"r")) {
        char line[1024];
        while (std::fgets(line, sizeof(line), f))
          count += std::strstr(line, "a draw compiled vertex shader") != nullptr
                || (std::strstr(line, "a draw waited") != nullptr && std::strstr(line, "for vertex shader") != nullptr);
        std::fclose(f);
      }
      return count;
    };
    int first = -1, second = -1, firstExit = -1, secondExit = -1;
    if (FILE* f = _wfopen(marker.c_str(), L"w")) {
      std::fclose(f);
      const unsigned nonce = (GetTickCount() ^ (GetCurrentProcessId() << 12)) % 1000000000u + 1;
      const std::string arguments = "--variant-child " + std::to_string(nonce);
      firstExit = runSelf(arguments.c_str());
      first = compiledAtDraws();
      // As after an update that changed the translator: no compiled shader
      // kept, the second run compiles from the recorded code.
      DeleteFileW((dir + L"dxup_pso_cache\\d3d9_shaders.bin").c_str());
      secondExit = runSelf(arguments.c_str());
      second = compiledAtDraws();
      DeleteFileW(marker.c_str());
    }
    const bool ok = firstExit == 0 && secondExit == 0 && first >= 1 && second == 0;
    std::printf("%s %-20s draws compiling or waiting: %d first run, %d second (exit %d, %d)\n", ok ? "ok  " : "FAIL",
                "shader_warmup", first, second, firstExit, secondExit);
    ok ? passed++ : failed++;
  }
  // 0 times infinity or NaN in mul, mad and dp3 with d3d9.floatEmulation =
  // strict, as Direct3D 9 drivers on NVIDIA (a child with dxup.conf).
  if (!filter || std::strstr("float_strict", filter)) {
    const std::wstring conf = dir + L"dxup.conf";
    int code = -1;
    if (FILE* f = _wfopen(conf.c_str(), L"w")) {
      std::fputs("d3d9.floatEmulation = strict\n", f);
      std::fclose(f);
      code = runSelf("--float-strict-child");
      DeleteFileW(conf.c_str());
    }
    const bool ok = code == 0;
    std::printf("%s %-20s mul, mad, dp3 with d3d9.floatEmulation = strict (child exit %d)\n", ok ? "ok  " : "FAIL", "float_strict",
                code);
    ok ? passed++ : failed++;
  }
  // The scenes again with the calls made on DXUP's worker thread
  // (d3d9.workerThread, a child with dxup.conf).
  if (!filter || std::strstr("worker_thread", filter)) {
    const std::wstring conf = dir + L"dxup.conf";
    int code = -1;
    if (FILE* f = _wfopen(conf.c_str(), L"w")) {
      std::fputs("d3d9.workerThread = true\n", f);
      std::fclose(f);
      code = runSelf("--worker-child", 600000);
      DeleteFileW(conf.c_str());
    }
    const bool ok = code == 0;
    std::printf("%s %-20s every scene with d3d9.workerThread (child exit %d: scenes differing)\n", ok ? "ok  " : "FAIL",
                "worker_thread", code);
    ok ? passed++ : failed++;
  }
  // The scenes again with the fixed-function pixel shader compiled for each
  // setup before its draw, as a game gets it soon after the first one.
  // dxup_screenshot.txt beside the DLLs: the next presented picture goes to
  // the PNG it names (on the way the backend choice takes: default D3D12
  // itself, DXUP_D3D9_BACKEND = d3d11 through DXUP's DXGI swap chain).
  if (!filter || std::strstr("screenshot", filter)) {
    const std::wstring marker = dir + L"dxup_screenshot.txt";
    const std::wstring shot = dir + L"d3d9_test_shot.png";
    DeleteFileW(shot.c_str());
    std::string detail = "no device";
    bool ok = false;
    IDirect3D9* d3d = dxup.create(D3D_SDK_VERSION);
    HWND window = createWindow();
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.hDeviceWindow = window;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9* device = nullptr;
    if (d3d && SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
      for (int frame = 0; frame < 200 && GetFileAttributesW(shot.c_str()) == INVALID_FILE_ATTRIBUTES; frame++) {
        if (frame == 5) {
          if (FILE* f = _wfopen(marker.c_str(), L"w")) {
            std::fputs("d3d9_test_shot.png", f);
            std::fclose(f);
          }
        }
        device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff2060a0u, 1.0f, 0);
        device->Present(nullptr, nullptr, nullptr, nullptr);
        Sleep(15);
      }
      device->Release();
      // (The PNG is written on a thread of its own.)
      for (int wait = 0; wait < 100 && GetFileAttributesW(shot.c_str()) == INVALID_FILE_ATTRIBUTES; wait++)
        Sleep(30);
      Sleep(200);
      unsigned char head[8] = {};
      size_t read = 0;
      long size = 0;
      if (FILE* f = _wfopen(shot.c_str(), L"rb")) {
        read = std::fread(head, 1, sizeof(head), f);
        std::fseek(f, 0, SEEK_END);
        size = std::ftell(f);
        std::fclose(f);
      }
      ok = read == 8 && std::memcmp(head, "\x89PNG\r\n\x1a\n", 8) == 0 && size > 64;
      detail = ok ? "PNG of " + std::to_string(size) + " bytes" : read ? "not a PNG" : "no picture written";
    }
    if (d3d) d3d->Release();
    DestroyWindow(window);
    DeleteFileW(marker.c_str());
    DeleteFileW(shot.c_str());
    std::printf("%s %-20s %s\n", ok ? "ok  " : "FAIL", "screenshot", detail.c_str());
    ok ? passed++ : failed++;
  }
  if (!filter || std::strstr("ffp_variants", filter)) {
    const std::wstring marker = dir + L"dxup_ffp_wait.txt";
    int code = -1;
    if (FILE* f = _wfopen(marker.c_str(), L"w")) {
      std::fclose(f);
      code = runSelf("--worker-child", 600000);
      DeleteFileW(marker.c_str());
    }
    const bool ok = code == 0;
    std::printf("%s %-20s every scene with specialized fixed-function pixel shaders (child exit %d: scenes differing)\n", ok ? "ok  " : "FAIL",
                "ffp_variants", code);
    ok ? passed++ : failed++;
  }
  // What leaves objects out is logged with saved frames on: a draw DXUP
  // could not draw and a failed call (a child with dxup_frame_dump.txt).
  if (!filter || std::strstr("dropped_report", filter)) {
    const std::wstring marker = dir + L"dxup_frame_dump.txt";
    const std::wstring log = dir + L"logdxup_dxup_d3d9.log";
    int code = -1;
    bool drawLine = false, frameLine = false, callLine = false, ringLine = false, occlusionLine = false;
    if (FILE* f = _wfopen(marker.c_str(), L"w")) {
      std::fclose(f);
      DeleteFileW(log.c_str());
      code = runSelf("--dropped-child");
      DeleteFileW(marker.c_str());
      if (FILE* l = _wfopen(log.c_str(), L"r")) {
        char line[2048];
        while (std::fgets(line, sizeof(line), l)) {
          drawLine |= std::strstr(line, "a draw was not drawn: no vertex declaration") != nullptr;
          frameLine |= std::strstr(line, "draws not drawn (1 without declaration)") != nullptr;
          callLine |= std::strstr(line, "call failed with D3DERR_INVALIDCALL: CreateTexture 64x64") != nullptr
                   && std::strstr(line, "A8R8G8B8, pool 2") != nullptr;
          ringLine |= std::strstr(line, "did not fit") != nullptr;
          occlusionLine |= std::strstr(line, "nearly every occlusion query saw no pixel (now 20 of 20)") != nullptr;
        }
        std::fclose(l);
      }
      // The child's frames are saved as images.
      for (const wchar_t* name : { L"dxup_frame_60.bmp", L"dxup_frame_300.bmp" })
        DeleteFileW((dir + name).c_str());
    }
    const bool ok = code == 0 && drawLine && frameLine && callLine && !ringLine && occlusionLine;
    std::printf("%s %-20s draw line %d, frame line %d, failed call %d, large draw %s, occlusion line %d (child exit %d)\n",
                ok ? "ok  " : "FAIL", "dropped_report", drawLine, frameLine, callLine, ringLine ? "dropped" : "drawn",
                occlusionLine, code);
    ok ? passed++ : failed++;
  }
  // DXUP's self-test of texture formats and vertex element types against
  // Direct3D 9 (with diagnostics on): nothing differs.
  if (!filter || std::strstr("self_test", filter)) {
    const std::wstring marker = dir + L"dxup_frame_dump.txt";
    const std::wstring log = dir + L"logdxup_dxup_d3d9.log";
    int code = -1, differing = 0;
    bool formats = false, types = false;
    if (FILE* f = _wfopen(marker.c_str(), L"w")) {
      std::fclose(f);
      DeleteFileW(log.c_str());
      code = runSelf("--selftest-child");
      DeleteFileW(marker.c_str());
      if (FILE* l = _wfopen(log.c_str(), L"r")) {
        char line[2048];
        while (std::fgets(line, sizeof(line), l)) {
          formats |= std::strstr(line, "texture formats read as with Direct3D 9") != nullptr;
          types |= std::strstr(line, "vertex element types read as with Direct3D 9") != nullptr;
          if (std::strstr(line, "glitch: self-test:")) {
            differing++;
            std::printf("     %s", std::strstr(line, "self-test:"));
          }
        }
        std::fclose(l);
      }
    }
    const bool ok = code == 0 && formats && types && !differing;
    std::printf("%s %-20s texture formats %s, vertex element types %s, %d differences (child exit %d)\n", ok ? "ok  " : "FAIL",
                "self_test", formats ? "ok" : "not checked", types ? "ok" : "not checked", differing, code);
    ok ? passed++ : failed++;
  }
  // Full screen on a scaled monitor (requested by name: covers the screen).
  if (filter && std::strstr("dpi_fullscreen", filter)) {
    const int code = runSelf("--dpi-child");
    if (code == 3) {
      std::printf("skip %-20s the monitor is not scaled\n", "dpi_fullscreen");
    } else {
      const bool ok = code == 0;
      std::printf("%s %-20s %s\n", ok ? "ok  " : "FAIL", "dpi_fullscreen",
        code == 0 ? "per-monitor DPI aware, window covers the monitor" : code == 1 ? "not DPI aware"
          : code == 2 ? "window not the monitor's size" : "no device");
      ok ? passed++ : failed++;
    }
  }
  // A full screen window restored (requested by name: covers the screen).
  if (filter && std::strstr("window_restore", filter)) {
    const int code = windowRestore(dxup);
    const int native = dxupOnly ? 0 : windowRestore(windows);
    const char* text[] = { "style restored", "not restored after Reset", "not restored after Release", "no device" };
    const bool ok = code == 0 && native == 0;
    std::printf("%s %-20s DXUP: %s, Windows: %s\n", ok ? "ok  " : "FAIL", "window_restore", text[code],
      dxupOnly ? "not run" : text[native]);
    ok ? passed++ : failed++;
  }
  if (skipped)
    std::printf("%d passed, %d failed, %d skipped\n", passed, failed, skipped);
  else
    std::printf("%d passed, %d failed\n", passed, failed);
  return failed ? 1 : 0;
}
