// Motion vectors of moving objects for the injected upscaler. The camera
// pass (d3d12_backend_upscale.cpp, kMotionShader) knows only the camera's
// motion; objects that move on their own, animated characters, the weapon
// in front of the camera move differently. While the scene is drawn, its
// draws are recorded (captureDraw); at the upscaler each draw found again
// from the frame before is drawn once more into the motion texture, with a
// copy of its vertex shader that also computes last frame's position from
// last frame's constants (dxbc::buildMotionVertexShader). Where the drawn
// geometry is what the scene shows (its depth matches the scene's), the
// motion is the difference of the two positions; elsewhere the camera
// motion stays.
//
// Last frame's constants must still be in memory: constant buffers are
// renamed for every update (a new slice), and while motion vectors are made
// the slices a buffer gives up are held two frames (retireSlice). Buffers
// written in place (GPU copies) lose last frame's contents: their draws are
// left to the camera motion.

#include "d3d12_backend_context.h"
#include "../util/util_paths.h"

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <d3dcompiler.h>
#include <intrin.h>
#endif

namespace dxup::d3d12 {

#ifdef _WIN32

  namespace {

    // Last frame's position (from the motion vertex shader) minus this
    // frame's (the pixel), in render pixels: the record's viewport (with the
    // frame's jitter) maps both, so the jitter falls out. Fragments whose
    // depth is not the scene's (hidden, or where an alpha test cut a hole)
    // are left to what is there.
    const char kMotionReplayShader[] = R"(
Texture2D<float> sceneDepth : register(t0);
cbuffer Replay : register(b0) { float4 viewport; float absTolerance; float relTolerance; float slopeTolerance; float pad; };
struct In { float4 pos : SV_Position; float4 prev : DXUP_PREVPOS; };
float2 main(In i) : SV_Target {
  const float depth = sceneDepth.Load(int3(i.pos.xy, 0));
  // (A multisampled scene's depth is its sample 0, off the pixel's centre.)
  const float slope = slopeTolerance * (abs(ddx(i.pos.z)) + abs(ddy(i.pos.z)));
  if (abs(i.pos.z - depth) > absTolerance + relTolerance * abs(depth) + slope || !(i.prev.w > 1e-7f))
    discard;
  const float2 ndc = i.prev.xy / i.prev.w;
  return viewport.xy + float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f) * viewport.zw - i.pos.xy;
}
)";

    constexpr uint32_t kRootReplayConstants = kMaxConstantBuffers;
    constexpr uint32_t kRootDepthTable = kMaxConstantBuffers + 1;
    constexpr uint32_t kRootSrvTable = kMaxConstantBuffers + 2;
    constexpr size_t kMaxMotionDraws = kSmallAddressSpace ? 8192 : 32768;
    // Slices held for last frame's constants, at most.
    constexpr uint64_t kMaxMotionHeldBytes = kSmallAddressSpace ? (64ull << 20) : (512ull << 20);

    // Diagnostics: DXUP_MOTION_DEBUG, or dxup_motion_debug.txt next to the
    // DLL (games started again through a launcher lose the environment).
    bool motionDebug() {
      static const bool debug = std::getenv("DXUP_MOTION_DEBUG") != nullptr || dxupSiblingExists("dxup_motion_debug.txt");
      return debug;
    }

    // Why draws were not captured since the last report (worker thread).
    struct RejectCount { const char* why; uint32_t count; };
    RejectCount g_rejects[16] = {};
    uint32_t g_captured = 0, g_captureOn = 0, g_captureOff = 0, g_rotations = 0, g_restarts = 0;

    inline uint32_t lowestSetBit(uint32_t bits) {
      unsigned long index = 0;
      _BitScanForward(&index, bits);
      return uint32_t(index);
    }

    inline uint64_t mix(uint64_t h, uint64_t v) {
      h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
      return h * 0x100000001b3ull;
    }

  }

  void D3D12BackendContext::setDrawCapture(bool on, uint64_t frame) {
    ContextLock ctxLock(*this);
    if (on)
      g_captureOn++;
    else
      g_captureOff++;
    if (on && frame != m_motionFrame) {
      g_rotations++;
      if (!(m_motionFrame != UINT64_MAX && frame == m_motionFrame + 1))
        g_restarts++;
      // A new frame: this frame's draws become last frame's (if they are of
      // the frame just before), and what was given up two frames ago goes.
      const bool next = m_motionFrame != UINT64_MAX && frame == m_motionFrame + 1;
      std::swap(m_motionDraws[0], m_motionDraws[1]);
      std::swap(m_motionSrvHeaps[0], m_motionSrvHeaps[1]);
      m_motionSrvUsed[1] = m_motionSrvUsed[0];
      m_motionSrvUsed[0] = 0;
      m_motionDraws[0].clear();
      if (!next)
        m_motionDraws[1].clear();
      m_pendingSlices.insert(m_pendingSlices.end(), m_motionHeld[1].begin(), m_motionHeld[1].end());
      m_motionHeld[1].swap(m_motionHeld[0]);
      m_motionHeld[0].clear();
      for (auto& upload : m_motionHeldUploads[1])
        m_pendingUploads.push_back(std::move(upload));
      m_motionHeldUploads[1].swap(m_motionHeldUploads[0]);
      m_motionHeldUploads[0].clear();
      m_motionHeldLists[1].swap(m_motionHeldLists[0]);
      m_motionHeldLists[0].clear();
      m_deferredInjectHeld = false;
      m_motionHeldBytes[1] = m_motionHeldBytes[0];
      m_motionHeldBytes[0] = 0;
      m_motionFrame = frame;
    }
    if (on) {
      m_motionHold = true;
      m_motionCaptured = true;
    }
    m_drawCapture = on;
  }

  void D3D12BackendContext::noteMotionFramePresented() {
    ContextLock ctxLock(*this);
    if (!m_motionHold)
      return;
    if (m_motionCaptured) {
      m_motionCaptured = false;
      m_motionIdleFrames = 0;
      return;
    }
    if (++m_motionIdleFrames >= 3)
      releaseMotionHold();
  }

  void D3D12BackendContext::releaseMotionHold() {
    for (auto& held : m_motionHeld) {
      m_pendingSlices.insert(m_pendingSlices.end(), held.begin(), held.end());
      held.clear();
    }
    for (auto& held : m_motionHeldUploads) {
      for (auto& upload : held)
        m_pendingUploads.push_back(std::move(upload));
      held.clear();
    }
    m_motionHeldLists[0].clear();
    m_motionHeldLists[1].clear();
    m_deferredInjectHeld = false;
    m_motionHeldBytes[0] = m_motionHeldBytes[1] = 0;
    m_motionDraws[0].clear();
    m_motionDraws[1].clear();
    m_motionSrvUsed[0] = m_motionSrvUsed[1] = 0;
    m_motionHold = false;
    m_motionFrame = UINT64_MAX;
    m_motionIdleFrames = 0;
  }

  void D3D12BackendContext::beginDeferredInject(std::shared_ptr<DeferredInjectTable> table) {
    ContextLock ctxLock(*this);
    m_deferredInject = std::move(table);
    m_deferredInjectHeld = false;
  }

  void D3D12BackendContext::deferredInjectMarker(uint64_t serial, uint32_t index) {
    ContextLock ctxLock(*this);
    // Another list's markers (one nested in this list) are not this table's.
    const DeferredInjectTable* table = m_deferredInject.get();
    if (!table || table->serial != serial || index >= table->decisions.size())
      return;
    const DeferredInjectDecision& decision = table->decisions[index];
    for (const auto& fn : decision.before)
      fn(this);
    if (decision.jittered)
      setViewportShift(decision.jitter[0], decision.jitter[1]);
    else
      setViewportShift(0.0f, 0.0f);
    if (decision.capture) {
      setDrawCapture(true, decision.frame);
      // The list's own buffers (its constants) stay until the draws were
      // drawn again.
      if (!m_deferredInjectHeld && table->list) {
        m_motionHeldLists[0].push_back(table->list);
        m_deferredInjectHeld = true;
      }
    } else if (m_drawCapture) {
      m_drawCapture = false;
    }
  }

  void D3D12BackendContext::endDeferredInject(bool capture, uint64_t frame) {
    ContextLock ctxLock(*this);
    m_deferredInject.reset();
    setViewportShift(0.0f, 0.0f);
    if (capture)
      setDrawCapture(true, frame);
    else
      m_drawCapture = false;
  }

  void D3D12BackendContext::setViewportShift(float x, float y) {
    if (x == m_viewportShift[0] && y == m_viewportShift[1])
      return;
    const float dx = x - m_viewportShift[0];
    const float dy = y - m_viewportShift[1];
    m_viewportShift[0] = x;
    m_viewportShift[1] = y;
    for (uint32_t i = 0; i < m_trackedViewportCount; i++) {
      m_trackedViewports[i].TopLeftX += dx;
      m_trackedViewports[i].TopLeftY += dy;
    }
    if (m_trackedViewportCount)
      m_cmdList->RSSetViewports(m_trackedViewportCount, m_trackedViewports);
  }

  bool D3D12BackendContext::holdForMotion(Rc<IBackendBuffer>& buffer) {
    if (!m_motionHold || !buffer)
      return false;
    m_motionHeldBytes[0] += buffer->getDesc().size;
    m_motionHeldUploads[0].push_back(std::move(buffer));
    checkMotionHold();
    return true;
  }

  void D3D12BackendContext::retireSlice(const D3D12UploadSuballocator::Slice& slice) {
    if (!m_motionHold) {
      m_pendingSlices.push_back(slice);
      return;
    }
    m_motionHeld[0].push_back(slice);
    m_motionHeldBytes[0] += m_device->getUploadSuballocator().sliceSize(slice.sizeClass);
    checkMotionHold();
  }

  void D3D12BackendContext::checkMotionHold() {
    // Too much held (a game that renames more than expected): nothing is
    // drawn again until it starts anew.
    if (m_motionHeldBytes[0] + m_motionHeldBytes[1] > kMaxMotionHeldBytes) {
      static bool warned = false;
      if (!warned)
        logMessage(LogLevel::Warn, "upscaler motion: more than %llu MB held for last frame's constants, objects' motion off for a frame",
          static_cast<unsigned long long>(kMaxMotionHeldBytes >> 20));
      warned = true;
      releaseMotionHold();
    }
  }

  void D3D12BackendContext::captureDraw(bool indexed, uint32_t count, uint32_t instances, uint32_t first,
                                        int32_t baseVertex, uint32_t firstInstance) {
    const bool debug = motionDebug();
    static int debugged = 0;
    auto reject = [&](const char* why) {
      if (debug) {
        for (auto& entry : g_rejects) {
          if (!entry.why || entry.why == why) {
            entry.why = why;
            entry.count++;
            break;
          }
        }
      }
      if (debug && debugged < 40) {
        debugged++;
        logMessage(LogLevel::Warn, "upscaler motion debug: draw not captured (%s), count %u", why, count);
      }
    };
    // Draws that leave the scene's depth as it is cannot be told apart
    // from what they cover.
    if (!m_pipelineDepthWrites || !m_boundGfxPipeline || m_isComputePipeline || !count || !instances)
      return reject(!count ? "indirect or empty" : !m_pipelineDepthWrites ? "no depth writes" : "no pipeline");
    const auto& source = m_boundGfxPipeline->motionSource();
    auto& draws = m_motionDraws[0];
    if (!source || !source->replayable || draws.size() >= kMaxMotionDraws || m_trackedViewportCount == 0
     || (indexed && !m_trackedIBBound))
      return reject(!source ? "no source" : !source->replayable ? "not replayable" : "other");
    MotionDraw draw;
    uint64_t key = source->stateHash;
    // Vertex buffers by address, CPU-written ones by buffer: their vertices
    // move (or are written anew) every frame, and last frame's are drawn too.
    for (uint32_t bits = source->vertexSlots; bits; bits &= bits - 1) {
      const uint32_t slot = lowestSetBit(bits);
      if (draw.vbCount == kMotionVertexBuffers)
        return reject("too many vertex buffers");
      const D3D12_VERTEX_BUFFER_VIEW view = m_trackedVBs[slot].bound ? m_trackedVBs[slot].view : D3D12_VERTEX_BUFFER_VIEW{};
      const D3D12BackendBuffer* buffer = m_trackedVBs[slot].bound ? m_vbBuffers[slot] : nullptr;
      const bool dynamic = buffer && buffer->getDesc().usage == ResourceUsage::Dynamic;
      draw.vbSlots[draw.vbCount] = uint8_t(slot);
      draw.vbs[draw.vbCount++] = view;
      key = mix(key, dynamic ? (buffer->replayId() << 1) | 1 : view.BufferLocation);
      key = mix(key, (uint64_t(view.StrideInBytes) << 32) | slot);
    }
    draw.indexed = indexed;
    if (indexed) {
      draw.ib = m_trackedIB;
      const bool dynamic = m_ibBuffer && m_ibBuffer->getDesc().usage == ResourceUsage::Dynamic;
      key = mix(key, (dynamic ? (m_ibBuffer->replayId() << 1) | 1 : draw.ib.BufferLocation) ^ uint64_t(draw.ib.Format));
    }
    draw.topology = m_trackedTopology;
    draw.viewport = m_trackedViewports[0];
    draw.scissor = m_trackedScissorCount ? m_trackedScissors[0]
      : D3D12_RECT{ 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
    draw.count = count;
    draw.instances = instances;
    draw.first = first;
    draw.firstInstance = firstInstance;
    draw.baseVertex = baseVertex;
    key = mix(key, (uint64_t(count) << 32) | instances);
    key = mix(key, (uint64_t(first) << 32) | uint32_t(baseVertex));
    key = mix(key, (uint64_t(firstInstance) << 32) | uint32_t(draw.topology));
    key = mix(key, (uint64_t(uint32_t(draw.viewport.Width)) << 32) | uint32_t(draw.viewport.Height));
    // Constant buffers by buffer, not by place: buffers renamed every frame
    // are the same buffer, rings of constants too.
    constexpr uint32_t vs = static_cast<uint32_t>(ShaderStage::Vertex);
    const ShaderResourceLimits* limits = activeResourceLimits(vs);
    const uint32_t icbSlot = limits && limits->icbAddress ? limits->icbSlot : UINT32_MAX;
    for (uint32_t bits = source->constantSlots & ((1u << kMaxConstantBuffers) - 1); bits; bits &= bits - 1) {
      const uint32_t slot = lowestSetBit(bits);
      if (slot == icbSlot) {
        draw.cb[slot] = limits->icbAddress;
        continue;
      }
      const CbvSlot& binding = m_cbvBindings[vs][slot];
      draw.cb[slot] = binding.bound ? binding.gpuAddress : 0;
      draw.cbWrites[slot] = binding.buffer ? binding.buffer->inPlaceWrites : 0;
      key = mix(key, (binding.buffer ? binding.buffer->replayId() : 0) * 16 + slot);
    }
    // Buffer views (bones of skinned meshes): their descriptors copied as
    // they are now, the buffers' identity in the key.
    if (source->srvSlots) {
      uint32_t count = 0;
      for (uint32_t slot = 0; slot < 16; slot++) {
        if (source->srvSlots & (1u << slot))
          count = slot + 1;
      }
      auto* device = m_device->getDevice();
      if (!m_motionSrvHeaps[0]) {
        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = kMotionSrvDescriptors;
        for (auto& heap : m_motionSrvHeaps) {
          if (!heap && FAILED(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap))))
            return;
        }
      }
      if (m_motionSrvUsed[0] + count > kMotionSrvDescriptors)
        return;
      D3D12_CPU_DESCRIPTOR_HANDLE first = m_motionSrvHeaps[0]->GetCPUDescriptorHandleForHeapStart();
      first.ptr += SIZE_T(m_motionSrvUsed[0]) * m_cbvSrvUavDescSize;
      uint32_t writes = 0;
      for (uint32_t bits = source->srvSlots; bits; bits &= bits - 1) {
        const uint32_t slot = lowestSetBit(bits);
        const DescriptorSlot& binding = m_srvBindings[vs][slot];
        D3D12BackendBufferView* view = m_srvBufferViews[vs][slot];
        if (!binding.bound || !binding.handle.ptr || !view || !view->getBuffer())
          return reject("texture or unbound resource");   // not drawn again
        auto* buffer = static_cast<D3D12BackendBuffer*>(view->getBuffer());
        D3D12_CPU_DESCRIPTOR_HANDLE copy = first;
        copy.ptr += SIZE_T(slot) * m_cbvSrvUavDescSize;
        device->CopyDescriptorsSimple(1, copy, binding.handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        // The view, not the buffer: a WRITE_DISCARD of a buffer with views
        // gives it a new buffer, the view stays.
        key = mix(key, view->replayId() * 64 + 32 + slot);
        writes = writes * 31 + buffer->inPlaceWrites + 1;
      }
      draw.srvFirst = m_motionSrvUsed[0];
      draw.srvCount = count;
      draw.srvWrites = writes;
      m_motionSrvUsed[0] += count;
    }
    draw.key = key;
    draw.source = source;
    draws.push_back(std::move(draw));
    g_captured++;
  }

  const D3D12BackendContext::MotionVs* D3D12BackendContext::motionVertexShader(const MotionSource& source) {
    auto& entry = m_motionVertexShaders[source.vs.get()];
    if (entry)
      return entry.get();
    entry = std::make_unique<MotionVs>();
    entry->source = source.vs;
    MotionVs& vs = *entry;
    if (!dxbc::buildMotionVertexShader(source.vs->data(), source.vs->size(), vs.shader) || vs.shader.usesResources
     || vs.shader.srvSlots != source.srvSlots)
      return entry.get();
    // The pixel shader with its inputs where this vertex shader writes the
    // position and last frame's position.
    uint32_t map[32];
    for (uint32_t i = 0; i < 32; i++)
      map[i] = i;
    map[0] = vs.shader.positionRegister;
    map[1] = vs.shader.previousRegister;
    std::vector<uint8_t> ps;
    if (!m_motionPixelShader || !dxbc::remapPixelInputs(m_motionPixelShader->GetBufferPointer(),
          m_motionPixelShader->GetBufferSize(), map, ps))
      return entry.get();
    vs.code = std::make_shared<const std::vector<uint8_t>>(std::move(vs.shader.code));
    vs.shader.code.clear();
    vs.ps = std::make_shared<const std::vector<uint8_t>>(std::move(ps));
    vs.ok = true;
    return entry.get();
  }

  D3D12BackendContext::MotionPso* D3D12BackendContext::motionPipeline(const MotionSource& source, const MotionVs& vs) {
    auto& entry = m_motionPipelines[source.stateHash];
    if (entry)
      return entry.get();
    entry = std::make_shared<MotionPso>();
    // Compiled on a compiler thread; the draws are left to the camera
    // motion until then.
    ComPtr<ID3D12Device> device = m_device->getDevice();
    ComPtr<ID3D12RootSignature> root = m_motionRootSignature;
    auto job = [device, root, entry, vsCode = vs.code, psCode = vs.ps,
                elements = source.elements, names = source.names, nullSlot = source.nullVertexSlot,
                previousSlot = std::vector<uint8_t>(source.previousSlot, source.previousSlot + 32),
                fill = source.fill, cull = source.cull, ccw = source.frontCounterClockwise,
                clip = source.depthClip, type = source.topologyType, cut = source.stripCut]() mutable {
      // The names the elements point to live in this copy of the deque.
      size_t n = 0;
      for (auto& element : elements)
        element.SemanticName = names[n++].c_str();
      // Last frame's vertices: each element again as the motion vertex
      // shader's "DXUP_PREVIN" input of its place in the signature, from the
      // slot after the used ones (where the replay binds last frame's buffers).
      dxbc::Signature inputs;
      if (dxbc::readSignature(vsCode->data(), vsCode->size(), false, inputs)) {
        const size_t count = elements.size();
        for (size_t i = 0; i < count; i++) {
          const D3D12_INPUT_ELEMENT_DESC original = elements[i];
          for (size_t k = 0; k < inputs.elements.size(); k++) {
            const auto& input = inputs.elements[k];
            if (input.systemValue != 0 || input.semanticIndex != original.SemanticIndex
             || _stricmp(input.name.c_str(), original.SemanticName) != 0)
              continue;
            D3D12_INPUT_ELEMENT_DESC copy = original;
            copy.SemanticName = "DXUP_PREVIN";
            copy.SemanticIndex = UINT(k);
            copy.InputSlot = original.InputSlot == nullSlot || original.InputSlot >= 32 ? original.InputSlot
              : previousSlot[original.InputSlot];
            elements.push_back(copy);
            break;
          }
        }
      }
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = root.Get();
      desc.VS = { vsCode->data(), vsCode->size() };
      desc.PS = { psCode->data(), psCode->size() };
      desc.InputLayout = { elements.empty() ? nullptr : elements.data(), UINT(elements.size()) };
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN;
      desc.SampleMask = UINT_MAX;
      desc.RasterizerState.FillMode = fill;
      desc.RasterizerState.CullMode = cull;
      desc.RasterizerState.FrontCounterClockwise = ccw;
      desc.RasterizerState.DepthClipEnable = clip;
      desc.PrimitiveTopologyType = type;
      desc.IBStripCutValue = cut;
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
      desc.SampleDesc.Count = 1;
      ComPtr<ID3D12PipelineState> pso;
      const HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
      if (FAILED(hr)) {
        static std::atomic<int> logged{ 0 };
        if (logged.fetch_add(1) < 4)
          logMessage(LogLevel::Warn, "upscaler motion: a replay pipeline failed (0x%08x)", static_cast<unsigned>(hr));
      }
      entry->pso = std::move(pso);
      entry->state.store(SUCCEEDED(hr) ? 1 : 2, std::memory_order_release);
    };
    if (!m_device->compileInBackground(job))
      job();
    return entry.get();
  }

  uint32_t D3D12BackendContext::prepareMotionReplay() {
    m_motionPairs.clear();
    const auto& current = m_motionDraws[0];
    const auto& previous = m_motionDraws[1];
    // DXUP_MOTION_REPLAY=0: camera motion only (diagnostics, A/B tests).
    static const bool disabled = [] {
      const char* value = std::getenv("DXUP_MOTION_REPLAY");
      return value && value[0] == '0';
    }();
    static uint32_t s_calls = 0;
    const bool report = motionDebug() && s_calls++ % 300 == 0;
    if (report) {
      std::string text;
      for (auto& entry : g_rejects) {
        if (entry.why) {
          char line[96];
          std::snprintf(line, sizeof(line), " %s: %u;", entry.why, entry.count);
          text += line;
        }
        entry = {};
      }
      logMessage(LogLevel::Warn, "upscaler motion debug: captured %u, capture on %u off %u, new frames %u (not following %u), "
        "not captured:%s", g_captured, g_captureOn, g_captureOff, g_rotations, g_restarts, text.c_str());
      g_captured = g_captureOn = g_captureOff = g_rotations = g_restarts = 0;
    }
    if (current.empty() || previous.empty() || m_motionFailed || disabled) {
      if (report)
        logMessage(LogLevel::Warn, "upscaler motion debug: %zu draws captured this frame, %zu last frame%s",
          current.size(), previous.size(), m_motionFailed ? " (failed)" : disabled ? " (off)" : "");
      return 0;
    }
    if (!m_motionRootSignature) {
      // b0-b13 for the vertex shader (its slots and last frame's), the
      // replay constants and the scene depth for the pixel shader.
      D3D12_ROOT_PARAMETER params[kMaxConstantBuffers + 3] = {};
      for (uint32_t i = 0; i < kMaxConstantBuffers; i++) {
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[i].Descriptor.ShaderRegister = i;
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
      }
      params[kRootReplayConstants].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
      params[kRootReplayConstants].Constants.Num32BitValues = 8;
      params[kRootReplayConstants].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      D3D12_DESCRIPTOR_RANGE range = {};
      range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      range.NumDescriptors = 1;
      params[kRootDepthTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[kRootDepthTable].DescriptorTable.NumDescriptorRanges = 1;
      params[kRootDepthTable].DescriptorTable.pDescriptorRanges = &range;
      params[kRootDepthTable].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
      // The vertex shader's buffer views: this frame's, then last frame's.
      D3D12_DESCRIPTOR_RANGE srvRange = {};
      srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
      srvRange.NumDescriptors = UINT_MAX;
      params[kRootSrvTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      params[kRootSrvTable].DescriptorTable.NumDescriptorRanges = 1;
      params[kRootSrvTable].DescriptorTable.pDescriptorRanges = &srvRange;
      params[kRootSrvTable].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
      D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
      rootDesc.NumParameters = kMaxConstantBuffers + 3;
      rootDesc.pParameters = params;
      rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
      ComPtr<ID3DBlob> serialized, errors;
      if (FAILED(D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, serialized.ReleaseAndGetAddressOf(),
            errors.ReleaseAndGetAddressOf()))
       || FAILED(m_device->getDevice()->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(&m_motionRootSignature)))
       || FAILED(D3DCompile(kMotionReplayShader, sizeof(kMotionReplayShader) - 1, "dxup_motion_replay", nullptr, nullptr,
            "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, m_motionPixelShader.ReleaseAndGetAddressOf(),
            errors.ReleaseAndGetAddressOf()))) {
        logMessage(LogLevel::Warn, "upscaler motion: the replay pass could not be made, camera motion only");
        m_motionFailed = true;
        m_motionRootSignature.Reset();
        return 0;
      }
    }

    // The same draws in both frames, in the same order: sorted by key (stable,
    // so draws of one key keep their order), paired where both frames have
    // as many of a key.
    for (uint32_t f = 0; f < 2; f++) {
      auto& sorted = m_motionSort[f];
      const auto& draws = m_motionDraws[f];
      sorted.resize(draws.size());
      for (uint32_t i = 0; i < draws.size(); i++)
        sorted[i] = { draws[i].key, i };
      std::stable_sort(sorted.begin(), sorted.end(),
        [](const std::pair<uint64_t, uint32_t>& a, const std::pair<uint64_t, uint32_t>& b) { return a.first < b.first; });
    }
    const auto& now = m_motionSort[0];
    const auto& before = m_motionSort[1];
    size_t i = 0, j = 0;
    while (i < now.size() && j < before.size()) {
      if (now[i].first < before[j].first) {
        i++;
        continue;
      }
      if (before[j].first < now[i].first) {
        j++;
        continue;
      }
      const uint64_t key = now[i].first;
      size_t iEnd = i, jEnd = j;
      while (iEnd < now.size() && now[iEnd].first == key)
        iEnd++;
      while (jEnd < before.size() && before[jEnd].first == key)
        jEnd++;
      if (iEnd - i == jEnd - j) {
        for (size_t k = 0; k < iEnd - i; k++)
          m_motionPairs.emplace_back(now[i + k].second, before[j + k].second);
      }
      i = iEnd;
      j = jEnd;
    }
    // Pairs whose last frame's constants are gone (written in place since)
    // or whose pipelines are not compiled yet are left out.
    size_t kept = 0;
    const size_t paired = m_motionPairs.size();
    uint32_t written = 0, badShader = 0, compiling = 0;
    for (const auto& pair : m_motionPairs) {
      const MotionDraw& c = current[pair.first];
      const MotionDraw& p = previous[pair.second];
      bool valid = c.srvCount == p.srvCount && c.srvWrites == p.srvWrites && c.vbCount == p.vbCount
        && std::equal(c.vbSlots, c.vbSlots + c.vbCount, p.vbSlots);
      for (uint32_t bits = c.source->constantSlots & ((1u << kMaxConstantBuffers) - 1); bits && valid; bits &= bits - 1) {
        const uint32_t slot = lowestSetBit(bits);
        valid = c.cbWrites[slot] == p.cbWrites[slot];
      }
      if (!valid) {
        written++;
        continue;
      }
      const MotionVs* vs = motionVertexShader(*c.source);
      if (!vs || !vs->ok) {
        badShader++;
        continue;
      }
      MotionPso* pso = motionPipeline(*c.source, *vs);
      if (pso->state.load(std::memory_order_acquire) != 1) {
        compiling++;
        continue;
      }
      m_motionPairs[kept++] = pair;
    }
    m_motionPairs.resize(kept);
    if (m_motionCoverage)
      m_motionCoverage->store(current.empty() ? 0u : uint32_t(kept * 1000 / current.size()), std::memory_order_relaxed);
    if (report)
      logMessage(LogLevel::Warn, "upscaler motion debug: %zu draws captured, %zu last frame, %zu paired, %u written in place, "
        "%u shaders not copyable, %u compiling, %zu drawn again", current.size(), previous.size(), paired, written,
        badShader, compiling, kept);
    return uint32_t(kept);
  }

  void D3D12BackendContext::recordMotionReplay(D3D12_GPU_DESCRIPTOR_HANDLE depthSrv, DXGI_FORMAT depthFormat) {
    // How far the drawn depth may be from the scene's: the depth buffer's
    // steps, and float rounding (the copy of the vertex shader may round
    // differently).
    float tolerance[2] = { 3.0e-7f, 2.0e-6f };
    switch (depthFormat) {
      case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_TYPELESS:
        tolerance[0] = 3.1e-5f;
        break;
      case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24G8_TYPELESS:
        tolerance[0] = 2.4e-7f;
        break;
      default:
        break;
    }
    m_cmdList->SetGraphicsRootSignature(m_motionRootSignature.Get());
    m_cmdList->SetGraphicsRootDescriptorTable(kRootDepthTable, depthSrv);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_upscaleMotionRtvHeap->GetCPUDescriptorHandleForHeapStart();
    m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_GPU_VIRTUAL_ADDRESS zero = m_device->getZeroConstantBufferAddress();
    const auto& current = m_motionDraws[0];
    const auto& previous = m_motionDraws[1];
    ID3D12PipelineState* boundPso = nullptr;
    D3D12_PRIMITIVE_TOPOLOGY boundTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D12_VIEWPORT boundViewport = {};
    D3D12_RECT boundScissor = { -1, -1, -1, -1 };
    D3D12_GPU_VIRTUAL_ADDRESS boundCb[kMaxConstantBuffers] = {};
    uint32_t drawn = 0;
    for (const auto& pair : m_motionPairs) {
      const MotionDraw& c = current[pair.first];
      const MotionDraw& p = previous[pair.second];
      const MotionVs* vs = motionVertexShader(*c.source);
      // Buffer views: this frame's copies, last frame's after them (the
      // motion vertex shader reads those at slot + srvOffset).
      if (c.srvCount) {
        if (c.srvCount != vs->shader.srvOffset || !m_motionSrvHeaps[0] || !m_motionSrvHeaps[1]
         || m_cbvSrvUavHeapOffset + 2 * c.srvCount + 256 > m_cbvSrvUavPartitionEndCached)
          continue;   // no room: the camera motion stays
        uint32_t offset = 0;
        const D3D12_CPU_DESCRIPTOR_HANDLE table = allocateShaderVisibleRange(2 * c.srvCount, offset);
        const D3D12_CPU_DESCRIPTOR_HANDLE now = m_motionSrvHeaps[0]->GetCPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE before = m_motionSrvHeaps[1]->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t bits = c.source->srvSlots; bits; bits &= bits - 1) {
          const uint32_t slot = lowestSetBit(bits);
          D3D12_CPU_DESCRIPTOR_HANDLE dst = table, src = now;
          dst.ptr += SIZE_T(slot) * m_cbvSrvUavDescSize;
          src.ptr += SIZE_T(c.srvFirst + slot) * m_cbvSrvUavDescSize;
          m_device->getDevice()->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
          dst.ptr += SIZE_T(c.srvCount) * m_cbvSrvUavDescSize;
          src = before;
          src.ptr += SIZE_T(p.srvFirst + slot) * m_cbvSrvUavDescSize;
          m_device->getDevice()->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = m_shaderVisibleCbvSrvUavHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.ptr += uint64_t(offset) * m_cbvSrvUavDescSize;
        m_cmdList->SetGraphicsRootDescriptorTable(kRootSrvTable, gpu);
      }
      drawn++;
      ID3D12PipelineState* pso = motionPipeline(*c.source, *vs)->pso.Get();
      if (pso != boundPso) {
        m_cmdList->SetPipelineState(pso);
        boundPso = pso;
      }
      if (c.topology != boundTopology) {
        m_cmdList->IASetPrimitiveTopology(c.topology);
        boundTopology = c.topology;
      }
      if (std::memcmp(&c.viewport, &boundViewport, sizeof(boundViewport)) != 0) {
        m_cmdList->RSSetViewports(1, &c.viewport);
        boundViewport = c.viewport;
        const float constants[8] = { c.viewport.TopLeftX, c.viewport.TopLeftY, c.viewport.Width, c.viewport.Height,
                                     tolerance[0], tolerance[1], m_injectDepthMultisampled ? 0.75f : 0.0f, 0.0f };
        m_cmdList->SetGraphicsRoot32BitConstants(kRootReplayConstants, 8, constants, 0);
      }
      if (std::memcmp(&c.scissor, &boundScissor, sizeof(boundScissor)) != 0) {
        m_cmdList->RSSetScissorRects(1, &c.scissor);
        boundScissor = c.scissor;
      }
      for (uint32_t k = 0; k < c.vbCount; k++) {
        m_cmdList->IASetVertexBuffers(c.vbSlots[k], 1, &c.vbs[k]);
        m_cmdList->IASetVertexBuffers(c.source->previousSlot[c.vbSlots[k]], 1, &p.vbs[k]);
      }
      if (c.source->nullVertexSlot < kMaxVertexBuffers) {
        const D3D12_VERTEX_BUFFER_VIEW none = {};
        m_cmdList->IASetVertexBuffers(c.source->nullVertexSlot, 1, &none);
      }
      // This frame's constants in their slots, last frame's where the motion
      // vertex shader reads them.
      for (uint32_t bits = c.source->constantSlots & ((1u << kMaxConstantBuffers) - 1); bits; bits &= bits - 1) {
        const uint32_t slot = lowestSetBit(bits);
        const uint32_t remapped = vs->shader.remap[slot];
        const D3D12_GPU_VIRTUAL_ADDRESS now = c.cb[slot] ? c.cb[slot] : zero;
        const D3D12_GPU_VIRTUAL_ADDRESS before = p.cb[slot] ? p.cb[slot] : zero;
        if (boundCb[slot] != now) {
          m_cmdList->SetGraphicsRootConstantBufferView(slot, now);
          boundCb[slot] = now;
        }
        if (boundCb[remapped] != before) {
          m_cmdList->SetGraphicsRootConstantBufferView(remapped, before);
          boundCb[remapped] = before;
        }
      }
      if (c.indexed) {
        m_cmdList->IASetIndexBuffer(&c.ib);
        m_cmdList->DrawIndexedInstanced(c.count, c.instances, c.first, c.baseVertex, c.firstInstance);
      } else {
        m_cmdList->DrawInstanced(c.count, c.instances, c.first, c.firstInstance);
      }
    }
    m_motionReplayed = drawn;
    static bool logged = false;
    if (!logged)
      logMessage(LogLevel::Warn, "upscaler motion: moving objects from %u of %zu scene draws drawn again",
        m_motionReplayed, current.size());
    logged = true;
  }

#endif

}
