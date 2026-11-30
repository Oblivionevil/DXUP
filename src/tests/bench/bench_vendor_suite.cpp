// Vendor and driver benchmarks: the costs that belong to the GPU and its driver
// rather than to DXUP, measured so a heuristic tuned against them is tuned
// against the hardware it runs on.
//
// NVIDIA and AMD differ in what a barrier batch, a descriptor table update, a
// present and a residency change cost, and a driver update moves those numbers
// with no change to DXUP at all. A baseline recorded here is therefore only
// comparable with a baseline from the same adapter and the same driver, which is
// why every suite writes what the adapter reported beside what it measured, and
// why a suite that cannot run says so instead of recording a zero.
//
// Metric ids are the contract with bench_manifest.json and must not change.
#include "bench_common.h"

#include <array>
#include <dxgi1_5.h>
#include <vector>

namespace bench {

  namespace {

    // The pipeline every workload here draws with: a full-screen triangle
    // reading the slot the suite bound. The draw is what makes the layer submit
    // the transitions it has pending, so a transition batch is measured only
    // once something consumes it.
    const char* kFullscreenVs() {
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

    const char* kFetchPs() {
      return R"(
Texture2D<float4> t0 : register(t0);
float4 main(float4 position : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
  return t0.Load(int3(int2(uv * 4.0f), 0));
}
)";
    }

    bool createDrawPipeline(Context& context, ComPtr<ID3D11VertexShader>& vs, ComPtr<ID3D11PixelShader>& ps,
                            std::string& error) {
      if (!context.createVertexShader(kFullscreenVs(), "main", vs, error))
        return false;
      return context.createPixelShader(kFetchPs(), "main", ps, error);
    }

    void bindDrawPipeline(Context& context, ID3D11VertexShader* vs, ID3D11PixelShader* ps, UINT width, UINT height) {
      ID3D11DeviceContext* immediate = context.context();
      immediate->IASetInputLayout(nullptr);
      immediate->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      immediate->VSSetShader(vs, nullptr, 0);
      immediate->PSSetShader(ps, nullptr, 0);
      context.setViewport(width, height);
    }

    // `count` surfaces of one size and one bind set, created before the clock
    // starts so a sample never pays for an allocation the workload does not own.
    bool createSurfaces(Context& context, UINT count, UINT width, UINT height, UINT bindFlags,
                        std::vector<Target>& surfaces, std::string& error) {
      surfaces.resize(count);
      for (Target& surface : surfaces) {
        if (!context.createColorTarget(width, height, DXGI_FORMAT_R8G8B8A8_UNORM, bindFlags, surface, error))
          return false;
      }
      return true;
    }

    std::string featureLevelName(D3D_FEATURE_LEVEL level) {
      switch (level) {
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        default: return formatString("0x%04X", static_cast<unsigned>(level));
      }
    }

    // Whether this driver lets a swap chain tear. Tearing is a property of the
    // flip model, so the answer also says whether a frame-limited present can
    // skip the queue at all. The device and its factory are Direct3D 11 API, not
    // a DDI query; a factory older than DXGI 1.5 answers "unknown".
    bool presentAllowsTearing(ID3D11Device* device, bool& supported) {
      supported = false;
      ComPtr<IDXGIDevice> dxgiDevice;
      ComPtr<IDXGIAdapter> adapter;
      ComPtr<IDXGIFactory> factory;
      ComPtr<IDXGIFactory5> factory5;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.ReleaseAndGetAddressOf())))
       || FAILED(dxgiDevice->GetAdapter(adapter.ReleaseAndGetAddressOf()))
       || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.ReleaseAndGetAddressOf())))
       || FAILED(factory->QueryInterface(IID_PPV_ARGS(factory5.ReleaseAndGetAddressOf()))))
        return false;
      BOOL allowed = FALSE;
      if (FAILED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowed, sizeof(allowed))))
        return false;
      supported = allowed != FALSE;
      return true;
    }

  } // namespace

  // ---------------------------------------------------------------------------
  // vendor.barrier_cost
  //
  // What one barrier batch costs on this driver. NVIDIA and AMD differ by
  // several microseconds per batch on legacy barriers, which is exactly the cost
  // DXUP's folding and batching heuristics trade against: a heuristic that pays
  // on one GPU silently loses on the other.
  //
  // The same 256 render-target to shader-resource round trips are submitted two
  // ways. (a) One round trip per draw: one surface's two transitions, submitted
  // together by the draw that follows them. (b) The same 256 transitions in
  // eight batches of 32: 32 surfaces leave render-target state in one
  // PSSetShaderResources call, and return to it eight targets at a time, the
  // widest write-state bind Direct3D 11 allows. Only submission costs are timed;
  // no pixel work is involved.
  bool vendorBarrierCost(Context& context, std::string& error) {
    constexpr unsigned kRoundTrips = 256;
    constexpr unsigned kGroupedTransitions = 32;
    constexpr unsigned kGroupedBatches = 8;
    constexpr unsigned kTargetsPerCall = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    constexpr UINT kSurfaceSize = 64;

    std::vector<Target> roundTrip;
    std::vector<Target> pool;
    if (!createSurfaces(context, 1, kSurfaceSize, kSurfaceSize,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, roundTrip, error)
     || !createSurfaces(context, kGroupedTransitions, kSurfaceSize, kSurfaceSize,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, pool, error))
      return false;

    Target sink;
    if (!context.createColorTarget(kSurfaceSize, kSurfaceSize, DXGI_FORMAT_R8G8B8A8_UNORM,
          D3D11_BIND_RENDER_TARGET, sink, error))
      return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!createDrawPipeline(context, vs, ps, error))
      return false;
    bindDrawPipeline(context, vs.Get(), ps.Get(), kSurfaceSize, kSurfaceSize);

    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* sinkRtv = sink.rtv.Get();
    immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);

    // (a) One surface written and read again, its two transitions submitted by
    // the draw that follows them: one batch per iteration.
    ID3D11RenderTargetView* roundTripRtv = roundTrip[0].rtv.Get();
    ID3D11ShaderResourceView* roundTripSrv = roundTrip[0].srv.Get();
    const std::vector<double> perRoundTrip = context.cpuMsPerIteration(kRoundTrips, context.options().samples,
      [&](unsigned) {
        immediate->OMSetRenderTargets(1, &roundTripRtv, nullptr);
        immediate->PSSetShaderResources(0, 1, &roundTripSrv);
        immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
        immediate->Draw(3, 0);
      });

    // (b) The same transitions grouped 32 to a batch.
    std::array<ID3D11ShaderResourceView*, kGroupedTransitions> poolViews = {};
    for (unsigned i = 0; i < kGroupedTransitions; i++)
      poolViews[i] = pool[i].srv.Get();

    std::vector<double> perBatch = context.cpuMsPerIteration(kGroupedBatches, context.options().samples,
      [&](unsigned) {
        for (unsigned batch = 0; batch < kGroupedBatches; batch++) {
          immediate->PSSetShaderResources(0, kGroupedTransitions, poolViews.data());
          immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
          immediate->Draw(3, 0);
          for (unsigned base = 0; base < kGroupedTransitions; base += kTargetsPerCall) {
            ID3D11RenderTargetView* targets[kTargetsPerCall] = {};
            for (unsigned i = 0; i < kTargetsPerCall; i++)
              targets[i] = pool[base + i].rtv.Get();
            immediate->OMSetRenderTargets(kTargetsPerCall, targets, nullptr);
          }
        }
      });
    // A sample covers all eight batches; the figure is the cost of one.
    for (double& sample : perBatch)
      sample /= double(kGroupedBatches);

    const double oneBatch = summarize(perRoundTrip).median;
    const double groupedBatch = summarize(perBatch).median;
    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.barrier_cost.ms_per_batch", "ms", perRoundTrip,
      MetricPolicy{ true, 8.0, 0.0005 });
    recorder.noteNumber("vendor.barrier_cost.ms_per_batch_one", oneBatch);
    recorder.noteNumber("vendor.barrier_cost.ms_per_batch_32", groupedBatch);
    recorder.note("vendor.barrier_cost.batch_def",
      "one batch is one submission of pending transitions: (a) a single surface's round trip per draw, "
      "(b) 32 surfaces in one PSSetShaderResources call plus their return to render-target state eight targets at a time");
    recorder.noteNumber("vendor.barrier_cost.ms_per_transition_one", oneBatch * 0.5);
    recorder.noteNumber("vendor.barrier_cost.ms_per_transition_32", groupedBatch / double(kGroupedTransitions * 2));
    return true;
  }

  // ---------------------------------------------------------------------------
  // vendor.descriptor_growth
  //
  // Growing a descriptor table one view at a time against growing it in one
  // step. D3D12 descriptor heaps are the usual translation bottleneck, the two
  // vendors' drivers charge differently for a partial table update, and a growth
  // strategy that is free on one can be the most expensive call in the frame on
  // the other.
  //
  // Each iteration rebuilds the whole table with different views, the way a
  // material loop does, so no bind is elided as redundant. Direct3D 11 exposes
  // 128 shader-resource slots per stage, so that is the table size a draw can be
  // bound to; the one-at-a-time path is the metric, and the single-call path is
  // recorded beside it so the ratio between them is in the file.
  bool vendorDescriptorGrowth(Context& context, std::string& error) {
    constexpr unsigned kTableViews = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    constexpr unsigned kIterations = 200;

    std::vector<Target> surfaces;
    if (!createSurfaces(context, kTableViews, 4, 4, D3D11_BIND_SHADER_RESOURCE, surfaces, error))
      return false;

    Target drawTarget;
    if (!context.createColorTarget(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, drawTarget, error))
      return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!createDrawPipeline(context, vs, ps, error))
      return false;
    bindDrawPipeline(context, vs.Get(), ps.Get(), 1, 1);

    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = drawTarget.rtv.Get();
    immediate->OMSetRenderTargets(1, &rtv, nullptr);

    // Two copies of the table back to back: a window starting at any offset is a
    // rotation of the views, so every iteration binds a table whose contents
    // differ from the one before without rebuilding a pointer array inside the
    // timed loop.
    std::array<ID3D11ShaderResourceView*, 2 * kTableViews> table = {};
    for (size_t i = 0; i < table.size(); i++)
      table[i] = surfaces[i % kTableViews].srv.Get();

    const std::vector<double> batched = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        immediate->PSSetShaderResources(0, kTableViews, &table[i % kTableViews]);
        immediate->Draw(3, 0);
      });
    const std::vector<double> grown = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned i) {
        const unsigned offset = i % kTableViews;
        for (unsigned slot = 0; slot < kTableViews; slot++)
          immediate->PSSetShaderResources(slot, 1, &table[offset + slot]);
        immediate->Draw(3, 0);
      });

    const double batchedTable = summarize(batched).median;
    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.descriptor_growth.ms_per_table", "ms", grown,
      MetricPolicy{ true, 8.0, 0.002 });
    recorder.noteNumber("vendor.descriptor_growth.ms_per_table_batched", batchedTable);
    recorder.noteNumber("vendor.descriptor_growth.table_views", double(kTableViews));
    recorder.noteNumber("vendor.descriptor_growth.max_srv_slots_bound", double(kTableViews));
    recorder.note("vendor.descriptor_growth.table_def",
      "the widest table a Direct3D 11 draw can be bound to is 128 views "
      "(D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT); a 1024-view table has no Direct3D 11 representation, "
      "so the growth measured here is 1 call against 128");
    recorder.note("vendor.descriptor_growth.binding_tier",
      "not reachable: Direct3D 11 does not expose the D3D12 resource binding tier, and this benchmark stays in "
      "the Direct3D 11 API");
    return true;
  }

  // ---------------------------------------------------------------------------
  // vendor.present_model
  //
  // What Present costs on this driver with the modes DXUP offers. Which mode a
  // driver makes cheap is not the same on NVIDIA and AMD, so the immediate path
  // is measured on its own, with the queue drained every eight frames so the
  // sample is the swap chain's submission and not the driver's queue depth.
  bool vendorPresentModel(Context& context, std::string& error) {
    constexpr unsigned kFrames = 240;
    constexpr unsigned kWarmUpFrames = 32;
    constexpr unsigned kDrainEvery = 8;
    constexpr unsigned kPresentProbes = 8;

    Recorder& recorder = context.recorder();
    // What this driver reports about its present path. The swap chain is the
    // harness's one chain, created with the blt model by bench_common.cpp; a
    // suite cannot reach its description, so the model is what the harness
    // created rather than a probed value, and tearing is asked of DXGI directly.
    bool tearingSupported = false;
    recorder.note("vendor.present_model.swap_effect", "DXGI_SWAP_EFFECT_DISCARD (blt model)");
    recorder.note("vendor.present_model.tearing_supported",
      presentAllowsTearing(context.device(), tearingSupported) ? (tearingSupported ? "true" : "false") : "unknown");
    recorder.note("vendor.present_model.sync_interval", "0");
    recorder.noteNumber("vendor.present_model.width", double(context.backBufferWidth()));
    recorder.noteNumber("vendor.present_model.height", double(context.backBufferHeight()));
    recorder.note("vendor.present_model.format",
      formatString("%u", static_cast<unsigned>(context.backBufferFormat())));

    // A hidden window that DXGI decides is occluded answers DXGI_STATUS_OCCLUDED
    // and then no present happened: the suite skips rather than time a short
    // circuit, because a made-up number is worse than a recorded skip.
    for (unsigned probe = 0; probe < kPresentProbes; probe++) {
      const HRESULT hr = context.present(0, 0);
      if (hr == DXGI_STATUS_OCCLUDED) {
        error = "SKIP: the benchmark window is occluded, so Present measures nothing";
        return false;
      }
      if (FAILED(hr)) {
        error = "Present(sync interval 0) failed: " + formatHResult(hr);
        return false;
      }
    }

    // 240 frames, or more if the run asks for a longer series: the frame itself
    // holds no work, so a sample is the swap chain's own cost.
    const unsigned frames = (std::max)(kFrames, context.options().samples);
    const std::vector<double> samples = context.frameTimesMs(frames, kWarmUpFrames, kDrainEvery,
      [](unsigned) {});
    record(recorder, "vendor", "vendor.present_model.ms_per_present", "ms", samples,
      MetricPolicy{ true, 10.0, 0.02 });
    recorder.noteNumber("vendor.present_model.drain_every_frames", double(kDrainEvery));
    recorder.noteNumber("vendor.present_model.frames", double(frames));
    return true;
  }

  // ---------------------------------------------------------------------------
  // vendor.spoof
  //
  // The per-draw floor under whichever vendor dxgi.spoofVendor presented to the
  // device, in the shape of cpu.draw_batch: 20000 draws, a 1x1 target, nothing
  // changing. A spoofed adapter is only a lie about identity, so a run with the
  // setting must record the same floor as one without it; a game must not pay
  // for being shown a different GPU.
  //
  // The adapter and vendor id the device reported are written beside the number,
  // because that pair is what makes two runs of this suite comparable. The
  // runner sets the configuration; this suite reads none of it.
  bool vendorSpoof(Context& context, std::string& error) {
    Recorder& recorder = context.recorder();
    const AdapterInfo& info = recorder.info();
    recorder.note("vendor.spoof.adapter", info.adapter);
    recorder.note("vendor.spoof.vendor", info.vendor);
    recorder.note("vendor.spoof.vendor_id", formatString("0x%04X", info.vendorId));
    recorder.note("vendor.spoof.device_id", formatString("0x%04X", info.deviceId));
    recorder.note("vendor.spoof.driver", info.driver);
    recorder.note("vendor.spoof.implementation", info.implementation);
    recorder.note("vendor.spoof.feature_level", featureLevelName(context.device()->GetFeatureLevel()));

    Target target;
    if (!context.createColorTarget(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET, target, error))
      return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!createDrawPipeline(context, vs, ps, error))
      return false;
    bindDrawPipeline(context, vs.Get(), ps.Get(), 1, 1);

    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = target.rtv.Get();
    immediate->OMSetRenderTargets(1, &rtv, nullptr);

    constexpr unsigned kIterations = 20000;
    double cycles = 0.0;
    const std::vector<double> samples = context.cpuMsPerIteration(kIterations, context.options().samples,
      [&](unsigned) { immediate->Draw(3, 0); }, &cycles);
    record(recorder, "vendor", "vendor.spoof.ms_per_draw", "ms", samples, MetricPolicy{ true, 3.0, 0.0002 });
    recorder.noteNumber("vendor.spoof.app_cycles_per_draw", cycles);
    return true;
  }

  // ---------------------------------------------------------------------------
  // vendor.residency
  //
  // Eviction and re-upload. A ring of 24 surfaces of 64 MB holds 1.5 GB, more
  // than an 8 GB card keeps comfortably resident beside a game, and every
  // iteration releases one surface and creates another: the driver has to make
  // the new allocation resident and the GPU has to touch it. Heap sizing and
  // residency behaviour differ per vendor, and this is the stutter an 8 GB card
  // shows when a game streams textures.
  //
  // GPU time, not wall time, because the cost of the upload is on the GPU: a
  // sample is 16 evictions, each followed by a draw that reads the surface it
  // created, so the driver has to make that surface resident before the draw
  // retires. The draw touches a corner of the surface, so the figure is what a
  // residency acquire costs this driver rather than the bandwidth of copying
  // 64 MB. A device that cannot hold the ring is skipped with the reason, never
  // measured as a fast zero.
  bool vendorResidency(Context& context, std::string& error) {
    constexpr UINT kRingSize = 24;
    constexpr UINT kSurfaceSize = 4096;   // 4096 x 4096 RGBA8 = 64 MB
    constexpr UINT kDrawSize = 64;
    constexpr unsigned kEvictionsPerSample = 16;

    std::vector<Target> ring;
    if (!createSurfaces(context, kRingSize, kSurfaceSize, kSurfaceSize, D3D11_BIND_SHADER_RESOURCE, ring, error)) {
      error = "SKIP: this device cannot allocate the 1.5 GB residency ring - " + error;
      return false;
    }

    Target drawTarget;
    if (!context.createColorTarget(kDrawSize, kDrawSize, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET,
          drawTarget, error))
      return false;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (!createDrawPipeline(context, vs, ps, error))
      return false;
    bindDrawPipeline(context, vs.Get(), ps.Get(), kDrawSize, kDrawSize);

    ID3D11DeviceContext* immediate = context.context();
    ID3D11RenderTargetView* rtv = drawTarget.rtv.Get();
    immediate->OMSetRenderTargets(1, &rtv, nullptr);

    // Read every surface once before the clock starts: the first read of a
    // surface is what makes the driver acquire it, and that acquisition is the
    // cost being measured, not a warm-up the first sample would otherwise hide.
    for (Target& surface : ring) {
      ID3D11ShaderResourceView* view = surface.srv.Get();
      immediate->PSSetShaderResources(0, 1, &view);
      immediate->Draw(3, 0);
    }
    context.waitGpu();

    unsigned cursor = 0;
    bool createFailed = false;
    std::vector<double> samples = context.gpuMsPerPass(context.options().samples, [&]() {
      for (unsigned i = 0; i < kEvictionsPerSample; i++) {
        if (createFailed)
          return;
        const unsigned slot = cursor % kRingSize;
        cursor++;
        // Unbind before releasing: the context holds a reference until it does,
        // and a release of a bound view is a different path from the one an
        // eviction takes.
        ID3D11ShaderResourceView* noView = nullptr;
        immediate->PSSetShaderResources(0, 1, &noView);
        ring[slot] = Target();
        if (!context.createColorTarget(kSurfaceSize, kSurfaceSize, DXGI_FORMAT_R8G8B8A8_UNORM,
              D3D11_BIND_SHADER_RESOURCE, ring[slot], error)) {
          createFailed = true;
          return;
        }
        ID3D11ShaderResourceView* view = ring[slot].srv.Get();
        immediate->PSSetShaderResources(0, 1, &view);
        immediate->Draw(3, 0);
      }
    });
    if (createFailed)
      return false;
    if (samples.empty()) {
      error = "GPU timestamp queries returned no samples";
      return false;
    }
    bool measured = false;
    for (double sample : samples) {
      if (sample > 0.0)
        measured = true;
    }
    if (!measured) {
      error = "the driver reported a disjoint GPU timestamp counter, so no eviction was measured";
      return false;
    }
    for (double& sample : samples)
      sample /= double(kEvictionsPerSample);

    Recorder& recorder = context.recorder();
    const unsigned long long surfaceBytes = static_cast<unsigned long long>(kSurfaceSize) * kSurfaceSize * 4ull;
    record(recorder, "vendor", "vendor.residency.ms_per_evict", "ms", samples, MetricPolicy{ true, 15.0, 0.05 });
    recorder.noteNumber("vendor.residency.surface_bytes", double(surfaceBytes));
    recorder.noteNumber("vendor.residency.ring_bytes", double(surfaceBytes * kRingSize));
    recorder.noteNumber("vendor.residency.adapter_memory_bytes", double(recorder.info().memoryBytes));
    recorder.noteNumber("vendor.residency.evictions_per_sample", double(kEvictionsPerSample));
    return true;
  }

  void registerVendorSuites(std::vector<Suite>& suites) {
    suites.push_back(Suite{ "vendor", "vendor.barrier_cost", "what one barrier batch costs on this driver",
      &vendorBarrierCost });
    suites.push_back(Suite{ "vendor", "vendor.descriptor_growth", "descriptor table grown one view at a time",
      &vendorDescriptorGrowth });
    suites.push_back(Suite{ "vendor", "vendor.present_model", "Present per frame with sync interval 0",
      &vendorPresentModel });
    suites.push_back(Suite{ "vendor", "vendor.spoof", "draws under whichever vendor the device reports",
      &vendorSpoof });
    suites.push_back(Suite{ "vendor", "vendor.residency", "texture eviction and re-upload in a 1.5 GB ring",
      &vendorResidency });
  }

} // namespace bench
