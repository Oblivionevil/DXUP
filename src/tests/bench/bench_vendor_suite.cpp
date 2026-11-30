// Vendor and driver benchmarks: the costs that belong to the GPU and its driver
// rather than to DXUP, measured so a heuristic tuned against them is tuned
// against the hardware it runs on.
//
// NVIDIA and AMD differ in what a barrier batch, a descriptor table update, a
// present and a residency change cost, and a driver update moves those numbers
// with no change to DXUP at all. A baseline recorded here is therefore only
// comparable with a baseline from the same adapter and the same driver: every
// suite writes what the adapter reported beside what it measured, and a run that
// measured nothing fails instead of recording a zero.
//
// Where a metric names a translation-layer cost, the same loop is timed with and
// without the transitions and only the difference is recorded, so a regression
// in draw submission cannot be reported as a change in barrier cost.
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

    // A surface created with content: the whole level is on the CPU side of the
    // call, so every creation copies 64 MB into the allocation instead of
    // handing back whatever the driver last left there.
    bool createUploadSurface(ID3D11Device* device, UINT size, const void* content, Target& target,
                             HRESULT& hr, std::string& error) {
      target = Target();
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = size;
      desc.Height = size;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA data = {};
      data.pSysMem = content;
      data.SysMemPitch = size * 4;
      data.SysMemSlicePitch = size * 4 * size;
      hr = device->CreateTexture2D(&desc, &data, target.texture.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = formatString("CreateTexture2D(%ux%u with content) failed: %s", size, size,
          formatHResult(hr).c_str());
        return false;
      }
      hr = device->CreateShaderResourceView(target.texture.Get(), nullptr, target.srv.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = "CreateShaderResourceView failed: " + formatHResult(hr);
        return false;
      }
      target.width = size;
      target.height = size;
      target.format = desc.Format;
      target.bindFlags = desc.BindFlags;
      return true;
    }

    std::string featureLevelName(D3D_FEATURE_LEVEL level) {
      switch (level) {
        case D3D_FEATURE_LEVEL_11_1: return "11_1";
        case D3D_FEATURE_LEVEL_11_0: return "11_0";
        default: return formatString("0x%04X", static_cast<unsigned>(level));
      }
    }

    std::string swapEffectName(DXGI_SWAP_EFFECT effect) {
      switch (effect) {
        case DXGI_SWAP_EFFECT_DISCARD: return "DXGI_SWAP_EFFECT_DISCARD (blt model)";
        case DXGI_SWAP_EFFECT_SEQUENTIAL: return "DXGI_SWAP_EFFECT_SEQUENTIAL (blt model)";
        case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL (flip model)";
        case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "DXGI_SWAP_EFFECT_FLIP_DISCARD (flip model)";
        default: return formatString("swap effect %u", static_cast<unsigned>(effect));
      }
    }

    // Whether this driver lets a swap chain tear, as an adapter and factory
    // capability. Whether the chain being measured can use it is a separate
    // question, answered by its own description.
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

    // The adapter's dedicated memory: what a residency ring has to be sized
    // against, since only past it does a creation force another surface out.
    unsigned long long adapterDedicatedMemory(ID3D11Device* device) {
      ComPtr<IDXGIDevice> dxgiDevice;
      ComPtr<IDXGIAdapter> adapter;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.ReleaseAndGetAddressOf())))
       || FAILED(dxgiDevice->GetAdapter(adapter.ReleaseAndGetAddressOf())))
        return 0;
      DXGI_ADAPTER_DESC desc = {};
      if (FAILED(adapter->GetDesc(&desc)))
        return 0;
      return static_cast<unsigned long long>(desc.DedicatedVideoMemory);
    }

    // The value of an environment variable the runner set, or an empty string.
    std::string environmentString(const char* name) {
      char value[512] = {};
      const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
      return length > 0 && length < sizeof(value) ? std::string(value) : std::string();
    }

    // A residency create that ran out of memory is a device the ring does not
    // fit on, and the suite skips with the budget in the message. Anything else
    // is a defect and fails the run.
    bool residencyCreateFailed(HRESULT hr, unsigned long long ringBytes, unsigned long long dedicated,
                               const std::string& createError, std::string& error) {
      if (hr == E_OUTOFMEMORY) {
        error = formatString(
          "SKIP: the residency ring needs %llu MiB and the adapter reports %llu MiB of dedicated memory - %s",
          ringBytes >> 20, dedicated >> 20, createError.c_str());
        return false;
      }
      error = createError;
      return false;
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
  // The transitions are measured against the same loop without them, so only the
  // difference is recorded: the draw submission a front end costs is what
  // cpu.draw_batch measures and must not land here. One one-at-a-time batch is
  // two transitions of one surface, submitted by the draw that follows. One
  // grouped batch moves 32 surfaces out of render-target state in a single call
  // and back in four eight-wide calls, 64 transitions, the return trip included
  // because the surfaces have to be render targets again for the next batch to
  // have anything to transition.
  //
  // No subresource is ever bound in two roles at once: the read slots are
  // cleared before a surface becomes a render target, and the render targets are
  // replaced before a surface is read, so no implicit copy lands inside a batch.
  bool vendorBarrierCost(Context& context, std::string& error) {
    static constexpr unsigned kRoundTrips = 256;
    static constexpr unsigned kGroupedSurfaces = 32;
    static constexpr unsigned kGroupedBatches = 8;
    static constexpr unsigned kTargetsPerCall = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
    static constexpr unsigned kTransitionsPerRoundTrip = 2;
    static constexpr unsigned kTransitionsPerGroupedBatch = 2 * kGroupedSurfaces;
    static constexpr UINT kSurfaceSize = 64;

    std::vector<Target> roundTrip;
    std::vector<Target> pool;
    if (!createSurfaces(context, 1, kSurfaceSize, kSurfaceSize,
          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, roundTrip, error)
     || !createSurfaces(context, kGroupedSurfaces, kSurfaceSize, kSurfaceSize,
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
    ID3D11RenderTargetView* roundTripRtv = roundTrip[0].rtv.Get();
    ID3D11ShaderResourceView* roundTripSrv = roundTrip[0].srv.Get();
    ID3D11ShaderResourceView* noView = nullptr;
    immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);

    // With the transitions: a surface written, unbound, read again, then drawn.
    const std::vector<double> withTransitions = context.cpuMsPerIteration(kRoundTrips, context.options().samples,
      [&](unsigned) {
        immediate->PSSetShaderResources(0, 1, &noView);
        immediate->OMSetRenderTargets(1, &roundTripRtv, nullptr);
        immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
        immediate->PSSetShaderResources(0, 1, &roundTripSrv);
        immediate->Draw(3, 0);
      });

    // The same draw, the same shader, the same target, no transition in front.
    immediate->PSSetShaderResources(0, 1, &roundTripSrv);
    immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
    const std::vector<double> drawOnly = context.cpuMsPerIteration(kRoundTrips, context.options().samples,
      [&](unsigned) { immediate->Draw(3, 0); });

    if (withTransitions.size() != drawOnly.size()) {
      error = "the two barrier series returned a different number of samples";
      return false;
    }
    const double medianWith = summarize(withTransitions).median;
    const double medianWithout = summarize(drawOnly).median;
    if (medianWithout >= medianWith) {
      error = formatString("the draw-only loop (%f ms) is not cheaper than the loop with transitions (%f ms), "
        "so their difference is not a barrier cost", medianWithout, medianWith);
      return false;
    }

    std::vector<double> perBatch;
    perBatch.reserve(withTransitions.size());
    for (size_t i = 0; i < withTransitions.size(); i++)
      perBatch.push_back(withTransitions[i] - drawOnly[i]);

    // The grouped workload: 32 surfaces out in one call, back eight at a time.
    std::array<ID3D11ShaderResourceView*, kGroupedSurfaces> poolViews = {};
    std::array<ID3D11ShaderResourceView*, kGroupedSurfaces> clearedViews = {};
    for (unsigned i = 0; i < kGroupedSurfaces; i++)
      poolViews[i] = pool[i].srv.Get();
    std::array<ID3D11RenderTargetView*, kTargetsPerCall> targets = {};

    std::vector<double> grouped = context.cpuMsPerIteration(kGroupedBatches, context.options().samples,
      [&](unsigned) {
        for (unsigned batch = 0; batch < kGroupedBatches; batch++) {
          // The sink replaces the render targets of the last batch before the
          // read slots bind the pool again, so no surface is ever in two roles.
          immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
          immediate->PSSetShaderResources(0, kGroupedSurfaces, poolViews.data());
          immediate->Draw(3, 0);
          immediate->PSSetShaderResources(0, kGroupedSurfaces, clearedViews.data());
          for (unsigned base = 0; base < kGroupedSurfaces; base += kTargetsPerCall) {
            for (unsigned i = 0; i < kTargetsPerCall; i++)
              targets[i] = pool[base + i].rtv.Get();
            immediate->OMSetRenderTargets(kTargetsPerCall, targets.data(), nullptr);
          }
        }
      });
    // A sample covers all eight batches, so the figure is the cost of one.
    for (double& sample : grouped)
      sample /= double(kGroupedBatches);

    const double groupedWithDraw = summarize(grouped).median;
    if (groupedWithDraw <= medianWithout) {
      error = formatString("a batch of %u surfaces (%f ms) is not more expensive than the draw-only loop (%f ms)",
        kGroupedSurfaces, groupedWithDraw, medianWithout);
      return false;
    }

    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.barrier_cost.ms_per_batch", "ms", perBatch,
      MetricPolicy{ true, 8.0, 0.0005 });
    recorder.noteNumber("vendor.barrier_cost.ms_median_with_transitions", medianWith);
    recorder.noteNumber("vendor.barrier_cost.ms_median_without_transitions", medianWithout);
    recorder.noteNumber("vendor.barrier_cost.ms_per_batch_32", groupedWithDraw - medianWithout);
    recorder.note("vendor.barrier_cost.batch_def", formatString(
      "one batch is one submission of pending transitions: %u transitions of one surface in five calls including "
      "the draw, against %u transitions of %u surfaces in eight calls including the draw for the grouped figure. "
      "Both are the same draw-only loop subtracted, and the metric is the one-at-a-time batch",
      kTransitionsPerRoundTrip, kTransitionsPerGroupedBatch, kGroupedSurfaces));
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
  // The one-at-a-time path is the metric, because it is the path a material loop
  // takes and the one DXUP can regress. The single-call path is recorded beside
  // it as information: the pair only means anything while one call is cheaper
  // than a slot-by-slot build, so the suite fails rather than record a pair that
  // has inverted. Every iteration rebuilds the whole table with different views,
  // so no bind is elided as redundant.
  bool vendorDescriptorGrowth(Context& context, std::string& error) {
    static constexpr unsigned kTableViews = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    static constexpr unsigned kIterations = 200;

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
    const double grownTable = summarize(grown).median;
    if (batchedTable > grownTable) {
      error = formatString("one call grew the table in %f ms and one view at a time took %f ms, so the ratio "
        "this suite exists to record is inverted", batchedTable, grownTable);
      return false;
    }

    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.descriptor_growth.ms_per_table", "ms", grown,
      MetricPolicy{ true, 8.0, 0.002 });
    recorder.noteNumber("vendor.descriptor_growth.ms_per_table_batched", batchedTable);
    recorder.noteNumber("vendor.descriptor_growth.ms_per_table_one_at_a_time", grownTable);
    recorder.noteNumber("vendor.descriptor_growth.table_views_requested", double(kTableViews));
    recorder.note("vendor.descriptor_growth.table_def", formatString(
      "the table is the %u views Direct3D 11 can bind to one draw, which is the width the suite asked for: the "
      "pixel shader reads slot 0 only, so a driver may legitimately drop the other slots and this note says nothing "
      "about what it accepted. The one-at-a-time path is gated as the metric, the single-call path is information",
      kTableViews));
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
  // is measured on its own.
  //
  // The window is shown for the series: a present is only paced to the display
  // for a window the desktop composes, and a hidden one answers at once instead
  // of presenting. Every frame is drained, so each sample is one present and the
  // work it waited for rather than the submit path with the queue filling behind
  // it. A present the desktop ignored is not a cheap frame, so the series fails
  // when one failed and skips when every one was occluded.
  bool vendorPresentModel(Context& context, std::string& error) {
    static constexpr unsigned kFrames = 240;
    static constexpr unsigned kWarmUpFrames = 32;
    static constexpr unsigned kDrainEveryFrame = 1;
    static constexpr unsigned kSyncInterval = 0;

    IDXGISwapChain* chain = context.swapChain();
    DXGI_SWAP_CHAIN_DESC desc = {};
    if (!chain || FAILED(chain->GetDesc(&desc))) {
      error = "the swap chain could not be described, so this Present path cannot be recorded";
      return false;
    }

    Recorder& recorder = context.recorder();
    recorder.note("vendor.present_model.swap_effect", swapEffectName(desc.SwapEffect));
    recorder.noteNumber("vendor.present_model.buffer_count", double(desc.BufferCount));
    recorder.noteNumber("vendor.present_model.swap_chain_flags", double(desc.Flags));
    recorder.noteNumber("vendor.present_model.width", double(desc.BufferDesc.Width));
    recorder.noteNumber("vendor.present_model.height", double(desc.BufferDesc.Height));
    recorder.note("vendor.present_model.format",
      formatString("%u", static_cast<unsigned>(desc.BufferDesc.Format)));

    // Tearing is an adapter and factory capability; the chain being measured is
    // a separate object, and its own description says whether it could use it.
    bool tearingSupported = false;
    const bool tearingKnown = presentAllowsTearing(context.device(), tearingSupported);
    const bool chainAllowsTearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
    recorder.note("vendor.present_model.tearing_capability",
      tearingKnown ? (tearingSupported ? "supported" : "unsupported") : "unknown");
    recorder.note("vendor.present_model.tearing_note", chainAllowsTearing
      ? "the chain description requests DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, so the series below can present with tearing"
      : "adapter capability only: the chain description does not request DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, so "
        "the series below is not a teared present path");

    context.setPresentVisible(true);
    recorder.noteNumber("vendor.present_model.visible", context.presentVisible() ? 1.0 : 0.0);
    recorder.noteNumber("vendor.present_model.drain_every_frames", double(kDrainEveryFrame));
    recorder.note("vendor.present_model.present_mode",
      "sync interval 0 with the window visible, every frame drained: one sample is one present and the GPU work it waited for");

    // 240 frames, or more if the run asks for a longer series: the frame itself
    // holds no work, so a sample is this swap chain's own cost.
    const unsigned frames = (std::max)(kFrames, context.options().samples);
    const Context::FrameSeries series = context.frameSeriesMs(frames, kWarmUpFrames, kDrainEveryFrame,
      kSyncInterval, [](unsigned) {});
    context.setPresentVisible(false);

    recorder.noteNumber("vendor.present_model.frames", double(frames));
    recorder.noteNumber("vendor.present_model.occluded_presents", double(series.occluded));
    recorder.noteNumber("vendor.present_model.failed_presents", double(series.presentFailures));
    if (series.presentFailures != 0) {
      error = formatString("Present failed on %u of %zu frames, the first with %s", series.presentFailures,
        series.ms.size(), formatHResult(series.firstFailure).c_str());
      return false;
    }
    if (series.allOccluded()) {
      error = "SKIP: the desktop did not compose the benchmark window, so every present measured the submit path";
      return false;
    }
    if (!series.anyTimed()) {
      error = "the frame series produced no samples";
      return false;
    }

    record(recorder, "vendor", "vendor.present_model.ms_per_present", "ms", series.ms,
      MetricPolicy{ true, 10.0, 0.02 });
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
  // A spoofed device reports the spoofed GPU, so the identity in the run line is
  // the identity the game was shown and cannot by itself say whether a spoof was
  // configured. The configured vendor and the d3d11.dll the process loaded are
  // therefore recorded beside it: those two are what make a spoofed run
  // comparable only with another run of the same configuration.
  bool vendorSpoof(Context& context, std::string& error) {
    Recorder& recorder = context.recorder();
    const AdapterInfo& info = recorder.info();
    const std::string configured = environmentString("DXUP_BENCH_SPOOF");

    std::string d3d11Path;
    HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
    if (d3d11) {
      char path[MAX_PATH] = {};
      const DWORD length = GetModuleFileNameA(d3d11, path, sizeof(path));
      if (length > 0 && length < sizeof(path))
        d3d11Path = path;
    }

    recorder.note("vendor.spoof.configured_vendor",
      configured.empty() ? std::string("none: DXUP_BENCH_SPOOF is not set, so nothing was spoofed") : configured);
    recorder.note("vendor.spoof.d3d11_module", d3d11Path.empty() ? std::string("unknown") : d3d11Path);
    recorder.note("vendor.spoof.adapter", info.adapter);
    recorder.note("vendor.spoof.vendor", info.vendor);
    recorder.note("vendor.spoof.vendor_id", formatString("0x%04X", info.vendorId));
    recorder.note("vendor.spoof.device_id", formatString("0x%04X", info.deviceId));
    recorder.note("vendor.spoof.driver", info.driver);
    recorder.note("vendor.spoof.implementation", info.implementation);
    recorder.note("vendor.spoof.feature_level", featureLevelName(context.device()->GetFeatureLevel()));
    recorder.note("vendor.spoof.identity_note",
      "adapter, vendor and ids above are what the device reported, which is the spoofed identity when "
      "configured_vendor is set; compare a spoofed run only with a run of the same configured_vendor and module");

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

    static constexpr unsigned kIterations = 20000;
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
  // Eviction and re-upload of a texture set. The ring is sized to three quarters
  // of the adapter's dedicated memory, which is past the budget a driver keeps
  // resident for one process, so each iteration that creates a surface forces
  // another one out and the driver pages: the stutter an 8 GB card shows when a
  // game streams textures.
  //
  // Every surface is created with 64 MB of content, so a re-creation uploads the
  // whole level instead of taking whatever the allocator hands back, and the
  // draw after each creation reads the surface it created. CPU time is the
  // measurement, because an eviction and that upload are driver calls on the
  // calling thread; the harness drains the GPU after every sample, so the upload
  // is consumed rather than queued. A device the ring does not fit on skips with
  // the budget in the message, never a fast zero.
  bool vendorResidency(Context& context, std::string& error) {
    static constexpr UINT kSurfaceSize = 4096;   // 4096 x 4096 RGBA8 = 64 MB
    static constexpr UINT kSurfaceBytes = kSurfaceSize * kSurfaceSize * 4;
    static constexpr UINT kDrawSize = 64;
    static constexpr unsigned kEvictionsPerSample = 16;
    static constexpr unsigned kMinimumRing = 24;

    ID3D11Device* device = context.device();
    const unsigned long long dedicated = adapterDedicatedMemory(device);
    // Three quarters of the adapter's memory, or the 1.5 GB ring when the
    // adapter reports none: below the budget no creation can force a page, and
    // the suite would time allocation and nothing else.
    unsigned long long ringBytes = dedicated > 0 ? (dedicated / 4ull) * 3ull : (1536ull << 20);
    unsigned ringSize = static_cast<unsigned>((ringBytes + kSurfaceBytes - 1) / kSurfaceBytes);
    if (ringSize < kMinimumRing)
      ringSize = kMinimumRing;
    ringBytes = static_cast<unsigned long long>(ringSize) * kSurfaceBytes;

    std::vector<unsigned char> content(kSurfaceBytes, static_cast<unsigned char>(0x3c));
    std::vector<Target> ring(ringSize);
    for (unsigned slot = 0; slot < ringSize; slot++) {
      std::string createError;
      HRESULT hr = S_OK;
      if (!createUploadSurface(device, kSurfaceSize, content.data(), ring[slot], hr, createError))
        return residencyCreateFailed(hr, ringBytes, dedicated, createError, error);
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

    // Read every surface once before the clock starts so each view is bound at
    // least once and the first sample is not paying for descriptor creation.
    for (Target& surface : ring) {
      ID3D11ShaderResourceView* view = surface.srv.Get();
      immediate->PSSetShaderResources(0, 1, &view);
      immediate->Draw(3, 0);
    }
    context.waitGpu();

    unsigned cursor = 0;
    bool createFailed = false;
    HRESULT createFailure = S_OK;
    std::string createError;
    const std::vector<double> samples = context.cpuMsPerIteration(kEvictionsPerSample, context.options().samples,
      [&](unsigned) {
        if (createFailed)
          return;
        const unsigned slot = cursor % ringSize;
        cursor++;
        // Unbind before releasing: the context holds a reference until it does,
        // and a release of a bound view is not the path an eviction takes.
        ID3D11ShaderResourceView* noView = nullptr;
        immediate->PSSetShaderResources(0, 1, &noView);
        ring[slot] = Target();
        HRESULT hr = S_OK;
        if (!createUploadSurface(device, kSurfaceSize, content.data(), ring[slot], hr, createError)) {
          createFailed = true;
          createFailure = hr;
          return;
        }
        ID3D11ShaderResourceView* view = ring[slot].srv.Get();
        immediate->PSSetShaderResources(0, 1, &view);
        immediate->Draw(3, 0);
      });
    if (createFailed)
      return residencyCreateFailed(createFailure, ringBytes, dedicated, createError, error);

    // A sample that is not a positive duration measured nothing, whether the
    // clock refused to advance or the loop ran without an eviction; a median
    // built out of those is not a fast eviction.
    std::vector<double> measured;
    measured.reserve(samples.size());
    unsigned rejected = 0;
    for (double sample : samples) {
      if (sample > 0.0)
        measured.push_back(sample);
      else
        rejected++;
    }
    const double median = summarize(measured).median;
    if (!(median > 0.0)) {
      error = formatString("no eviction was measured: %u of %zu samples were not positive", rejected, samples.size());
      return false;
    }

    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.residency.ms_per_evict", "ms", measured, MetricPolicy{ true, 15.0, 0.05 });
    recorder.noteNumber("vendor.residency.surfaces", double(ringSize));
    recorder.noteNumber("vendor.residency.surface_bytes", double(kSurfaceBytes));
    recorder.noteNumber("vendor.residency.ring_bytes", double(ringBytes));
    recorder.noteNumber("vendor.residency.adapter_memory_bytes", double(dedicated));
    recorder.noteNumber("vendor.residency.ring_share_of_adapter",
      dedicated > 0 ? double(ringBytes) / double(dedicated) : 0.0);
    recorder.noteNumber("vendor.residency.rejected_samples", double(rejected));
    recorder.note("vendor.residency.ring_def",
      "the ring is three quarters of the adapter's dedicated memory, or 1.5 GB when the adapter reports none; "
      "a zero share means the adapter reported no dedicated memory. Every surface is created with 64 MB of "
      "content, so each re-creation uploads it again");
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
    suites.push_back(Suite{ "vendor", "vendor.residency", "texture eviction and re-upload past the budget",
      &vendorResidency });
  }

} // namespace bench
