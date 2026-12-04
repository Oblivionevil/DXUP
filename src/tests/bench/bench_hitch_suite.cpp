// Frame-time benchmarks: what a player feels, recorded as a distribution rather
// than as an average.
//
// A frame rate hides the frame that took three times as long as the one before
// it, and that frame is the one a player notices. Every suite here measures a
// series of per-frame times instead: the median says what a frame costs, the 1%
// low and the hitch count say how often it costs more, and the policy's frames
// flag makes the comparison gate the 1% low as well, so no change may trade a
// better average for worse stutter.
//
// That gate only means something on a series long enough for summarize() to
// average the slowest samples instead of naming one of them, so every suite
// measures 300 frames. A software adapter measures a tenth of that and drops the
// gate rather than gating a single frame; its note says so.
//
// The frame loops run through context.frameSeriesMs(): untimed warm-up of the
// same work, one Present per frame with its sync interval spelled out, and the
// GPU drained after every frame for the suites whose number is the GPU's cost
// rather than the queue's depth. A series reports what its presents did, and a
// present that failed ends the suite: otherwise a device removed mid-run turns
// every later frame into a cheap one and the suite passes on work that stopped.
//
// A present only does its work when the desktop composes the window - Windows'
// Direct3D 11 answers DXGI_STATUS_OCCLUDED at once for a hidden one, and the
// present-mode suite's VSync wait needs it too - so every series shows the
// window without activating it (VisibleWindow) and skips when the desktop
// ignored it anyway.
//
// DXUP's present path walks the allocator on every present and gates its
// sub-trims on DXUP_TRIM_INTERVAL_MS, which DXUP reads through its C runtime's
// environment snapshot at DLL load: a value set from this process afterwards
// never reaches it, so this file reports the interval in force - the runner's, or
// DXUP's ten second default - in every suite, because at a short one that walk
// does work inside all of these frames and not only the residency suite's.
//
// What these ids measure changed when the series, the frame and the present mode
// were fixed: every series grew to 300 frames (120 for four of them, 200 for
// streaming), every frame gained a composite draw into the swap chain's back
// buffer, the present-mode series measures frames the desktop paced instead of
// occluded submits that returned at once, and the limiter paces a light 720p
// frame instead of the realistic one, which is too slow to sit on its grid. A
// baseline recorded before that is not comparable with one taken after it.
//
// Metric ids are the contract with bench_manifest.json and must not change.
#include "bench_common.h"

#include <intrin.h>

#include <cstdio>
#include <utility>
#include <vector>

namespace bench {

  namespace {

    // The realistic frame five of the suites draw: 1513 draws at 1920x1080, which
    // is a game's draw count for a frame and the load that makes a frame's CPU
    // cost and its GPU cost overlap the way they do in one.
    constexpr UINT kSceneWidth = 1920;
    constexpr UINT kSceneHeight = 1080;
    constexpr UINT kShadowSize = 1024;
    constexpr unsigned kShadowDraws = 640;
    constexpr unsigned kGeometryDraws = 640;
    constexpr unsigned kLightPasses = 24;
    constexpr unsigned kParticleDraws = 200;
    constexpr unsigned kPostPasses = 8;

    // The frame the frame-limiter suite paces, kept far below the 16.667 ms slot
    // in both CPU submit and GPU work: a few hundred draws into one 1280x720
    // target. Pacing the realistic frame instead would take about 32 ms of 1080p
    // writes, miss the grid on every frame, and leave a series of whole slot
    // multiples where a regression cannot move the number the comparison gates.
    constexpr UINT kPacingWidth = 1280;
    constexpr UINT kPacingHeight = 720;
    constexpr unsigned kPacingDraws = 256;

    // A 32 by 16 grid of cells, two triangles each: 1024 triangles per draw.
    constexpr unsigned kMeshColumns = 32;
    constexpr unsigned kMeshRows = 16;

    // One vertex format for the scene mesh and the particle quads: position,
    // normal, texture coordinate, 32 bytes with no padding. The input layout
    // offsets below are this layout.
    struct MeshVertex {
      float position[3];
      float normal[3];
      float uv[2];
    };

    const D3D11_INPUT_ELEMENT_DESC kMeshElements[3] = {
      { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };

    // The particle quads are read with the normal skipped, so they share the
    // vertex buffer format without the sprite shader declaring a normal.
    const D3D11_INPUT_ELEMENT_DESC kSpriteElements[2] = {
      { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
      { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };

    const char* kMeshVs() {
      return R"(
cbuffer Frame : register(b0) { float4 params[4]; };
struct VSInput {
  float3 position : POSITION;
  float3 normal : NORMAL;
  float2 uv : TEXCOORD0;
};
struct VSOutput {
  float4 position : SV_Position;
  float3 normal : NORMAL;
  float2 uv : TEXCOORD0;
};
VSOutput main(VSInput input) {
  VSOutput output;
  output.position = float4(input.position * params[0].xyz + params[1].xyz, 1.0f);
  output.normal = input.normal;
  output.uv = input.uv;
  return output;
}
)";
    }

    const char* kSpriteVs() {
      return R"(
cbuffer Frame : register(b0) { float4 params[4]; };
struct VSInput {
  float3 position : POSITION;
  float2 uv : TEXCOORD0;
};
struct VSOutput {
  float4 position : SV_Position;
  float2 uv : TEXCOORD0;
};
VSOutput main(VSInput input) {
  VSOutput output;
  output.position = float4(input.position * params[0].x, 1.0f);
  output.uv = input.uv;
  return output;
}
)";
    }

    const char* kGbufferPs() {
      return R"(
cbuffer Frame : register(b0) { float4 params[4]; };
struct PSInput {
  float4 position : SV_Position;
  float3 normal : NORMAL;
  float2 uv : TEXCOORD0;
};
struct PSOutput {
  float4 albedo : SV_Target0;
  float4 normal : SV_Target1;
  float4 material : SV_Target2;
};
PSOutput main(PSInput input) {
  PSOutput output;
  output.albedo = float4(input.uv, params[2].z, 1.0f);
  output.normal = float4(normalize(input.normal) * 0.5f + 0.5f, 1.0f);
  output.material = float4(params[2].x, params[2].y, 0.5f, 1.0f);
  return output;
}
)";
    }

    const char* kLightPs() {
      return R"(
Texture2D<float4> albedoTexture : register(t0);
Texture2D<float4> normalTexture : register(t1);
Texture2D<float4> materialTexture : register(t2);
SamplerState linearSampler : register(s0);
cbuffer Frame : register(b0) { float4 params[4]; };
float4 main(float4 position : SV_Position) : SV_Target {
  float2 uv = position.xy * params[3].xy;
  float3 albedo = albedoTexture.SampleLevel(linearSampler, uv, 0).rgb;
  float3 normal = normalize(normalTexture.SampleLevel(linearSampler, uv, 0).xyz * 2.0f - 1.0f);
  float material = materialTexture.SampleLevel(linearSampler, uv, 0).r;
  float3 light = params[2].rgb * saturate(dot(normal, float3(0.0f, 0.0f, 1.0f)) + material * 0.5f);
  return float4(albedo * light, 1.0f);
}
)";
    }

    const char* kParticlePs() {
      return R"(
Texture2D<float4> albedoTexture : register(t0);
SamplerState linearSampler : register(s0);
cbuffer Frame : register(b0) { float4 params[4]; };
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  float3 albedo = albedoTexture.SampleLevel(linearSampler, uv, 0).rgb;
  float2 centered = uv * 2.0f - 1.0f;
  float falloff = saturate(1.0f - dot(centered, centered));
  return float4(albedo * params[2].rgb + params[2].rgb * 0.25f, falloff);
}
)";
    }

    const char* kPostPs() {
      return R"(
Texture2D<float4> sourceTexture : register(t0);
SamplerState linearSampler : register(s0);
cbuffer Frame : register(b0) { float4 params[4]; };
float4 main(float4 position : SV_Position) : SV_Target {
  float2 uv = position.xy * params[3].xy;
  float2 texel = params[3].xy * params[3].zw;
  float4 color = sourceTexture.SampleLevel(linearSampler, uv, 0) * 0.5f;
  color += sourceTexture.SampleLevel(linearSampler, uv + texel, 0) * 0.25f;
  color += sourceTexture.SampleLevel(linearSampler, uv - texel, 0) * 0.25f;
  return float4(color.rgb * params[2].w, 1.0f);
}
)";
    }

    // The pacing frame's only pass: a triangle of the scene mesh into one 720p
    // target, with nothing in it that could take a millisecond of its own.
    const char* kForwardPs() {
      return R"(
float4 main(float2 uv : TEXCOORD0) : SV_Target {
  return float4(uv, 0.5f, 1.0f);
}
)";
    }

    // A vertex shader plus the input layout its bytecode describes:
    // createVertexShader() does not return the bytecode a layout is created
    // from, and the mesh and particle draws read vertex buffers.
    bool createLayoutVertexShader(Context& context, const char* source,
                                  const D3D11_INPUT_ELEMENT_DESC* elements, UINT elementCount,
                                  ComPtr<ID3D11InputLayout>& layout, ComPtr<ID3D11VertexShader>& shader,
                                  std::string& error) {
      ComPtr<ID3DBlob> bytecode;
      if (!context.compiler().compile(source, "main", "vs_5_0", bytecode, error))
        return false;
      ID3D11Device* device = context.device();
      HRESULT hr = device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr,
        shader.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = "CreateVertexShader failed: " + formatHResult(hr);
        return false;
      }
      hr = device->CreateInputLayout(elements, elementCount, bytecode->GetBufferPointer(),
        bytecode->GetBufferSize(), layout.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = "CreateInputLayout failed: " + formatHResult(hr);
        return false;
      }
      return true;
    }

    void appendTriangle(std::vector<MeshVertex>& vertices, float ax, float ay, float az, float au, float av,
                        float bx, float by, float bz, float bu, float bv,
                        float cx, float cy, float cz, float cu, float cv) {
      const MeshVertex triangle[3] = {
        { { ax, ay, az }, { 0.0f, 0.0f, 1.0f }, { au, av } },
        { { bx, by, bz }, { 0.0f, 0.0f, 1.0f }, { bu, bv } },
        { { cx, cy, cz }, { 0.0f, 0.0f, 1.0f }, { cu, cv } },
      };
      for (unsigned i = 0; i < 3; i++)
        vertices.push_back(triangle[i]);
    }

    // The scene mesh: a gently curved grid large enough that a draw does real
    // vertex work and small enough that the 1512 draws stay a frame's draws
    // rather than a vertex-throughput benchmark.
    std::vector<MeshVertex> buildMeshVertices() {
      std::vector<MeshVertex> vertices;
      vertices.reserve(size_t(kMeshColumns) * kMeshRows * 6);
      for (unsigned row = 0; row < kMeshRows; row++) {
        for (unsigned column = 0; column < kMeshColumns; column++) {
          const float x0 = -1.0f + 2.0f * float(column) / float(kMeshColumns);
          const float x1 = -1.0f + 2.0f * float(column + 1) / float(kMeshColumns);
          const float y0 = -1.0f + 2.0f * float(row) / float(kMeshRows);
          const float y1 = -1.0f + 2.0f * float(row + 1) / float(kMeshRows);
          const float z00 = 0.25f * (x0 * x0 + y0 * y0) - 0.25f;
          const float z10 = 0.25f * (x1 * x1 + y0 * y0) - 0.25f;
          const float z11 = 0.25f * (x1 * x1 + y1 * y1) - 0.25f;
          const float z01 = 0.25f * (x0 * x0 + y1 * y1) - 0.25f;
          appendTriangle(vertices, x0, y0, z00, 0.0f, 0.0f, x1, y0, z10, 1.0f, 0.0f, x1, y1, z11, 1.0f, 1.0f);
          appendTriangle(vertices, x0, y0, z00, 0.0f, 0.0f, x1, y1, z11, 1.0f, 1.0f, x0, y1, z01, 0.0f, 1.0f);
        }
      }
      return vertices;
    }

    // Two hundred particle quads, each at its own place and size, drawn as six
    // vertices so one dynamic stream serves the whole pass.
    std::vector<MeshVertex> buildParticleVertices() {
      std::vector<MeshVertex> vertices;
      vertices.reserve(size_t(kParticleDraws) * 6);
      for (unsigned particle = 0; particle < kParticleDraws; particle++) {
        const float t = float(particle) / float(kParticleDraws);
        const float centerX = -0.9f + 1.8f * t;
        const float centerY = 0.6f * float(particle % 7) / 7.0f - 0.3f;
        const float half = 0.02f + 0.03f * float(particle % 5) / 5.0f;
        const float x0 = centerX - half;
        const float x1 = centerX + half;
        const float y0 = centerY - half;
        const float y1 = centerY + half;
        appendTriangle(vertices, x0, y0, 0.0f, 0.0f, 0.0f, x1, y0, 0.0f, 1.0f, 0.0f, x1, y1, 0.0f, 1.0f, 1.0f);
        appendTriangle(vertices, x0, y0, 0.0f, 0.0f, 0.0f, x1, y1, 0.0f, 1.0f, 1.0f, x0, y1, 0.0f, 0.0f, 1.0f);
      }
      return vertices;
    }

    // Everything the realistic frame binds, created once before the first warm-up
    // frame so no creation cost lands inside a measured frame.
    struct GameFrame {
      Target shadowDepth;
      Target sceneDepth;
      Target gbuffer[3];
      Target accumulation;
      Target post[2];
      ComPtr<ID3D11Buffer> geometry;
      ComPtr<ID3D11Buffer> particles;
      ComPtr<ID3D11Buffer> sceneConstants;
      ComPtr<ID3D11Buffer> shadowConstants;
      ComPtr<ID3D11InputLayout> meshLayout;
      ComPtr<ID3D11InputLayout> spriteLayout;
      ComPtr<ID3D11VertexShader> meshVs;
      ComPtr<ID3D11VertexShader> spriteVs;
      ComPtr<ID3D11VertexShader> fullscreenVs;
      ComPtr<ID3D11PixelShader> gbufferPs;
      ComPtr<ID3D11PixelShader> lightPs;
      ComPtr<ID3D11PixelShader> particlePs;
      ComPtr<ID3D11PixelShader> postPs;
      ComPtr<ID3D11SamplerState> sampler;
      ComPtr<ID3D11BlendState> additiveBlend;
      ComPtr<ID3D11BlendState> alphaBlend;
      ComPtr<ID3D11DepthStencilState> depthWrite;
      ComPtr<ID3D11DepthStencilState> depthDisabled;
      ComPtr<ID3D11RasterizerState> cullNone;
      // The swap chain's back buffer, and the constants a pass into it needs: the
      // frame is only the frame it claims to be when Present hands the compositor
      // the pixels it drew, and that surface is not the scene's size.
      ComPtr<ID3D11RenderTargetView> backBufferRtv;
      ComPtr<ID3D11Buffer> compositeConstants;
      UINT meshVertexCount = 0;
    };

    bool createGameFrame(Context& context, GameFrame& frame, std::string& error) {
      if (!context.createDepthTarget(kShadowSize, kShadowSize, frame.shadowDepth, error)
       || !context.createDepthTarget(kSceneWidth, kSceneHeight, frame.sceneDepth, error))
        return false;
      for (Target& target : frame.gbuffer) {
        if (!context.createColorTarget(kSceneWidth, kSceneHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, target, error))
          return false;
      }
      for (Target& target : frame.post) {
        if (!context.createColorTarget(kSceneWidth, kSceneHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, target, error))
          return false;
      }
      if (!context.createColorTarget(kSceneWidth, kSceneHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, frame.accumulation, error))
        return false;

      const std::vector<MeshVertex> mesh = buildMeshVertices();
      const std::vector<MeshVertex> particles = buildParticleVertices();
      frame.meshVertexCount = static_cast<UINT>(mesh.size());
      if (!context.createBuffer(static_cast<UINT>(mesh.size() * sizeof(MeshVertex)), D3D11_BIND_VERTEX_BUFFER,
            0, 0, mesh.data(), frame.geometry, error)
       || !context.createBuffer(static_cast<UINT>(particles.size() * sizeof(MeshVertex)),
            D3D11_BIND_VERTEX_BUFFER, 0, 0, particles.data(), frame.particles, error))
        return false;

      // The frame's constants never change, so they are created with their data:
      // nothing inside a frame can fail, and a per-frame constant update is
      // cpu.constant_update's subject rather than a frame-time one.
      const float sceneParams[16] = {
        0.95f, 0.95f, 0.5f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.9f, 0.7f, 0.5f, 1.0f,
        1.0f / float(kSceneWidth), 1.0f / float(kSceneHeight), 2.0f, 2.0f,
      };
      // The shadow pass covers more of the world than the camera does, which is
      // the whole point of a light's matrix.
      const float shadowParams[16] = {
        1.3f, 1.3f, 0.5f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.9f, 0.7f, 0.5f, 1.0f,
        1.0f / float(kSceneWidth), 1.0f / float(kSceneHeight), 2.0f, 2.0f,
      };
      if (!context.createBuffer(static_cast<UINT>(sizeof(sceneParams)), D3D11_BIND_CONSTANT_BUFFER, 0, 0,
            sceneParams, frame.sceneConstants, error)
       || !context.createBuffer(static_cast<UINT>(sizeof(shadowParams)), D3D11_BIND_CONSTANT_BUFFER, 0, 0,
            shadowParams, frame.shadowConstants, error))
        return false;

      if (!createLayoutVertexShader(context, kMeshVs(), kMeshElements, 3, frame.meshLayout, frame.meshVs, error)
       || !createLayoutVertexShader(context, kSpriteVs(), kSpriteElements, 2, frame.spriteLayout, frame.spriteVs,
            error)
       || !context.createVertexShader(fullscreenTriangleVs(), "main", frame.fullscreenVs, error)
       || !context.createPixelShader(kGbufferPs(), "main", frame.gbufferPs, error)
       || !context.createPixelShader(kLightPs(), "main", frame.lightPs, error)
       || !context.createPixelShader(kParticlePs(), "main", frame.particlePs, error)
       || !context.createPixelShader(kPostPs(), "main", frame.postPs, error))
        return false;

      D3D11_SAMPLER_DESC samplerDesc = {};
      samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
      samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
      if (FAILED(context.device()->CreateSamplerState(&samplerDesc, frame.sampler.ReleaseAndGetAddressOf()))) {
        error = "CreateSamplerState failed";
        return false;
      }

      D3D11_BLEND_DESC blendDesc = {};
      blendDesc.RenderTarget[0].BlendEnable = TRUE;
      blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
      blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
      blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
      blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
      blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
      blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
      blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      if (FAILED(context.device()->CreateBlendState(&blendDesc, frame.additiveBlend.ReleaseAndGetAddressOf()))) {
        error = "CreateBlendState(additive) failed";
        return false;
      }
      // The particles blend by their own alpha over what the lights wrote.
      blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
      blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
      blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
      if (FAILED(context.device()->CreateBlendState(&blendDesc, frame.alphaBlend.ReleaseAndGetAddressOf()))) {
        error = "CreateBlendState(alpha) failed";
        return false;
      }

      D3D11_DEPTH_STENCIL_DESC depthDesc = {};
      depthDesc.DepthEnable = TRUE;
      depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      depthDesc.DepthFunc = D3D11_COMPARISON_LESS;
      depthDesc.StencilEnable = FALSE;
      if (FAILED(context.device()->CreateDepthStencilState(&depthDesc,
            frame.depthWrite.ReleaseAndGetAddressOf()))) {
        error = "CreateDepthStencilState(depth write) failed";
        return false;
      }
      // A full-screen pass covers its target and tests no depth.
      depthDesc.DepthEnable = FALSE;
      depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
      if (FAILED(context.device()->CreateDepthStencilState(&depthDesc,
            frame.depthDisabled.ReleaseAndGetAddressOf()))) {
        error = "CreateDepthStencilState(depth disabled) failed";
        return false;
      }

      D3D11_RASTERIZER_DESC rasterizerDesc = {};
      rasterizerDesc.FillMode = D3D11_FILL_SOLID;
      rasterizerDesc.CullMode = D3D11_CULL_NONE;
      rasterizerDesc.DepthClipEnable = TRUE;
      rasterizerDesc.ScissorEnable = FALSE;
      if (FAILED(context.device()->CreateRasterizerState(&rasterizerDesc,
            frame.cullNone.ReleaseAndGetAddressOf()))) {
        error = "CreateRasterizerState failed";
        return false;
      }

      // The frame's last pass draws into the swap chain's own back buffer, so the
      // surface Present is handed is the surface the frame drew. The harness's
      // view of it is private, so it is taken from the swap chain; a blt-model
      // swap chain's buffer 0 stays the back buffer across presents.
      ComPtr<ID3D11Texture2D> backBuffer;
      if (FAILED(context.swapChain()->GetBuffer(0, IID_PPV_ARGS(backBuffer.ReleaseAndGetAddressOf())))
       || FAILED(context.device()->CreateRenderTargetView(backBuffer.Get(), nullptr,
            frame.backBufferRtv.ReleaseAndGetAddressOf()))) {
        error = "swap chain back buffer render target failed";
        return false;
      }
      const float compositeParams[16] = {
        0.95f, 0.95f, 0.5f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.9f, 0.7f, 0.5f, 1.0f,
        1.0f / float(context.backBufferWidth()), 1.0f / float(context.backBufferHeight()), 2.0f, 2.0f,
      };
      if (!context.createBuffer(static_cast<UINT>(sizeof(compositeParams)), D3D11_BIND_CONSTANT_BUFFER, 0, 0,
            compositeParams, frame.compositeConstants, error))
        return false;
      return true;
    }

    // One frame of the realistic game work: a shadow pass, a three-target
    // G-buffer, 24 deferred light passes with blending, 200 particle quads, eight
    // post passes that read the target the previous one wrote, and a composite
    // into the swap chain's back buffer - 1513 draws. `streamed`, when given, is
    // sampled by the particle pass instead of the albedo target: a resource the
    // GPU is still reading cannot have its memory handed to the next allocation.
    // It cannot fail: everything it binds was created before the first warm-up
    // frame, so a creation failure is the suite's failure and never a fast frame.
    void drawGameFrame(Context& context, const GameFrame& frame, ID3D11ShaderResourceView* streamed = nullptr) {
      ID3D11DeviceContext* immediate = context.context();
      const float clearColor[4] = { 0.05f, 0.06f, 0.08f, 1.0f };
      ID3D11Buffer* sceneConstants = frame.sceneConstants.Get();
      ID3D11Buffer* shadowConstants = frame.shadowConstants.Get();
      ID3D11Buffer* geometry = frame.geometry.Get();
      ID3D11Buffer* particles = frame.particles.Get();
      const UINT meshStride = static_cast<UINT>(sizeof(MeshVertex));
      const UINT zeroOffset = 0;

      // Shadow pass: depth only, the light's own transform, 640 draws.
      immediate->OMSetDepthStencilState(frame.depthWrite.Get(), 0);
      immediate->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      immediate->RSSetState(frame.cullNone.Get());
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      immediate->IASetInputLayout(frame.meshLayout.Get());
      immediate->IASetVertexBuffers(0, 1, &geometry, &meshStride, &zeroOffset);
      immediate->VSSetConstantBuffers(0, 1, &shadowConstants);
      immediate->VSSetShader(frame.meshVs.Get(), nullptr, 0);
      immediate->PSSetShader(nullptr, nullptr, 0);
      ID3D11DepthStencilView* shadowDsv = frame.shadowDepth.dsv.Get();
      immediate->OMSetRenderTargets(0, nullptr, shadowDsv);
      context.setViewport(kShadowSize, kShadowSize);
      immediate->ClearDepthStencilView(shadowDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
      for (unsigned draw = 0; draw < kShadowDraws; draw++)
        immediate->Draw(frame.meshVertexCount, 0);

      // G-buffer: the same geometry written into albedo, normal and material.
      immediate->VSSetConstantBuffers(0, 1, &sceneConstants);
      immediate->PSSetConstantBuffers(0, 1, &sceneConstants);
      immediate->PSSetShader(frame.gbufferPs.Get(), nullptr, 0);
      ID3D11RenderTargetView* gbufferTargets[3] = {
        frame.gbuffer[0].rtv.Get(), frame.gbuffer[1].rtv.Get(), frame.gbuffer[2].rtv.Get() };
      ID3D11DepthStencilView* sceneDsv = frame.sceneDepth.dsv.Get();
      immediate->OMSetRenderTargets(3, gbufferTargets, sceneDsv);
      context.setViewport(kSceneWidth, kSceneHeight);
      immediate->ClearDepthStencilView(sceneDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
      for (unsigned draw = 0; draw < kGeometryDraws; draw++)
        immediate->Draw(frame.meshVertexCount, 0);

      // Twenty-four deferred lights: additive full-screen passes over the frame,
      // each one sampling the three G-buffer targets.
      immediate->OMSetDepthStencilState(frame.depthDisabled.Get(), 0);
      immediate->OMSetBlendState(frame.additiveBlend.Get(), nullptr, 0xFFFFFFFF);
      immediate->IASetInputLayout(nullptr);
      immediate->VSSetShader(frame.fullscreenVs.Get(), nullptr, 0);
      immediate->PSSetShader(frame.lightPs.Get(), nullptr, 0);
      ID3D11RenderTargetView* accumulationTarget = frame.accumulation.rtv.Get();
      // The target first, then the views that read the G-buffer: Direct3D 11
      // unbinds a view the new render target would conflict with.
      immediate->OMSetRenderTargets(1, &accumulationTarget, nullptr);
      immediate->ClearRenderTargetView(accumulationTarget, clearColor);
      ID3D11ShaderResourceView* gbufferViews[3] = {
        frame.gbuffer[0].srv.Get(), frame.gbuffer[1].srv.Get(), frame.gbuffer[2].srv.Get() };
      ID3D11SamplerState* sampler = frame.sampler.Get();
      immediate->PSSetSamplers(0, 1, &sampler);
      immediate->PSSetShaderResources(0, 3, gbufferViews);
      for (unsigned light = 0; light < kLightPasses; light++)
        immediate->Draw(3, 0);

      // Two hundred alpha-blended particle quads over the lit frame. They sample
      // the albedo target, or the texture the streaming suite created in this same
      // frame: reading a resource is what keeps its memory from being reused
      // before the GPU retires the draw that read it.
      ID3D11ShaderResourceView* particleSource = streamed ? streamed : gbufferViews[0];
      immediate->OMSetBlendState(frame.alphaBlend.Get(), nullptr, 0xFFFFFFFF);
      immediate->IASetInputLayout(frame.spriteLayout.Get());
      immediate->IASetVertexBuffers(0, 1, &particles, &meshStride, &zeroOffset);
      immediate->VSSetShader(frame.spriteVs.Get(), nullptr, 0);
      immediate->PSSetShader(frame.particlePs.Get(), nullptr, 0);
      immediate->PSSetShaderResources(0, 1, &particleSource);
      for (unsigned particle = 0; particle < kParticleDraws; particle++)
        immediate->Draw(6, particle * 6);

      // Eight post passes that read what the previous one wrote: the dependency
      // chain DXUP's barrier handling has to get right.
      immediate->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      immediate->IASetInputLayout(nullptr);
      immediate->VSSetShader(frame.fullscreenVs.Get(), nullptr, 0);
      immediate->PSSetShader(frame.postPs.Get(), nullptr, 0);
      ID3D11ShaderResourceView* source = frame.accumulation.srv.Get();
      unsigned destination = 0;
      for (unsigned pass = 0; pass < kPostPasses; pass++) {
        ID3D11RenderTargetView* target = frame.post[destination].rtv.Get();
        immediate->OMSetRenderTargets(1, &target, nullptr);
        immediate->PSSetShaderResources(0, 1, &source);
        immediate->Draw(3, 0);
        source = frame.post[destination].srv.Get();
        destination ^= 1;
      }

      // Composite into the swap chain's back buffer, which is the surface this
      // frame presents: `source` holds the last post target, so the presented
      // pixels are the pixels the frame drew, and the draw-into-a-copy path a
      // translation layer may take at Present runs here. The target is the swap
      // chain's size, so the pass carries the composite constants.
      ID3D11RenderTargetView* backBufferTarget = frame.backBufferRtv.Get();
      immediate->OMSetRenderTargets(1, &backBufferTarget, nullptr);
      ID3D11Buffer* compositeConstants = frame.compositeConstants.Get();
      immediate->PSSetConstantBuffers(0, 1, &compositeConstants);
      immediate->PSSetShaderResources(0, 1, &source);
      context.setViewport(context.backBufferWidth(), context.backBufferHeight());
      immediate->Draw(3, 0);
    }

    // What the frame-limiter suite paces: the scene mesh drawn a few hundred times
    // into one 1280x720 target, no depth, no blend, no second pass. Its whole point
    // is to cost far less than the 16.667 ms slot its pacer targets, so that a
    // missed deadline means the pacer or the present moved rather than the drawing.
    struct PacingFrame {
      Target target;
      ComPtr<ID3D11Buffer> geometry;
      ComPtr<ID3D11Buffer> constants;
      ComPtr<ID3D11InputLayout> layout;
      ComPtr<ID3D11VertexShader> vs;
      ComPtr<ID3D11PixelShader> ps;
      ComPtr<ID3D11DepthStencilState> depthDisabled;
      ComPtr<ID3D11RasterizerState> cullNone;
      UINT vertexCount = 0;
    };

    bool createPacingFrame(Context& context, PacingFrame& frame, std::string& error) {
      if (!context.createColorTarget(kPacingWidth, kPacingHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_RENDER_TARGET, frame.target, error))
        return false;
      const std::vector<MeshVertex> mesh = buildMeshVertices();
      frame.vertexCount = static_cast<UINT>(mesh.size());
      if (!context.createBuffer(static_cast<UINT>(mesh.size() * sizeof(MeshVertex)), D3D11_BIND_VERTEX_BUFFER,
            0, 0, mesh.data(), frame.geometry, error))
        return false;
      if (!createLayoutVertexShader(context, kMeshVs(), kMeshElements, 3, frame.layout, frame.vs, error))
        return false;
      if (!context.createPixelShader(kForwardPs(), "main", frame.ps, error))
        return false;
      // Unit scale and no offset: the mesh covers the pacing target as it is.
      const float params[16] = {
        1.0f, 1.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.9f, 0.7f, 0.5f, 1.0f,
        1.0f / float(kPacingWidth), 1.0f / float(kPacingHeight), 2.0f, 2.0f,
      };
      if (!context.createBuffer(static_cast<UINT>(sizeof(params)), D3D11_BIND_CONSTANT_BUFFER, 0, 0, params,
            frame.constants, error))
        return false;

      D3D11_DEPTH_STENCIL_DESC depthDesc = {};
      depthDesc.DepthEnable = FALSE;
      depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
      depthDesc.StencilEnable = FALSE;
      if (FAILED(context.device()->CreateDepthStencilState(&depthDesc,
            frame.depthDisabled.ReleaseAndGetAddressOf()))) {
        error = "CreateDepthStencilState(pacing frame) failed";
        return false;
      }
      D3D11_RASTERIZER_DESC rasterizerDesc = {};
      rasterizerDesc.FillMode = D3D11_FILL_SOLID;
      rasterizerDesc.CullMode = D3D11_CULL_NONE;
      rasterizerDesc.DepthClipEnable = TRUE;
      if (FAILED(context.device()->CreateRasterizerState(&rasterizerDesc,
            frame.cullNone.ReleaseAndGetAddressOf()))) {
        error = "CreateRasterizerState(pacing frame) failed";
        return false;
      }
      return true;
    }

    // One pacing frame: a few hundred draws of the scene mesh into the 720p target.
    void drawPacingFrame(Context& context, const PacingFrame& frame) {
      ID3D11DeviceContext* immediate = context.context();
      ID3D11RenderTargetView* target = frame.target.rtv.Get();
      immediate->OMSetRenderTargets(1, &target, nullptr);
      immediate->OMSetDepthStencilState(frame.depthDisabled.Get(), 0);
      immediate->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
      immediate->RSSetState(frame.cullNone.Get());
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      immediate->IASetInputLayout(frame.layout.Get());
      ID3D11Buffer* geometry = frame.geometry.Get();
      const UINT stride = static_cast<UINT>(sizeof(MeshVertex));
      const UINT offset = 0;
      immediate->IASetVertexBuffers(0, 1, &geometry, &stride, &offset);
      ID3D11Buffer* constants = frame.constants.Get();
      immediate->VSSetConstantBuffers(0, 1, &constants);
      immediate->VSSetShader(frame.vs.Get(), nullptr, 0);
      immediate->PSSetShader(frame.ps.Get(), nullptr, 0);
      context.setViewport(kPacingWidth, kPacingHeight);
      for (unsigned draw = 0; draw < kPacingDraws; draw++)
        immediate->Draw(frame.vertexCount, 0);
    }

    // How many frames a suite measures.
    //
    // The frames flag makes a comparison gate worst1Pct, and summarize() takes
    // that as the mean of the slowest max(1, count / 100) samples: at 120 frames
    // the "1% low" was a single frame, which moves by more than any useful
    // tolerance between two runs of the same build. Every series here therefore
    // measures at least 300 frames, where the statistic is a mean of three. The
    // only exception is a software adapter, which draws this group tens of
    // minutes long: it measures a tenth of the frames, and because three samples
    // are not a 1% low either, that run drops the frames gate instead of gating
    // one frame - framePolicy() and the note say both.
    unsigned frameCount(Context& context, const char* suite, unsigned frames) {
      const unsigned samples = context.options().samples;
      if (context.isWarp()) {
        const unsigned shortened = (std::max)(samples, frames / 10);
        context.recorder().note(std::string(suite) + ".frames", formatString(
          "%u measured frames instead of %u, and no frames gate: the %s adapter cannot run the full series in a "
          "reasonable time, and %u samples are too few for a 1%% low", shortened, frames,
          context.driverType().c_str(), shortened));
        return shortened;
      }
      return (std::max)(frames, samples);
    }

    // The policy a frame-time series is recorded with: the same tolerances
    // everywhere, and the frames gate wherever the series is long enough for the
    // 1% low to be a mean rather than a single frame. A shortened series - a
    // software adapter - keeps its tolerance and loses the gate, as its note says.
    MetricPolicy framePolicy(const Context& context, double tolerancePct, double floor) {
      return MetricPolicy{ true, tolerancePct, floor, !context.isWarp() };
    }

    // A series that did not measure frames must not be recorded. A present that
    // failed mid-series (a removed device) does no work, so every later frame is
    // a cheap one and the suite would report a faster run for work that stopped.
    bool checkSeries(const Context::FrameSeries& series, const char* suite, std::string& error) {
      if (!series.anyTimed()) {
        error = formatString("%s recorded no frames", suite);
        return false;
      }
      if (series.presentFailures) {
        error = formatString("%s: %u of %zu presents failed (first %s), so the series is not a frame time",
          suite, series.presentFailures, series.ms.size(), formatHResult(series.firstFailure).c_str());
        return false;
      }
      // An occluded present did no present work (Windows' Direct3D 11 answers
      // DXGI_STATUS_OCCLUDED for a window the desktop does not compose), so its
      // frame time would describe the submit alone - and differently on each
      // implementation. Every series runs with the window shown (VisibleWindow);
      // a fifth occluded all the same is a skip, not a frame time.
      if (series.allOccluded() || series.occluded * 5 > series.ms.size()) {
        error = formatString("SKIP: %s: %u of %zu presents were occluded, so the desktop did not compose the window "
          "and the frames were not presented", suite, series.occluded, series.ms.size());
        return false;
      }
      return true;
    }

    // A hidden window is why a VSync present answers at once with
    // DXGI_STATUS_OCCLUDED: DXGI paces a present only for a window the desktop
    // composes. The window is shown for the series and hidden however the suite
    // leaves, including the paths that fail.
    class VisibleWindow {
    public:
      explicit VisibleWindow(Context& context) : m_context(context) { m_context.setPresentVisible(true); }
      ~VisibleWindow() { m_context.setPresentVisible(false); }
      VisibleWindow(const VisibleWindow&) = delete;
      VisibleWindow& operator=(const VisibleWindow&) = delete;

    private:
      Context& m_context;
    };

    // DXUP's own limiter is dxgi.maxFrameRate, off by default and owned by the
    // runner's DXUP_config.ini, which a benchmark cannot set: the note says
    // whether it can have been engaged at all, so nobody reads this metric as
    // DXUP's limiter when it is the application's own pacing.
    std::string limiterConfigNote() {
      char path[512] = {};
      const DWORD length = GetEnvironmentVariableA("DXUP_CONFIG_FILE", path, sizeof(path));
      if (length > 0 && length < sizeof(path)) {
        return formatString("DXUP_CONFIG_FILE=%s: dxgi.maxFrameRate there decides whether DXUP's limiter is in this "
          "number", path);
      }
      return "DXUP_CONFIG_FILE unset: dxgi.maxFrameRate defaults to 0, so DXUP's own limiter is not engaged and this "
        "metric measures application-side pacing only";
    }

    // The interval DXUP_TRIM_INTERVAL_MS holds, empty when the run has none.
    std::string trimIntervalSetting() {
      char text[64] = {};
      const DWORD length = GetEnvironmentVariableA("DXUP_TRIM_INTERVAL_MS", text, sizeof(text));
      return length > 0 && length < sizeof(text) ? std::string(text) : std::string();
    }

    // The interval DXUP's allocator actually trims on: its own default, ten
    // seconds, when the variable is absent.
    double trimIntervalInForce() {
      const std::string setting = trimIntervalSetting();
      return setting.empty() ? 10000.0 : std::strtod(setting.c_str(), nullptr);
    }

    // A series' own length, summed from its frames: what decides whether a trim on
    // that interval can fall inside it.
    double seriesDurationMs(const Context::FrameSeries& series) {
      double total = 0.0;
      for (double ms : series.ms)
        total += ms;
      return total;
    }

    // DXUP reads DXUP_TRIM_INTERVAL_MS through std::getenv
    // (d3d12_placed_allocator.h trimIntervalMs), which on MSVC reads the C
    // runtime's snapshot of the environment taken when d3d11.dll initialised -
    // before main, because the DLL is import-linked. SetEnvironmentVariableA
    // cannot reach that snapshot, so this file reads the variable and reports it
    // instead of setting one: the value the process was launched with is the value
    // DXUP uses, and only the runner's launch environment (or a shell that already
    // had it) can put a short one there. The repository's own test app spawns a
    // child for the same reason.
    //
    // DXUP's present path calls trimIdleMemory() on every present
    // (d3d12_backend_context.cpp presentImage) and that walk's sub-trims are gated
    // by this interval: when it is short enough to fall inside a series it does
    // allocator, recycle-order and staging-spare work inside the frames of every
    // suite in this group - game_frame, game_frame_gpu, shader_compile, streaming,
    // residency_trim, frame_limiter and present_mode, on DXUP, whose allocator it
    // is - so each suite records the interval its own numbers were taken under,
    // and how many trims fit in them. At the ten second default none does, and a
    // note that claimed otherwise would be the one thing a reader cannot check.
    void noteTrimInterval(Context& context, const char* suite, const Context::FrameSeries& series) {
      const std::string setting = trimIntervalSetting();
      const double interval = trimIntervalInForce();
      context.recorder().noteNumber(std::string(suite) + ".trim_interval_ms", interval);
      if (setting.empty()) {
        context.recorder().note(std::string(suite) + ".trim_interval_source",
          "unset: DXUP trims on its ten second default, so the allocator walk does no sub-trim work inside these "
          "frames, and only a launch environment that set it reaches DXUP's C runtime");
        return;
      }
      const unsigned trims = interval > 0.0 ? static_cast<unsigned>(seriesDurationMs(series) / interval) : 0u;
      context.recorder().note(std::string(suite) + ".trim_interval_source", formatString(
        "from the launch environment, the only path to DXUP's C runtime: about %u trims fall inside this series",
        trims));
    }

    // A winmm entry point the benchmark links no import library for, loaded the
    // way the shader compiler loads D3DCompile.
    FARPROC winmmFunction(const char* name) {
      static HMODULE module = LoadLibraryA("winmm.dll");
      return module ? GetProcAddress(module, name) : nullptr;
    }

    // timeBeginPeriod/timeEndPeriod through winmm.dll, the fallback when no
    // high-resolution waitable timer exists. Both sides name the same period: a
    // raise of 1 ms is undone by timeEndPeriod(1), while timeEndPeriod(0) answers
    // TIMERR_NOCANDO and leaves the 1 ms request standing for the rest of the
    // process, which is the process-wide state this benchmark must give back.
    bool beginTimerPeriod(unsigned milliseconds) {
      using TimePeriodFn = UINT(WINAPI*)(UINT);
      static const TimePeriodFn begin = reinterpret_cast<TimePeriodFn>(winmmFunction("timeBeginPeriod"));
      return begin && begin(milliseconds) == 0;
    }

    bool endTimerPeriod(unsigned milliseconds) {
      using TimePeriodFn = UINT(WINAPI*)(UINT);
      static const TimePeriodFn end = reinterpret_cast<TimePeriodFn>(winmmFunction("timeEndPeriod"));
      return end && end(milliseconds) == 0;
    }

    // The machine's timer resolution, in milliseconds: ntdll reports it in 100 ns
    // units, and Windows keeps one value for the whole system - another process
    // holding 1 ms shows here as readily as this one. Zero when it cannot be read.
    double queryTimerResolutionMs() {
      using QueryTimerResolutionFn = LONG(WINAPI*)(ULONG*, ULONG*, ULONG*);
      static const QueryTimerResolutionFn query = [] {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        if (!ntdll)
          return static_cast<QueryTimerResolutionFn>(nullptr);
        return reinterpret_cast<QueryTimerResolutionFn>(GetProcAddress(ntdll, "NtQueryTimerResolution"));
      }();
      ULONG minimum = 0, maximum = 0, current = 0;
      if (query && query(&minimum, &maximum, &current) == 0 && current)
        return double(current) / 10000.0;
      return 0.0;
    }

    // A 60 Hz deadline grid, paced the way DXUP's own limiter paces it
    // (d3d12_frame_pacer.h paceSleep): a high-resolution waitable timer up to the
    // last half millisecond, which is a real spin. Sleep alone cannot hold a
    // 16.667 ms grid - its granularity is the system timer, 1 to 15.625 ms - and
    // that granularity is the subject of this metric, not noise around it. A
    // frame that overran skips the slots it missed instead of bursting to catch
    // up, as a limiter that targets the display's grid does.
    class FramePacer {
    public:
      FramePacer() {
        QueryPerformanceFrequency(&m_frequency);
        m_period = static_cast<long long>(double(m_frequency.QuadPart) * kPeriodMs / 1000.0 + 0.5);
        m_spin = m_frequency.QuadPart / 2000;
        LARGE_INTEGER anchor = {};
        QueryPerformanceCounter(&anchor);
        m_deadline = anchor.QuadPart + m_period;

        // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION is 0x2 (Windows 10 1803), spelled
        // out here as DXUP's pacer spells it rather than relied on from a header.
        m_timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
        if (m_timer) {
          m_timerKind = "high-resolution waitable timer";
        } else {
          m_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
          // A timer at the default resolution rounds a wait up to the system
          // tick, so the process asks for a 1 ms period, as a game's pacer does,
          // and gives that same period back when it is done.
          m_requestedPeriod = kTimerPeriodMs;
          m_periodRaised = beginTimerPeriod(m_requestedPeriod);
          m_timerKind = m_timer ? "waitable timer at the system resolution" : "spin only";
        }
        m_resolution = queryTimerResolutionMs();
      }

      ~FramePacer() {
        // Only a raise that was granted is undone, and it is undone with the
        // period it asked for: timeEndPeriod(0) answers TIMERR_NOCANDO and leaves
        // the request standing.
        if (m_periodRaised)
          endTimerPeriod(m_requestedPeriod);
        if (m_timer)
          CloseHandle(m_timer);
      }

      FramePacer(const FramePacer&) = delete;
      FramePacer& operator=(const FramePacer&) = delete;

      // Waits for the slot this frame belongs to.
      void wait() {
        for (;;) {
          LARGE_INTEGER now = {};
          QueryPerformanceCounter(&now);
          const long long left = m_deadline - m_spin - now.QuadPart;
          if (left <= 0 || !m_timer)
            break;
          LARGE_INTEGER due = {};
          due.QuadPart = -static_cast<long long>(double(left) * 1e7 / double(m_frequency.QuadPart));
          if (!SetWaitableTimer(m_timer, &due, 0, nullptr, nullptr, FALSE))
            break;
          WaitForSingleObject(m_timer, static_cast<DWORD>(left * 1000 / m_frequency.QuadPart) + 1);
        }
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= m_deadline) {
          // The frame before this one overran its slot, so the wait found nothing
          // left to wait for: the deadline this metric counts as missed.
          if (now.QuadPart > m_deadline)
            m_lateFrames++;
          return;
        }
        do {
          YieldProcessor();
          QueryPerformanceCounter(&now);
        } while (now.QuadPart < m_deadline);
      }

      // Schedules the next slot on the 16.667 ms grid.
      void advance() {
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        unsigned steps = 1;
        m_deadline += m_period;
        while (m_deadline <= now.QuadPart) {
          m_deadline += m_period;
          steps++;
        }
        if (steps > 1)
          m_skippedSlots += steps - 1;
      }

      unsigned lateFrames() const { return m_lateFrames; }
      unsigned skippedSlots() const { return m_skippedSlots; }

      // What paced the series, the period this run asked for and the resolution
      // the machine runs at. ntdll's timer resolution is system-wide: another
      // process holding 1 ms shows up here as easily as this run's own request,
      // so the requested period is what says whether this run asked for anything.
      std::string pacingDescription() const {
        const std::string period = m_requestedPeriod
          ? formatString("this run requested a %u ms period (%s)", m_requestedPeriod,
              m_periodRaised ? "granted" : "refused")
          : std::string("this run requested no system timer period");
        const std::string resolution = m_resolution > 0.0
          ? formatString("%.3f ms", m_resolution)
          : std::string("unreadable");
        return formatString("%s, %s, machine timer resolution %s (system-wide: another process's request shows "
          "here too)", m_timerKind, period.c_str(), resolution.c_str());
      }

    private:
      static constexpr double kPeriodMs = 1000.0 / 60.0;
      static constexpr unsigned kTimerPeriodMs = 1;
      LARGE_INTEGER m_frequency = {};
      long long m_period = 0;
      long long m_spin = 0;
      long long m_deadline = 0;
      HANDLE m_timer = nullptr;
      const char* m_timerKind = "unknown";
      unsigned m_lateFrames = 0;
      unsigned m_skippedSlots = 0;
      unsigned m_requestedPeriod = 0;
      double m_resolution = 0.0;
      bool m_periodRaised = false;
    };

  } // namespace

  // ---------------------------------------------------------------------------
  // hitch.game_frame
  //
  // A realistic 1080p game frame with the GPU pipelined behind it: 1513 draws,
  // 24 deferred lights and eight dependent post passes, presented once a frame
  // with no drain. This is where the effort's acceptance rule is measured - a
  // change that shortens the average frame by submitting differently can also
  // make one frame in a hundred long, and the 1% low and hitch count catch it.
  bool hitchGameFrame(Context& context, std::string& error) {
    GameFrame frame;
    if (!createGameFrame(context, frame, error))
      return false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.game_frame", 300), 40, 0, 0,
      [&](unsigned) { drawGameFrame(context, frame); });
    if (!checkSeries(series, "hitch.game_frame", error))
      return false;
    context.recorder().note("hitch.game_frame.work", formatString(
      "%u shadow + %u G-buffer + %u light + %u particle + %u post draws and 1 composite at %ux%u, GPU pipelined",
      kShadowDraws, kGeometryDraws, kLightPasses, kParticleDraws, kPostPasses, kSceneWidth, kSceneHeight));
    noteTrimInterval(context, "hitch.game_frame", series);
    record(context.recorder(), "hitch", "hitch.game_frame.frame_ms", "ms", series.ms,
      framePolicy(context, 4.0, 0.001));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.game_frame_gpu
  //
  // The same frame with the GPU drained after every frame: the pure cost of one
  // frame with nothing queued behind it, comparable across builds. A change that
  // wins CPU time by moving work onto the GPU shows up here and not in the
  // pipelined suite above.
  bool hitchGameFrameGpu(Context& context, std::string& error) {
    GameFrame frame;
    if (!createGameFrame(context, frame, error))
      return false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.game_frame_gpu", 300), 30, 1,
      0, [&](unsigned) { drawGameFrame(context, frame); });
    if (!checkSeries(series, "hitch.game_frame_gpu", error))
      return false;
    noteTrimInterval(context, "hitch.game_frame_gpu", series);
    record(context.recorder(), "hitch", "hitch.game_frame_gpu.frame_ms", "ms", series.ms,
      framePolicy(context, 4.0, 0.001));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.shader_compile
  //
  // First-use pipeline creation inside the frame loop: every frame compiles one
  // pixel shader whose bytecode no earlier frame produced, draws once with it and
  // keeps it. This is the classic multi-hundred-millisecond hitch, and what
  // d3d11.asyncShaders exists for. The spike frames are the measurement, so the
  // compiles are never hoisted out of the series; only the target, the vertex
  // shader and the draw path are warm.
  bool hitchShaderCompile(Context& context, std::string& error) {
    Target target;
    if (!context.createColorTarget(kSceneWidth, kSceneHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, target, error))
      return false;
    ComPtr<ID3D11VertexShader> fullscreenVs;
    if (!context.createVertexShader(fullscreenTriangleVs(), "main", fullscreenVs, error))
      return false;
    const float params[16] = {
      0.5f, 0.75f, 1.0f, 1.0f,
      0.0f, 0.0f, 0.0f, 0.0f,
      0.9f, 0.7f, 0.5f, 1.0f,
      1.0f / float(kSceneWidth), 1.0f / float(kSceneHeight), 2.0f, 2.0f,
    };
    ComPtr<ID3D11Buffer> constants;
    if (!context.createBuffer(static_cast<UINT>(sizeof(params)), D3D11_BIND_CONSTANT_BUFFER, 0, 0, params,
          constants, error))
      return false;

    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = target.rtv.Get();
    immediate->OMSetRenderTargets(1, &rtv, nullptr);
    immediate->IASetInputLayout(nullptr);
    immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    immediate->VSSetShader(fullscreenVs.Get(), nullptr, 0);
    ID3D11Buffer* constantBuffer = constants.Get();
    immediate->PSSetConstantBuffers(0, 1, &constantBuffer);
    context.setViewport(kSceneWidth, kSceneHeight);

    // Every variant stays alive, as a game keeps the shader it compiled, and the
    // counter runs across warm-up so no measured frame repeats warm-up bytecode.
    std::vector<ComPtr<ID3D11PixelShader>> variants;
    unsigned long long variant = 0;
    bool compileFailed = false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.shader_compile", 300), 8, 0,
      0, [&](unsigned) {
      if (compileFailed)
        return;
      char source[512] = {};
      std::snprintf(source, sizeof(source),
        "cbuffer Frame : register(b0) { float4 params[4]; };\n"
        "float4 main(float4 position : SV_Position) : SV_Target {\n"
        "  return float4(params[0].xyz * %.1ff + float3(position.xy * 0.0001f, 0.0f), 1.0f);\n"
        "}\n", double(variant));
      variant++;
      ComPtr<ID3D11PixelShader> shader;
      std::string compileError;
      if (!context.createPixelShader(source, "main", shader, compileError)) {
        error = "CreatePixelShader(first-use variant) failed: " + compileError;
        compileFailed = true;
        return;
      }
      variants.push_back(std::move(shader));
      immediate->PSSetShader(variants.back().Get(), nullptr, 0);
      immediate->Draw(3, 0);
    });
    if (compileFailed)
      return false;
    if (!checkSeries(series, "hitch.shader_compile", error))
      return false;
    context.recorder().note("hitch.shader_compile.variants", formatString(
      "%zu distinct ps_5_0 bytecodes, D3DCompile and CreatePixelShader inside the frame", variants.size()));
    noteTrimInterval(context, "hitch.shader_compile", series);
    record(context.recorder(), "hitch", "hitch.shader_compile.frame_ms", "ms", series.ms,
      framePolicy(context, 5.0, 0.001));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.streaming
  //
  // Resource management inside the frame loop: eight 256x256 textures and four
  // vertex buffers created per frame while the game frame draws, with the ones
  // created eight frames ago destroyed in the same frame. One of the new textures
  // is sampled by that frame's particle pass, so its memory cannot be handed to
  // the next allocation until the GPU retires the draw that read it - that wait
  // is what a streaming game hitches on. That is a streaming game's steady state,
  // and where an allocation strategy that batches work per frame turns into a
  // visible hitch.
  bool hitchStreaming(Context& context, std::string& error) {
    GameFrame frame;
    if (!createGameFrame(context, frame, error))
      return false;

    constexpr unsigned kTexturesPerFrame = 8;
    constexpr unsigned kBuffersPerFrame = 4;
    constexpr unsigned kRingFrames = 8;
    // A ring, not a create/destroy pair: a streamed resource lives a few frames,
    // as the GPU is still reading it while its replacement is recorded.
    std::vector<Target> textures(kTexturesPerFrame * kRingFrames);
    std::vector<ComPtr<ID3D11Buffer>> buffers(kBuffersPerFrame * kRingFrames);
    unsigned long long frameIndex = 0;
    bool churnFailed = false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.streaming", 300), 40, 0, 0,
      [&](unsigned) {
      if (churnFailed)
        return;
      const unsigned slot = static_cast<unsigned>(frameIndex % kRingFrames);
      frameIndex++;
      for (unsigned i = 0; i < kTexturesPerFrame; i++) {
        // createColorTarget() releases what the slot held, so the destruction of
        // the texture streamed eight frames ago lands inside this frame.
        if (!context.createColorTarget(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE,
              textures[slot * kTexturesPerFrame + i], error)) {
          churnFailed = true;
          return;
        }
      }
      for (unsigned i = 0; i < kBuffersPerFrame; i++) {
        if (!context.createBuffer(64 * 1024, D3D11_BIND_VERTEX_BUFFER, 0, 0, nullptr,
              buffers[slot * kBuffersPerFrame + i], error)) {
          churnFailed = true;
          return;
        }
      }
      drawGameFrame(context, frame, textures[slot * kTexturesPerFrame].srv.Get());
    });
    if (churnFailed)
      return false;
    if (!checkSeries(series, "hitch.streaming", error))
      return false;
    context.recorder().note("hitch.streaming.ring", formatString(
      "%u textures of 256x256 and %u vertex buffers of 64 KB per frame, released %u frames later, one texture "
      "sampled by the frame that created it", kTexturesPerFrame, kBuffersPerFrame, kRingFrames));
    // A wider tolerance than a CPU metric's: the allocator hands out different
    // addresses every run, and the driver's heuristics move with them.
    noteTrimInterval(context, "hitch.streaming", series);
    record(context.recorder(), "hitch", "hitch.streaming.frame_ms", "ms", series.ms,
      framePolicy(context, 6.0, 0.001));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.residency_trim
  //
  // Memory pressure against a running frame loop: two gigabytes of 64 MB
  // textures are resident while every frame allocates one more and releases the
  // oldest, so the driver has to evict to honour an allocation. Eviction and
  // DXUP's idle trim are the part of residency that lands in a frame - the trim
  // only when the process was launched with a short trim interval, which the
  // suite's note reports; an adapter that cannot hold the budget skips rather
  // than reporting a frame with no pressure behind it.
  bool hitchResidencyTrim(Context& context, std::string& error) {
    // What has to be resident for the pressure to be real: the ring, the frame's
    // own targets, and the slot the loop adds before it releases the oldest.
    // D3D11 satisfies an allocation over budget by evicting or paging, so a card
    // that cannot hold this would run the suite with the ring paged over PCIe and
    // the frame times would describe paging, not residency.
    constexpr unsigned kRingSize = 32;
    constexpr UINT kTextureSize = 4096;   // 64 MB of RGBA8
    const unsigned long long ringBytes = static_cast<unsigned long long>(kRingSize) * 64ull * 1024ull * 1024ull;
    const unsigned long long frameBytes =
      6ull * kSceneWidth * kSceneHeight * 4ull       // three G-buffer targets, accumulation, two post targets
      + 1ull * kSceneWidth * kSceneHeight * 4ull     // the scene's depth target
      + 1ull * kShadowSize * kShadowSize * 4ull;     // the shadow map
    const unsigned long long slotBytes = 64ull * 1024ull * 1024ull;
    const unsigned long long budget = ringBytes + frameBytes + slotBytes;
    const AdapterInfo& adapter = context.recorder().info();
    if (adapter.memoryBytes < budget) {
      error = formatString("SKIP: needs %llu MB of dedicated video memory (a %llu MB ring, a %llu MB frame and one "
        "slot more), this adapter has %llu MB", budget >> 20, ringBytes >> 20, frameBytes >> 20,
        static_cast<unsigned long long>(adapter.memoryBytes) >> 20);
      return false;
    }

    GameFrame frame;
    if (!createGameFrame(context, frame, error))
      return false;
    std::vector<Target> ring(kRingSize);
    for (unsigned i = 0; i < kRingSize; i++) {
      if (!context.createColorTarget(kTextureSize, kTextureSize, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, ring[i], error)) {
        const std::string reason = error;
        error = formatString("SKIP: the adapter cannot hold %u MB of residency textures (%s)",
          kRingSize * 64, reason.c_str());
        return false;
      }
    }

    unsigned long long frameIndex = 0;
    bool trimFailed = false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.residency_trim", 300), 30, 0,
      0, [&](unsigned) {
      if (trimFailed)
        return;
      const unsigned slot = static_cast<unsigned>(frameIndex % kRingSize);
      frameIndex++;
      // One texture more than the ring holds, then the oldest one goes: the
      // allocation has to evict, and both land in the frame they are timed in.
      Target fresh;
      if (!context.createColorTarget(kTextureSize, kTextureSize, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D11_BIND_SHADER_RESOURCE, fresh, error)) {
        trimFailed = true;
        return;
      }
      ring[slot] = std::move(fresh);
      drawGameFrame(context, frame);
    });
    if (trimFailed)
      return false;
    if (!checkSeries(series, "hitch.residency_trim", error))
      return false;
    // The trim is half of what this suite is for, and it only happens when the
    // process was launched with a short DXUP_TRIM_INTERVAL_MS: DXUP's idle trim
    // runs on the interval the suite recorded above, and a series of a few seconds
    // holds one only when that interval is shorter than it. Otherwise these frames
    // measure eviction alone, which the note states rather than implies.
    const double interval = trimIntervalInForce();
    const double duration = seriesDurationMs(series);
    const unsigned trims = interval > 0.0 ? static_cast<unsigned>(duration / interval) : 0u;
    context.recorder().note("hitch.residency_trim.trim", trims > 0
      ? formatString("about %u idle trims fall inside this %.0f ms series at the %u ms interval recorded above, so "
          "trim work is part of these frames", trims, duration, static_cast<unsigned>(interval))
      : formatString("no idle trim falls inside this %.0f ms series at the %u ms interval recorded above: these "
          "frames measure eviction without a trim, and only a process launched with a shorter "
          "DXUP_TRIM_INTERVAL_MS measures one", duration, static_cast<unsigned>(interval)));
    context.recorder().note("hitch.residency_trim.budget", formatString(
      "%u resident 64 MB RGBA8 textures, one allocation and one release per frame", kRingSize));
    // Eviction is the driver's heuristic, and it moves by more than a percentage
    // between driver versions: the tolerance is wide, the metric is not ignored.
    noteTrimInterval(context, "hitch.residency_trim", series);
    record(context.recorder(), "hitch", "hitch.residency_trim.frame_ms", "ms", series.ms,
      framePolicy(context, 10.0, 0.001));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.frame_limiter
  //
  // A 60 Hz CPU-capped loop: present immediately, then sit out the rest of the
  // 16.667 ms slot on a high-resolution timer and a spin, as DXUP's own limiter
  // paces. The metric is the interval between presents, so this measures pacing -
  // the frames that arrive late and the frames that arrive unevenly - and not
  // throughput.
  //
  // The frame it paces is the light one, 256 draws into a 1280x720 target, and it
  // has to be lighter than the slot: the realistic frame the other suites draw is
  // about 32 ms of 1080p writes, so it would miss the grid on every frame, the
  // pacer would push the deadline a whole period at a time, and the series would
  // be whole multiples of 16.667 ms - a frame that got 30% slower would leave the
  // number the comparison gates exactly where it was. Light, a missed deadline
  // means the pacer or the present cost moved, which is what the id is for.
  //
  // The policy floor is jitter-sized, a quarter of a millisecond, and deliberately
  // not one display interval: a 16.7 ms floor would also swallow a frame rate
  // halved from 60 to 30 fps, which is a 16.6 ms difference and has to be able to
  // fail. The percentage and the frames gate decide.
  bool hitchFrameLimiter(Context& context, std::string& error) {
    PacingFrame pacing;
    if (!createPacingFrame(context, pacing, error))
      return false;

    FramePacer pacer;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.frame_limiter", 300), 30, 0,
      0, [&](unsigned) {
      // Wait first: the sample then spans the whole slot from the previous
      // present, with the wait inside it where the jitter is.
      pacer.wait();
      drawPacingFrame(context, pacing);
      pacer.advance();
    });
    if (!checkSeries(series, "hitch.frame_limiter", error))
      return false;
    // What paced the series, the resolution it achieved, and how many deadlines
    // it missed: a coarse process has to be visible here rather than folded into
    // the median, and so does a limiter that could not be engaged at all.
    context.recorder().note("hitch.frame_limiter.work", formatString(
      "%u draws into %ux%u, light enough that the pacer decides the interval", kPacingDraws, kPacingWidth,
      kPacingHeight));
    context.recorder().note("hitch.frame_limiter.timer", pacer.pacingDescription());
    context.recorder().noteNumber("hitch.frame_limiter.late_frames", double(pacer.lateFrames()));
    context.recorder().noteNumber("hitch.frame_limiter.skipped_slots", double(pacer.skippedSlots()));
    context.recorder().note("hitch.frame_limiter.limiter", limiterConfigNote());
    noteTrimInterval(context, "hitch.frame_limiter", series);
    record(context.recorder(), "hitch", "hitch.frame_limiter.frame_ms", "ms", series.ms,
      framePolicy(context, 8.0, 0.25));
    return true;
  }

  // ---------------------------------------------------------------------------
  // hitch.present_mode
  //
  // The realistic frame presented with sync interval 1: the VSync path, where a
  // driver may block in Present instead of returning, and where an improvement to
  // the immediate path can quietly break the presented one. The window is shown
  // for the series because DXGI only paces a present the desktop composes; if it
  // was ignored anyway the suite skips instead of recording submit times as a
  // frame.
  bool hitchPresentMode(Context& context, std::string& error) {
    GameFrame frame;
    if (!createGameFrame(context, frame, error))
      return false;
    VisibleWindow visible(context);
    const Context::FrameSeries series = context.frameSeriesMs(frameCount(context, "hitch.present_mode", 300), 30, 1,
      1, [&](unsigned) { drawGameFrame(context, frame); });
    if (!checkSeries(series, "hitch.present_mode", error))
      return false;
    context.recorder().noteNumber("hitch.present_mode.occluded_presents", double(series.occluded));
    context.recorder().note("hitch.present_mode.window", context.presentVisible()
      ? "visible: the desktop composes it, so a VSync present waits for the display"
      : "hidden: a VSync present would answer at once");
    // An occluded present did no display work. A fifth of the series is enough to
    // say the desktop did not compose the window, so real VSync pacing was not
    // measured: that is a skip, not a frame time.
    if (series.allOccluded() || series.occluded * 5 > series.ms.size()) {
      error = formatString("SKIP: %u of %zu presents were occluded with the window shown, so the desktop did not "
        "compose it and VSync pacing was not measured", series.occluded, series.ms.size());
      return false;
    }
    noteTrimInterval(context, "hitch.present_mode", series);
    record(context.recorder(), "hitch", "hitch.present_mode.frame_ms", "ms", series.ms,
      framePolicy(context, 4.0, 0.001));
    return true;
  }

  void registerHitchSuites(std::vector<Suite>& suites) {
    // Nothing is configured here. DXUP reads its trim interval through the C
    // runtime's environment snapshot taken when d3d11.dll loaded, so a variable
    // this process sets would never reach it: the runner launches the process with
    // DXUP_TRIM_INTERVAL_MS in its environment, and the suites report the value
    // that arrived.
    suites.push_back(Suite{ "hitch", "hitch.game_frame", "a realistic 1080p game frame, GPU pipelined",
      &hitchGameFrame });
    suites.push_back(Suite{ "hitch", "hitch.game_frame_gpu", "the same frame, GPU drained every frame",
      &hitchGameFrameGpu });
    suites.push_back(Suite{ "hitch", "hitch.shader_compile", "first-use pixel shader per frame",
      &hitchShaderCompile });
    suites.push_back(Suite{ "hitch", "hitch.streaming", "textures and buffers created inside the frame loop",
      &hitchStreaming });
    suites.push_back(Suite{ "hitch", "hitch.residency_trim", "residency eviction against a running frame loop",
      &hitchResidencyTrim });
    suites.push_back(Suite{ "hitch", "hitch.frame_limiter", "60 Hz CPU-capped pacing", &hitchFrameLimiter });
    suites.push_back(Suite{ "hitch", "hitch.present_mode", "the same frame presented with sync interval 1",
      &hitchPresentMode });
  }

} // namespace bench
