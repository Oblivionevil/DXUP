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
// without the transitions, in the same block, and only the difference is
// recorded, so neither draw submission nor drift between two series can be
// reported as a change in barrier cost.
//
// Metric ids are the contract with bench_manifest.json and must not change. This
// rework changed what three of them measure: barrier_cost is now a difference
// against the same loop with the transitions removed, present_model a visible
// chain drained every frame instead of a hidden one drained every eighth, and
// residency CPU time with an upload per creation instead of GPU timestamps over
// empty surfaces. No baseline recorded before it describes this code.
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

    // A surface the residency suite owns: the ring entries carry content, so
    // every creation copies the whole level into the allocation instead of
    // handing back whatever the driver last left there; the draw target is a
    // bare render target. Both report the HRESULT, because a create that runs
    // out of memory is a budget skip and not a defect.
    bool createResidencySurface(ID3D11Device* device, UINT size, const void* content, UINT bindFlags,
                                Target& target, HRESULT& hr, std::string& error) {
      target = Target();
      D3D11_TEXTURE2D_DESC desc = {};
      desc.Width = size;
      desc.Height = size;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.BindFlags = bindFlags;
      D3D11_SUBRESOURCE_DATA data = {};
      data.pSysMem = content;
      data.SysMemPitch = size * 4;
      data.SysMemSlicePitch = size * 4 * size;
      hr = device->CreateTexture2D(&desc, content ? &data : nullptr, target.texture.ReleaseAndGetAddressOf());
      if (FAILED(hr)) {
        error = formatString("CreateTexture2D(%ux%u) failed: %s", size, size, formatHResult(hr).c_str());
        return false;
      }
      if ((bindFlags & D3D11_BIND_RENDER_TARGET) != 0) {
        hr = device->CreateRenderTargetView(target.texture.Get(), nullptr, target.rtv.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
          error = "CreateRenderTargetView failed: " + formatHResult(hr);
          return false;
        }
      }
      if ((bindFlags & D3D11_BIND_SHADER_RESOURCE) != 0) {
        hr = device->CreateShaderResourceView(target.texture.Get(), nullptr, target.srv.ReleaseAndGetAddressOf());
        if (FAILED(hr)) {
          error = "CreateShaderResourceView failed: " + formatHResult(hr);
          return false;
        }
      }
      target.width = size;
      target.height = size;
      target.format = desc.Format;
      target.bindFlags = bindFlags;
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

    // The adapter's dedicated memory: the total, not this process's share of it.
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

    // The budget the driver grants this process, which is what a creation has to
    // exceed to force another surface out; the adapter's total is shared with
    // the compositor and every other process, so it is the wrong number to size
    // against and only a fallback when the budget cannot be queried.
    bool adapterVideoMemoryBudget(ID3D11Device* device, unsigned long long& budget) {
      budget = 0;
      ComPtr<IDXGIDevice> dxgiDevice;
      ComPtr<IDXGIAdapter> adapter;
      ComPtr<IDXGIAdapter3> adapter3;
      if (FAILED(device->QueryInterface(IID_PPV_ARGS(dxgiDevice.ReleaseAndGetAddressOf())))
       || FAILED(dxgiDevice->GetAdapter(adapter.ReleaseAndGetAddressOf()))
       || FAILED(adapter->QueryInterface(IID_PPV_ARGS(adapter3.ReleaseAndGetAddressOf()))))
        return false;
      DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
      if (FAILED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        return false;
      budget = static_cast<unsigned long long>(info.Budget);
      return true;
    }

    // The value of an environment variable the runner set, or an empty string.
    std::string environmentString(const char* name) {
      char value[512] = {};
      const DWORD length = GetEnvironmentVariableA(name, value, sizeof(value));
      return length > 0 && length < sizeof(value) ? std::string(value) : std::string();
    }

    // A series whose median is not a positive duration measured nothing, and a
    // metric recorded from it would read as a fast one.
    bool requirePositiveSeries(const std::vector<double>& samples, const char* what, std::string& error) {
      if (summarize(samples).median > 0.0)
        return true;
      error = formatString("%s measured no positive duration, so there is no sample to record", what);
      return false;
    }

    // The two ways the residency ring fails for reasons outside DXUP: the device
    // cannot hold it, or the device went away while it was measured. Both are
    // skips that name the budget, because by then the run has spent GiB and
    // seconds on it, and its numbers are the only ones this hardware will give.
    bool residencyBudgetFailed(HRESULT hr, unsigned long long ringBytes, unsigned long long budget,
                               unsigned long long dedicated, const std::string& createError, std::string& error) {
      if (hr == E_OUTOFMEMORY || hr == DXGI_ERROR_DEVICE_REMOVED) {
        error = formatString(
          "SKIP: the residency ring of %llu MiB could not be held or kept on this device (driver budget "
          "%llu MiB, adapter %llu MiB dedicated) - %s",
          ringBytes >> 20, budget >> 20, dedicated >> 20, createError.c_str());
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
  // A batch is a few microseconds: four state calls and a draw for a round trip,
  // so the floor this metric records against is 0.1 us and the tolerance, not
  // the floor, is what gates a change.
  //
  // The transitions are measured against the same loop without them, and both
  // halves are timed inside one block, eight batches each, so a difference is
  // taken across one block of drift instead of across two series minutes apart.
  // The draw submission a front end costs is what cpu.draw_batch measures and
  // cancels out here. One one-at-a-time batch is two transitions of one surface;
  // one grouped batch moves 32 surfaces out of render-target state in a single
  // call and back in four eight-wide calls, 64 transitions, the return trip
  // included because the surfaces have to be render targets again for the next
  // batch to have anything to transition.
  //
  // The two halves differ only in the transitions, so a difference that is not
  // positive means the layer folded the round trip into the draw: that is a
  // measurement of zero, recorded as zero, not a broken run.
  //
  // No subresource is ever bound in two roles at once: the read slots are
  // cleared before a surface becomes a render target, and the render targets are
  // replaced before a surface is read, so no implicit copy lands inside a batch.
  bool vendorBarrierCost(Context& context, std::string& error) {
    static constexpr unsigned kBlocks = 128;
    static constexpr unsigned kRoundsPerBlock = 8;
    static constexpr unsigned kGroupedSurfaces = 32;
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

    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    const double msPerTick = 1000.0 / double(frequency.QuadPart);

    // One timed block: eight round trips, then the same eight draws without
    // them, each half divided down to one batch.
    std::vector<double> batches;
    std::vector<double> withTimes;
    std::vector<double> withoutTimes;
    // The harness owns the warm-up, the block length and the drain; the pair
    // inside the block is what gets recorded, so its own figure is not used.
    context.cpuMsPerIteration(kBlocks, context.options().samples, [&](unsigned) {
      LARGE_INTEGER start = {}, middle = {}, end = {};
      QueryPerformanceCounter(&start);
      for (unsigned round = 0; round < kRoundsPerBlock; round++) {
        immediate->PSSetShaderResources(0, 1, &noView);
        immediate->OMSetRenderTargets(1, &roundTripRtv, nullptr);
        immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
        immediate->PSSetShaderResources(0, 1, &roundTripSrv);
        immediate->Draw(3, 0);
      }
      QueryPerformanceCounter(&middle);
      for (unsigned round = 0; round < kRoundsPerBlock; round++)
        immediate->Draw(3, 0);
      QueryPerformanceCounter(&end);
      const double with = double(middle.QuadPart - start.QuadPart) * msPerTick / double(kRoundsPerBlock);
      const double without = double(end.QuadPart - middle.QuadPart) * msPerTick / double(kRoundsPerBlock);
      withTimes.push_back(with);
      withoutTimes.push_back(without);
      batches.push_back(with - without);
    });

    // Only the block WITH the transitions has to be measurable. The block
    // without them is eight draws of a 64x64 target with nothing else, which on
    // a fast front end lands under the timer's resolution: a zero there is not a
    // broken measurement, it is the draw cost being too small to see, and the
    // difference then equals the whole block - an upper bound that is recorded
    // with a note rather than treated as an error.
    if (!requirePositiveSeries(withTimes, "the block with the transitions", error))
      return false;
    const bool withoutMeasurable = summarize(withoutTimes).median > 0.0;

    // The grouped workload, interleaved the same way against the same draws.
    std::array<ID3D11ShaderResourceView*, kGroupedSurfaces> poolViews = {};
    std::array<ID3D11ShaderResourceView*, kGroupedSurfaces> clearedViews = {};
    for (unsigned i = 0; i < kGroupedSurfaces; i++)
      poolViews[i] = pool[i].srv.Get();
    std::array<ID3D11RenderTargetView*, kTargetsPerCall> targets = {};

    std::vector<double> groupedBatches;
    std::vector<double> groupedTimes;
    context.cpuMsPerIteration(kBlocks, context.options().samples, [&](unsigned) {
      LARGE_INTEGER start = {}, middle = {}, end = {};
      QueryPerformanceCounter(&start);
      for (unsigned round = 0; round < kRoundsPerBlock; round++) {
        // The read slots are cleared before the pool becomes render targets
        // again, so no surface is ever bound in two roles; the round ends on the
        // draw, which leaves the state the draw-only block below runs in.
        immediate->PSSetShaderResources(0, kGroupedSurfaces, clearedViews.data());
        for (unsigned base = 0; base < kGroupedSurfaces; base += kTargetsPerCall) {
          for (unsigned i = 0; i < kTargetsPerCall; i++)
            targets[i] = pool[base + i].rtv.Get();
          immediate->OMSetRenderTargets(kTargetsPerCall, targets.data(), nullptr);
        }
        immediate->OMSetRenderTargets(1, &sinkRtv, nullptr);
        immediate->PSSetShaderResources(0, kGroupedSurfaces, poolViews.data());
        immediate->Draw(3, 0);
      }
      QueryPerformanceCounter(&middle);
      for (unsigned round = 0; round < kRoundsPerBlock; round++)
        immediate->Draw(3, 0);
      QueryPerformanceCounter(&end);
      const double with = double(middle.QuadPart - start.QuadPart) * msPerTick / double(kRoundsPerBlock);
      const double without = double(end.QuadPart - middle.QuadPart) * msPerTick / double(kRoundsPerBlock);
      groupedTimes.push_back(with);
      groupedBatches.push_back(with - without);
    });

    if (!requirePositiveSeries(groupedTimes, "the grouped batch block", error))
      return false;

    // A difference below zero is noise around a round trip the layer folded
    // away; it is recorded as zero rather than as a negative duration, and the
    // count says how much of the series landed there.
    unsigned clamped = 0;
    for (double& batch : batches) {
      if (!(batch > 0.0)) {
        batch = 0.0;
        clamped++;
      }
    }
    unsigned groupedClamped = 0;
    for (double& batch : groupedBatches) {
      if (!(batch > 0.0)) {
        batch = 0.0;
        groupedClamped++;
      }
    }

    const double medianWith = summarize(withTimes).median;
    const double medianWithout = summarize(withoutTimes).median;
    const double oneBatch = summarize(batches).median;
    const double groupedBatch = summarize(groupedBatches).median;

    Recorder& recorder = context.recorder();
    record(recorder, "vendor", "vendor.barrier_cost.ms_per_batch", "ms", batches,
      MetricPolicy{ true, 8.0, 0.0001 });
    recorder.noteNumber("vendor.barrier_cost.ms_median_with_transitions", medianWith);
    recorder.noteNumber("vendor.barrier_cost.ms_median_without_transitions", medianWithout);
    if (!withoutMeasurable)
      recorder.note("vendor.barrier_cost.baseline_below_resolution",
        "the block without the transitions measured below the timer's resolution, so the recorded "
        "difference equals the whole block and is an upper bound that includes draw submission");
    recorder.noteNumber("vendor.barrier_cost.ms_per_batch_32", groupedBatch);
    recorder.noteNumber("vendor.barrier_cost.clamped_samples", double(clamped));
    recorder.noteNumber("vendor.barrier_cost.clamped_grouped_samples", double(groupedClamped));
    if (!(oneBatch > 0.0)) {
      recorder.note("vendor.barrier_cost.folded",
        "the round trip cost nothing measurable on this driver: the block with the transitions and the block "
        "without them took the same time, so this batch is recorded as zero");
    }
    recorder.note("vendor.barrier_cost.batch_def", formatString(
      "one batch is one submission of pending transitions: %u transitions of one surface in five calls including "
      "the draw, against %u transitions of %u surfaces in eight calls including the draw for the grouped figure. "
      "Both are timed in the same block as the same draws without transitions, subtracted per block, and the "
      "metric is the one-at-a-time batch",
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

    if (!requirePositiveSeries(grown, "the one-at-a-time table build", error)
     || !requirePositiveSeries(batched, "the single-call table build", error))
      return false;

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
  // it. This is the one frame-time series in the file, so its policy gates the
  // 1% low as well as the median. A present the desktop ignored is not a cheap
  // frame: a series with more than a fifth of its frames occluded blends real
  // presents with short-circuits and skips, and a failed present fails the run.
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

    const size_t timedFrames = series.ms.size();
    recorder.noteNumber("vendor.present_model.frames", double(frames));
    recorder.noteNumber("vendor.present_model.occluded_presents", double(series.occluded));
    recorder.noteNumber("vendor.present_model.failed_presents", double(series.presentFailures));
    if (series.presentFailures != 0) {
      error = formatString("Present failed on %u of %zu frames, the first with %s", series.presentFailures,
        timedFrames, formatHResult(series.firstFailure).c_str());
      return false;
    }
    if (!series.anyTimed()) {
      error = "the frame series produced no samples";
      return false;
    }
    // A series that lost more than a fifth of its frames to occlusion is mostly
    // presents that never happened; what survives is not this chain's cost.
    const size_t surviving = timedFrames - series.occluded;
    if (series.occluded > timedFrames / 5) {
      error = formatString(
        "SKIP: the desktop occluded %u of %zu timed frames, %zu survived and a series needs more than four fifths "
        "to describe the present path", series.occluded, timedFrames, surviving);
      return false;
    }
    if (!requirePositiveSeries(series.ms, "the present series", error))
      return false;

    record(recorder, "vendor", "vendor.present_model.ms_per_present", "ms", series.ms,
      MetricPolicy{ true, 10.0, 0.02, true });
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
  // configured. What the runner declared and the d3d11.dll the process loaded
  // are therefore recorded beside it, and the note says which of the two
  // unknowns a missing value leaves.
  bool vendorSpoof(Context& context, std::string& error) {
    Recorder& recorder = context.recorder();
    const AdapterInfo& info = recorder.info();
    const std::string declared = environmentString("DXUP_BENCH_SPOOF");

    std::string d3d11Path;
    HMODULE d3d11 = GetModuleHandleA("d3d11.dll");
    if (d3d11) {
      char path[MAX_PATH] = {};
      const DWORD length = GetModuleFileNameA(d3d11, path, sizeof(path));
      if (length > 0 && length < sizeof(path))
        d3d11Path = path;
    }

    recorder.note("vendor.spoof.configured_vendor", declared.empty()
      ? "no declaration: DXUP_BENCH_SPOOF is unset, which says this process was not told what the runner "
        "configured - not that nothing was configured"
      : "declared by the runner: " + declared);
    recorder.note("vendor.spoof.d3d11_module", d3d11Path.empty() ? std::string("unknown") : d3d11Path);
    recorder.note("vendor.spoof.adapter", info.adapter);
    recorder.note("vendor.spoof.vendor", info.vendor);
    recorder.note("vendor.spoof.vendor_id", formatString("0x%04X", info.vendorId));
    recorder.note("vendor.spoof.device_id", formatString("0x%04X", info.deviceId));
    recorder.note("vendor.spoof.driver", info.driver);
    recorder.note("vendor.spoof.implementation", info.implementation);
    recorder.note("vendor.spoof.feature_level", featureLevelName(context.device()->GetFeatureLevel()));
    recorder.note("vendor.spoof.identity_note",
      "adapter, vendor and ids above are what the device reported, which is the spoofed identity when the runner "
      "declared one; compare a run with a declaration only against a run of the same configured_vendor and module, "
      "and a run without one has an identity no note here can vouch for");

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
    if (!requirePositiveSeries(samples, "the spoof draw loop", error))
      return false;
    record(recorder, "vendor", "vendor.spoof.ms_per_draw", "ms", samples, MetricPolicy{ true, 3.0, 0.0002 });
    recorder.noteNumber("vendor.spoof.app_cycles_per_draw", cycles);
    return true;
  }

  // ---------------------------------------------------------------------------
  // vendor.residency
  //
  // A texture set under memory pressure: every iteration releases one surface
  // and creates another with its content, so the driver has to place 64 MB and
  // copy it on the calling thread, and when the ring is larger than the budget
  // it was given it also has to page another surface out.
  //
  // The ring is sized against the budget the driver grants this process, not the
  // adapter's total, which the compositor and every other allocation share: one
  // tenth past the budget, so a creation cannot be served from what is left
  // beside the ring. The share that resulted is recorded rather than assumed,
  // because a driver that flexes its budget upward leaves the ring inside it and
  // the number is then allocation and upload without a forced page. The ring is
  // never smaller than 24 surfaces, and a device the ring does not fit on skips
  // with the budget in the message.
  //
  // CPU time is the measurement, because the placement and the copy are driver
  // calls on the calling thread. The harness reads its clock before it drains
  // the GPU, so page-in and copy completion that happen on the GPU sit outside
  // every sample: what is recorded is CPU submission, with only the queue-depth
  // blocking the upload causes folded in.
  bool vendorResidency(Context& context, std::string& error) {
    static constexpr UINT kSurfaceSize = 4096;   // 4096 x 4096 RGBA8 = 64 MB
    static constexpr UINT kSurfaceBytes = kSurfaceSize * kSurfaceSize * 4;
    static constexpr UINT kDrawSize = 64;
    static constexpr unsigned kEvictionsPerSample = 16;
    static constexpr unsigned kMinimumRing = 24;
    static constexpr unsigned kMaximumRing = 512;

    if (context.isWarp()) {
      error = "SKIP: a software adapter keeps the ring in system memory, so an eviction there copies through the "
        "CPU and this suite would report a memcpy as a driver cost";
      return false;
    }

    ID3D11Device* device = context.device();
    const unsigned long long dedicated = adapterDedicatedMemory(device);
    unsigned long long budget = 0;
    const bool budgetKnown = adapterVideoMemoryBudget(device, budget) && budget > 0;
    const unsigned long long target = budgetKnown ? (budget / 10ull) * 11ull
      : (dedicated > 0 ? (dedicated / 4ull) * 3ull : (1536ull << 20));
    unsigned long long count = (target + kSurfaceBytes - 1) / kSurfaceBytes;
    if (count < kMinimumRing)
      count = kMinimumRing;
    if (count > kMaximumRing)
      count = kMaximumRing;
    const unsigned ringSize = static_cast<unsigned>(count);
    const unsigned long long ringBytes = static_cast<unsigned long long>(ringSize) * kSurfaceBytes;

    // Every surface carries content, so a re-creation uploads it again instead
    // of taking whatever the allocator hands back.
    std::vector<unsigned char> content(kSurfaceBytes, static_cast<unsigned char>(0x3c));
    std::vector<Target> ring(ringSize);
    for (unsigned slot = 0; slot < ringSize; slot++) {
      std::string createError;
      HRESULT hr = S_OK;
      if (!createResidencySurface(device, kSurfaceSize, content.data(), D3D11_BIND_SHADER_RESOURCE, ring[slot],
            hr, createError))
        return residencyBudgetFailed(hr, ringBytes, budget, dedicated, createError, error);
    }

    // The draw target is created after the ring has taken its share, so a device
    // that is out of memory here is the same budget skip, not a defect.
    Target drawTarget;
    {
      std::string createError;
      HRESULT hr = S_OK;
      if (!createResidencySurface(device, kDrawSize, nullptr, D3D11_BIND_RENDER_TARGET, drawTarget, hr, createError))
        return residencyBudgetFailed(hr, ringBytes, budget, dedicated, createError, error);
    }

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
        if (!createResidencySurface(device, kSurfaceSize, content.data(), D3D11_BIND_SHADER_RESOURCE, ring[slot],
              hr, createError)) {
          createFailed = true;
          createFailure = hr;
          return;
        }
        ID3D11ShaderResourceView* view = ring[slot].srv.Get();
        immediate->PSSetShaderResources(0, 1, &view);
        immediate->Draw(3, 0);
      });
    if (createFailed)
      return residencyBudgetFailed(createFailure, ringBytes, budget, dedicated, createError, error);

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
    recorder.noteNumber("vendor.residency.adapter_budget_bytes", double(budgetKnown ? budget : 0ull));
    recorder.noteNumber("vendor.residency.ring_share_of_budget",
      budgetKnown ? double(ringBytes) / double(budget) : 0.0);
    recorder.noteNumber("vendor.residency.ring_share_of_adapter",
      dedicated > 0 ? double(ringBytes) / double(dedicated) : 0.0);
    recorder.noteNumber("vendor.residency.rejected_samples", double(rejected));
    recorder.note("vendor.residency.ring_def",
      "the ring is one tenth past the driver's budget for this process, or three quarters of the adapter's "
      "dedicated memory when no budget is reported, and never fewer than 24 surfaces. The shares above are what "
      "actually resulted: a share at or under 1 means the ring fits the budget, so the number is allocation and "
      "upload without a surface having been forced out");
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
    suites.push_back(Suite{ "vendor", "vendor.residency", "texture eviction and re-upload under the budget",
      &vendorResidency });
  }

} // namespace bench
