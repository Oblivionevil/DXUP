// Direct3D 9 translation benchmarks: the vocabulary a Direct3D 9 game builds
// its frame from and Direct3D 12 does not have - fixed-function vertex
// processing, texture stage states, state blocks, Lock/Unlock, the managed
// pool, Direct3D 9's own occlusion queries - and what DXUP's translation of
// each costs per call.
//
// Direct3D 9 has no timestamp queries, so a GPU cost here is the wall time of
// a frame the device's event query drains (bench_d3d9_common.h), and a
// per-call cost is the time the calling thread spends in the API with the GPU
// drained after each sample. Both are what a Direct3D 9 game itself can see:
// a stall in a translation layer shows up as either.
//
// Five ids below measure different work than they did in the first version of
// this file, so a result recorded before that change is not a baseline for them:
// translate.d3d9_fvf draws an object-space (D3DFVF_XYZ) stream through world,
// view and projection instead of a pre-transformed one whose world change was
// inert; translate.d3d9_stateblock times Apply alone, with the D3DSBT_ALL
// capture moved out of the timed region; translate.d3d9_mipchain draws a
// 16x16-pixel quad with a linear mip filter, so the levels past the first are
// sampled, where it drew a 64x64 quad with no mip filtering; and
// translate.d3d9_swapchain presented to a shown, composed window, while
// translate.d3d8_fvf presented inside the timed body every 4096 draws rather
// than once after all of them.
//
// Two of those ids changed shape again in the pass that made their series
// usable, so a result recorded before it is not a baseline for either:
// translate.d3d8_fvf's present is outside the timed interval now (one per
// sample, never inside the draws) where it was one draw in 4096, and
// translate.d3d9_swapchain skips a drained series it cannot repeat where it used
// to record one. No id, unit or manifest entry changed.
//
// Metric ids are the contract with bench_manifest.json and must not change.
#include "bench_d3d9_common.h"

#include "../../d3d8/d3d8_types.h"

namespace bench9 {

  // bench_common.h's smart pointer, in the namespace the suites below use.
  using bench::ComPtr;

  namespace {

    // ---- Vertex formats the fixed-function suites draw ----

    // A pre-transformed vertex with a diffuse colour and one texture coordinate
    // set: the fixed-function vocabulary of a Direct3D 9 sprite path.
    struct TlVertex {
      float x, y, z, rhw;
      DWORD color;
      float u, v;
    };

    // The same vertex without the colour, for the suites whose FVF names only
    // a texture coordinate set: a channel the FVF omits reads white in
    // Direct3D 9, which is what makes the modulate in stage 0 the texture.
    struct TlTexVertex {
      float x, y, z, rhw;
      float u, v;
    };

    // An object-space vertex: Direct3D 9 applies world, view and projection to
    // a D3DFVF_XYZ stream and to no other, so this is the stream whose draw
    // goes through the fixed-function vertex processing itself.
    struct WorldVertex {
      float x, y, z;
      float u, v;
    };

    constexpr DWORD kTexFvf = D3DFVF_XYZRHW | D3DFVF_TEX1;
    constexpr DWORD kColorTexFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
    constexpr DWORD kWorldFvf = D3DFVF_XYZ | D3DFVF_TEX1;

    // Where the per-draw suites cover the back buffer: real geometry on the
    // back buffer, 64x64 pixels of it, so a sample is the translation's CPU
    // cost rather than the GPU's pixel fill.
    constexpr float kQuadLeft = 16.0f;
    constexpr float kQuadTop = 16.0f;
    constexpr float kQuadRight = 80.0f;
    constexpr float kQuadBottom = 80.0f;

    // The first failing call of a timed series, with the call's name. A body
    // that could not issue its work must never reach the recorder as a sample:
    // a benchmark that measured nothing fails instead of reporting 0.000.
    struct ApiFailure {
      bool failed = false;
      HRESULT result = D3D_OK;
      const char* call = "";

      void observe(HRESULT hr, const char* name) {
        if (FAILED(hr) && !failed) {
          failed = true;
          result = hr;
          call = name;
        }
      }

      void describe(std::string& error) const {
        error = bench::formatString("%s failed: %s", call, bench::formatHResult(result).c_str());
      }
    };

    // ---- Objects the fixed-function suites share ----

    struct FixedFunctionSetup {
      ComPtr<IDirect3DVertexBuffer9> vertices;
      ComPtr<IDirect3DIndexBuffer9> indices;
      ComPtr<IDirect3DTexture9> first;    // the two textures the draws alternate
      ComPtr<IDirect3DTexture9> second;
      D3DMATRIX world[2];                 // the transforms a draw switches to
    };

    struct ShaderSetup {
      ComPtr<IDirect3DVertexBuffer9> vertices;
      ComPtr<IDirect3DIndexBuffer9> indices;
      ComPtr<IDirect3DVertexDeclaration9> declaration;
      ComPtr<IDirect3DTexture9> texture;
      ComPtr<IDirect3DVertexShader9> vertexShader;
      ComPtr<IDirect3DPixelShader9> pixelShader;
    };

    // A managed checkerboard: the drawn texture, and sampling it is the same
    // work whatever implementation answers.
    bool createCheckerTexture(IDirect3DDevice9* device, UINT size, ComPtr<IDirect3DTexture9>& texture,
                              std::string& error) {
      HRESULT hr = device->CreateTexture(size, size, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
        texture.GetAddressOf(), nullptr);
      if (FAILED(hr)) {
        error = bench::formatString("CreateTexture(%ux%u) failed: %s", size, size,
          bench::formatHResult(hr).c_str());
        return false;
      }
      D3DLOCKED_RECT locked = {};
      if (FAILED(hr = texture->LockRect(0, &locked, nullptr, 0))) {
        error = bench::formatString("LockRect(%ux%u) failed: %s", size, size, bench::formatHResult(hr).c_str());
        return false;
      }
      BYTE* row = static_cast<BYTE*>(locked.pBits);
      for (UINT y = 0; y < size; y++, row += locked.Pitch) {
        DWORD* texels = reinterpret_cast<DWORD*>(row);
        for (UINT x = 0; x < size; x++)
          texels[x] = ((x / 2 + y / 2) & 1) ? 0xffffe0d0u : 0xff204060u;
      }
      texture->UnlockRect(0);
      return true;
    }

    // One static quad in screen space.
    bool createQuadBuffer(IDirect3DDevice9* device, float left, float top, float right, float bottom,
                          ComPtr<IDirect3DVertexBuffer9>& vertices, std::string& error) {
      const TlTexVertex quad[4] = {
        { left, top, 0.5f, 1.0f, 0.0f, 0.0f }, { right, top, 0.5f, 1.0f, 1.0f, 0.0f },
        { left, bottom, 0.5f, 1.0f, 0.0f, 1.0f }, { right, bottom, 0.5f, 1.0f, 1.0f, 1.0f },
      };
      HRESULT hr = device->CreateVertexBuffer(UINT(sizeof(quad)), 0, kTexFvf, D3DPOOL_MANAGED,
        vertices.GetAddressOf(), nullptr);
      if (FAILED(hr)) {
        error = "CreateVertexBuffer(quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      void* data = nullptr;
      if (FAILED(hr = vertices->Lock(0, 0, &data, 0))) {
        error = "Lock(quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      std::memcpy(data, quad, sizeof(quad));
      vertices->Unlock();
      return true;
    }

    // The quad the transform suite draws, in object space. The identity view and
    // projection leave those coordinates in clip space, so the world matrix is
    // the only transform between the stream and the back buffer.
    bool createWorldQuad(IDirect3DDevice9* device, ComPtr<IDirect3DVertexBuffer9>& vertices, std::string& error) {
      const WorldVertex quad[4] = {
        { -0.95f, 0.95f, 0.5f, 0.0f, 0.0f }, { -0.85f, 0.95f, 0.5f, 1.0f, 0.0f },
        { -0.95f, 0.75f, 0.5f, 0.0f, 1.0f }, { -0.85f, 0.75f, 0.5f, 1.0f, 1.0f },
      };
      HRESULT hr = device->CreateVertexBuffer(UINT(sizeof(quad)), 0, kWorldFvf, D3DPOOL_MANAGED,
        vertices.GetAddressOf(), nullptr);
      if (FAILED(hr)) {
        error = "CreateVertexBuffer(object-space quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      void* data = nullptr;
      if (FAILED(hr = vertices->Lock(0, 0, &data, 0))) {
        error = "Lock(object-space quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      std::memcpy(data, quad, sizeof(quad));
      vertices->Unlock();
      return true;
    }

    // The two triangles over a quad.
    bool createQuadIndices(IDirect3DDevice9* device, ComPtr<IDirect3DIndexBuffer9>& indices, std::string& error) {
      const WORD triangles[6] = { 0, 1, 2, 2, 1, 3 };
      HRESULT hr = device->CreateIndexBuffer(UINT(sizeof(triangles)), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16,
        D3DPOOL_MANAGED, indices.GetAddressOf(), nullptr);
      if (FAILED(hr)) {
        error = "CreateIndexBuffer(quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      void* data = nullptr;
      if (FAILED(hr = indices->Lock(0, 0, &data, 0))) {
        error = "Lock(quad indices) failed: " + bench::formatHResult(hr);
        return false;
      }
      std::memcpy(data, triangles, sizeof(triangles));
      indices->Unlock();
      return true;
    }

    // Everything the fixed-function suites bind, plus every stage 0 state they
    // draw against, built once per suite so a sample times only its own calls.
    // The stage arguments are set here rather than inherited from the suite
    // before: one that draws the diffuse channel must not decide whether the
    // texture below is sampled at all, and a suite must report the same number
    // whichever suites ran ahead of it.
    bool createFixedFunctionSetup(Context& context, FixedFunctionSetup& setup, std::string& error) {
      IDirect3DDevice9* device = context.device();
      if (!createQuadBuffer(device, kQuadLeft, kQuadTop, kQuadRight, kQuadBottom, setup.vertices, error)
       || !createQuadIndices(device, setup.indices, error)
       || !createCheckerTexture(device, 64, setup.first, error)
       || !createCheckerTexture(device, 32, setup.second, error))
        return false;

      // Two world transforms, picked per draw: a state change between draws is
      // what a game's scene graph is made of, and what may not be hoisted. The
      // second moves the quad a twentieth of the back buffer along x, which the
      // transform suite still draws on screen.
      for (int i = 0; i < 2; i++) {
        std::memset(&setup.world[i], 0, sizeof(D3DMATRIX));
        setup.world[i]._11 = 1.0f;
        setup.world[i]._22 = 1.0f;
        setup.world[i]._33 = 1.0f;
        setup.world[i]._44 = 1.0f;
        setup.world[i]._41 = i ? 0.05f : 0.0f;
      }

      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
      device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
      device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
      // Nearest filtering: the filter is the GPU's, and a bilinear tap is not
      // what these metrics name.
      for (int stage = 0; stage < 2; stage++) {
        const DWORD index = DWORD(stage);
        device->SetSamplerState(index, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        device->SetSamplerState(index, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        device->SetSamplerState(index, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        device->SetSamplerState(index, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        device->SetSamplerState(index, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        device->SetTextureStageState(index, D3DTSS_COLOROP, stage == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE);
        device->SetTextureStageState(index, D3DTSS_COLORARG1, stage == 0 ? D3DTA_TEXTURE : D3DTA_CURRENT);
        device->SetTextureStageState(index, D3DTSS_COLORARG2, D3DTA_CURRENT);
        device->SetTextureStageState(index, D3DTSS_ALPHAOP, stage == 0 ? D3DTOP_MODULATE : D3DTOP_DISABLE);
        device->SetTextureStageState(index, D3DTSS_ALPHAARG1, stage == 0 ? D3DTA_TEXTURE : D3DTA_CURRENT);
        device->SetTextureStageState(index, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
      }
      return true;
    }

    // The FVF, the stream, the quad's indices and the texture of stage 0: the
    // state a fixed-function draw is issued against.
    void bindFixedFunctionQuad(IDirect3DDevice9* device, const FixedFunctionSetup& setup) {
      device->SetFVF(kTexFvf);
      device->SetStreamSource(0, setup.vertices.Get(), 0, UINT(sizeof(TlTexVertex)));
      device->SetIndices(setup.indices.Get());
      device->SetTexture(0, setup.first.Get());
    }

    // The clip-space quad the shader suites draw. A vertex shader is active, so
    // the stream carries a declaration instead of an FVF.
    bool createShaderSetup(Context& context, ShaderSetup& setup, std::string& error) {
      IDirect3DDevice9* device = context.device();
      const D3DVERTEXELEMENT9 elements[] = {
        { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
        { 0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
        D3DDECL_END(),
      };
      HRESULT hr = device->CreateVertexDeclaration(elements, setup.declaration.GetAddressOf());
      if (FAILED(hr)) {
        error = "CreateVertexDeclaration failed: " + bench::formatHResult(hr);
        return false;
      }
      // Positions in clip space and the identity projection the constants
      // carry: the same small rectangle the fixed-function suites draw.
      struct ShaderVertex {
        float x, y, z;
        float u, v;
      };
      const ShaderVertex quad[4] = {
        { -0.975f, 0.956f, 0.5f, 0.0f, 0.0f }, { -0.875f, 0.956f, 0.5f, 1.0f, 0.0f },
        { -0.975f, 0.778f, 0.5f, 0.0f, 1.0f }, { -0.875f, 0.778f, 0.5f, 1.0f, 1.0f },
      };
      if (FAILED(hr = device->CreateVertexBuffer(UINT(sizeof(quad)), 0, 0, D3DPOOL_MANAGED,
            setup.vertices.GetAddressOf(), nullptr))) {
        error = "CreateVertexBuffer(shader quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      void* data = nullptr;
      if (FAILED(hr = setup.vertices->Lock(0, 0, &data, 0))) {
        error = "Lock(shader quad) failed: " + bench::formatHResult(hr);
        return false;
      }
      std::memcpy(data, quad, sizeof(quad));
      setup.vertices->Unlock();
      if (!createQuadIndices(device, setup.indices, error) || !createCheckerTexture(device, 64, setup.texture, error))
        return false;

      device->SetRenderState(D3DRS_LIGHTING, FALSE);
      device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
      device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
      device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
      device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);

      device->SetVertexDeclaration(setup.declaration.Get());
      device->SetStreamSource(0, setup.vertices.Get(), 0, UINT(sizeof(ShaderVertex)));
      device->SetIndices(setup.indices.Get());
      device->SetTexture(0, setup.texture.Get());
      return true;
    }

    // ---- Shader sources ----

    // The vs_2_0 of the constants suite: it reads all fifty constant registers
    // the suite writes. A register the shader does not read may legitimately be
    // dropped before Direct3D 12, which would hide the cost the metric names,
    // so the colour below sums every one of them.
    std::string vertexConstantsSource() {
      std::string source = "float4x4 worldViewProj : register(c0);\n";
      for (int i = 0; i < 46; i++)
        source += bench::formatString("float4 p%d : register(c%d);\n", i, i + 4);
      source +=
        "struct VO {\n"
        "  float4 position : POSITION;\n"
        "  float4 color : COLOR0;\n"
        "  float2 uv : TEXCOORD0;\n"
        "};\n"
        "VO main(float3 position : POSITION, float2 uv : TEXCOORD0) {\n"
        "  VO output;\n"
        "  output.position = mul(float4(position, 1.0), worldViewProj);\n"
        "  output.color = (";
      for (int i = 0; i < 46; i++)
        source += bench::formatString(i ? " + p%d" : "p%d", i);
      source += ") * 0.02;\n  output.uv = uv;\n  return output;\n}\n";
      return source;
    }

    // The ps_2_0 of the constants suite, reading all eight of its registers.
    std::string pixelConstantsSource() {
      // SamplerState, not the deprecated sampler2D: the harness compiles with
      // D3DCOMPILE_ENABLE_STRICTNESS, which rejects sampler2D with X3086 before
      // the shader can ever run. tex2D works with both, so the ps_2_0 output is
      // the same.
      std::string source = "SamplerState tex0 : register(s0);\nfloat4 tint : register(c0);\n";
      for (int i = 0; i < 7; i++)
        source += bench::formatString("float4 q%d : register(c%d);\n", i, i + 1);
      source +=
        "float4 main(float4 color : COLOR0, float2 uv : TEXCOORD0) : COLOR {\n"
        "  float4 sum = tint";
      for (int i = 0; i < 7; i++)
        source += bench::formatString(" + q%d", i);
      source += ";\n  return tex2D(tex0, uv) * color + sum * 0.01;\n}\n";
      return source;
    }

    // The shader pair the CreateVertexShader/CreatePixelShader suite builds.
    const char* compileVsSource() {
      return R"(
struct VO {
  float4 position : POSITION;
  float2 uv : TEXCOORD0;
};
VO main(float3 position : POSITION, float2 uv : TEXCOORD0) {
  VO output;
  output.position = float4(position, 1.0);
  output.uv = uv;
  return output;
}
)";
    }

    const char* compilePsSource() {
      return R"(
SamplerState tex0 : register(s0);
float4 main(float2 uv : TEXCOORD0) : COLOR { return tex2D(tex0, uv); }
)";
    }

    // ---- Direct3D 8 through its own DLL ----

    using Direct3DCreate8Function = IDirect3D8*(WINAPI*)(UINT);

    // A module loaded for the run-time route and released on every path out of
    // the suite, the skips included: a translation layer's d3d8.dll must not stay
    // resident for the suites after this one. Declared before the interfaces it
    // hands out, so it outlives them.
    struct LoadedModule {
      HMODULE handle = nullptr;

      ~LoadedModule() {
        if (handle)
          FreeLibrary(handle);
      }
    };

    constexpr const char* kD3d8WindowClass = "DxupBenchD3d8Window";

    // The window the Direct3D 8 device presents into. The benchmark's own
    // window is held by the Direct3D 9 device's swap chain, and two devices on
    // one window is not something either runtime promises.
    struct D3d8Window {
      HWND handle = nullptr;
      bool registered = false;

      ~D3d8Window() {
        if (handle)
          DestroyWindow(handle);
        if (registered)
          UnregisterClassA(kD3d8WindowClass, GetModuleHandleA(nullptr));
      }

      bool create(UINT width, UINT height) {
        WNDCLASSEXA windowClass = {};
        windowClass.cbSize = sizeof(windowClass);
        windowClass.lpfnWndProc = DefWindowProcA;
        windowClass.hInstance = GetModuleHandleA(nullptr);
        windowClass.lpszClassName = kD3d8WindowClass;
        if (RegisterClassExA(&windowClass)) {
          registered = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
          return false;
        }
        handle = CreateWindowExA(0, kD3d8WindowClass, "DXUP Direct3D 8 benchmark", WS_OVERLAPPEDWINDOW,
          CW_USEDEFAULT, CW_USEDEFAULT, int(width), int(height), nullptr, nullptr, GetModuleHandleA(nullptr),
          nullptr);
        if (!handle)
          return false;
        ShowWindow(handle, SW_HIDE);
        return true;
      }
    };

    // The path of the module a call reached: which d3d8.dll answered is the
    // evidence that a Direct3D 8 number was measured on this implementation.
    std::string modulePath(HMODULE module) {
      char path[MAX_PATH * 2] = {};
      const DWORD length = GetModuleFileNameA(module, path, DWORD(sizeof(path)));
      return length > 0 ? std::string(path, length) : std::string("unknown");
    }

  } // namespace

  // ---------------------------------------------------------------------------
  // translate.d3d9_fvf
  //
  // Fixed-function vertex processing: SetFVF and an FVF draw with no vertex or
  // pixel shader bound. Direct3D 12 has no fixed-function pipeline, so DXUP
  // generates the vertex and pixel shaders for the FVF and the render state
  // that folds into them, looks the pipeline up and uploads the transform
  // constants the generated shader reads, per draw. A game pays that thousands
  // of times a frame and the shader creation once.
  //
  // The stream is object space (D3DFVF_XYZ): Direct3D 9 applies world, view and
  // projection only to a transformed stream, so a pre-transformed FVF would
  // bypass the vertex processing this metric names and leave the world change
  // below inert. View and projection are the identity, which leaves the object
  // coordinates in clip space and the world transform's translation visible on
  // the back buffer.
  bool translateD3d9Fvf(Context& context, std::string& error) {
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    if (!createWorldQuad(device, setup.vertices, error))
      return false;
    device->SetFVF(kWorldFvf);
    device->SetStreamSource(0, setup.vertices.Get(), 0, UINT(sizeof(WorldVertex)));
    device->SetIndices(setup.indices.Get());
    device->SetTransform(D3DTS_VIEW, &setup.world[0]);
    device->SetTransform(D3DTS_PROJECTION, &setup.world[0]);
    device->SetTransform(D3DTS_WORLD, &setup.world[0]);
    constexpr unsigned kIterations = 20000;
    ApiFailure failure;
    double cycles = 0.0;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        // Every sixteen draws another world transform: the state a translation
        // may not treat as constant for the whole sample.
        if ((i & 15) == 0) {
          const HRESULT transformed = device->SetTransform(D3DTS_WORLD, &setup.world[(i >> 4) & 1]);
          if (FAILED(transformed)) {
            failure.observe(transformed, "SetTransform");
            return;
          }
        }
        const HRESULT textured = device->SetTexture(0, (i & 1) ? setup.second.Get() : setup.first.Get());
        if (FAILED(textured)) {
          failure.observe(textured, "SetTexture");
          return;
        }
        const HRESULT drawn = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
        if (FAILED(drawn))
          failure.observe(drawn, "DrawIndexedPrimitive");
      }, &cycles);
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_fvf.ms_per_draw", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    context.recorder().noteNumber("translate.d3d9_fvf.app_cycles_per_draw", cycles);
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_texture_stage
  //
  // Texture stage state churn: Direct3D 9's fixed-function sampler model, which
  // Direct3D 12 expresses as the blend or shade of a pixel shader and the
  // sampler state of one pipeline state object. Alternating the color and alpha
  // operations of stage 0 between draws, with the texture the stage samples,
  // measures what a game's material switch costs when the translation has to
  // look up or build a pipeline state per change.
  bool translateD3d9TextureStage(Context& context, std::string& error) {
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    bindFixedFunctionQuad(device, setup);
    constexpr unsigned kIterations = 20000;
    ApiFailure failure;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        const bool alternate = (i & 1) != 0;
        IDirect3DTexture9* texture = alternate ? setup.second.Get() : setup.first.Get();
        HRESULT hr = device->SetTextureStageState(0, D3DTSS_COLOROP, alternate ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE);
        if (FAILED(hr)) {
          failure.observe(hr, "SetTextureStageState(COLOROP)");
          return;
        }
        if (FAILED(hr = device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE))) {
          failure.observe(hr, "SetTextureStageState(COLORARG1)");
          return;
        }
        if (FAILED(hr = device->SetTextureStageState(0, D3DTSS_COLORARG2, alternate ? D3DTA_CURRENT : D3DTA_DIFFUSE))) {
          failure.observe(hr, "SetTextureStageState(COLORARG2)");
          return;
        }
        if (FAILED(hr = device->SetTextureStageState(0, D3DTSS_ALPHAOP, alternate ? D3DTOP_SELECTARG1 : D3DTOP_MODULATE))) {
          failure.observe(hr, "SetTextureStageState(ALPHAOP)");
          return;
        }
        if (FAILED(hr = device->SetTexture(0, texture))) {
          failure.observe(hr, "SetTexture");
          return;
        }
        if (FAILED(hr = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2)))
          failure.observe(hr, "DrawIndexedPrimitive");
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_texture_stage.ms_per_draw", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_constants
  //
  // Vertex and pixel shader constants set Direct3D 9 style: two hundred floats
  // of vertex constants and thirty-two of pixel constants per draw, which D3D9
  // games emit as matrices, bone palettes and light arrays. Direct3D 12 wants
  // them in a constant buffer at a descriptor's offset, so the translation
  // packs and uploads per draw - the place a D3D11 optimization is most likely
  // to regress the D3D9 path, and the reason the shader reads every register
  // the suite writes.
  bool translateD3d9Constants(Context& context, std::string& error) {
    ShaderSetup setup;
    if (!createShaderSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    bench::ShaderCompiler compiler;
    if (!compiler.available()) {
      error = "SKIP: no D3D shader compiler";
      return false;
    }
    const std::string vertexSource = vertexConstantsSource();
    const std::string pixelSource = pixelConstantsSource();
    ComPtr<ID3DBlob> vertexBytecode;
    ComPtr<ID3DBlob> pixelBytecode;
    if (!compiler.compile(vertexSource.c_str(), "main", "vs_2_0", vertexBytecode, error)
     || !compiler.compile(pixelSource.c_str(), "main", "ps_2_0", pixelBytecode, error))
      return false;
    HRESULT hr = device->CreateVertexShader(static_cast<const DWORD*>(vertexBytecode->GetBufferPointer()),
      setup.vertexShader.GetAddressOf());
    if (FAILED(hr)) {
      error = "CreateVertexShader(vs_2_0) failed: " + bench::formatHResult(hr);
      return false;
    }
    if (FAILED(hr = device->CreatePixelShader(static_cast<const DWORD*>(pixelBytecode->GetBufferPointer()),
          setup.pixelShader.GetAddressOf()))) {
      error = "CreatePixelShader(ps_2_0) failed: " + bench::formatHResult(hr);
      return false;
    }
    device->SetVertexShader(setup.vertexShader.Get());
    device->SetPixelShader(setup.pixelShader.Get());

    // The constant data: an identity projection in c0-c3 and forty-six
    // registers of parameters after it, plus the pixel shader's eight.
    float vertexConstants[50 * 4] = {};
    for (int i = 0; i < 50 * 4; i++)
      vertexConstants[i] = 1.0f;
    for (int row = 0; row < 4; row++) {
      for (int column = 0; column < 4; column++)
        vertexConstants[row * 4 + column] = row == column ? 1.0f : 0.0f;
    }
    float pixelConstants[8 * 4] = {};
    for (int i = 0; i < 8 * 4; i++)
      pixelConstants[i] = 0.5f;

    constexpr unsigned kIterations = 10000;
    ApiFailure failure;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        // One register changes per draw, as an object's matrix does: identical
        // uploads may legitimately be skipped, a changed one may not.
        vertexConstants[16] = 0.5f + float(i & 7) * 0.0625f;
        pixelConstants[0] = float(i & 3) * 0.25f;
        HRESULT call = device->SetVertexShaderConstantF(0, vertexConstants, 50);
        if (FAILED(call)) {
          failure.observe(call, "SetVertexShaderConstantF");
          return;
        }
        if (FAILED(call = device->SetPixelShaderConstantF(0, pixelConstants, 8))) {
          failure.observe(call, "SetPixelShaderConstantF");
          return;
        }
        if (FAILED(call = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2)))
          failure.observe(call, "DrawIndexedPrimitive");
      });
    device->SetVertexShader(nullptr);
    device->SetPixelShader(nullptr);
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_constants.ms_per_draw", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_stateblock
  //
  // State blocks: the Direct3D 9 idiom for a material, captured once at load
  // time and applied per object. Capture is outside the timed region on
  // purpose: a D3DSBT_ALL capture walks the whole device state, which a game
  // does once when it loads a material set, while Apply is what it does per
  // object, and one number covering both would attribute neither. Applying
  // replays every captured state through the front end, which is where a
  // translation that re-validates each state separately pays where it should
  // not. Two sets are captured and alternated, as a game switching between two
  // materials does.
  //
  // This is the only suite of the group whose timed region holds no draw, so its
  // number is not comparable with one that does: a translation that defers
  // state validation to draw time pays it there and not here.
  bool translateD3d9StateBlock(Context& context, std::string& error) {
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    // The state both sets share: the stream, the FVF and the two triangles.
    device->SetFVF(kTexFvf);
    device->SetStreamSource(0, setup.vertices.Get(), 0, UINT(sizeof(TlTexVertex)));
    device->SetIndices(setup.indices.Get());

    // The two sets the series alternates, captured here and applied there.
    ComPtr<IDirect3DStateBlock9> blended;
    ComPtr<IDirect3DStateBlock9> opaque;

    // The first set: blended, the first texture and the first world transform.
    device->SetTexture(0, setup.first.Get());
    device->SetTransform(D3DTS_WORLD, &setup.world[0]);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
    device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    HRESULT hr = device->CreateStateBlock(D3DSBT_ALL, blended.GetAddressOf());
    if (FAILED(hr)) {
      error = "CreateStateBlock(D3DSBT_ALL) failed: " + bench::formatHResult(hr);
      return false;
    }
    if (FAILED(hr = blended->Capture())) {
      error = "IDirect3DStateBlock9::Capture failed: " + bench::formatHResult(hr);
      return false;
    }

    // The second set: opaque, the other texture, the other transform and a
    // stage that passes the texture through.
    device->SetTexture(0, setup.second.Get());
    device->SetTransform(D3DTS_WORLD, &setup.world[1]);
    device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    if (FAILED(hr = device->CreateStateBlock(D3DSBT_ALL, opaque.GetAddressOf()))) {
      error = "CreateStateBlock(D3DSBT_ALL) failed: " + bench::formatHResult(hr);
      return false;
    }
    if (FAILED(hr = opaque->Capture())) {
      error = "IDirect3DStateBlock9::Capture failed: " + bench::formatHResult(hr);
      return false;
    }

    constexpr unsigned kIterations = 5000;
    ApiFailure failure;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        IDirect3DStateBlock9* block = (i & 1) ? opaque.Get() : blended.Get();
        const HRESULT applied = block->Apply();
        if (FAILED(applied))
          failure.observe(applied, "IDirect3DStateBlock9::Apply");
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_stateblock.ms_per_apply", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_lock_unlock
  //
  // A dynamic vertex buffer updated the Direct3D 9 way: Lock with DISCARD,
  // write the frame's 4 KB of vertices, Unlock, draw. Direct3D 12 has no
  // equivalent, so the translation renames or recycles an allocation per lock;
  // an implementation that allocates or waits on the GPU here is a hitch in a
  // game that streams geometry every frame.
  bool translateD3d9LockUnlock(Context& context, std::string& error) {
    constexpr UINT kBufferBytes = 64 * 1024;
    constexpr UINT kWrittenBytes = 4 * 1024;
    IDirect3DDevice9* device = context.device();
    ComPtr<IDirect3DVertexBuffer9> buffer;
    HRESULT hr = device->CreateVertexBuffer(kBufferBytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, kColorTexFvf,
      D3DPOOL_DEFAULT, buffer.GetAddressOf(), nullptr);
    if (FAILED(hr)) {
      error = bench::formatString("CreateVertexBuffer(%u, dynamic) failed: %s", kBufferBytes,
        bench::formatHResult(hr).c_str());
      return false;
    }
    // A diffuse triangle with no texture: this suite's stage state is its own,
    // and every suite that binds a texture sets the arguments it samples with.
    device->SetFVF(kColorTexFvf);
    device->SetStreamSource(0, buffer.Get(), 0, UINT(sizeof(TlVertex)));
    device->SetTexture(0, nullptr);
    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
    device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);

    constexpr unsigned kIterations = 5000;
    ApiFailure failure;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) {
        void* data = nullptr;
        HRESULT call = buffer->Lock(0, 0, &data, D3DLOCK_DISCARD);
        if (FAILED(call)) {
          failure.observe(call, "IDirect3DVertexBuffer9::Lock");
          return;
        }
        if (!data) {
          failure.observe(E_POINTER, "IDirect3DVertexBuffer9::Lock (no pointer)");
          return;
        }
        // 4 KB written: one triangle at the front and empty vertices after it,
        // so the sample is the update path and not pixel fill.
        std::memset(data, 0, kWrittenBytes);
        TlVertex* vertices = static_cast<TlVertex*>(data);
        vertices[0] = TlVertex{ kQuadLeft, kQuadTop, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f };
        vertices[1] = TlVertex{ kQuadRight, kQuadTop, 0.5f, 1.0f, 0xffc0c0c0u, 1.0f, 0.0f };
        vertices[2] = TlVertex{ kQuadLeft, kQuadBottom, 0.5f, 1.0f, 0xff808080u, 0.0f, 1.0f };
        buffer->Unlock();
        if (FAILED(call = device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1)))
          failure.observe(call, "DrawPrimitive");
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_lock_unlock.ms_per_lock", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_mipchain
  //
  // A managed texture created with a full mip chain, sampled and released. The
  // managed pool is the Direct3D 9 path a D3D12 backend has to translate: no
  // Direct3D 12 pool keeps the copy the runtime may evict, so every level, its
  // upload and its residency are the translation's work. Streaming games
  // create textures inside the frame, which is where this cost is felt.
  //
  // The draw is minified on purpose: 16x16 pixels of back buffer from a 512x512
  // texture is a 32:1 reduction, so the linear mip filter reads the levels
  // around 5 of the ten the texture has. A quad the texture's own size would
  // sample level 0 and prove nothing about the other nine.
  bool translateD3d9Mipchain(Context& context, std::string& error) {
    constexpr UINT kSize = 512;
    constexpr float kMinified = 16.0f;
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    if (!createQuadBuffer(device, kQuadLeft, kQuadTop, kQuadLeft + kMinified, kQuadTop + kMinified,
          setup.vertices, error))
      return false;
    device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
    bindFixedFunctionQuad(device, setup);
    constexpr unsigned kIterations = 128;
    ApiFailure failure;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) {
        ComPtr<IDirect3DTexture9> texture;
        // Level count 0: the whole chain, ten levels from 512x512 down to 1x1.
        HRESULT call = device->CreateTexture(kSize, kSize, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
          texture.GetAddressOf(), nullptr);
        if (FAILED(call)) {
          failure.observe(call, "CreateTexture(512x512, managed)");
          return;
        }
        if (FAILED(call = device->SetTexture(0, texture.Get()))) {
          failure.observe(call, "SetTexture");
          return;
        }
        if (FAILED(call = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2)))
          failure.observe(call, "DrawIndexedPrimitive");
        // The texture is released at the end of the iteration, while the device
        // still holds the binding the draw used: what a game streaming a
        // texture does.
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_mipchain.ms_per_texture", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_shader_compile
  //
  // CreateVertexShader and CreatePixelShader on bytecode compiled once at
  // setup: what a game pays at load time and at first use, where a translation
  // layer also builds the Direct3D 12 pipeline behind the Direct3D 9 object.
  // A hitch of hundreds of milliseconds is made of thousands of these, so the
  // per-shader number is the one to hold to account.
  bool translateD3d9ShaderCompile(Context& context, std::string& error) {
    bench::ShaderCompiler compiler;
    if (!compiler.available()) {
      error = "SKIP: no D3D shader compiler";
      return false;
    }
    ComPtr<ID3DBlob> vertexBytecode;
    ComPtr<ID3DBlob> pixelBytecode;
    if (!compiler.compile(compileVsSource(), "main", "vs_2_0", vertexBytecode, error)
     || !compiler.compile(compilePsSource(), "main", "ps_2_0", pixelBytecode, error))
      return false;
    IDirect3DDevice9* device = context.device();
    constexpr unsigned kIterations = 200;
    constexpr double kShadersPerIteration = 2.0;
    ApiFailure failure;
    std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) {
        ComPtr<IDirect3DVertexShader9> vertexShader;
        ComPtr<IDirect3DPixelShader9> pixelShader;
        HRESULT call = device->CreateVertexShader(static_cast<const DWORD*>(vertexBytecode->GetBufferPointer()),
          vertexShader.GetAddressOf());
        if (FAILED(call)) {
          failure.observe(call, "CreateVertexShader");
          return;
        }
        if (FAILED(call = device->CreatePixelShader(static_cast<const DWORD*>(pixelBytecode->GetBufferPointer()),
              pixelShader.GetAddressOf())))
          failure.observe(call, "CreatePixelShader");
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    // Per shader, not per iteration: the pair is one unit of a game's load.
    for (double& sample : samples)
      sample /= kShadersPerIteration;
    bench::record(context.recorder(), "translate", "translate.d3d9_shader_compile.ms_per_shader", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    context.recorder().noteNumber("translate.d3d9_shader_compile.shaders_per_iteration", kShadersPerIteration);
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_queries
  //
  // An occlusion query issued around a draw and waited for. Direct3D 9 games
  // cull with these every frame, and a translation that cannot answer without
  // flushing its whole queue stalls here: the metric is the round trip, which
  // is why the wait polls with D3DGETDATA_FLUSH, as a game that needs the
  // answer does.
  bool translateD3d9Queries(Context& context, std::string& error) {
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    IDirect3DDevice9* device = context.device();
    bindFixedFunctionQuad(device, setup);
    ComPtr<IDirect3DQuery9> query;
    HRESULT hr = device->CreateQuery(D3DQUERYTYPE_OCCLUSION, query.GetAddressOf());
    if (FAILED(hr)) {
      error = "CreateQuery(D3DQUERYTYPE_OCCLUSION) failed: " + bench::formatHResult(hr);
      return false;
    }
    constexpr unsigned kIterations = 2000;
    ApiFailure failure;
    // The deadline of a wait that never answers, measured once: a counter read
    // per poll would be part of what the sample measures.
    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) {
        HRESULT call = query->Issue(D3DISSUE_BEGIN);
        if (FAILED(call)) {
          failure.observe(call, "IDirect3DQuery9::Issue(BEGIN)");
          return;
        }
        if (FAILED(call = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2))) {
          failure.observe(call, "DrawIndexedPrimitive");
          return;
        }
        if (FAILED(call = query->Issue(D3DISSUE_END))) {
          failure.observe(call, "IDirect3DQuery9::Issue(END)");
          return;
        }
        // Polled with a flush and given up on after five seconds: a query that
        // never answers is a stall, and a stall is not a sample.
        LARGE_INTEGER start = {};
        QueryPerformanceCounter(&start);
        for (unsigned poll = 0;; poll++) {
          DWORD pixels = 0;
          call = query->GetData(&pixels, DWORD(sizeof(pixels)), D3DGETDATA_FLUSH);
          if (call != S_FALSE)
            break;
          if ((poll & 1023u) == 1023u) {
            LARGE_INTEGER now = {};
            QueryPerformanceCounter(&now);
            const double elapsed = double(now.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
            if (elapsed > 5000.0) {
              call = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
              break;
            }
          }
        }
        if (FAILED(call))
          failure.observe(call, "IDirect3DQuery9::GetData");
      });
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_queries.ms_per_query", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d9_swapchain
  //
  // The Direct3D 9 present path: one present per frame with the GPU drained
  // every frame, so a sample is one frame start to the next with nothing queued
  // ahead of it - the back buffer copy or flip between Direct3D 9's back buffer
  // and Direct3D 12's swap chain, and not the queue depth of the frames before
  // it. The drain is what makes the number a per-frame cost instead of a measure
  // of how full the queue happened to be, and it is not enough on its own: a
  // session that drains every frame still spreads past 100%, because what the
  // drain ends up waiting for is a present that the desktop retires on its own
  // schedule. The series is a frame-time distribution, so a comparison gates the
  // 1% low too: no change may trade a better median for worse stutter.
  //
  // What this id can and cannot see. Direct3D 9 has no way to ask whether a
  // present was paced by the display, and DXUP cannot report it either -
  // SwapChain::Present returns D3D_OK whatever the swap chain's own present
  // answered (src/d3d9/d3d9_device.cpp) - so display pacing is not observable
  // through Direct3D 9 under DXUP at all. This metric therefore cannot detect a
  // VSync or pacing regression; that is what gpu.present and
  // vendor.present_model are for, on the Direct3D 11 side where DXGI answers
  // DXGI_STATUS_OCCLUDED and the swap chain's own result reaches the caller. What
  // it measures is the cost DXUP adds outside the draw stream, per frame, on a
  // device whose queue is empty when the frame starts.
  //
  // The window is shown for the series (without taking the focus) and hidden
  // again after it: a Direct3D 9 present is only paced to the display of a
  // window the desktop composes, and a present that failed did not put a frame
  // anywhere - its time is not a frame time, so a series with a failure fails
  // the suite rather than reporting the faster frames of a lost device.
  //
  // An occluded present is the same trap behind a success code: Direct3D 9
  // answers S_PRESENT_OCCLUDED for a frame the desktop did not compose, which
  // costs nothing, so a headless or remote session would record 280 submit
  // times as frame times and pass. That accounting stays for the implementations
  // that do report it; under DXUP it never fires, which is the last hook left.
  bool translateD3d9Swapchain(Context& context, std::string& error) {
    IDirect3DDevice9* device = context.device();
    FixedFunctionSetup setup;
    if (!createFixedFunctionSetup(context, setup, error))
      return false;
    // The frame covers the whole back buffer: fill is what a frame's present
    // path carries.
    if (!createQuadBuffer(device, 0.0f, 0.0f, float(context.width()), float(context.height()), setup.vertices,
          error))
      return false;
    device->SetFVF(kTexFvf);
    device->SetStreamSource(0, setup.vertices.Get(), 0, UINT(sizeof(TlTexVertex)));
    device->SetIndices(setup.indices.Get());
    device->SetTexture(0, setup.first.Get());
    device->SetTransform(D3DTS_WORLD, &setup.world[0]);

    constexpr unsigned kFrames = 240;
    constexpr unsigned kWarmupFrames = 40;
    constexpr unsigned kSeriesFrames = kFrames + kWarmupFrames;
    // The drain that makes the sample one frame start to the next: every frame,
    // after its present, before the clock that closes it.
    constexpr unsigned kDrainEveryFrame = 1;
    ApiFailure failure;
    context.setPresentVisible(true);
    const Context::FrameSeries series = context.frameSeriesMs(kFrames, kWarmupFrames, kDrainEveryFrame, [&](unsigned) {
      HRESULT call = device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xff102030u, 1.0f, 0);
      if (FAILED(call)) {
        failure.observe(call, "IDirect3DDevice9::Clear");
        return;
      }
      if (FAILED(call = device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2)))
        failure.observe(call, "DrawIndexedPrimitive");
    });
    context.setPresentVisible(false);

    // What each present did and what the series came out as, written before any
    // decision: a PASS and a SKIP both have to be readable afterwards, and a
    // count and a spread are the only evidence of which of the two ran.
    const bench::Summary summary = bench::summarize(series.ms);
    context.recorder().noteNumber("translate.d3d9_swapchain.presents", double(kSeriesFrames));
    context.recorder().noteNumber("translate.d3d9_swapchain.occluded_presents", double(series.occluded));
    context.recorder().noteNumber("translate.d3d9_swapchain.present_failures", double(series.presentFailures));
    context.recorder().noteNumber("translate.d3d9_swapchain.drained_median_ms", summary.median);
    context.recorder().noteNumber("translate.d3d9_swapchain.drained_spread_pct", summary.spreadPct);
    context.recorder().note("translate.d3d9_swapchain.needs",
      "a composited window: an occluded present is a success code that did no work");

    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    if (series.presentFailures != 0) {
      error = bench::formatString("%u of %u presents failed, the first with %s", series.presentFailures,
        kSeriesFrames, bench::formatHResult(series.firstFailure).c_str());
      return false;
    }
    // Four frames in five composed is the least a frame time can be read from:
    // a present the desktop ignored returns success without doing the work, so a
    // series with a fifth of them is not a distribution of one thing.
    if (series.allOccluded() || series.occluded * 5 > kSeriesFrames) {
      error = bench::formatString("SKIP: %u of %u presents were occluded (S_PRESENT_OCCLUDED), so no frame "
        "reached a composited window", series.occluded, kSeriesFrames);
      return false;
    }

    // A drained frame is a per-frame cost only if one frame can be compared
    // with the next, and a series the gate has to refuse is not one: the noise
    // budget is 10% (bench_coverage.py's DEFAULT_NOISE_PCT, which
    // bench_compare.py imports), and a run above it is reported as noise rather
    // than as a verdict. So the suite refuses the series first and says why,
    // instead of recording a number the next tool throws away. On this session
    // the drain is waiting for a present that the desktop retires on its own
    // schedule, so what a gate would compare is the schedule. The price is that
    // a change which only adds noise skips here rather than failing - the
    // Direct3D 11 present ids are where a present regression has to show, for
    // the reason above.
    constexpr double kRecordableSpreadPct = 10.0;
    if (summary.spreadPct > kRecordableSpreadPct) {
      error = bench::formatString("SKIP: the drained per-frame series varies by %.1f%% (median %.4f ms) over %u "
        "presents, %u of them occluded, above the %g%% noise budget a comparison applies, so this session cannot "
        "measure a per-frame present cost: each frame is drained before the next one starts, so the interval is "
        "the present retiring, and a Direct3D 9 present under DXUP answers D3D_OK whether or not the desktop "
        "composed the frame (src/d3d9/d3d9_device.cpp), leaving no way to tell a session that composes nothing "
        "from one that paces the frames. The id needs a composited window",
        summary.spreadPct, summary.median, kSeriesFrames, series.occluded, kRecordableSpreadPct);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d9_swapchain.ms_per_frame", "ms", series.ms,
      bench::MetricPolicy{ true, 4.0, 0.0, true });
    return true;
  }

  // ---------------------------------------------------------------------------
  // translate.d3d8_fvf
  //
  // Direct3D 8's fixed-function path, reached the only way a 64-bit build can
  // reach it: d3d8.dll loaded at run time, so Windows' runtime and DXUP's
  // answer the same call and neither is linked. Two translations deep, a
  // Direct3D 8 draw arrives at Direct3D 9 and then at Direct3D 12, so its cost
  // is not the sum of the two layers': an optimization for either one can
  // regress this.
  //
  // The drain is the suite's own: Direct3D 8 has no query to wait on, and the
  // benchmark's waitGpu() issues its event query on the Direct3D 9 device, so a
  // present is the only thing that drains this device's queue - and it goes
  // between samples, never inside a measured interval. The per-draw figure is
  // then the draws' own interval divided by the draws in it.
  bool translateD3d8Fvf(Context& context, std::string& error) {
    LoadedModule module;
    module.handle = LoadLibraryA("d3d8.dll");
    if (!module.handle) {
      error = "SKIP: d3d8.dll is unavailable";
      return false;
    }
    auto create = reinterpret_cast<Direct3DCreate8Function>(GetProcAddress(module.handle, "Direct3DCreate8"));
    if (!create) {
      error = "SKIP: d3d8.dll has no Direct3DCreate8";
      return false;
    }
    ComPtr<IDirect3D8> d3d8;
    d3d8.attach(create(D3D8_SDK_VERSION));
    if (!d3d8) {
      error = "SKIP: Direct3DCreate8 failed";
      return false;
    }

    D3d8Window window;
    if (!window.create(context.width(), context.height())) {
      error = "SKIP: no window for a Direct3D 8 device";
      return false;
    }
    D3DPRESENT_PARAMETERS8 present = {};
    present.Windowed = TRUE;
    present.SwapEffect = D3DSWAPEFFECT_DISCARD;
    present.BackBufferWidth = context.width();
    present.BackBufferHeight = context.height();
    present.BackBufferFormat = D3DFMT_A8R8G8B8;
    present.BackBufferCount = 1;
    present.hDeviceWindow = window.handle;
    present.FullScreen_PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

    ComPtr<IDirect3DDevice8> device;
    HRESULT hr = d3d8->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window.handle,
      D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, device.GetAddressOf());
    if (FAILED(hr)) {
      hr = d3d8->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window.handle,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE, &present, device.GetAddressOf());
    }
    if (FAILED(hr) || !device) {
      error = "SKIP: Direct3D 8 device creation failed: " + bench::formatHResult(hr);
      return false;
    }
    context.recorder().note("translate.d3d8_fvf.module", modulePath(module.handle));

    // The same quad and texture suite 1 draws, in a Direct3D 8 vertex buffer.
    const TlVertex quad[4] = {
      { kQuadLeft, kQuadTop, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f },
      { kQuadRight, kQuadTop, 0.5f, 1.0f, 0xffffffffu, 1.0f, 0.0f },
      { kQuadLeft, kQuadBottom, 0.5f, 1.0f, 0xffffffffu, 0.0f, 1.0f },
      { kQuadRight, kQuadBottom, 0.5f, 1.0f, 0xffffffffu, 1.0f, 1.0f },
    };
    ComPtr<IDirect3DVertexBuffer8> vertices;
    if (FAILED(hr = device->CreateVertexBuffer(UINT(sizeof(quad)), D3DUSAGE_WRITEONLY, kColorTexFvf,
          D3DPOOL_MANAGED, vertices.GetAddressOf()))) {
      error = "Direct3D 8 CreateVertexBuffer failed: " + bench::formatHResult(hr);
      return false;
    }
    BYTE* data = nullptr;
    if (FAILED(hr = vertices->Lock(0, 0, &data, 0))) {
      error = "Direct3D 8 Lock failed: " + bench::formatHResult(hr);
      return false;
    }
    std::memcpy(data, quad, sizeof(quad));
    vertices->Unlock();

    constexpr UINT kTextureSize = 64;
    ComPtr<IDirect3DTexture8> texture;
    if (FAILED(hr = device->CreateTexture(kTextureSize, kTextureSize, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
          texture.GetAddressOf()))) {
      error = "Direct3D 8 CreateTexture(64x64) failed: " + bench::formatHResult(hr);
      return false;
    }
    D3DLOCKED_RECT locked = {};
    if (FAILED(hr = texture->LockRect(0, &locked, nullptr, 0))) {
      error = "Direct3D 8 LockRect(64x64) failed: " + bench::formatHResult(hr);
      return false;
    }
    BYTE* row = static_cast<BYTE*>(locked.pBits);
    for (UINT y = 0; y < kTextureSize; y++, row += locked.Pitch) {
      DWORD* texels = reinterpret_cast<DWORD*>(row);
      for (UINT x = 0; x < kTextureSize; x++)
        texels[x] = ((x / 2 + y / 2) & 1) ? 0xffffe0d0u : 0xff204060u;
    }
    texture->UnlockRect(0);

    device->SetRenderState(D3DRS_LIGHTING, FALSE);
    device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    // Direct3D 8 spells the sampler states as texture stage states.
    device->SetTextureStageState(0, D3DTEXTURESTAGESTATETYPE(D3DTSS8_MINFILTER), D3DTEXF_POINT);
    device->SetTextureStageState(0, D3DTEXTURESTAGESTATETYPE(D3DTSS8_MAGFILTER), D3DTEXF_POINT);
    device->SetTextureStageState(0, D3DTEXTURESTAGESTATETYPE(D3DTSS8_MIPFILTER), D3DTEXF_NONE);

    // A local sampling loop, and the only suite of the group that needs one:
    // Context::cpuMsPerIteration drains through the benchmark's Direct3D 9
    // device, whose event query says nothing about work this Direct3D 8 device
    // submitted, so its drain would leave this suite's draws queued between
    // samples. Direct3D 8 has no query of its own, which leaves a present as the
    // only drain a Direct3D 8 device offers - so the sample is: read the clock,
    // issue the draws, read the clock, present to drain. The present is outside
    // the measured interval, where a composition wait cannot be attributed to
    // whichever draw happened to be the last one, and the next sample starts
    // from an idle queue.
    //
    // What the shared helper's discipline still gives: a sample long enough to
    // time. A Direct3D 8 draw is a fraction of a microsecond, so the draw count
    // grows until one sample lasts kMinSampleMs, exactly as the helper grows its
    // iteration count, and for the same reason - a shorter sample measures
    // Windows' timer resolution and the scheduler, not the call.
    constexpr double kMinSampleMs = 5.0;
    ApiFailure failure;
    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    auto wallMs = [&frequency](LARGE_INTEGER start, LARGE_INTEGER end) {
      return double(end.QuadPart - start.QuadPart) * 1000.0 / double(frequency.QuadPart);
    };

    // The four calls a Direct3D 8 fixed-function draw costs: the FVF as the
    // vertex-shader handle, the stream, the texture, the draw. The first failure
    // is kept, so a call that could not issue its work fails the suite instead
    // of being reported as a fast draw.
    auto drawOnce = [&]() {
      HRESULT call = device->SetVertexShader(kColorTexFvf);
      if (FAILED(call)) {
        failure.observe(call, "IDirect3DDevice8::SetVertexShader");
        return;
      }
      if (FAILED(call = device->SetStreamSource(0, vertices.Get(), UINT(sizeof(TlVertex))))) {
        failure.observe(call, "IDirect3DDevice8::SetStreamSource");
        return;
      }
      if (FAILED(call = device->SetTexture(0, texture.Get()))) {
        failure.observe(call, "IDirect3DDevice8::SetTexture");
        return;
      }
      if (FAILED(call = device->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2)))
        failure.observe(call, "IDirect3DDevice8::DrawPrimitive");
    };

    // The drain a sample ends on. A failed present still fails the suite: the
    // frame never reached the swap chain, so the sample it closed is not a
    // measurement of anything.
    auto drain = [&]() {
      const HRESULT presented = device->Present(nullptr, nullptr, nullptr, nullptr);
      if (FAILED(presented))
        failure.observe(presented, "IDirect3DDevice8::Present");
    };

    unsigned drawsPerSample = 20480;
    for (unsigned i = 0; i < drawsPerSample; i++)
      drawOnce();
    drain();

    for (unsigned attempt = 0; attempt < 4; attempt++) {
      LARGE_INTEGER start = {}, end = {};
      QueryPerformanceCounter(&start);
      for (unsigned i = 0; i < drawsPerSample; i++)
        drawOnce();
      QueryPerformanceCounter(&end);
      drain();
      const double ms = wallMs(start, end);
      if (ms >= kMinSampleMs || drawsPerSample > (1u << 24) || failure.failed)
        break;
      const double factor = ms > 0.0 ? kMinSampleMs / ms : 8.0;
      drawsPerSample = static_cast<unsigned>(double(drawsPerSample) * (std::min)((std::max)(factor, 2.0), 16.0));
    }

    std::vector<double> samples;
    std::vector<double> cycles;
    samples.reserve(context.options().samples);
    cycles.reserve(context.options().samples);
    for (unsigned sample = 0; sample < context.options().samples && !failure.failed; sample++) {
      ULONG64 cyclesBefore = 0, cyclesAfter = 0;
      QueryThreadCycleTime(GetCurrentThread(), &cyclesBefore);
      LARGE_INTEGER start = {}, end = {};
      QueryPerformanceCounter(&start);
      for (unsigned i = 0; i < drawsPerSample; i++)
        drawOnce();
      QueryPerformanceCounter(&end);
      QueryThreadCycleTime(GetCurrentThread(), &cyclesAfter);
      drain();
      samples.push_back(wallMs(start, end) / double(drawsPerSample));
      cycles.push_back(double(cyclesAfter - cyclesBefore) / double(drawsPerSample));
    }
    context.recorder().noteNumber("translate.d3d8_fvf.draws_per_sample", double(drawsPerSample));
    // The application thread's own cycles per draw, as the Direct3D 9 suites
    // report them: a per-draw cost this small moves with the processor's clock
    // state, and a wall time that doubles while this stays flat is the clock and
    // not the code under test.
    if (!cycles.empty()) {
      std::sort(cycles.begin(), cycles.end());
      context.recorder().noteNumber("translate.d3d8_fvf.app_cycles_per_draw", cycles.front());
    }
    device.reset();
    if (failure.failed) {
      failure.describe(error);
      return false;
    }
    bench::record(context.recorder(), "translate", "translate.d3d8_fvf.ms_per_draw", "ms", samples,
      bench::MetricPolicy{ true, 4.0, 0.0 });
    return true;
  }

  void registerD3d9Suites(std::vector<Suite>& suites) {
    suites.push_back(Suite{ "translate.d3d9_fvf", "fixed-function FVF draws with a texture and a world change",
      &translateD3d9Fvf });
    suites.push_back(Suite{ "translate.d3d9_texture_stage", "texture stage states changed per draw",
      &translateD3d9TextureStage });
    suites.push_back(Suite{ "translate.d3d9_constants", "200 vertex and 32 pixel shader floats set per draw",
      &translateD3d9Constants });
    suites.push_back(Suite{ "translate.d3d9_stateblock", "two state blocks applied, alternating",
      &translateD3d9StateBlock });
    suites.push_back(Suite{ "translate.d3d9_lock_unlock", "64 KB dynamic vertex buffer locked, written, drawn",
      &translateD3d9LockUnlock });
    suites.push_back(Suite{ "translate.d3d9_mipchain", "managed texture with a full mip chain created and drawn",
      &translateD3d9Mipchain });
    suites.push_back(Suite{ "translate.d3d9_shader_compile", "vs_2_0 and ps_2_0 objects created",
      &translateD3d9ShaderCompile , false });
    suites.push_back(Suite{ "translate.d3d9_queries", "occlusion query issued around a draw and waited for",
      &translateD3d9Queries });
    suites.push_back(Suite{ "translate.d3d9_swapchain", "frames drawn, presented and drained every frame",
      &translateD3d9Swapchain });
    suites.push_back(Suite{ "translate.d3d8_fvf", "Direct3D 8 fixed-function draws through d3d8.dll",
      &translateD3d8Fvf });
  }

} // namespace bench9
