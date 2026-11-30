// CPU-bound benchmarks: what a draw, a bind or a resource costs on the thread
// that calls Direct3D, with the GPU given nothing to do (a 1x1 target) so the
// number describes DXUP's front end and D3D12 backend rather than the GPU.
//
// Every suite reaches the same decisions a D3D11 game makes thousands of times
// a frame: bind state, write a constant buffer, map a vertex buffer, switch a
// render target, look up a pipeline. Those are where a translation layer's CPU
// time goes, and where a change that helps one path can quietly hurt another.
//
// Metric ids are the contract with bench_manifest.json and must not change.
#include "bench_common.h"

#include <array>

namespace bench {

  namespace {

    // Shader sources: trivial work so nothing but the API call is measured.
    const char* kSolidVs() {
      return R"(
struct VSOutput {
  float4 position : SV_Position;
  float2 uv : TEXCOORD0;
};
VSOutput main(uint vertexId : SV_VertexID) {
  float2 positions[3] = { float2(-1.0f, -1.0f), float2(-1.0f, 3.0f), float2(3.0f, -1.0f) };
  VSOutput output;
  output.position = float4(positions[vertexId], 0.0f, 1.0f);
  output.uv = positions[vertexId] * 0.5f + 0.5f;
  return output;
}
)";
    }

    const char* kSamplePs() {
      return R"(
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
Texture2D<float4> t2 : register(t2);
Texture2D<float4> t3 : register(t3);
Texture2D<float4> t4 : register(t4);
Texture2D<float4> t5 : register(t5);
Texture2D<float4> t6 : register(t6);
Texture2D<float4> t7 : register(t7);
// u1, not u0: a UAV may not share the register the output hangs off.
RWTexture2D<float4> u1 : register(u1);
cbuffer Params : register(b0) { float4 params[16]; };
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  int3 at = int3(int2(uv * 4.0f), 0);
  float4 sum = t0.Load(at) + t1.Load(at) + t2.Load(at) + t3.Load(at)
    + t4.Load(at) + t5.Load(at) + t6.Load(at) + t7.Load(at);
  sum += u1.Load(at);
  return sum * 0.125f + params[0];
}
)";
    }

    const char* kComputePs() {
      return R"(
cbuffer Params : register(b0) { float4 params[16]; };
float4 main(float4 position : SV_Position) : SV_Target { return params[1] * 0.25f; }
)";
    }

    const char* kWriteCs() {
      return R"(
RWStructuredBuffer<uint> counter : register(u0);
[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) { counter[0] = id.x; }
)";
    }

    // Everything the CPU suites bind, built once so each suite times only its
    // own calls.
    struct CpuSetup {
      Target target;                    // 1x1 render target
      ComPtr<ID3D11VertexShader> vs;
      ComPtr<ID3D11PixelShader> ps;
      ComPtr<ID3D11PixelShader> altPs;
      ComPtr<ID3D11ComputeShader> cs;
      ComPtr<ID3D11Buffer> constants;
      ComPtr<ID3D11Buffer> dynamicVertexBuffer;
      ComPtr<ID3D11Buffer> dynamicConstants;
      ComPtr<ID3D11Buffer> counter;
      std::array<Target, 8> textures;
      std::array<ComPtr<ID3D11SamplerState>, 2> samplers;
      std::array<ComPtr<ID3D11BlendState>, 4> blendStates;
      std::array<ComPtr<ID3D11RasterizerState>, 2> rasterizerStates;
      std::array<ComPtr<ID3D11DepthStencilState>, 2> depthStates;
      std::array<Target, 4> switchTargets;
      std::array<ComPtr<ID3D11VertexShader>, 16> pipelineShaders;
    };

    bool createCpuSetup(Context& context, CpuSetup& setup, std::string& error) {
      if (!context.createColorTarget(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, setup.target, error)
       || !context.createVertexShader(kSolidVs(), "main", setup.vs, error)
       || !context.createPixelShader(kSamplePs(), "main", setup.ps, error)
       || !context.createPixelShader(kComputePs(), "main", setup.altPs, error)
       || !context.createComputeShader(kWriteCs(), "main", setup.cs, error))
        return false;

      if (!context.createBuffer(256, D3D11_BIND_CONSTANT_BUFFER, 0, 0, nullptr, setup.constants, error)
       || !context.createDynamicBuffer(64 * 1024, D3D11_BIND_VERTEX_BUFFER, setup.dynamicVertexBuffer, error)
       || !context.createDynamicBuffer(256, D3D11_BIND_CONSTANT_BUFFER, setup.dynamicConstants, error)
       || !context.createBuffer(4, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4, nullptr,
            setup.counter, error))
        return false;

      for (Target& texture : setup.textures) {
        if (!context.createColorTarget(4, 4, DXGI_FORMAT_R8G8B8A8_UNORM,
              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, texture, error))
          return false;
      }
      for (Target& target : setup.switchTargets) {
        if (!context.createColorTarget(64, 64, DXGI_FORMAT_R8G8B8A8_UNORM,
              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, target, error))
          return false;
      }

      D3D11_SAMPLER_DESC samplerDesc = {};
      samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
      samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
      for (auto& sampler : setup.samplers) {
        if (FAILED(context.device()->CreateSamplerState(&samplerDesc, sampler.ReleaseAndGetAddressOf()))) {
          error = "CreateSamplerState failed";
          return false;
        }
      }

      D3D11_BLEND_DESC blendDesc = {};
      blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      for (size_t i = 0; i < setup.blendStates.size(); i++) {
        blendDesc.RenderTarget[0].BlendEnable = i != 0;
        blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        if (FAILED(context.device()->CreateBlendState(&blendDesc, setup.blendStates[i].ReleaseAndGetAddressOf()))) {
          error = "CreateBlendState failed";
          return false;
        }
      }

      D3D11_RASTERIZER_DESC rasterizerDesc = {};
      rasterizerDesc.FillMode = D3D11_FILL_SOLID;
      rasterizerDesc.CullMode = D3D11_CULL_NONE;
      rasterizerDesc.DepthClipEnable = TRUE;
      for (size_t i = 0; i < setup.rasterizerStates.size(); i++) {
        rasterizerDesc.ScissorEnable = i != 0;
        if (FAILED(context.device()->CreateRasterizerState(&rasterizerDesc, setup.rasterizerStates[i].ReleaseAndGetAddressOf()))) {
          error = "CreateRasterizerState failed";
          return false;
        }
      }

      D3D11_DEPTH_STENCIL_DESC depthDesc = {};
      depthDesc.DepthEnable = TRUE;
      depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      depthDesc.DepthFunc = D3D11_COMPARISON_LESS;
      depthDesc.StencilEnable = FALSE;
      for (size_t i = 0; i < setup.depthStates.size(); i++) {
        // Two distinct states: the second writes no depth.
        depthDesc.DepthWriteMask = i == 0 ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        if (FAILED(context.device()->CreateDepthStencilState(&depthDesc, setup.depthStates[i].ReleaseAndGetAddressOf()))) {
          error = "CreateDepthStencilState failed";
          return false;
        }
      }

      // Sixteen distinguishable vertex shaders: distinct bytecode produces
      // distinct pipelines, as a game's shader variants do.
      char source[4096] = {};
      for (size_t i = 0; i < setup.pipelineShaders.size(); i++) {
        std::snprintf(source, sizeof(source),
          "cbuffer P : register(b0) { float4 params[16]; };\n"
          "struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
          "VO main(uint id : SV_VertexID) {\n"
          "  float2 pos[3] = { float2(-1.0f, -1.0f), float2(-1.0f, 3.0f), float2(3.0f, -1.0f) };\n"
          "  VO o; o.p = float4(pos[id], 0.0f, 1.0f); o.uv = pos[id] * %d.0f * 0.0001f + params[0].xy; return o;\n"
          "}\n", static_cast<int>(i + 1));
        if (!context.createVertexShader(source, "main", setup.pipelineShaders[i], error))
          return false;
      }

      context.context()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      return true;
    }

    // The draw state the CPU suites start from.
    void bindDrawState(Context& context, CpuSetup& setup) {
      ID3D11DeviceContext* immediate = context.context();
      immediate->ClearState();
      ID3D11RenderTargetView* rtv = setup.target.rtv.Get();
      immediate->OMSetRenderTargets(1, &rtv, nullptr);
      context.setViewport(1, 1);
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      immediate->IASetInputLayout(nullptr);
      immediate->VSSetShader(setup.vs.Get(), nullptr, 0);
      immediate->PSSetShader(setup.ps.Get(), nullptr, 0);
      ID3D11Buffer* constants = setup.constants.Get();
      immediate->VSSetConstantBuffers(0, 1, &constants);
      immediate->PSSetConstantBuffers(0, 1, &constants);
      std::array<ID3D11ShaderResourceView*, 8> views = {};
      for (size_t i = 0; i < 8; i++)
        views[i] = setup.textures[i].srv.Get();
      immediate->PSSetShaderResources(0, 8, views.data());
      ID3D11SamplerState* sampler = setup.samplers[0].Get();
      immediate->PSSetSamplers(0, 1, &sampler);
    }

    // A map of a dynamic buffer, discarded whole: the path a game's per-frame
    // constant and vertex data takes.
    bool mapDiscard(Context& context, ID3D11Buffer* buffer, size_t bytes) {
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(context.context()->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        return false;
      std::memset(mapped.pData, 0, bytes);
      context.context()->Unmap(buffer, 0);
      return true;
    }

  } // namespace

  // ---------------------------------------------------------------------------
  // cpu.draw_batch
  //
  // Draws with nothing changing between them: the floor of what DXUP adds to
  // each Draw. A front end that re-derives state, re-scans hazards or records a
  // fresh command list per draw shows up here and nowhere else.
  bool cpuDrawBatch(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 20000;
    double cycles = 0.0;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) { immediate->Draw(3, 0); }, &cycles);
    record(context.recorder(), "cpu", "cpu.draw_batch.ms_per_draw", "ms", samples, MetricPolicy{ true, 5.0, 0.000001 });
    context.recorder().noteNumber("cpu.draw_batch.app_cycles_per_draw", cycles);
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.state_bind
  //
  // Render states, pipelines and samplers rebound without drawing: what
  // DXUP's front end costs per bind, and what a redundant bind must cost
  // (nothing, since it must be elided before it reaches D3D12).
  bool cpuStateBind(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 20000;
    std::vector<double> blend, raster, depth;
    // Each sample measures all three kinds over the same iteration count.
    blend = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      immediate->OMSetBlendState(setup.blendStates[1 + (i & 3)].Get(), nullptr, 0xFFFFFFFF);
    });
    raster = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      immediate->RSSetState(setup.rasterizerStates[i & 1].Get());
    });
    depth = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      immediate->OMSetDepthStencilState(setup.depthStates[i & 1].Get(), 0);
    });
    // The headline is the most expensive bind kind: a change may not win one
    // kind by making another worse.
    std::vector<double> combined;
    combined.reserve(blend.size());
    for (size_t i = 0; i < blend.size(); i++)
      combined.push_back((std::max)(blend[i], (std::max)(raster[i], depth[i])));
    record(context.recorder(), "cpu", "cpu.state_bind.ms_per_draw", "ms", combined, MetricPolicy{ true, 12.0, 0.000001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.constant_update
  //
  // A constant buffer written per draw (64 floats) and then drawn: the single
  // most common per-draw CPU cost in a D3D11 frame.
  bool cpuConstantUpdate(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 10000;
    bool mapFailed = false;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      if (!mapDiscard(context, setup.dynamicConstants.Get(), 256)) {
        mapFailed = true;
        return;
      }
      ID3D11Buffer* constants = setup.dynamicConstants.Get();
      immediate->PSSetConstantBuffers(0, 1, &constants);
      immediate->Draw(3, 0);
    });
    if (mapFailed) {
      error = "Map(WRITE_DISCARD) of the constant buffer failed";
      return false;
    }
    record(context.recorder(), "cpu", "cpu.constant_update.ms_per_draw", "ms", samples, MetricPolicy{ true, 6.0, 0.0000015 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.dynamic_vb
  //
  // A 64 KB dynamic vertex buffer mapped with DISCARD and drawn from, per draw:
  // what DXUP's buffer recycling and upload path costs per draw.
  bool cpuDynamicVertexBuffer(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 5000;
    bool mapFailed = false;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      if (!mapDiscard(context, setup.dynamicVertexBuffer.Get(), 64 * 1024)) {
        mapFailed = true;
        return;
      }
      ID3D11Buffer* buffers[1] = { setup.dynamicVertexBuffer.Get() };
      UINT strides[1] = { 16 };
      UINT offsets[1] = { 0 };
      immediate->IASetVertexBuffers(0, 1, buffers, strides, offsets);
      immediate->Draw(3, 0);
    });
    if (mapFailed) {
      error = "Map(WRITE_DISCARD) of the vertex buffer failed";
      return false;
    }
    record(context.recorder(), "cpu", "cpu.dynamic_vb.ms_per_draw", "ms", samples, MetricPolicy{ true, 6.0, 0.0001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.descriptor_churn
  //
  // Eight read-only views rebound per draw: DXUP's descriptor-table updates and
  // the hazard bookkeeping that goes with them.
  bool cpuDescriptorChurn(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 5000;
    std::array<ID3D11ShaderResourceView*, 8> views = {};
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      for (UINT slot = 0; slot < 8; slot++)
        views[slot] = setup.textures[(i + slot) & 7].srv.Get();
      immediate->PSSetShaderResources(0, 8, views.data());
      immediate->Draw(3, 0);
    });
    record(context.recorder(), "cpu", "cpu.descriptor_churn.ms_per_draw", "ms", samples, MetricPolicy{ true, 5.0, 0.00001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.rt_switch
  //
  // Four render targets alternated, each drawn once: the hazard rescan and
  // barrier batching a change may rework, timed on its own (the targets are
  // 64x64, so no pixel work interferes).
  bool cpuRenderTargetSwitch(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    context.setViewport(64, 64);
    constexpr unsigned kIterations = 10000;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      ID3D11RenderTargetView* rtv = setup.switchTargets[i & 3].rtv.Get();
      immediate->OMSetRenderTargets(1, &rtv, nullptr);
      immediate->Draw(3, 0);
    });
    record(context.recorder(), "cpu", "cpu.rt_switch.ms_per_switch", "ms", samples, MetricPolicy{ true, 10.0, 0.00001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.pso_switch
  //
  // Sixteen vertex pipelines alternated: pipeline lookups, hashing and creation
  // of the D3D12 pipeline state DXUP caches.
  bool cpuPipelineSwitch(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    constexpr unsigned kIterations = 10000;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned i) {
      immediate->VSSetShader(setup.pipelineShaders[i & 15].Get(), nullptr, 0);
      immediate->Draw(3, 0);
    });
    record(context.recorder(), "cpu", "cpu.pso_switch.ms_per_switch", "ms", samples, MetricPolicy{ true, 5.0, 0.000001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.query_readback
  //
  // An occlusion query begun, ended and waited for: the round trip that makes a
  // game stall its CPU. Part of the cost is the driver's, so the comparison is
  // DXUP against DXUP over time, and against Windows' Direct3D 11 beside it.
  bool cpuQueryReadback(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    D3D11_QUERY_DESC queryDesc = {};
    queryDesc.Query = D3D11_QUERY_OCCLUSION;
    ComPtr<ID3D11Query> query;
    if (FAILED(context.device()->CreateQuery(&queryDesc, query.ReleaseAndGetAddressOf()))) {
      error = "CreateQuery(OCCLUSION) failed";
      return false;
    }
    constexpr unsigned kIterations = 2000;
    bool failed = false;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      immediate->Begin(query.Get());
      immediate->Draw(3, 0);
      immediate->End(query.Get());
      UINT64 pixels = 0;
      // D3D11_ASYNC_GETDATA_DON'T_FLUSH would let the CPU run on; a game that
      // needs the answer stalls, and so does this sample. The stall is bounded:
      // a removed device never answers, and `failed` is what turns that into a
      // reported failure instead of a hang.
      bool answered = false;
      for (unsigned spin = 0; spin < 1u << 22; spin++) {
        const HRESULT hr = immediate->GetData(query.Get(), &pixels, sizeof(pixels), 0);
        if (hr == S_OK) {
          answered = true;
          break;
        }
        if (FAILED(hr) || FAILED(context.device()->GetDeviceRemovedReason()))
          break;
      }
      if (!answered)
        failed = true;
    });
    if (failed) {
      error = "GetData(OCCLUSION) did not answer";
      return false;
    }
    record(context.recorder(), "cpu", "cpu.query_readback.ms_per_query", "ms", samples, MetricPolicy{ true, 5.0, 0.0002 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.resource_churn
  //
  // A texture created and destroyed, over and over: DXUP's view and allocation
  // bookkeeping per resource, with the deferred release that keeps the GPU from
  // reading freed memory.
  bool cpuResourceChurn(Context& context, std::string& error) {
    constexpr unsigned kIterations = 2000;
    bool failed = false;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = 256;
      desc.Height = 256;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      ComPtr<ID3D11Texture2D> texture;
      if (FAILED(context.device()->CreateTexture2D(&desc, nullptr, texture.ReleaseAndGetAddressOf()))) {
        failed = true;
        return;
      }
      ComPtr<ID3D11ShaderResourceView> view;
      if (FAILED(context.device()->CreateShaderResourceView(texture.Get(), nullptr, view.ReleaseAndGetAddressOf())))
        failed = true;
    });
    if (failed) {
      error = "CreateTexture2D(256x256) failed";
      return false;
    }
    record(context.recorder(), "cpu", "cpu.resource_churn.ms_per_pair", "ms", samples, MetricPolicy{ true, 4.0, 0.001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.deferred_context
  //
  // Sixty-four draws recorded into a deferred context and executed: the
  // multithreaded path a game with a render thread uses, where DXUP's command
  // list recording and its translation of D3D11 command lists to D3D12 collide.
  bool cpuDeferredContext(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ComPtr<ID3D11DeviceContext> deferred;
    if (FAILED(context.device()->CreateDeferredContext(0, deferred.ReleaseAndGetAddressOf()))) {
      error = "CreateDeferredContext failed";
      return false;
    }
    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = setup.target.rtv.Get();
    constexpr unsigned kDrawsPerList = 64;
    constexpr unsigned kIterations = 1000;
    bool failed = false;
    std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      ComPtr<ID3D11CommandList> list;
      deferred->ClearState();
      deferred->OMSetRenderTargets(1, &rtv, nullptr);
      deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      deferred->VSSetShader(setup.vs.Get(), nullptr, 0);
      deferred->PSSetShader(setup.ps.Get(), nullptr, 0);
      for (unsigned draw = 0; draw < kDrawsPerList; draw++)
        deferred->Draw(3, 0);
      if (FAILED(deferred->FinishCommandList(FALSE, list.ReleaseAndGetAddressOf()))) {
        failed = true;
        return;
      }
      immediate->ExecuteCommandList(list.Get(), FALSE);
    });
    if (failed) {
      error = "FinishCommandList failed";
      return false;
    }
    // Per draw, not per list: the unit matches the immediate path above.
    for (double& sample : samples)
      sample /= double(kDrawsPerList);
    record(context.recorder(), "cpu", "cpu.deferred_context.ms_per_draw", "ms", samples,
      MetricPolicy{ true, 12.0, 0.000002 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.clear_state
  //
  // ClearState with real bindings to drop: the teardown a game does between
  // passes and a profiler's frame boundary.
  bool cpuClearState(Context& context, std::string& error) {
    CpuSetup setup;
    if (!createCpuSetup(context, setup, error))
      return false;
    bindDrawState(context, setup);
    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = setup.target.rtv.Get();
    constexpr unsigned kIterations = 20000;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      immediate->ClearState();
      immediate->OMSetRenderTargets(1, &rtv, nullptr);
      immediate->VSSetShader(setup.vs.Get(), nullptr, 0);
      immediate->PSSetShader(setup.ps.Get(), nullptr, 0);
    });
    record(context.recorder(), "cpu", "cpu.clear_state.ms_per_call", "ms", samples, MetricPolicy{ true, 4.0, 0.00001 });
    return true;
  }

  // ---------------------------------------------------------------------------
  // cpu.map_discard
  //
  // A 4 MB buffer mapped with DISCARD: the renaming path DXUP's D3D12 backend
  // implements for D3D11's dynamic buffers. A change that allocates per map or
  // waits on the GPU here is a hitch in a game.
  bool cpuMapDiscard(Context& context, std::string& error) {
    ComPtr<ID3D11Buffer> buffer;
    if (!context.createDynamicBuffer(4 * 1024 * 1024, D3D11_BIND_VERTEX_BUFFER, buffer, error))
      return false;
    constexpr unsigned kIterations = 500;
    bool failed = false;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples, [&](unsigned) {
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(context.context()->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        failed = true;
        return;
      }
      // Touch one byte: mapping cost, not memory bandwidth.
      static_cast<unsigned char*>(mapped.pData)[0] = 1;
      context.context()->Unmap(buffer.Get(), 0);
    });
    if (failed) {
      error = "Map(WRITE_DISCARD) failed";
      return false;
    }
    record(context.recorder(), "cpu", "cpu.map_discard.ms_per_map", "ms", samples, MetricPolicy{ true, 4.0, 0.00001 });
    return true;
  }

  void registerCpuSuites(std::vector<Suite>& suites) {
    suites.push_back(Suite{ "cpu", "cpu.draw_batch", "draws with nothing changing (the per-Draw floor)",
      &cpuDrawBatch });
    suites.push_back(Suite{ "cpu", "cpu.state_bind", "render state, rasterizer and depth-stencil binds",
      &cpuStateBind });
    suites.push_back(Suite{ "cpu", "cpu.constant_update", "constant buffer written per draw",
      &cpuConstantUpdate });
    suites.push_back(Suite{ "cpu", "cpu.dynamic_vb", "64 KB dynamic vertex buffer mapped per draw",
      &cpuDynamicVertexBuffer });
    suites.push_back(Suite{ "cpu", "cpu.descriptor_churn", "eight views rebound per draw", &cpuDescriptorChurn });
    suites.push_back(Suite{ "cpu", "cpu.rt_switch", "render target alternated per draw", &cpuRenderTargetSwitch });
    suites.push_back(Suite{ "cpu", "cpu.pso_switch", "sixteen pipelines alternated", &cpuPipelineSwitch });
    suites.push_back(Suite{ "cpu", "cpu.query_readback", "occlusion query waited for", &cpuQueryReadback });
    suites.push_back(Suite{ "cpu", "cpu.resource_churn", "texture created and destroyed", &cpuResourceChurn });
    suites.push_back(Suite{ "cpu", "cpu.deferred_context", "64 draws recorded on a deferred context",
      &cpuDeferredContext });
    suites.push_back(Suite{ "cpu", "cpu.clear_state", "ClearState with live bindings", &cpuClearState });
    suites.push_back(Suite{ "cpu", "cpu.map_discard", "4 MB buffer mapped with DISCARD", &cpuMapDiscard });
  }

} // namespace bench
