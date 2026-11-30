// GPU-bound benchmarks: what a pass, a copy, a resolve or a draw costs on the
// GPU with the CPU out of the way. Every sample is a timestamp pair around the
// work with the GPU drained afterwards, so a number describes the code the
// suite names rather than the driver's queue depth.
//
// These are the metrics no CPU-side benchmark can see: fill rate and the
// bandwidth ceiling, the barrier a dependent pass needs, a multisample resolve,
// GenerateMips, clears, a depth copy, blended overdraw, anisotropic filtering,
// tessellation and an indirect draw's argument buffer. A change that buys front
// end time by moving work onto the GPU raises one of them; barrier folding
// lowers gpu.barrier_chain while gpu.rt_alternate - the same passes with no read
// dependency - must not move at all, and that pair is what proves the barrier
// was the thing removed.
//
// Metric ids are the contract with bench_manifest.json and must not change.
#include "bench_common.h"

#include <array>

namespace bench {

  namespace {

    // ----- policy -----------------------------------------------------------

    // Every GPU metric is a time, so lower is better, and a difference has to
    // clear both 3% and the absolute floor. The floor is 0.2 microseconds: a
    // pass that costs a fraction of a microsecond moves by whole microseconds
    // between runs, and a large percentage of 200 ns is not a regression.
    const MetricPolicy kPolicy{ true, 3.0, 0.0002 };
    // A dependent chain's cost includes the driver's own barrier placement and
    // its render-pass merging, which move by a few percent between runs of the
    // same build (and by more between driver revisions), so gpu.barrier_chain
    // and gpu.rt_alternate gate at 5%: anything tighter fails on the driver
    // rather than on DXUP.
    const MetricPolicy kBarrierPolicy{ true, 5.0, 0.0002 };
    // A frame at 1280x720 is a millisecond or more, so its floor is a
    // correspondingly larger 2 microseconds.
    const MetricPolicy kPresentPolicy{ true, 3.0, 0.002 };

    // 3840x2160: where a full-screen pass stops being free and becomes a memory
    // stream. The bandwidth ceiling and the two barrier suites share it so their
    // per-pass numbers are directly comparable.
    constexpr UINT kFullWidth = 3840;
    constexpr UINT kFullHeight = 2160;

    // ----- helpers ----------------------------------------------------------

    bool createSampler(ID3D11Device* device, D3D11_FILTER filter, UINT maxAnisotropy,
                       ComPtr<ID3D11SamplerState>& sampler, std::string& error) {
      D3D11_SAMPLER_DESC desc = {};
      desc.Filter = filter;
      desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
      desc.MaxAnisotropy = maxAnisotropy;
      desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
      desc.MinLOD = 0.0f;
      desc.MaxLOD = D3D11_FLOAT32_MAX;
      const HRESULT hr = device->CreateSamplerState(&desc, sampler.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = "CreateSamplerState failed: " + formatHResult(hr);
        return false;
      }
      return true;
    }

    // A texture whose description the shared helpers cannot express: a sample
    // count, a full mip chain, a typeless format. The caller makes the views it
    // needs, because a typeless resource has none.
    bool createTexture(ID3D11Device* device, UINT width, UINT height, DXGI_FORMAT format,
                       UINT mipLevels, UINT sampleCount, UINT bindFlags, UINT miscFlags,
                       ComPtr<ID3D11Texture2D>& texture, std::string& error) {
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = width;
      desc.Height = height;
      desc.MipLevels = mipLevels;
      desc.ArraySize = 1;
      desc.Format = format;
      desc.SampleDesc.Count = sampleCount;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = bindFlags;
      desc.MiscFlags = miscFlags;
      const HRESULT hr = device->CreateTexture2D(&desc, nullptr, texture.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = formatString("CreateTexture2D(%ux%u, format %u) failed: %s", width, height,
          static_cast<unsigned>(format), formatHResult(hr).c_str());
        return false;
      }
      return true;
    }

    // Binds one render target and its viewport: no sample inherits the previous
    // suite's pass, and a null target leaves the copy state a readback needs.
    void bindPass(Context& context, ID3D11RenderTargetView* rtv, UINT width, UINT height) {
      context.context()->OMSetRenderTargets(rtv ? 1u : 0u, rtv ? &rtv : nullptr, nullptr);
      context.setViewport(width, height);
    }

    // The full-screen triangle with one texture read and one sampler: the pass
    // every fill and sampling metric is built from.
    void bindFullscreenPass(Context& context, ID3D11VertexShader* vs, ID3D11PixelShader* ps,
                            ID3D11ShaderResourceView* view, ID3D11SamplerState* sampler) {
      ID3D11DeviceContext* immediate = context.context();
      immediate->IASetInputLayout(nullptr);
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      immediate->VSSetShader(vs, nullptr, 0);
      immediate->PSSetShader(ps, nullptr, 0);
      immediate->PSSetShaderResources(0, 1, &view);
      immediate->PSSetSamplers(0, 1, &sampler);
    }

    // The totals gpuMsPerPass returns, divided into the unit the metric id
    // names. A sample the driver reported as disjoint comes back 0, which is not
    // a measurement: recording it would say the pass is infinitely fast.
    bool perOperation(std::vector<double> totals, unsigned operationsPerSample, const char* metric,
                      std::vector<double>& samples, std::string& error) {
      if (totals.empty()) {
        error = formatString("%s: no GPU timestamps (the driver reported a disjoint counter)", metric);
        return false;
      }
      samples.clear();
      samples.reserve(totals.size());
      for (double total : totals) {
        if (!(total > 0.0)) {
          error = formatString("%s: a sample measured no GPU time, so nothing was measured", metric);
          return false;
        }
        samples.push_back(total / double(operationsPerSample));
      }
      return true;
    }

    bool recordGpuMetric(Context& context, const char* id, std::vector<double> totals,
                         unsigned operationsPerSample, const MetricPolicy& policy, std::string& error) {
      std::vector<double> samples;
      if (!perOperation(std::move(totals), operationsPerSample, id, samples, error))
        return false;
      record(context.recorder(), "gpu", id, "ms", std::move(samples), policy);
      return true;
    }

    // Reads the argument buffer back once: a dropped dispatch or a copy the
    // runtime refused would leave the draws with no vertices, and the sample
    // would be the cost of drawing nothing.
    bool verifyDrawArguments(Context& context, ID3D11Buffer* argsBuffer, std::string& error) {
      D3D11_BUFFER_DESC desc = {};
      argsBuffer->GetDesc(&desc);
      D3D11_BUFFER_DESC stagingDesc = desc;
      stagingDesc.Usage = D3D11_USAGE_STAGING;
      stagingDesc.BindFlags = 0;
      stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      stagingDesc.MiscFlags = 0;
      ComPtr<ID3D11Buffer> staging;
      if (FAILED(context.device()->CreateBuffer(&stagingDesc, nullptr, staging.ReleaseAndGetAddressOf()))) {
        error = "CreateBuffer(staging) for the draw arguments failed";
        return false;
      }
      context.context()->CopyResource(staging.Get(), argsBuffer);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(context.context()->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        error = "Map(READ) of the draw arguments failed";
        return false;
      }
      unsigned arguments[4] = {};
      std::memcpy(arguments, mapped.pData, sizeof(arguments));
      context.context()->Unmap(staging.Get(), 0);
      if (arguments[0] != 3 || arguments[1] != 1) {
        error = formatString("the compute pass did not reach the draw (vertex count %u, instances %u)",
          arguments[0], arguments[1]);
        return false;
      }
      return true;
    }

    // ----- shaders ----------------------------------------------------------

    // The pass gpu.bandwidth, gpu.barrier_chain and gpu.rt_alternate share: one
    // point sample of a full-size texture into a full-size target. One source
    // for all three on purpose, so the only thing that differs between them is
    // the dependency from a pass to the one before it.
    std::string makeCopyPs(UINT width, UINT height) {
      char source[1024] = {};
      std::snprintf(source, sizeof(source),
        "Texture2D<float4> source : register(t0);\n"
        "SamplerState pointSampler : register(s0);\n"
        "float4 main(float4 position : SV_Position) : SV_Target {\n"
        "  float2 uv = position.xy * float2(%.10g, %.10g);\n"
        "  return source.SampleLevel(pointSampler, uv, 0.0f);\n"
        "}\n",
        1.0 / double(width), 1.0 / double(height));
      return std::string(source);
    }

    // Sixteen taps with a 16x anisotropic sampler. The footprint is stretched
    // 64:1 along v, which is what makes the sampler walk all sixteen taps
    // instead of relaxing to a single bilinear footprint on a cheaper mip.
    std::string makeAnisoPs(UINT width, UINT height, UINT stretch) {
      char source[2048] = {};
      std::snprintf(source, sizeof(source),
        "Texture2D<float4> source : register(t0);\n"
        "SamplerState anisoSampler : register(s0);\n"
        "float4 main(float4 position : SV_Position) : SV_Target {\n"
        "  float2 texel = float2(%.10g, %.10g);\n"
        "  float2 uv = position.xy * texel;\n"
        "  float2 ddx = float2(texel.x, 0.0f);\n"
        "  float2 ddy = float2(0.0f, texel.y * %u.0f);\n"
        "  float4 sum = 0.0f;\n"
        "  [unroll] for (uint tap = 0; tap < 16; tap++) {\n"
        "    float2 offset = float2(float(tap) * 0.0625f * texel.x, 0.0f);\n"
        "    sum += source.SampleGrad(anisoSampler, uv + offset, ddx, ddy);\n"
        "  }\n"
        "  return sum * 0.0625f;\n"
        "}\n",
        1.0 / double(width), 1.0 / double(height), stretch);
      return std::string(source);
    }

    // The depth the readback suite samples: one channel of a typeless view.
    const char* kDepthPs() {
      return R"(
Texture2D<float> depthTexture : register(t0);
SamplerState pointSampler : register(s0);
float4 main(float4 position : SV_Position) : SV_Target {
  float2 uv = position.xy * float2(1.0f / 1920.0f, 1.0f / 1080.0f);
  float value = depthTexture.SampleLevel(pointSampler, uv, 0.0f);
  return float4(value, value, value, 1.0f);
}
)";
    }

    // A quarter-transparent colour: blended over itself, every layer has to read
    // the destination back, which is the overdraw cost.
    const char* kBlendPs() {
      return R"(
float4 main(float4 position : SV_Position) : SV_Target {
  return float4(0.35f, 0.45f, 0.55f, 0.25f);
}
)";
    }

    // A pass with no texture read: fill alone, for the suites that measure a
    // state change rather than a sample.
    const char* kPlainPs() {
      return R"(
float4 main(float4 position : SV_Position) : SV_Target {
  return float4(0.5f, 0.5f, 0.5f, 1.0f);
}
)";
    }

    // The arguments a culling pass writes: the three vertices of the
    // full-screen triangle, one instance, from the start of the vertex stream.
    const char* kDrawArgsCs() {
      return R"(
RWByteAddressBuffer drawArgs : register(u0);
[numthreads(1, 1, 1)]
void main(uint3 dispatchThread : SV_DispatchThreadID) {
  if (dispatchThread.x == 0)
    drawArgs.Store4(0, uint4(3, 1, 0, 0));
}
)";
    }

    // One source, four entries: the geometry is generated in the domain stage
    // from the patch index and the domain location, so nothing comes from a
    // vertex buffer and the tessellation work is all the pipeline's.
    const char* kTessellationSource() {
      return R"(
struct PatchVertex {
  float2 corner : TEXCOORD0;
};
PatchVertex vsMain(uint vertexId : SV_VertexID) {
  float2 corners[4] = { float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(0.0f, 1.0f), float2(1.0f, 1.0f) };
  PatchVertex output;
  output.corner = corners[vertexId & 3];
  return output;
}

struct PatchConstants {
  float edges[4] : SV_TessFactor;
  float inside[2] : SV_InsideTessFactor;
};

PatchConstants patchConstants(InputPatch<PatchVertex, 4> patch) {
  PatchConstants output;
  // Eight segments an edge: 64 quads, 128 triangles and 384 domain-shader
  // invocations per patch, which is where the cost of tessellation sits.
  output.edges[0] = 8.0f;
  output.edges[1] = 8.0f;
  output.edges[2] = 8.0f;
  output.edges[3] = 8.0f;
  output.inside[0] = 8.0f;
  output.inside[1] = 8.0f;
  return output;
}

[domain("quad")]
[partitioning("fractional_odd")]
[outputtopology("triangle_cw")]
[outputcontrolpoints(4)]
[patchconstantfunc("patchConstants")]
PatchVertex hsMain(InputPatch<PatchVertex, 4> patch, uint controlPoint : SV_OutputControlPointID) {
  return patch[controlPoint];
}

struct DomainVertex {
  float4 position : SV_Position;
  float2 uv : TEXCOORD0;
};

[domain("quad")]
DomainVertex dsMain(PatchConstants constants, float2 location : SV_DomainLocation,
                    const OutputPatch<PatchVertex, 4> patch, uint patchId : SV_PrimitiveID) {
  float2 top = lerp(patch[0].corner, patch[1].corner, location.x);
  float2 bottom = lerp(patch[2].corner, patch[3].corner, location.x);
  float2 cell = lerp(top, bottom, location.y);
  float2 grid = (float2(float(patchId % 32), float(patchId / 32)) + cell) * (1.0f / 32.0f);
  DomainVertex output;
  output.position = float4(grid * 2.0f - 1.0f, sin(grid.x * 12.0f) * cos(grid.y * 12.0f) * 0.15f, 1.0f);
  output.uv = grid;
  return output;
}

float4 psMain(float2 uv : TEXCOORD0) : SV_Target {
  return float4(uv, 0.5f, 1.0f);
}
)";
    }

    // ----- shared setup -----------------------------------------------------

    // The two 4K RGBA16F targets and the copy pass the bandwidth and barrier
    // suites draw with.
    struct CopyPass {
      std::array<Target, 2> targets;
      ComPtr<ID3D11VertexShader> vs;
      ComPtr<ID3D11PixelShader> ps;
      ComPtr<ID3D11SamplerState> sampler;
    };

    bool createCopyPass(Context& context, UINT width, UINT height, CopyPass& setup, std::string& error) {
      for (Target& target : setup.targets) {
        if (!context.createColorTarget(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, target, error))
          return false;
      }
      const std::string source = makeCopyPs(width, height);
      if (!context.createVertexShader(fullscreenTriangleVs(), "main", setup.vs, error)
       || !context.createPixelShader(source.c_str(), "main", setup.ps, error)
       || !createSampler(context.device(), D3D11_FILTER_MIN_MAG_MIP_POINT, 1, setup.sampler, error))
        return false;
      return true;
    }

  } // namespace

  // ---------------------------------------------------------------------------
  // gpu.bandwidth
  //
  // Full-screen passes at 4K reading one RGBA16F target and writing another:
  // the memory ceiling of the machine, and the number the other fill-bound
  // metrics are read against. Nothing changes between passes, so the driver has
  // no barrier to insert and the pass is pure stream cost.
  bool gpuBandwidth(Context& context, std::string& error) {
    constexpr unsigned kPassesPerSample = 32;
    CopyPass setup;
    if (!createCopyPass(context, kFullWidth, kFullHeight, setup, error))
      return false;
    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      bindPass(context, setup.targets[0].rtv.Get(), kFullWidth, kFullHeight);
      bindFullscreenPass(context, setup.vs.Get(), setup.ps.Get(), setup.targets[1].srv.Get(), setup.sampler.Get());
      for (unsigned pass = 0; pass < kPassesPerSample; pass++)
        immediate->Draw(3, 0);
    });
    if (!recordGpuMetric(context, "gpu.bandwidth.ms_per_pass", totals, kPassesPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.bandwidth.sample", "3840x2160 RGBA16F read and written, 32 passes per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.barrier_chain
  //
  // Eight dependent passes: pass i reads the target pass i-1 wrote, so every
  // pass needs a real transition on both sides of it and the GPU cannot start a
  // pixel of one before the one before it is finished. The chain repeats four
  // times per sample so one sample stays long enough to time, and the dependency
  // holds across the repeats: pass 0 of a repeat reads what the last pass of the
  // one before wrote.
  bool gpuBarrierChain(Context& context, std::string& error) {
    constexpr unsigned kChainLength = 8;
    constexpr unsigned kChainsPerSample = 4;
    constexpr unsigned kPassesPerSample = kChainLength * kChainsPerSample;
    CopyPass setup;
    if (!createCopyPass(context, kFullWidth, kFullHeight, setup, error))
      return false;
    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      for (unsigned pass = 0; pass < kPassesPerSample; pass++) {
        // Written this pass, read from the other target, which the pass before
        // this one wrote: the read cannot be hoisted above that write.
        Target& output = setup.targets[pass & 1];
        Target& input = setup.targets[(pass + 1) & 1];
        bindPass(context, output.rtv.Get(), kFullWidth, kFullHeight);
        bindFullscreenPass(context, setup.vs.Get(), setup.ps.Get(), input.srv.Get(), setup.sampler.Get());
        immediate->Draw(3, 0);
      }
    });
    if (!recordGpuMetric(context, "gpu.barrier_chain.ms_per_pass", totals, kPassesPerSample,
          kBarrierPolicy, error))
      return false;
    context.recorder().note("gpu.barrier_chain.sample",
      "3840x2160 RGBA16F, 8 dependent passes x 4 chains per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.rt_alternate
  //
  // The same eight passes, the same shaders and the same two targets, but the
  // read comes from a 4x4 texture that never changes: no pass depends on the one
  // before it, so no barrier is needed and the driver is free to merge the
  // passes. This is the number barrier folding and hoisting is supposed to make
  // free, and the difference to gpu.barrier_chain is what a dependent transition
  // costs on this driver.
  bool gpuRtAlternate(Context& context, std::string& error) {
    constexpr unsigned kChainLength = 8;
    constexpr unsigned kChainsPerSample = 4;
    constexpr unsigned kPassesPerSample = kChainLength * kChainsPerSample;
    CopyPass setup;
    Target constant;
    if (!createCopyPass(context, kFullWidth, kFullHeight, setup, error)
     || !context.createColorTarget(4, 4, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE,
          constant, error))
      return false;
    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      // The read never changes, so it is bound once: only the render target
      // alternates, and its unbind-and-rebind cost is the whole measurement.
      bindFullscreenPass(context, setup.vs.Get(), setup.ps.Get(), constant.srv.Get(), setup.sampler.Get());
      for (unsigned pass = 0; pass < kPassesPerSample; pass++) {
        bindPass(context, setup.targets[pass & 1].rtv.Get(), kFullWidth, kFullHeight);
        immediate->Draw(3, 0);
      }
    });
    if (!recordGpuMetric(context, "gpu.rt_alternate.ms_per_pass", totals, kPassesPerSample,
          kBarrierPolicy, error))
      return false;
    context.recorder().note("gpu.rt_alternate.sample",
      "3840x2160 RGBA16F, 8 passes over 2 targets with no read dependency x 4 chains per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.msaa_resolve
  //
  // A 4x multisampled RGBA8 target drawn into and resolved into a single-sample
  // one: the pass a game pays for every frame once MSAA is on, and the cost
  // DXUP's forced-MSAA path adds to a game that asked for none. The resolve is
  // the interesting half - it reads four samples per pixel and writes one, and a
  // driver that keeps the multisampled surface compressed is faster here than
  // one that does not.
  bool gpuMsaaResolve(Context& context, std::string& error) {
    constexpr UINT kWidth = 1920;
    constexpr UINT kHeight = 1080;
    constexpr UINT kSampleCount = 4;
    constexpr unsigned kPassesPerSample = 32;
    UINT qualityLevels = 0;
    if (FAILED(context.device()->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, kSampleCount,
          &qualityLevels)) || qualityLevels == 0) {
      error = "SKIP: the adapter does not support 4x multisampling on R8G8B8A8_UNORM";
      return false;
    }

    ComPtr<ID3D11Texture2D> multisampled;
    ComPtr<ID3D11RenderTargetView> multisampledRtv;
    if (!createTexture(context.device(), kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, 1, kSampleCount,
          D3D11_BIND_RENDER_TARGET, 0, multisampled, error))
      return false;
    if (FAILED(context.device()->CreateRenderTargetView(multisampled.Get(), nullptr,
          multisampledRtv.ReleaseAndGetAddressOf()))) {
      error = "CreateRenderTargetView(4x MSAA) failed";
      return false;
    }
    Target resolveTarget;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          resolveTarget, error))
      return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(kPlainPs(), "main", ps, error))
      return false;

    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      for (unsigned pass = 0; pass < kPassesPerSample; pass++) {
        bindPass(context, multisampledRtv.Get(), kWidth, kHeight);
        bindFullscreenPass(context, vs.Get(), ps.Get(), nullptr, nullptr);
        immediate->Draw(3, 0);
        // A resolve needs both resources out of the pipeline: the multisampled
        // target is the copy source, and the destination may not be an output.
        immediate->OMSetRenderTargets(0, nullptr, nullptr);
        immediate->ResolveSubresource(resolveTarget.texture.Get(), 0, multisampled.Get(), 0,
          DXGI_FORMAT_R8G8B8A8_UNORM);
      }
    });
    if (!recordGpuMetric(context, "gpu.msaa_resolve.ms_per_pass", totals, kPassesPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.msaa_resolve.sample",
      "1920x1080 R8G8B8A8_UNORM at 4x drawn and resolved, 32 draw-and-resolve pairs per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.mip_gen
  //
  // GenerateMips over a full chain: DXUP's own compute pass, on the GPU, where a
  // bad dispatch size, a missing barrier or a dispatch per level shows up as
  // time rather than as a wrong picture. One call per iteration, so the number
  // is the whole eleven-level chain of a 1024x1024 texture.
  bool gpuMipGen(Context& context, std::string& error) {
    constexpr UINT kSize = 1024;
    constexpr unsigned kCallsPerSample = 128;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> level0Rtv;
    ComPtr<ID3D11ShaderResourceView> chainSrv;
    if (!createTexture(context.device(), kSize, kSize, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_GENERATE_MIPS,
          texture, error)) {
      error = "SKIP: GenerateMips is unavailable (" + error + ")";
      return false;
    }
    // Null description: every level, which is what GenerateMips rewrites.
    if (FAILED(context.device()->CreateShaderResourceView(texture.Get(), nullptr,
          chainSrv.ReleaseAndGetAddressOf()))) {
      error = "SKIP: a full mip chain view cannot be created on this device";
      return false;
    }
    if (FAILED(context.device()->CreateRenderTargetView(texture.Get(), nullptr,
          level0Rtv.ReleaseAndGetAddressOf()))) {
      error = "CreateRenderTargetView(mip chain) failed";
      return false;
    }
    // Level zero has to hold something before it can be filtered down, and the
    // texture has to be out of the output slots for GenerateMips to run.
    ID3D11DeviceContext* immediate = context.context();
    const float clearColor[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    immediate->ClearRenderTargetView(level0Rtv.Get(), clearColor);
    immediate->OMSetRenderTargets(0, nullptr, nullptr);
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      for (unsigned call = 0; call < kCallsPerSample; call++)
        immediate->GenerateMips(chainSrv.Get());
    });
    if (!recordGpuMetric(context, "gpu.mip_gen.ms_per_call", totals, kCallsPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.mip_gen.sample",
      "1024x1024 R8G8B8A8_UNORM, 11 levels, 128 GenerateMips calls per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.clear
  //
  // Clears at 4K: what a pass boundary costs in fill, and the number DXUP's
  // clear-skip optimization has to beat without changing a pixel. The colour
  // changes every clear, as a game's does.
  bool gpuClear(Context& context, std::string& error) {
    constexpr unsigned kClearsPerSample = 64;
    Target target;
    if (!context.createColorTarget(kFullWidth, kFullHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_BIND_RENDER_TARGET, target, error))
      return false;
    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      bindPass(context, target.rtv.Get(), kFullWidth, kFullHeight);
      for (unsigned clear = 0; clear < kClearsPerSample; clear++) {
        const float color[4] = { static_cast<float>(clear & 7) * 0.125f, 0.25f, 0.5f, 1.0f };
        immediate->ClearRenderTargetView(target.rtv.Get(), color);
      }
    });
    if (!recordGpuMetric(context, "gpu.clear.ms_per_clear", totals, kClearsPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.clear.sample", "3840x2160 R8G8B8A8_UNORM, 64 clears per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.depth_readback
  //
  // Depth written, copied out into a typeless texture an SRV can read, and then
  // sampled: the transition, copy and re-transition chain D3D11 hides behind one
  // CopyResource. A missing barrier here costs a full flush of the command
  // stream, which is a visible stall rather than a few microseconds. Both
  // textures are R32_TYPELESS, so the copy is between identical descriptions and
  // the depth can be viewed as depth on one side and as float on the other.
  bool gpuDepthReadback(Context& context, std::string& error) {
    constexpr UINT kWidth = 1920;
    constexpr UINT kHeight = 1080;
    constexpr unsigned kReadbacksPerSample = 32;
    ComPtr<ID3D11Texture2D> depthTexture;
    ComPtr<ID3D11Texture2D> copyTexture;
    if (!createTexture(context.device(), kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, 1, 1,
          D3D11_BIND_DEPTH_STENCIL, 0, depthTexture, error)
     || !createTexture(context.device(), kWidth, kHeight, DXGI_FORMAT_R32_TYPELESS, 1, 1,
          D3D11_BIND_SHADER_RESOURCE, 0, copyTexture, error))
      return false;

    D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
    dsvDesc.Format = DXGI_FORMAT_D32_FLOAT;
    dsvDesc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> dsv;
    if (FAILED(context.device()->CreateDepthStencilView(depthTexture.Get(), &dsvDesc,
          dsv.ReleaseAndGetAddressOf()))) {
      error = "CreateDepthStencilView(D32_FLOAT) failed";
      return false;
    }
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;
    ComPtr<ID3D11ShaderResourceView> depthSrv;
    if (FAILED(context.device()->CreateShaderResourceView(copyTexture.Get(), &srvDesc,
          depthSrv.ReleaseAndGetAddressOf()))) {
      error = "CreateShaderResourceView(R32_FLOAT) failed";
      return false;
    }

    Target colorTarget;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11DepthStencilState> depthState;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_BIND_RENDER_TARGET, colorTarget, error)
     || !context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(kDepthPs(), "main", ps, error)
     || !createSampler(context.device(), D3D11_FILTER_MIN_MAG_MIP_POINT, 1, sampler, error))
      return false;
    D3D11_DEPTH_STENCIL_DESC depthDesc = {};
    depthDesc.DepthEnable = TRUE;
    depthDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
    // Less-or-equal, so every pass of the loop writes depth and the copy always
    // has new data to move.
    depthDesc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
    depthDesc.StencilEnable = FALSE;
    if (FAILED(context.device()->CreateDepthStencilState(&depthDesc, depthState.ReleaseAndGetAddressOf()))) {
      error = "CreateDepthStencilState failed";
      return false;
    }

    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      immediate->OMSetDepthStencilState(depthState.Get(), 0);
      // The triangle writes depth and nothing else here; the pass below rebinds
      // the same stages with the copied depth attached as its source.
      bindFullscreenPass(context, vs.Get(), ps.Get(), nullptr, nullptr);
      for (unsigned readback = 0; readback < kReadbacksPerSample; readback++) {
        // The depth pass: a full-screen triangle into the depth buffer and
        // nothing else, so the copy chain is what the sample measures.
        immediate->OMSetRenderTargets(0, nullptr, dsv.Get());
        context.setViewport(kWidth, kHeight);
        immediate->Draw(3, 0);
        // Both resources have to be out of the pipeline: D3D11 drops a copy
        // whose source it considers still bound.
        immediate->OMSetRenderTargets(0, nullptr, nullptr);
        immediate->CopyResource(copyTexture.Get(), depthTexture.Get());
        bindPass(context, colorTarget.rtv.Get(), kWidth, kHeight);
        bindFullscreenPass(context, vs.Get(), ps.Get(), depthSrv.Get(), sampler.Get());
        immediate->Draw(3, 0);
        ID3D11ShaderResourceView* noView[1] = { nullptr };
        immediate->PSSetShaderResources(0, 1, noView);
      }
    });
    if (!recordGpuMetric(context, "gpu.depth_readback.ms_per_readback", totals, kReadbacksPerSample,
          kPolicy, error))
      return false;
    context.recorder().note("gpu.depth_readback.sample",
      "1920x1080 D32_FLOAT written, copied to R32_TYPELESS and sampled, 32 readbacks per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.blend_overdraw
  //
  // Thirty-two full-screen layers with alpha blending at 2560x1440: every pixel
  // is written once and read back thirty-one more times, which is what a game's
  // particles, fog and interface cost. A driver-side render-pass merge or split
  // moves this number and nothing else here. The burst repeats four times per
  // sample, because 32 layers is a couple of milliseconds on a fast card and a
  // sample shorter than that measures the timer.
  bool gpuBlendOverdraw(Context& context, std::string& error) {
    constexpr UINT kWidth = 2560;
    constexpr UINT kHeight = 1440;
    constexpr unsigned kLayersPerBurst = 32;
    constexpr unsigned kBurstsPerSample = 4;
    constexpr unsigned kLayersPerSample = kLayersPerBurst * kBurstsPerSample;
    Target target;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11BlendState> blendState;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          target, error)
     || !context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(kBlendPs(), "main", ps, error))
      return false;
    D3D11_BLEND_DESC blendDesc = {};
    blendDesc.RenderTarget[0].BlendEnable = TRUE;
    blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(context.device()->CreateBlendState(&blendDesc, blendState.ReleaseAndGetAddressOf()))) {
      error = "CreateBlendState failed";
      return false;
    }

    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      bindPass(context, target.rtv.Get(), kWidth, kHeight);
      bindFullscreenPass(context, vs.Get(), ps.Get(), nullptr, nullptr);
      immediate->OMSetBlendState(blendState.Get(), nullptr, 0xFFFFFFFF);
      for (unsigned layer = 0; layer < kLayersPerSample; layer++)
        immediate->Draw(3, 0);
    });
    if (!recordGpuMetric(context, "gpu.blend_overdraw.ms_per_pass", totals, kLayersPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.blend_overdraw.sample",
      "2560x1440 R8G8B8A8_UNORM, 32 blended full-screen layers x 4 bursts per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.sampling
  //
  // One full-screen pass at 4K doing sixteen taps from a 2048x2048 texture with
  // a 16x anisotropic sampler: the filter work is the GPU's, but the sampler,
  // the view and its mip chain are DXUP's, and a forced-anisotropy setting moves
  // exactly this number. Two passes per sample keeps a sample at a few
  // milliseconds on the fastest cards, where one pass is close to the timer's
  // own resolution.
  bool gpuSampling(Context& context, std::string& error) {
    constexpr UINT kWidth = kFullWidth;
    constexpr UINT kHeight = kFullHeight;
    constexpr UINT kSourceSize = 2048;
    constexpr UINT kAnisotropy = 16;
    constexpr UINT kStretch = 64;
    constexpr unsigned kPassesPerSample = 2;
    Target target;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          target, error))
      return false;

    ComPtr<ID3D11Texture2D> source;
    ComPtr<ID3D11RenderTargetView> sourceRtv;
    ComPtr<ID3D11ShaderResourceView> sourceSrv;
    if (!createTexture(context.device(), kSourceSize, kSourceSize, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_GENERATE_MIPS,
          source, error))
      return false;
    if (FAILED(context.device()->CreateShaderResourceView(source.Get(), nullptr,
          sourceSrv.ReleaseAndGetAddressOf()))) {
      error = "CreateShaderResourceView(2048x2048) failed";
      return false;
    }
    if (FAILED(context.device()->CreateRenderTargetView(source.Get(), nullptr,
          sourceRtv.ReleaseAndGetAddressOf()))) {
      error = "CreateRenderTargetView(2048x2048) failed";
      return false;
    }
    ID3D11DeviceContext* immediate = context.context();
    // The chain has to exist for the stretched footprint to pick a mip from.
    const float clearColor[4] = { 0.5f, 0.25f, 0.75f, 1.0f };
    immediate->ClearRenderTargetView(sourceRtv.Get(), clearColor);
    immediate->OMSetRenderTargets(0, nullptr, nullptr);
    immediate->GenerateMips(sourceSrv.Get());

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    const std::string sourceText = makeAnisoPs(kWidth, kHeight, kStretch);
    if (!context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(sourceText.c_str(), "main", ps, error)
     || !createSampler(context.device(), D3D11_FILTER_ANISOTROPIC, kAnisotropy, sampler, error))
      return false;

    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      bindPass(context, target.rtv.Get(), kWidth, kHeight);
      bindFullscreenPass(context, vs.Get(), ps.Get(), sourceSrv.Get(), sampler.Get());
      for (unsigned pass = 0; pass < kPassesPerSample; pass++)
        immediate->Draw(3, 0);
    });
    if (!recordGpuMetric(context, "gpu.sampling.ms_per_pass", totals, kPassesPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.sampling.sample",
      "3840x2160 out of a 2048x2048 chain, 16 taps at 16x anisotropy, 2 passes per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.tessellation
  //
  // A hull and domain shader pipeline over a 32x32 patch grid at 1920x1080:
  // eight segments an edge, so 64 quads and 384 domain-shader invocations per
  // patch. D3D11's hull and domain stages on D3D12 are a pipeline DXUP builds by
  // hand, with the patch constants the runtime does not translate for it, and
  // this is the only metric that sees the tessellator at all. Eight draws per
  // sample keeps a sample long enough to time.
  bool gpuTessellation(Context& context, std::string& error) {
    constexpr UINT kWidth = 1920;
    constexpr UINT kHeight = 1080;
    constexpr unsigned kPatchGrid = 32;
    constexpr unsigned kControlPoints = 4;
    constexpr unsigned kPatches = kPatchGrid * kPatchGrid;
    constexpr unsigned kPassesPerSample = 8;
    Target target;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11HullShader> hs;
    ComPtr<ID3D11DomainShader> ds;
    ComPtr<ID3D11RasterizerState> rasterizer;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          target, error)
     || !context.createVertexShader(kTessellationSource(), "vsMain", vs, error)
     || !context.createPixelShader(kTessellationSource(), "psMain", ps, error))
      return false;

    ComPtr<ID3DBlob> bytecode;
    if (!context.compiler().compile(kTessellationSource(), "hsMain", "hs_5_0", bytecode, error)) {
      error = "SKIP: the hull shader stage is unavailable (" + error + ")";
      return false;
    }
    if (FAILED(context.device()->CreateHullShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
          nullptr, hs.ReleaseAndGetAddressOf()))) {
      error = "SKIP: the device cannot create a hull shader";
      return false;
    }
    if (!context.compiler().compile(kTessellationSource(), "dsMain", "ds_5_0", bytecode, error)) {
      error = "SKIP: the domain shader stage is unavailable (" + error + ")";
      return false;
    }
    if (FAILED(context.device()->CreateDomainShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(),
          nullptr, ds.ReleaseAndGetAddressOf()))) {
      error = "SKIP: the device cannot create a domain shader";
      return false;
    }

    // The domain shader emits clockwise triangles; culling is off so a driver's
    // winding interpretation cannot turn the pass into an empty draw.
    D3D11_RASTERIZER_DESC rasterizerDesc = {};
    rasterizerDesc.FillMode = D3D11_FILL_SOLID;
    rasterizerDesc.CullMode = D3D11_CULL_NONE;
    rasterizerDesc.DepthClipEnable = TRUE;
    if (FAILED(context.device()->CreateRasterizerState(&rasterizerDesc,
          rasterizer.ReleaseAndGetAddressOf()))) {
      error = "CreateRasterizerState failed";
      return false;
    }

    ID3D11DeviceContext* immediate = context.context();
    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, [&]() {
      bindPass(context, target.rtv.Get(), kWidth, kHeight);
      immediate->IASetInputLayout(nullptr);
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
      immediate->RSSetState(rasterizer.Get());
      immediate->VSSetShader(vs.Get(), nullptr, 0);
      immediate->HSSetShader(hs.Get(), nullptr, 0);
      immediate->DSSetShader(ds.Get(), nullptr, 0);
      immediate->PSSetShader(ps.Get(), nullptr, 0);
      for (unsigned pass = 0; pass < kPassesPerSample; pass++)
        immediate->Draw(kPatches * kControlPoints, 0);
    });
    if (!recordGpuMetric(context, "gpu.tessellation.ms_per_pass", totals, kPassesPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.tessellation.sample",
      "1920x1080, 32x32 quad patches at 8 segments an edge, 8 draws per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.indirect_draw
  //
  // DrawInstancedIndirect with the argument buffer written by a compute shader
  // each iteration: the path where DXUP has to keep the GPU's own copy of the
  // arguments in sync, which is where a translation layer serialises. The
  // arguments reach the draw through a copy, because D3D11 will not let an
  // argument buffer be bound to the pipeline, so one unit is a dispatch, that
  // copy and a draw.
  bool gpuIndirectDraw(Context& context, std::string& error) {
    constexpr UINT kWidth = 256;
    constexpr UINT kHeight = 256;
    constexpr unsigned kDrawsPerSample = 4096;
    Target target;
    ComPtr<ID3D11Buffer> argsSource;
    ComPtr<ID3D11Buffer> argsIndirect;
    ComPtr<ID3D11UnorderedAccessView> argsUav;
    ComPtr<ID3D11ComputeShader> cs;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!context.createColorTarget(kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          target, error)
     || !context.createBuffer(16, D3D11_BIND_UNORDERED_ACCESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS,
          0, nullptr, argsSource, error)
     || !context.createBuffer(16, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0, nullptr, argsIndirect, error)
     || !context.createComputeShader(kDrawArgsCs(), "main", cs, error)
     || !context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(kPlainPs(), "main", ps, error))
      return false;

    // A raw view: the four 32-bit arguments, which is what the copy moves into
    // the argument buffer.
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
    uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0;
    uavDesc.Buffer.NumElements = 4;
    uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    if (FAILED(context.device()->CreateUnorderedAccessView(argsSource.Get(), &uavDesc,
          argsUav.ReleaseAndGetAddressOf()))) {
      error = "CreateUnorderedAccessView(draw arguments) failed";
      return false;
    }

    ID3D11DeviceContext* immediate = context.context();
    bindPass(context, target.rtv.Get(), kWidth, kHeight);
    bindFullscreenPass(context, vs.Get(), ps.Get(), nullptr, nullptr);
    auto sample = [&]() {
      ID3D11UnorderedAccessView* uav = argsUav.Get();
      ID3D11UnorderedAccessView* noUav = nullptr;
      for (unsigned draw = 0; draw < kDrawsPerSample; draw++) {
        // The compute pass writes the arguments, the copy makes them the draw's,
        // and the draw reads them back: the round trip DXUP has to keep ordered.
        immediate->CSSetShader(cs.Get(), nullptr, 0);
        immediate->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        immediate->Dispatch(1, 1, 1);
        // The copy's source may not still be a write target.
        immediate->CSSetUnorderedAccessViews(0, 1, &noUav, nullptr);
        immediate->CopySubresourceRegion(argsIndirect.Get(), 0, 0, 0, 0, argsSource.Get(), 0, nullptr);
        immediate->DrawInstancedIndirect(argsIndirect.Get(), 0);
      }
    };

    // Both stages have to have landed: a dropped dispatch or a copy the runtime
    // refused would leave the draws with no vertices, and the metric would
    // report the cost of drawing nothing.
    sample();
    context.waitGpu();
    if (!verifyDrawArguments(context, argsIndirect.Get(), error))
      return false;

    const std::vector<double> totals = context.gpuMsPerPass(context.options().samples, sample);
    if (!recordGpuMetric(context, "gpu.indirect_draw.ms_per_draw", totals, kDrawsPerSample, kPolicy, error))
      return false;
    context.recorder().note("gpu.indirect_draw.sample",
      "256x256 R8G8B8A8_UNORM, 4096 dispatch-copy-draw round trips per sample");
    return true;
  }

  // ---------------------------------------------------------------------------
  // gpu.present
  //
  // Present itself at 1280x720, drained every frame: the cost a translation
  // layer adds outside the draw stream, and where a flip model and a blt model
  // differ. frameTimesMs presents once per frame with sync interval 0, so a
  // sample is a whole frame - the draw the present has to carry plus the present
  // - with the GPU finished before the next one starts.
  bool gpuPresent(Context& context, std::string& error) {
    const UINT width = context.backBufferWidth();
    const UINT height = context.backBufferHeight();

    // The back buffer view resetState() bound, taken and then checked against
    // the swap chain's own description rather than assumed.
    ComPtr<ID3D11RenderTargetView> backBufferView;
    ID3D11RenderTargetView* bound = nullptr;
    context.context()->OMGetRenderTargets(1, &bound, nullptr);
    backBufferView.attach(bound);
    if (!backBufferView) {
      error = "the swap chain back buffer is not bound";
      return false;
    }
    ComPtr<ID3D11Resource> resource;
    backBufferView->GetResource(resource.ReleaseAndGetAddressOf());
    ComPtr<ID3D11Texture2D> texture;
    if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.ReleaseAndGetAddressOf())))) {
      error = "the bound render target is not a texture";
      return false;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    texture->GetDesc(&desc);
    if (desc.Width != width || desc.Height != height || desc.Format != context.backBufferFormat()) {
      error = formatString("the bound render target is %ux%u, not the %ux%u swap chain back buffer",
        desc.Width, desc.Height, width, height);
      return false;
    }

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!context.createVertexShader(fullscreenTriangleVs(), "main", vs, error)
     || !context.createPixelShader(kPlainPs(), "main", ps, error))
      return false;
    // Bound once, outside the frame loop: the swap effect is blt, so the back
    // buffer view stays valid across presents and a frame is only the draw the
    // present has to carry.
    bindPass(context, backBufferView.Get(), width, height);
    bindFullscreenPass(context, vs.Get(), ps.Get(), nullptr, nullptr);

    // One present before the frames: a swap chain the window server refuses to
    // take would make every measured frame a no-op.
    const HRESULT probe = context.present(0, 0);
    if (FAILED(probe)) {
      error = "Present failed: " + formatHResult(probe);
      return false;
    }
    if (probe == DXGI_STATUS_OCCLUDED) {
      error = "SKIP: the swap chain window is occluded, so Present does no work";
      return false;
    }
    context.recorder().note("gpu.present.present_hresult", formatHResult(probe));

    const unsigned frames = (std::max)(context.options().samples, 120u);
    const std::vector<double> samples = context.frameTimesMs(frames, 20, 1, [&](unsigned) {
      context.context()->Draw(3, 0);
    });
    for (double sample : samples) {
      if (!(sample > 0.0)) {
        error = "gpu.present: a frame measured no time";
        return false;
      }
    }
    record(context.recorder(), "gpu", "gpu.present.ms_per_frame", "ms", samples, kPresentPolicy);
    context.recorder().note("gpu.present.sample",
      "1280x720 back buffer, one Present per frame, drained every frame");
    return true;
  }

  void registerGpuSuites(std::vector<Suite>& suites) {
    suites.push_back(Suite{ "gpu", "gpu.bandwidth", "4K full-screen passes: the bandwidth ceiling",
      &gpuBandwidth });
    suites.push_back(Suite{ "gpu", "gpu.barrier_chain", "eight dependent 4K passes, a barrier per pass",
      &gpuBarrierChain });
    suites.push_back(Suite{ "gpu", "gpu.rt_alternate", "the same eight passes with no read dependency",
      &gpuRtAlternate });
    suites.push_back(Suite{ "gpu", "gpu.msaa_resolve", "4x MSAA target drawn and resolved", &gpuMsaaResolve });
    suites.push_back(Suite{ "gpu", "gpu.mip_gen", "GenerateMips over an 11-level chain", &gpuMipGen });
    suites.push_back(Suite{ "gpu", "gpu.clear", "64 clears of a 4K render target", &gpuClear });
    suites.push_back(Suite{ "gpu", "gpu.depth_readback", "depth copied out and sampled", &gpuDepthReadback });
    suites.push_back(Suite{ "gpu", "gpu.blend_overdraw", "32 blended full-screen layers", &gpuBlendOverdraw });
    suites.push_back(Suite{ "gpu", "gpu.sampling", "16 anisotropic taps at 4K", &gpuSampling });
    suites.push_back(Suite{ "gpu", "gpu.tessellation", "hull and domain stages over a 32x32 patch grid",
      &gpuTessellation });
    suites.push_back(Suite{ "gpu", "gpu.indirect_draw", "indirect draws fed by a compute pass",
      &gpuIndirectDraw });
    suites.push_back(Suite{ "gpu", "gpu.present", "Present at 1280x720, drained every frame", &gpuPresent });
  }

} // namespace bench
