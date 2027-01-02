#pragma once

#ifdef _WIN32

#include <d3d11.h>
#include <d3d11_1.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../util/util_live.h"
#include "../directx/directx_backend.h"
#include "../util/util_types.h"
#include "../util/util_paths.h"
#include "../util/util_upscaler_cache.h"
#include "../util/com_private_data.h"
#include "d3d11_d3d12_bridge.h"
#include "d3d11_draw_history.h"
#include "d3d11_trace_tools.h"
#include "../d3d12/d3d12_backend_context.h"
#include "d3d11_binding_hazards.h"
#include "d3d11_pipeline_key.h"
#include "d3d11_taa_auto.h"
#include "d3d11_taa_inject.h"
#include "d3d11_scene_scale.h"

namespace dxup {

  // Forward declarations - defined in d3d11_device.h
  class D3D11Device;
  class D3D11Buffer;
  class D3D11Texture1D;
  class D3D11Texture2D;
  class D3D11Texture3D;
  class D3D11ShaderResourceView;
  class D3D11RenderTargetView;
  class D3D11DepthStencilView;
  class D3D11UnorderedAccessView;
  class D3D11SamplerState;
  class D3D11VertexShader;
  class D3D11PixelShader;
  class D3D11GeometryShader;
  class D3D11HullShader;
  class D3D11DomainShader;
  class D3D11ComputeShader;
  class D3D11InputLayout;
  class D3D11BlendState;
  class D3D11RasterizerState;
  class D3D11DepthStencilState;
  class D3D11Query;

  // ============================================================
  // Constants
  // ============================================================
  static constexpr uint32_t D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX = 32;
  static constexpr uint32_t D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX = 14;
  static constexpr uint32_t D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX = 128;
  static constexpr uint32_t D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX = 16;
  static constexpr uint32_t D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX = 8;
  static constexpr uint32_t D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX = 16;
  static constexpr uint32_t D3D11_SO_BUFFER_SLOT_COUNT_MAX = 4;
  static constexpr uint32_t D3D11_1_UAV_SLOT_COUNT_MAX = 64;
  static constexpr uint32_t D3D11_PS_CS_UAV_REGISTER_COUNT_MAX = 8;
  static constexpr uint32_t SHADER_STAGE_COUNT = 6;

  // Index of the lowest set bit of bits (not zero).
  inline uint32_t lowestSetBit(uint64_t bits) {
    unsigned long index = 0;
#if defined(_M_X64) || defined(_M_ARM64) || defined(__x86_64__)
    _BitScanForward64(&index, bits);
#else
    if (!_BitScanForward(&index, static_cast<unsigned long>(bits))) {
      _BitScanForward(&index, static_cast<unsigned long>(bits >> 32));
      index += 32;
    }
#endif
    return static_cast<uint32_t>(index);
  }

  inline bool renameSrvUavUpdatesEnabled() {
    static bool enabled = dxupSiblingExists("dxup_rename_srv_uav_updates.txt");
    return enabled;
  }

  inline bool batchSrvUavUpdatesEnabled() {
    static bool enabled = dxupSiblingExists("dxup_batch_srv_uav_updates.txt");
    return enabled;
  }

  // ============================================================
  // D3D11ImmediateContext
  //
  // COM implementation of ID3D11DeviceContext that wraps the
  // DirectX backend context.
  // ============================================================
  // Holds the device lock for the call when multithread protection is on
  // (ID3D10Multithread / ID3D11Multithread); deferred contexts are not
  // protected, as in D3D11.
  struct D3D11ContextMtGuard {
    std::recursive_mutex* mutex = nullptr;
    D3D11ContextMtGuard(D3D11Device* device, bool deferred) {
      if (!deferred && device && device->GetMultithread().isProtected()) {
        mutex = &device->GetMultithread().mutex();
        mutex->lock();
      }
    }
    ~D3D11ContextMtGuard() {
      if (mutex)
        mutex->unlock();
    }
    D3D11ContextMtGuard(const D3D11ContextMtGuard&) = delete;
    D3D11ContextMtGuard& operator=(const D3D11ContextMtGuard&) = delete;
  };

#define DXUP_CONTEXT_MT_GUARD D3D11ContextMtGuard mtGuard(m_device, m_isDeferred)

  class D3D11ImmediateContext final : public ID3D11DeviceContext4 {
  public:

    D3D11ImmediateContext(
        D3D11Device*        pDevice,
        Rc<IBackendContext>  backendCtx,
        bool                isDeferred = false)
    : m_refCount   (1)
    , m_device     (pDevice)
    , m_backendCtx (std::move(backendCtx))
    , m_isDeferred (isDeferred)
    , m_outputMergerRebinds(m_backendCtx && m_backendCtx->outputMergerStateCanNeedRebind())
    , m_infoLogging(d3d11FinalPassTraceEnabled()) {
      m_state = ContextState{};
      // A deferred context is a device child and keeps the device alive.
      // The immediate context shares the device's reference count instead.
      if (m_isDeferred && m_device)
        m_device->AddRef();
      // A command list starts from the default dynamic state, not from the
      // immediate context's when it runs (setters skip unchanged values).
      if (m_isDeferred && m_backendCtx) {
        m_backendCtx->setBlendFactor(m_state.om.blendFactor);
        m_backendCtx->setStencilRef(m_state.om.stencilRef);
        m_backendCtx->setViewports(0, nullptr);
      }
    }

    ~D3D11ImmediateContext() {
      flushPendingBufferUpdates();
      // Make the backend forget its bindings first: releasing ours may
      // destroy views whose descriptors it would otherwise reapply when its
      // command list is reset during teardown.
      if (m_backendCtx)
        m_backendCtx->releaseBindings();
      releaseAllBindings();
      m_bufferOverrides.clear();
      m_retargetedViews.clear();
      m_recordedDiscards.clear();
      if (m_activeContextState) {
        static_cast<D3D11DeviceChild<ID3DDeviceContextState>*>(m_activeContextState)->ReleasePrivate();
        m_activeContextState = nullptr;
      }

      if (m_isDeferred && m_device) {
        m_backendCtx = nullptr;
        m_device->Release();
      }
    }

    // ============================================================
    // IUnknown
    // ============================================================

    HRESULT STDMETHODCALLTYPE QueryInterface(
        REFIID  riid,
        void**  ppvObject) override {
      if (!ppvObject)
        return E_POINTER;

      *ppvObject = nullptr;

      if (riid == __uuidof(IUnknown)
       || riid == __uuidof(ID3D11DeviceChild)
       || riid == __uuidof(ID3D11DeviceContext)
       || riid == __uuidof(ID3D11DeviceContext1)
       || riid == __uuidof(ID3D11DeviceContext2)
       || riid == __uuidof(ID3D11DeviceContext3)
       || riid == __uuidof(ID3D11DeviceContext4)) {
        *ppvObject = this;
        AddRef();
        return S_OK;
      }
      // Engines mark GPU events through it (UE4); without a profiler
      // nothing records them.
      if (riid == __uuidof(ID3DUserDefinedAnnotation)) {
        *ppvObject = static_cast<ID3DUserDefinedAnnotation*>(&m_annotation);
        AddRef();
        return S_OK;
      }
      // The immediate context's lock (ID3D11Multithread) is the device's.
      if (!m_isDeferred && (riid == __uuidof(ID3D11Multithread) || riid == __uuidof(ID3D10Multithread)))
        return reinterpret_cast<IUnknown*>(m_device)->QueryInterface(riid, ppvObject);

      logMessage(LogLevel::Debug, "D3D11ImmediateContext::QueryInterface unsupported riid=%s",
        formatGuid(riid).c_str());
      return E_NOINTERFACE;
    }

    // As in native D3D11, references to the immediate context are references
    // to the device, which owns the context and destroys it with itself.
    ULONG STDMETHODCALLTYPE AddRef() override {
      if (!m_isDeferred)
        return m_device->AddRef();
      return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    ULONG STDMETHODCALLTYPE Release() override {
      if (!m_isDeferred)
        return m_device->Release();

      ULONG ref = m_refCount.fetch_sub(1, std::memory_order_release) - 1;
      if (ref == 0 && !processExiting()) {
        std::atomic_thread_fence(std::memory_order_acquire);
        delete this;
      }
      return ref;
    }

    // ============================================================
    // ID3D11DeviceChild
    // ============================================================

    void STDMETHODCALLTYPE GetDevice(
        ID3D11Device** ppDevice) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!ppDevice) return;
      // D3D11Device inherits from ID3D11Device.
      // AddRef is handled by the caller convention: we AddRef here.
      *ppDevice = reinterpret_cast<ID3D11Device*>(m_device);
      if (*ppDevice)
        (*ppDevice)->AddRef();
    }

    HRESULT STDMETHODCALLTYPE GetPrivateData(
        REFGUID guid,
        UINT*   pDataSize,
        void*   pData) override {
      DXUP_CONTEXT_MT_GUARD;
      return m_privateData.getData(guid, pDataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateData(
        REFGUID     guid,
        UINT        DataSize,
        const void* pData) override {
      DXUP_CONTEXT_MT_GUARD;
      return m_privateData.setData(guid, DataSize, pData);
    }

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
        REFGUID         guid,
        const IUnknown* pData) override {
      DXUP_CONTEXT_MT_GUARD;
      return m_privateData.setInterface(guid, pData);
    }

    // ============================================================
    // ID3D11DeviceContext - Context Type
    // ============================================================

    D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType() override {
      DXUP_CONTEXT_MT_GUARD;
      return m_isDeferred ? D3D11_DEVICE_CONTEXT_DEFERRED : D3D11_DEVICE_CONTEXT_IMMEDIATE;
    }

    UINT STDMETHODCALLTYPE GetContextFlags() override {
      DXUP_CONTEXT_MT_GUARD;
      return 0;
    }

    // ============================================================
    // ID3D11DeviceContext - Input Assembler Stage
    // ============================================================

    void STDMETHODCALLTYPE IASetInputLayout(
        ID3D11InputLayout* pInputLayout) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!replaceContextReference(m_state.ia.inputLayout, pInputLayout))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE IASetVertexBuffers(
        UINT         StartSlot,
        UINT         NumBuffers,
        ID3D11Buffer* const* ppVertexBuffers,
        const UINT*  pStrides,
        const UINT*  pOffsets) override {
      DXUP_CONTEXT_MT_GUARD;
      prefetchForBind<D3D11Buffer>(ppVertexBuffers, m_state.ia.vertexBuffers, StartSlot, NumBuffers,
        D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX);
      for (UINT i = 0; i < NumBuffers; i++) {
        UINT slot = StartSlot + i;
        if (slot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX)
          break;

        ID3D11Buffer* buffer = ppVertexBuffers ? ppVertexBuffers[i] : nullptr;
        UINT stride = pStrides ? pStrides[i] : 0;
        UINT offset = pOffsets ? pOffsets[i] : 0;
        // Binding a buffer for writing unbinds it from the input assembler,
        // so one still in its slot is readable: setting it again needs no
        // hazard check.
        if (m_state.ia.vertexBuffers[slot] == buffer
         && m_state.ia.vertexStrides[slot] == stride
         && m_state.ia.vertexOffsets[slot] == offset)
          continue;
        buffer = readableBuffer(buffer);
        if (m_state.ia.vertexBuffers[slot] == buffer
         && m_state.ia.vertexStrides[slot] == stride
         && m_state.ia.vertexOffsets[slot] == offset)
          continue;

        replaceVertexBuffer(m_state.ia, slot, buffer);
        m_state.ia.vertexStrides[slot] = stride;
        m_state.ia.vertexOffsets[slot] = offset;

        IBackendBuffer* backendBuf = getBackendBuffer(buffer);
        m_backendCtx->bindVertexBuffer(slot, backendBuf, offset, stride);
      }
    }

    void STDMETHODCALLTYPE IASetIndexBuffer(
        ID3D11Buffer*  pIndexBuffer,
        DXGI_FORMAT    Format,
        UINT           Offset) override {
      DXUP_CONTEXT_MT_GUARD;
      // As for vertex buffers: the bound index buffer is readable.
      if (m_state.ia.indexBuffer == pIndexBuffer
       && m_state.ia.indexFormat == Format
       && m_state.ia.indexOffset == Offset)
        return;
      pIndexBuffer = readableBuffer(pIndexBuffer);
      if (m_state.ia.indexBuffer == pIndexBuffer
       && m_state.ia.indexFormat == Format
       && m_state.ia.indexOffset == Offset)
        return;

      const bool indexFormatChanged = m_state.ia.indexFormat != Format;
      replaceContextReference(m_state.ia.indexBuffer, pIndexBuffer);
      m_state.ia.indexFormat = Format;
      m_state.ia.indexOffset = Offset;

      IndexType idxType = (Format == DXGI_FORMAT_R32_UINT)
        ? IndexType::UInt32 : IndexType::UInt16;

      IBackendBuffer* backendBuf = getBackendBuffer(pIndexBuffer);
      m_backendCtx->bindIndexBuffer(backendBuf, Offset, idxType);

      if (indexFormatChanged) {
        switch (m_state.ia.topology) {
          case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP:
          case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
          case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
          case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
            markPipelineDirty();
            break;
          default:
            break;
        }
      }
    }

    void STDMETHODCALLTYPE IASetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY Topology) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_state.ia.topology == Topology)
        return;
      m_state.ia.topology = Topology;
      m_backendCtx->setPrimitiveTopology(convertTopology(Topology));
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE IAGetInputLayout(
        ID3D11InputLayout** ppInputLayout) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!ppInputLayout) return;
      *ppInputLayout = m_state.ia.inputLayout;
      if (*ppInputLayout)
        (*ppInputLayout)->AddRef();
    }

    void STDMETHODCALLTYPE IAGetVertexBuffers(
        UINT          StartSlot,
        UINT          NumBuffers,
        ID3D11Buffer** ppVertexBuffers,
        UINT*         pStrides,
        UINT*         pOffsets) override {
      DXUP_CONTEXT_MT_GUARD;
      for (UINT i = 0; i < NumBuffers; i++) {
        UINT slot = StartSlot + i;
        if (ppVertexBuffers) {
          ppVertexBuffers[i] = (slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX)
            ? m_state.ia.vertexBuffers[slot] : nullptr;
          if (ppVertexBuffers[i])
            ppVertexBuffers[i]->AddRef();
        }
        if (pStrides) {
          pStrides[i] = (slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX)
            ? m_state.ia.vertexStrides[slot] : 0;
        }
        if (pOffsets) {
          pOffsets[i] = (slot < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX)
            ? m_state.ia.vertexOffsets[slot] : 0;
        }
      }
    }

    void STDMETHODCALLTYPE IAGetIndexBuffer(
        ID3D11Buffer** pIndexBuffer,
        DXGI_FORMAT*   Format,
        UINT*          Offset) override {
      DXUP_CONTEXT_MT_GUARD;
      if (pIndexBuffer) {
        *pIndexBuffer = m_state.ia.indexBuffer;
        if (*pIndexBuffer)
          (*pIndexBuffer)->AddRef();
      }
      if (Format) *Format = m_state.ia.indexFormat;
      if (Offset) *Offset = m_state.ia.indexOffset;
    }

    void STDMETHODCALLTYPE IAGetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY* pTopology) override {
      DXUP_CONTEXT_MT_GUARD;
      if (pTopology) *pTopology = m_state.ia.topology;
    }

    // ============================================================
    // ID3D11DeviceContext - Vertex Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE VSSetShader(
        ID3D11VertexShader*         pVertexShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pVertexShader);
      if (!replaceBinding<D3D11VertexShader>(m_state.vs.shader, shader))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE VSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Vertex, m_state.vs, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE VSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Vertex, m_state.vs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE VSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Vertex, m_state.vs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE VSGetShader(
        ID3D11VertexShader**   ppVertexShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppVertexShader) {
        *ppVertexShader = reinterpret_cast<ID3D11VertexShader*>(m_state.vs.shader);
        if (*ppVertexShader)
          (*ppVertexShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE VSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.vs.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE VSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.vs.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE VSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.vs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    // ============================================================
    // ID3D11DeviceContext - Hull Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE HSSetShader(
        ID3D11HullShader*           pHullShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pHullShader);
      if (!replaceBinding<D3D11HullShader>(m_state.hs.shader, shader))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE HSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Hull, m_state.hs, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE HSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Hull, m_state.hs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE HSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Hull, m_state.hs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE HSGetShader(
        ID3D11HullShader**     ppHullShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppHullShader) {
        *ppHullShader = reinterpret_cast<ID3D11HullShader*>(m_state.hs.shader);
        if (*ppHullShader)
          (*ppHullShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE HSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.hs.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE HSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.hs.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE HSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.hs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    // ============================================================
    // ID3D11DeviceContext - Domain Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE DSSetShader(
        ID3D11DomainShader*         pDomainShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pDomainShader);
      if (!replaceBinding<D3D11DomainShader>(m_state.ds.shader, shader))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE DSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Domain, m_state.ds, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE DSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Domain, m_state.ds, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE DSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Domain, m_state.ds.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE DSGetShader(
        ID3D11DomainShader**   ppDomainShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppDomainShader) {
        *ppDomainShader = reinterpret_cast<ID3D11DomainShader*>(m_state.ds.shader);
        if (*ppDomainShader)
          (*ppDomainShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE DSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.ds.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE DSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.ds.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE DSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.ds.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    // ============================================================
    // ID3D11DeviceContext - Geometry Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE GSSetShader(
        ID3D11GeometryShader*       pShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pShader);
      if (!replaceBinding<D3D11GeometryShader>(m_state.gs.shader, shader))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE GSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Geometry, m_state.gs, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE GSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Geometry, m_state.gs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE GSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Geometry, m_state.gs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE GSGetShader(
        ID3D11GeometryShader** ppGeometryShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppGeometryShader) {
        *ppGeometryShader = reinterpret_cast<ID3D11GeometryShader*>(m_state.gs.shader);
        if (*ppGeometryShader)
          (*ppGeometryShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE GSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.gs.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE GSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.gs.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE GSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.gs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    // ============================================================
    // ID3D11DeviceContext - Pixel Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE PSSetShader(
        ID3D11PixelShader*          pPixelShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pPixelShader);
      if (!replaceBinding<D3D11PixelShader>(m_state.ps.shader, shader))
        return;
      markPipelineDirty();
    }

    void STDMETHODCALLTYPE PSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Pixel, m_state.ps, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE PSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Pixel, m_state.ps, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE PSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Pixel, m_state.ps.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE PSGetShader(
        ID3D11PixelShader**    ppPixelShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppPixelShader) {
        *ppPixelShader = reinterpret_cast<ID3D11PixelShader*>(m_state.ps.shader);
        if (*ppPixelShader)
          (*ppPixelShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE PSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.ps.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE PSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.ps.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE PSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.ps.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    // ============================================================
    // ID3D11DeviceContext - Compute Shader Stage
    // ============================================================

    void STDMETHODCALLTYPE CSSetShader(
        ID3D11ComputeShader*        pComputeShader,
        ID3D11ClassInstance* const* ppClassInstances,
        UINT                        NumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      auto* shader = reinterpret_cast<ID3D11DeviceChild*>(pComputeShader);
      if (!replaceBinding<D3D11ComputeShader>(m_state.cs.shader, shader))
        return;
      m_computePipelineDirty = true;
    }

    void STDMETHODCALLTYPE CSSetConstantBuffers(
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers(ShaderStage::Compute, m_state.cs, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE CSSetShaderResources(
        UINT                              StartSlot,
        UINT                              NumViews,
        ID3D11ShaderResourceView* const*  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      setShaderResources(ShaderStage::Compute, m_state.cs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE CSSetSamplers(
        UINT                         StartSlot,
        UINT                         NumSamplers,
        ID3D11SamplerState* const*   ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      setSamplers(ShaderStage::Compute, m_state.cs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE CSSetUnorderedAccessViews(
        UINT                              StartSlot,
        UINT                              NumUAVs,
        ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
        const UINT*                       pUAVInitialCounts) override {
      DXUP_CONTEXT_MT_GUARD;
      // The hazards of all new views in one pass: unbinding for one of them
      // leaves the compute UAVs alone.
      D3D11ViewRange writes[D3D11_1_UAV_SLOT_COUNT_MAX];
      UINT writeCount = 0;
      for (UINT i = 0; i < NumUAVs; i++) {
        UINT slot = StartSlot + i;
        if (slot >= D3D11_1_UAV_SLOT_COUNT_MAX)
          break;

        ID3D11UnorderedAccessView* view = ppUnorderedAccessViews
          ? ppUnorderedAccessViews[i]
          : nullptr;
        if (replaceContextReference(m_state.cs.uavs[slot], view)) {
          if (view && slot >= m_state.cs.uavSlotEnd)
            m_state.cs.uavSlotEnd = slot + 1;
          invalidateWriteBindings();
          bindUnorderedAccessView(ShaderStage::Compute, slot, view);
          if (view)
            writes[writeCount++] = unorderedAccessRange(view);
        }

        if (pUAVInitialCounts && pUAVInitialCounts[i] != 0xFFFFFFFF && view) {
          IBackendBufferView* backendView = getBackendBufferUAV(view);
          if (backendView)
            m_backendCtx->setUnorderedAccessCounter(backendView, pUAVInitialCounts[i]);
        }
      }
      unbindForWrites(writes, writeCount, WriteSource::Compute);
    }

    void STDMETHODCALLTYPE CSGetShader(
        ID3D11ComputeShader**  ppComputeShader,
        ID3D11ClassInstance**  ppClassInstances,
        UINT*                  pNumClassInstances) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppComputeShader) {
        *ppComputeShader = reinterpret_cast<ID3D11ComputeShader*>(m_state.cs.shader);
        if (*ppComputeShader)
          (*ppComputeShader)->AddRef();
      }
      if (pNumClassInstances) *pNumClassInstances = 0;
    }

    void STDMETHODCALLTYPE CSGetConstantBuffers(
        UINT           StartSlot,
        UINT           NumBuffers,
        ID3D11Buffer** ppConstantBuffers) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers(m_state.cs.constantBuffers, StartSlot, NumBuffers, ppConstantBuffers);
    }

    void STDMETHODCALLTYPE CSGetShaderResources(
        UINT                        StartSlot,
        UINT                        NumViews,
        ID3D11ShaderResourceView**  ppShaderResourceViews) override {
      DXUP_CONTEXT_MT_GUARD;
      getShaderResources(m_state.cs.srvs, StartSlot, NumViews, ppShaderResourceViews);
    }

    void STDMETHODCALLTYPE CSGetSamplers(
        UINT                  StartSlot,
        UINT                  NumSamplers,
        ID3D11SamplerState**  ppSamplers) override {
      DXUP_CONTEXT_MT_GUARD;
      getSamplers(m_state.cs.samplers, StartSlot, NumSamplers, ppSamplers);
    }

    void STDMETHODCALLTYPE CSGetUnorderedAccessViews(
        UINT                        StartSlot,
        UINT                        NumUAVs,
        ID3D11UnorderedAccessView** ppUnorderedAccessViews) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!ppUnorderedAccessViews) return;
      for (UINT i = 0; i < NumUAVs; i++) {
        UINT slot = StartSlot + i;
        ppUnorderedAccessViews[i] = (slot < D3D11_1_UAV_SLOT_COUNT_MAX)
          ? m_state.cs.uavs[slot] : nullptr;
        if (ppUnorderedAccessViews[i])
          ppUnorderedAccessViews[i]->AddRef();
      }
    }

    // ============================================================
    // ID3D11DeviceContext - Output Merger Stage
    // ============================================================

    void STDMETHODCALLTYPE OMSetRenderTargets(
        UINT                          NumViews,
        ID3D11RenderTargetView* const* ppRenderTargetViews,
        ID3D11DepthStencilView*       pDepthStencilView) override {
      DXUP_CONTEXT_MT_GUARD;
      setOutputMergerRenderTargets(
        NumViews,
        ppRenderTargetViews,
        pDepthStencilView,
        D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX);
      // The native runtime unbinds the output merger's UAVs here too.
      clearPixelUnorderedAccessViewsBefore(m_state.om.uavSlotEnd);
    }

    void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(
        UINT                              NumRTVs,
        ID3D11RenderTargetView* const*    ppRenderTargetViews,
        ID3D11DepthStencilView*           pDepthStencilView,
        UINT                              UAVStartSlot,
        UINT                              NumUAVs,
        ID3D11UnorderedAccessView* const* ppUnorderedAccessViews,
        const UINT*                       pUAVInitialCounts) override {
      DXUP_CONTEXT_MT_GUARD;

      static int omSetRtUavLogCount = 0;
      if (omSetRtUavLogCount < 48) {
        logMessage(LogLevel::Info,
          "OMSetRTAndUAV: tid=%lu numRT=%u keepRT=%u dsv=%p uavStart=%u numUAV=%u keepUAV=%u rtv0=%p uav0=%p",
          static_cast<unsigned long>(currentThreadId()),
          NumRTVs,
          NumRTVs == D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL ? 1u : 0u,
          pDepthStencilView,
          UAVStartSlot,
          NumUAVs,
          NumUAVs == D3D11_KEEP_UNORDERED_ACCESS_VIEWS ? 1u : 0u,
          ppRenderTargetViews ? ppRenderTargetViews[0] : nullptr,
          ppUnorderedAccessViews ? ppUnorderedAccessViews[0] : nullptr);
        omSetRtUavLogCount++;
      }

      const bool newTargets = NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL;
      const bool newUavs = NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS;
      auto overlaps = [&](ID3D11RenderTargetView* rtv, ID3D11UnorderedAccessView* uav) {
        if (!rtv || !uav)
          return false;
        const D3D11ViewRange uavRange = unorderedAccessRange(uav);
        return viewResource(rtv) == uavRange.resource && viewRangesOverlap(renderTargetRange(rtv), uavRange);
      };
      // New render targets and new UAVs of the same part of a resource:
      // D3D11 ignores the call.
      if (newTargets && newUavs && NumUAVs && ppUnorderedAccessViews) {
        const UINT rtvCount = (std::min)(NumRTVs, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX));
        for (UINT i = 0; i < NumUAVs; i++)
          for (UINT rt = 0; rt < rtvCount; rt++)
            if (overlaps(ppRenderTargetViews ? ppRenderTargetViews[rt] : nullptr, ppUnorderedAccessViews[i])) {
              logMessage(LogLevel::Warn, "OMSetRenderTargetsAndUnorderedAccessViews: render target and UAV overlap, call ignored");
              return;
            }
      }

      if (newTargets) {
        const UINT maxRenderTargetCount = !newUavs || NumUAVs == 0
          ? UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX)
          : UAVStartSlot;

        setOutputMergerRenderTargets(
          NumRTVs,
          ppRenderTargetViews,
          pDepthStencilView,
          maxRenderTargetCount);
        // Kept UAVs of the new targets' parts are unbound (native runtime).
        if (!newUavs) {
          const UINT uavEnd = m_state.om.uavSlotEnd;
          for (UINT slot = 0; slot < uavEnd; slot++)
            for (UINT rt = 0; rt < m_state.om.numRenderTargets; rt++)
              if (overlaps(m_state.om.renderTargets[rt], m_state.om.uavs[slot])) {
                clearPixelUnorderedAccessView(slot);
                break;
              }
        }
      }

      if (!newUavs)
        return;

      if (!newTargets && NumUAVs) {
        truncateOutputMergerRenderTargets(UAVStartSlot);
        // Kept render targets of the new UAVs' parts are unbound (native).
        if (ppUnorderedAccessViews) {
          ID3D11RenderTargetView* kept[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX] = {};
          bool changed = false;
          for (UINT rt = 0; rt < m_state.om.numRenderTargets; rt++) {
            kept[rt] = m_state.om.renderTargets[rt];
            for (UINT i = 0; i < NumUAVs && kept[rt]; i++)
              if (overlaps(kept[rt], ppUnorderedAccessViews[i])) {
                kept[rt] = nullptr;
                changed = true;
              }
          }
          if (changed)
            setOutputMergerRenderTargets(m_state.om.numRenderTargets, kept, m_state.om.depthStencilView,
                                         D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX);
        }
      }

      // The UAVs outside the new range are unbound (native runtime; NumUAVs
      // of 0 unbinds them all).
      const UINT boundEnd = m_state.om.uavSlotEnd;
      for (UINT slot = 0; slot < boundEnd; slot++)
        if (slot < UAVStartSlot || slot - UAVStartSlot >= NumUAVs)
          clearPixelUnorderedAccessView(slot);
      if (!NumUAVs)
        return;

      // As for compute UAVs: one hazard pass for all new views.
      D3D11ViewRange writes[D3D11_1_UAV_SLOT_COUNT_MAX];
      UINT writeCount = 0;
      for (UINT i = 0; i < NumUAVs; i++) {
        UINT slot = UAVStartSlot + i;
        if (slot < D3D11_1_UAV_SLOT_COUNT_MAX) {
          ID3D11UnorderedAccessView* view = ppUnorderedAccessViews
            ? ppUnorderedAccessViews[i]
            : nullptr;
          if (view && slot >= m_state.om.uavSlotEnd)
            m_state.om.uavSlotEnd = slot + 1;
          if (replaceContextReference(m_state.om.uavs[slot], view)) {
            invalidateWriteBindings();
            bindUnorderedAccessView(ShaderStage::Pixel, slot, view);
            if (view)
              writes[writeCount++] = unorderedAccessRange(view);
          }

          if (pUAVInitialCounts && pUAVInitialCounts[i] != 0xFFFFFFFF && view) {
            IBackendBufferView* backendView = getBackendBufferUAV(view);
            if (backendView)
              m_backendCtx->setUnorderedAccessCounter(backendView, pUAVInitialCounts[i]);
          }
        }
      }
      unbindForWrites(writes, writeCount, WriteSource::OutputMerger);

      static int omSetRtUavStateLogCount = 0;
      if (omSetRtUavStateLogCount < 48) {
        logMessage(LogLevel::Info,
          "OMSetRTAndUAV-state: tid=%lu activeRT=%u dsv=%p uav0=%p uav1=%p",
          static_cast<unsigned long>(currentThreadId()),
          getActiveRenderTargetCount(),
          m_state.om.depthStencilView,
          m_state.om.uavs[0],
          m_state.om.uavs[1]);
        omSetRtUavStateLogCount++;
      }
    }

    void STDMETHODCALLTYPE OMSetBlendState(
        ID3D11BlendState* pBlendState,
        const FLOAT       BlendFactor[4],
        UINT              SampleMask) override {
      DXUP_CONTEXT_MT_GUARD;
      const bool psoChanged = replaceContextReference(m_state.om.blendState, pBlendState)
                           || m_state.om.sampleMask != SampleMask;
      m_state.om.sampleMask = SampleMask;
      // A NULL factor is {1, 1, 1, 1}, as with the native runtime.
      static const float kOnes[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
      const float* factor = BlendFactor ? BlendFactor : kOnes;
      if (std::memcmp(m_state.om.blendFactor, factor, sizeof(float) * 4) != 0) {
        std::memcpy(m_state.om.blendFactor, factor, sizeof(float) * 4);
        m_backendCtx->setBlendFactor(factor);
      }
      if (psoChanged)
        markPipelineDirty();
    }

    void STDMETHODCALLTYPE OMSetDepthStencilState(
        ID3D11DepthStencilState* pDepthStencilState,
        UINT                     StencilRef) override {
      DXUP_CONTEXT_MT_GUARD;
      const bool usedDepthStencil = depthStencilUsed();
      const bool psoChanged = replaceContextReference(m_state.om.depthStencilState, pDepthStencilState);
      // A bound depth view decides the forced multisampling scope only
      // while draws use it.
      if (psoChanged && m_state.om.depthStencilView && usedDepthStencil != depthStencilUsed())
        m_msaaScopeDirty = true;
      const bool stencilChanged = m_state.om.stencilRef != StencilRef;
      m_state.om.stencilRef = StencilRef;
      if (stencilChanged)
        m_backendCtx->setStencilRef(StencilRef);
      if (psoChanged)
        markPipelineDirty();
    }

    void STDMETHODCALLTYPE OMGetRenderTargets(
        UINT                        NumViews,
        ID3D11RenderTargetView**    ppRenderTargetViews,
        ID3D11DepthStencilView**    ppDepthStencilView) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppRenderTargetViews) {
        for (UINT i = 0; i < NumViews; i++) {
          ppRenderTargetViews[i] = (i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX)
            ? m_state.om.renderTargets[i] : nullptr;
          if (ppRenderTargetViews[i])
            ppRenderTargetViews[i]->AddRef();
        }
      }
      if (ppDepthStencilView) {
        *ppDepthStencilView = m_state.om.depthStencilView;
        if (*ppDepthStencilView)
          (*ppDepthStencilView)->AddRef();
      }
    }

    void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(
        UINT                        NumRTVs,
        ID3D11RenderTargetView**    ppRenderTargetViews,
        ID3D11DepthStencilView**    ppDepthStencilView,
        UINT                        UAVStartSlot,
        UINT                        NumUAVs,
        ID3D11UnorderedAccessView** ppUnorderedAccessViews) override {
      DXUP_CONTEXT_MT_GUARD;
      OMGetRenderTargets(NumRTVs, ppRenderTargetViews, ppDepthStencilView);

      if (ppUnorderedAccessViews) {
        for (UINT i = 0; i < NumUAVs; i++) {
          UINT slot = UAVStartSlot + i;
          ppUnorderedAccessViews[i] = (slot < D3D11_1_UAV_SLOT_COUNT_MAX)
            ? m_state.om.uavs[slot] : nullptr;
          if (ppUnorderedAccessViews[i])
            ppUnorderedAccessViews[i]->AddRef();
        }
      }
    }

    void STDMETHODCALLTYPE OMGetBlendState(
        ID3D11BlendState** ppBlendState,
        FLOAT              BlendFactor[4],
        UINT*              pSampleMask) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppBlendState) {
        *ppBlendState = m_state.om.blendState;
        if (*ppBlendState)
          (*ppBlendState)->AddRef();
      }
      if (BlendFactor)
        std::memcpy(BlendFactor, m_state.om.blendFactor, sizeof(float) * 4);
      if (pSampleMask)
        *pSampleMask = m_state.om.sampleMask;
    }

    void STDMETHODCALLTYPE OMGetDepthStencilState(
        ID3D11DepthStencilState** ppDepthStencilState,
        UINT*                     pStencilRef) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppDepthStencilState) {
        *ppDepthStencilState = m_state.om.depthStencilState;
        if (*ppDepthStencilState)
          (*ppDepthStencilState)->AddRef();
      }
      if (pStencilRef)
        *pStencilRef = m_state.om.stencilRef;
    }

    // ============================================================
    // ID3D11DeviceContext - Rasterizer Stage
    // ============================================================

    void STDMETHODCALLTYPE RSSetViewports(
        UINT              NumViewports,
        const D3D11_VIEWPORT* pViewports) override {
      DXUP_CONTEXT_MT_GUARD;
      // D3D11 ignores the call for a viewport out of bounds or with a depth
      // range outside [0, 1] or inverted; D3D12 would draw with it.
      if (NumViewports > D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX
       || (NumViewports && !pViewports))
        return;
      // The bound viewports passed the checks below.
      if (m_state.rs.numViewports == NumViewports
       && (!NumViewports || std::memcmp(m_state.rs.viewports, pViewports, sizeof(D3D11_VIEWPORT) * NumViewports) == 0))
        return;
      for (UINT i = 0; i < NumViewports; i++) {
        const D3D11_VIEWPORT& v = pViewports[i];
        if (!(v.MinDepth >= 0.0f && v.MaxDepth <= 1.0f && v.MinDepth <= v.MaxDepth
           && v.Width >= 0.0f && v.Height >= 0.0f
           && v.TopLeftX >= float(D3D11_VIEWPORT_BOUNDS_MIN) && v.TopLeftY >= float(D3D11_VIEWPORT_BOUNDS_MIN)
           && v.TopLeftX + v.Width <= float(D3D11_VIEWPORT_BOUNDS_MAX)
           && v.TopLeftY + v.Height <= float(D3D11_VIEWPORT_BOUNDS_MAX)))
          return;
      }

      m_state.rs.numViewports = NumViewports;
      if (pViewports && NumViewports > 0) {
        Viewport backendViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX];
        for (UINT i = 0; i < NumViewports; i++) {
          m_state.rs.viewports[i] = pViewports[i];
          backendViewports[i].x        = pViewports[i].TopLeftX;
          backendViewports[i].y        = pViewports[i].TopLeftY;
          backendViewports[i].width    = pViewports[i].Width;
          backendViewports[i].height   = pViewports[i].Height;
          backendViewports[i].minDepth = pViewports[i].MinDepth;
          backendViewports[i].maxDepth = pViewports[i].MaxDepth;
        }
        m_backendCtx->setViewports(NumViewports, backendViewports);
      } else {
        // No viewports: nothing is rasterized.
        m_backendCtx->setViewports(0, nullptr);
      }
      m_injectViewportJittered = false;
      if (m_injectViewportScaled) {
        // (The pixel shader's samplers without the scaled scene's bias.)
        m_injectViewportScaled = false;
        for (UINT slot = 0; slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX; slot++) {
          if (m_state.ps.samplers[slot])
            m_backendCtx->bindSampler(ShaderStage::Pixel, slot, getBackendSampler(m_state.ps.samplers[slot]));
        }
      }
      if (!rasterizerScissorEnabled())
        applyRasterizerScissorState();
    }

    void STDMETHODCALLTYPE RSSetScissorRects(
        UINT             NumRects,
        const D3D11_RECT* pRects) override {
      DXUP_CONTEXT_MT_GUARD;
      // The native runtime ignores more rects than a pipeline has.
      if (NumRects > D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX || (NumRects && !pRects))
        return;
      if (m_state.rs.numScissorRects == NumRects
       && (!NumRects || std::memcmp(m_state.rs.scissorRects, pRects, sizeof(D3D11_RECT) * NumRects) == 0))
        return;
      // Nor any of them with one inside out: the rects before stay (interfaces
      // clip what is scrolled out of sight so; an empty one draws nothing).
      for (UINT i = 0; i < NumRects; i++)
        if (pRects[i].left > pRects[i].right || pRects[i].top > pRects[i].bottom)
          return;

      m_state.rs.numScissorRects = NumRects;
      if (pRects && NumRects > 0) {
        for (UINT i = 0; i < NumRects; i++) {
          m_state.rs.scissorRects[i] = pRects[i];
        }
      }
      if (rasterizerScissorEnabled())
        applyRasterizerScissorState();
    }

    void STDMETHODCALLTYPE RSSetState(
        ID3D11RasterizerState* pRasterizerState) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!replaceContextReference(m_state.rs.state, pRasterizerState))
        return;
      markPipelineDirty();
      applyRasterizerScissorState();
    }

    void STDMETHODCALLTYPE RSGetViewports(
        UINT*          pNumViewports,
        D3D11_VIEWPORT* pViewports) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pNumViewports) return;
      if (!pViewports) {
        *pNumViewports = m_state.rs.numViewports;
        return;
      }
      // Entries past the bound ones are zeroed (native runtime).
      for (UINT i = 0; i < *pNumViewports; i++)
        pViewports[i] = i < m_state.rs.numViewports ? m_state.rs.viewports[i] : D3D11_VIEWPORT{};
      *pNumViewports = (std::min)(*pNumViewports, m_state.rs.numViewports);
    }

    void STDMETHODCALLTYPE RSGetScissorRects(
        UINT*      pNumRects,
        D3D11_RECT* pRects) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pNumRects) return;
      if (!pRects) {
        *pNumRects = m_state.rs.numScissorRects;
        return;
      }
      for (UINT i = 0; i < *pNumRects; i++)
        pRects[i] = i < m_state.rs.numScissorRects ? m_state.rs.scissorRects[i] : D3D11_RECT{};
      *pNumRects = (std::min)(*pNumRects, m_state.rs.numScissorRects);
    }

    void STDMETHODCALLTYPE RSGetState(
        ID3D11RasterizerState** ppRasterizerState) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!ppRasterizerState) return;
      *ppRasterizerState = m_state.rs.state;
      if (*ppRasterizerState)
        (*ppRasterizerState)->AddRef();
    }

    // ============================================================
    // ID3D11DeviceContext - Stream Output Stage
    // ============================================================

    void STDMETHODCALLTYPE SOSetTargets(
        UINT                NumBuffers,
        ID3D11Buffer* const* ppSOTargets,
        const UINT*         pOffsets) override {
      DXUP_CONTEXT_MT_GUARD;
      IBackendBuffer* backendBuffers[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      uint32_t backendOffsets[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};

      for (UINT i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT_MAX; i++) {
        if (i < NumBuffers && ppSOTargets) {
          replaceContextReference(m_state.so.targets[i], ppSOTargets[i]);
          m_state.so.offsets[i] = pOffsets ? pOffsets[i] : 0;
          backendBuffers[i] = getBackendBuffer(ppSOTargets[i]);
          backendOffsets[i] = pOffsets ? pOffsets[i] : 0;
        } else {
          clearContextReference(m_state.so.targets[i]);
          m_state.so.offsets[i] = 0;
        }
      }
      m_backendCtx->bindStreamOutputTargets(NumBuffers, backendBuffers, backendOffsets);
      invalidateWriteBindings();
      D3D11ViewRange writes[D3D11_SO_BUFFER_SLOT_COUNT_MAX];
      UINT writeCount = 0;
      for (UINT i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT_MAX; i++) {
        if (m_state.so.targets[i])
          writes[writeCount++] = wholeBufferRange(m_state.so.targets[i]);
      }
      unbindForWrites(writes, writeCount, WriteSource::StreamOutput);
    }

    static D3D11_USAGE resourceUsage(ID3D11Resource* resource) {
      D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      resource->GetType(&dimension);
      switch (dimension) {
        case D3D11_RESOURCE_DIMENSION_BUFFER:
          return static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(resource))->GetDescRef().Usage;
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
          D3D11_TEXTURE1D_DESC desc;
          static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
          return desc.Usage;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
          D3D11_TEXTURE2D_DESC desc;
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
          return desc.Usage;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
          D3D11_TEXTURE3D_DESC desc;
          static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
          return desc.Usage;
        }
        default:
          return D3D11_USAGE_DEFAULT;
      }
    }

    void rebindStreamOutputTargets() {
      IBackendBuffer* backendBuffers[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      uint32_t backendOffsets[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      UINT count = 0;
      for (UINT i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT_MAX; i++) {
        backendBuffers[i] = getBackendBuffer(m_state.so.targets[i]);
        // The remaining targets go on appending where they stopped.
        backendOffsets[i] = UINT32_MAX;
        if (m_state.so.targets[i])
          count = i + 1;
      }
      m_backendCtx->bindStreamOutputTargets(count, backendBuffers, backendOffsets);
    }

    void STDMETHODCALLTYPE SOGetTargets(
        UINT           NumBuffers,
        ID3D11Buffer** ppSOTargets) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!ppSOTargets) return;
      for (UINT i = 0; i < NumBuffers; i++) {
        ppSOTargets[i] = (i < D3D11_SO_BUFFER_SLOT_COUNT_MAX)
          ? m_state.so.targets[i] : nullptr;
        if (ppSOTargets[i])
          ppSOTargets[i]->AddRef();
      }
    }

    // ============================================================
    // ID3D11DeviceContext - Draw Commands
    // ============================================================

    void STDMETHODCALLTYPE Draw(
        UINT VertexCount,
        UINT StartVertexLocation) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState("Draw");
      if (!prepareRecorded(RecordOp::Draw, VertexCount, 1, StartVertexLocation, 0)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      // Full-screen passes: a TAA pass of the game's in a pixel shader?
      if (VertexCount <= 6 && upscalerNow() && m_overrides.upscalerAuto) {
        if (m_isDeferred) {
          recordInjectTaaUses(VertexCount);
        } else {
          observeAutoTaaDraw();
          if (drawUpscaler(false, VertexCount, StartVertexLocation, 0))
            return;
        }
      }
      m_backendCtx->draw(VertexCount, 1, StartVertexLocation, 0);
    }

    void STDMETHODCALLTYPE DrawIndexed(
        UINT IndexCount,
        UINT StartIndexLocation,
        INT  BaseVertexLocation) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState("DrawIndexed");
      if (m_infoLogging)
        logTrackedFinalPassState("DrawIndexed", IndexCount, 1u, StartIndexLocation, BaseVertexLocation, 0u);
      if (!prepareRecorded(RecordOp::DrawIndexed, IndexCount, 1, StartIndexLocation, BaseVertexLocation)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      if (IndexCount <= 6 && upscalerNow() && m_overrides.upscalerAuto) {
        if (m_isDeferred) {
          recordInjectTaaUses(IndexCount);
        } else {
          observeAutoTaaDraw();
          if (drawUpscaler(true, IndexCount, StartIndexLocation, BaseVertexLocation))
            return;
        }
      }
      m_backendCtx->drawIndexed(IndexCount, 1, StartIndexLocation, BaseVertexLocation, 0);
    }

    void STDMETHODCALLTYPE DrawInstanced(
        UINT VertexCountPerInstance,
        UINT InstanceCount,
        UINT StartVertexLocation,
        UINT StartInstanceLocation) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState("DrawInstanced");
      if (!prepareRecorded(RecordOp::Draw, VertexCountPerInstance, InstanceCount, StartVertexLocation, 0)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      m_backendCtx->draw(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
    }

    void STDMETHODCALLTYPE DrawIndexedInstanced(
        UINT IndexCountPerInstance,
        UINT InstanceCount,
        UINT StartIndexLocation,
        INT  BaseVertexLocation,
        UINT StartInstanceLocation) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState("DrawIndexedInstanced");
      if (m_infoLogging)
        logTrackedFinalPassState("DrawIndexedInstanced", IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
      if (!prepareRecorded(RecordOp::DrawIndexed, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      m_backendCtx->drawIndexed(IndexCountPerInstance, InstanceCount,
                                StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
    }

    void STDMETHODCALLTYPE DrawAuto() override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState("DrawAuto");
      // Draws what stream output wrote into the buffer in vertex slot 0.
      IBackendBuffer* vertexBuffer = getBackendBuffer(m_state.ia.vertexBuffers[0]);
      const uint32_t stride = m_state.ia.vertexStrides[0];
      if (!vertexBuffer || !stride) return;

      if (!prepareRecorded(RecordOp::DrawAuto, 0, 1, 0, 0)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      m_backendCtx->drawAuto(vertexBuffer, stride, m_state.ia.vertexOffsets[0]);
    }

    void STDMETHODCALLTYPE DrawInstancedIndirect(
        ID3D11Buffer* pBufferForArgs,
        UINT          AlignedByteOffsetForArgs) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState(("DrawInstancedIndirect" + traceIndirectArgs(pBufferForArgs, AlignedByteOffsetForArgs, 4)).c_str());
      if (!pBufferForArgs) return;
      if (!prepareRecorded(RecordOp::DrawIndirect, 0, 0, AlignedByteOffsetForArgs, 0)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      IBackendBuffer* backendBuf = getBackendBuffer(pBufferForArgs);
      if (backendBuf) {
        m_backendCtx->drawIndirect(backendBuf, AlignedByteOffsetForArgs);
      }
    }

    void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(
        ID3D11Buffer* pBufferForArgs,
        UINT          AlignedByteOffsetForArgs) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDrawState(("DrawIndexedInstancedIndirect" + traceIndirectArgs(pBufferForArgs, AlignedByteOffsetForArgs, 5)).c_str());
      if (!pBufferForArgs) return;
      if (!prepareRecorded(RecordOp::DrawIndirect, 0, 0, AlignedByteOffsetForArgs, 0)) return;
      flushPendingBufferUpdates();
      rebindGraphicsDrawState();
      IBackendBuffer* backendBuf = getBackendBuffer(pBufferForArgs);
      if (backendBuf) {
        m_backendCtx->drawIndexedIndirect(backendBuf, AlignedByteOffsetForArgs);
      }
    }

    // ============================================================
    // ID3D11DeviceContext - Dispatch
    // ============================================================

    // A dispatch with its shader hash (as the GPU profiler and the shader
    // dumps name it), group counts, the views with their resources, and the
    // constant buffers; with dxup_trace_cbs.txt their contents go to
    // dxup_trace_<call>_cb<slot>.bin next to the DLL (immediate context only).
    void traceDispatch(const char* kind, UINT x = 0, UINT y = 0, UINT z = 0) {
      if (m_probing)
        return;
      const uint32_t call = m_device->diagTraceIndex.load(std::memory_order_relaxed) + 1;
      std::string line = kind;
      uint64_t hash = 0;
      if (auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader))
        if (auto* backend = cs->GetBackendShader())
          hash = backend->getBytecodeHash();
      line += formatTrace(" cs=%p hash=%016llx groups=%u,%u,%u", static_cast<void*>(m_state.cs.shader),
        static_cast<unsigned long long>(hash), x, y, z);
      for (UINT i = 0; i < 32; i++) {
        if (ID3D11ShaderResourceView* view = m_state.cs.srvs[i]) {
          ComPtr<ID3D11Resource> resource;
          view->GetResource(resource.GetAddressOf());
          line += formatTrace(" cs.t%u(%s = %s)", i, traceView(view, false).c_str(), describeTraceResource(resource.Get()).c_str());
        }
      }
      for (UINT i = 0; i < 8; i++) {
        if (ID3D11UnorderedAccessView* view = m_state.cs.uavs[i]) {
          ComPtr<ID3D11Resource> resource;
          view->GetResource(resource.GetAddressOf());
          line += formatTrace(" cs.u%u(%s = %s)", i, traceView(view, true).c_str(), describeTraceResource(resource.Get()).c_str());
        }
      }
      for (UINT i = 0; i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX; i++) {
        ID3D11Buffer* buffer = m_state.cs.constantBuffers[i];
        if (!buffer)
          continue;
        D3D11_BUFFER_DESC desc = {};
        buffer->GetDesc(&desc);
        line += formatTrace(" cs.cb%u(%p size=%u first=%u count=%u%s)", i, static_cast<void*>(buffer), desc.ByteWidth,
          m_state.cs.constantBufferFirst[i], m_state.cs.constantBufferCount[i],
          traceConstantBuffersEnabled() && dumpTraceBuffer(buffer, call, i) ? " dumped" : "");
      }
      traceCall(line);
    }

    // What a texture holds of the scene drawn smaller (d3d11_scene_scale.h).
    static const char* traceContents(ID3D11Resource* resource) {
      const SceneContents contents = static_cast<D3D11Texture2D*>(resource)->sceneContents;
      return contents == SceneContents::Scaled ? " SCALED" : contents == SceneContents::Uniform ? " cleared" : "";
    }

    static std::string describeTraceResource(ID3D11Resource* resource) {
      if (!resource)
        return "null";
      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      resource->GetType(&dim);
      char out[160];
      if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
        D3D11_TEXTURE2D_DESC d = {};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&d);
        sprintf_s(out, "tex2d %p %ux%u fmt=%u mips=%u arr=%u samples=%u bind=0x%x%s", static_cast<void*>(resource), d.Width, d.Height,
          static_cast<unsigned>(d.Format), d.MipLevels, d.ArraySize, d.SampleDesc.Count, d.BindFlags, traceContents(resource));
      } else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
        D3D11_TEXTURE3D_DESC d = {};
        static_cast<ID3D11Texture3D*>(resource)->GetDesc(&d);
        sprintf_s(out, "tex3d %ux%ux%u fmt=%u mips=%u bind=0x%x", d.Width, d.Height, d.Depth,
          static_cast<unsigned>(d.Format), d.MipLevels, d.BindFlags);
      } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        D3D11_BUFFER_DESC d = {};
        static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
        sprintf_s(out, "buf size=%u stride=%u usage=%u bind=0x%x misc=0x%x", d.ByteWidth, d.StructureByteStride,
          static_cast<unsigned>(d.Usage), d.BindFlags, d.MiscFlags);
      } else {
        sprintf_s(out, "res dim=%u", static_cast<unsigned>(dim));
      }
      return out;
    }

    // The buffer as the GPU work before it left it, into a file next to the
    // DLL. Immediate context only: a deferred one cannot read back.
    bool dumpTraceBuffer(ID3D11Buffer* buffer, uint32_t call, UINT slot) {
      if (m_isDeferred || m_probing)
        return false;
      D3D11_BUFFER_DESC desc = {};
      buffer->GetDesc(&desc);
      const UINT size = (std::min)(desc.ByteWidth, 65536u);
      D3D11_BUFFER_DESC stagingDesc = { size, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
      ComPtr<ID3D11Buffer> staging;
      if (!size || FAILED(m_device->CreateBuffer(&stagingDesc, nullptr, staging.GetAddressOf())))
        return false;
      char name[64];
      sprintf_s(name, "dxup_trace_%u_cb%u.bin", call, slot);
      m_probing = true;
      const D3D11_BOX box = { 0, 0, 0, size, 1, 1 };
      CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, buffer, 0, &box);
      bool written = false;
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (SUCCEEDED(Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        if (FILE* file = dxupOpenSibling(name, "wb")) {
          written = fwrite(mapped.pData, 1, size, file) == size;
          fclose(file);
        }
        Unmap(staging.Get(), 0);
      }
      m_probing = false;
      return written;
    }

    void STDMETHODCALLTYPE Dispatch(
        UINT ThreadGroupCountX,
        UINT ThreadGroupCountY,
        UINT ThreadGroupCountZ) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDispatch("Dispatch", ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
      if (m_sceneScale && !m_isDeferred)
        prepareSceneDispatch();
      const bool computePrepared = prepareComputePipeline();
      if (m_historyOn && !m_isDeferred)
        recordCall(RecordOp::Dispatch, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ, 0, !computePrepared);
      if (!computePrepared) return;
      flushPendingBufferUpdates();
      if (m_injectTaa)
        injectObserveDispatch();
      else if (injectRecording())
        recordInjectDispatch();
      rebindComputeDispatchState();
      if (upscalerNow() && m_overrides.upscalerAuto && !m_isDeferred)
        observeAutoTaa();
      if (upscalerNow() && dispatchUpscaler(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ))
        return;
      m_backendCtx->dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    }

    // Unreal Engine 4's temporal AA (TAAU) compute pass, as DXUP replaces it
    // with an upscaler: its scene color, depth, velocity and output slots,
    // and where its constants hold the view size and jitter (TAA parameters)
    // and ClipToPrevClip (View uniform buffer), in bytes from the bound range.
    struct UpscaleProfile {
      uint64_t shaderHash;
      UINT     colorSlot, depthSlot, velocitySlot, outputSlot;
      UINT     paramsBuffer, viewSizeOffset, jitterOffset;
      UINT     viewBuffer, clipToPrevClipOffset;
      // Profiles found by d3d11.upscalerAuto: the jitter's own buffer and
      // units, and a view size taken from the color texture.
      UINT     jitterBuffer = ~0u;
      float    jitterScale[2] = { 1.0f, 1.0f };
      bool     viewSizeFromTexture = false;
    };

    // d3d11.upscalerAuto: a full-screen draw's pixel shader textures and
    // render targets (AutoTaa::observeDraw).
    void observeAutoTaaDraw() {
      if (!m_autoTaa)
        m_autoTaa = std::make_unique<AutoTaa>();
      auto* ps = static_cast<D3D11PixelShader*>(m_state.ps.shader);
      IBackendShader* shader = ps ? ps->GetBackendShader() : nullptr;
      if (!shader || !m_state.om.renderTargets[0])
        return;
      if (m_autoTaa->state() != AutoTaa::State::Searching) {
        // A pixel shader pass found: its constants while they are read.
        if (m_autoTaa->wantsSnapshot(shader->getBytecodeHash()))
          snapshotAutoTaaConstants(m_state.ps);
        return;
      }
      if (m_autoTaa->sawDrawTaa())
        return;
      AutoTaa::TextureUse srvs[16];
      AutoTaa::TextureUse rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      size_t srvCount = 0, rtvCount = 0;
      auto describe = [](ID3D11Resource* resource, DXGI_FORMAT format, UINT slot, AutoTaa::TextureUse& use) {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        if (!resource)
          return false;
        resource->GetType(&dim);
        if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
          return false;
        D3D11_TEXTURE2D_DESC desc = {};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
        use.resource = resource;
        use.viewFormat = format;
        use.width = desc.Width;
        use.height = desc.Height;
        use.slot = slot;
        use.depth = (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
        return true;
      };
      const UINT srvEnd = (std::min)(m_state.ps.srvSlotEnd, UINT(16));
      for (UINT slot = 0; slot < srvEnd; slot++) {
        auto* view = static_cast<D3D11ShaderResourceView*>(m_state.ps.srvs[slot]);
        if (!view)
          continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
        view->GetDesc(&desc);
        if (describe(view->GetResourceRaw(), desc.Format, slot, srvs[srvCount]))
          srvCount++;
      }
      for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[slot]);
        if (!view)
          continue;
        D3D11_RENDER_TARGET_VIEW_DESC desc = {};
        view->GetDesc(&desc);
        if (describe(view->GetResourceRaw(), desc.Format, slot, rtvs[rtvCount]))
          rtvCount++;
      }
      if (srvCount >= 2 && rtvCount)
        m_autoTaa->observeDraw(shader->getBytecodeHash(), srvs, srvCount, rtvs, rtvCount);
    }

    // d3d11.upscalerAuto: the dispatch's textures and, while the detector
    // samples, its constant buffers as the worker sees them.
    void observeAutoTaa() {
      if (!m_autoTaa)
        m_autoTaa = std::make_unique<AutoTaa>();
      auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
      IBackendShader* shader = cs ? cs->GetBackendShader() : nullptr;
      if (!shader)
        return;
      const uint64_t hash = shader->getBytecodeHash();
      if (m_autoTaa->state() == AutoTaa::State::Searching) {
        AutoTaa::TextureUse srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX];
        AutoTaa::TextureUse uavs[D3D11_1_UAV_SLOT_COUNT_MAX];
        size_t srvCount = 0, uavCount = 0;
        auto describe = [](ID3D11Resource* resource, DXGI_FORMAT format, UINT slot, AutoTaa::TextureUse& use) {
          D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
          if (!resource)
            return false;
          resource->GetType(&dim);
          if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
            return false;
          D3D11_TEXTURE2D_DESC desc = {};
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
          use.resource = resource;
          use.viewFormat = format;
          use.width = desc.Width;
          use.height = desc.Height;
          use.slot = slot;
          use.depth = (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
          return true;
        };
        const UINT srvEnd = (std::min)(m_state.cs.srvSlotEnd, UINT(D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX));
        for (UINT slot = 0; slot < srvEnd; slot++) {
          auto* view = static_cast<D3D11ShaderResourceView*>(m_state.cs.srvs[slot]);
          if (!view)
            continue;
          D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
          view->GetDesc(&desc);
          if (describe(view->GetResourceRaw(), desc.Format, slot, srvs[srvCount]))
            srvCount++;
        }
        const UINT uavEnd = (std::min)(m_state.cs.uavSlotEnd, UINT(D3D11_1_UAV_SLOT_COUNT_MAX));
        for (UINT slot = 0; slot < uavEnd; slot++) {
          auto* view = static_cast<D3D11UnorderedAccessView*>(m_state.cs.uavs[slot]);
          if (!view)
            continue;
          D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
          view->GetDesc(&desc);
          if (describe(view->GetResourceRaw(), desc.Format, slot, uavs[uavCount]))
            uavCount++;
        }
        m_autoTaa->observeDispatch(hash, srvs, srvCount, uavs, uavCount);
      } else if (m_autoTaa->wantsSnapshot(hash)) {
        snapshotAutoTaaConstants(m_state.cs);
      }
    }

    // The TAA pass's constant buffers as the worker sees them, for the
    // analysis (jitter, view size, ClipToPrevClip).
    template<typename Stage>   // ShaderStageState, declared further down
    void snapshotAutoTaaConstants(const Stage& stage) {
      {
        struct Range { d3d12::D3D12BackendBuffer* buffer; UINT offset, size; };
        std::vector<Range> ranges(D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX);
        const UINT cbEnd = (std::min)(stage.cbSlotEnd, UINT(D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX));
        for (UINT slot = 0; slot < cbEnd; slot++) {
          ID3D11Buffer* buffer = stage.constantBuffers[slot];
          ranges[slot] = { buffer ? static_cast<d3d12::D3D12BackendBuffer*>(getBackendBuffer(buffer)) : nullptr,
                           stage.constantBufferFirst[slot] * 16, stage.constantBufferCount[slot] * 16 };
        }
        auto sink = m_autoTaa->sink();
        const uint64_t frame = m_autoTaa->frameIndex();
        m_backendCtx->executeOnBackend([sink, frame, ranges](IBackendContext*) {
          taa_auto::FrameSnapshot snapshot(ranges.size());
          for (size_t slot = 0; slot < ranges.size(); slot++) {
            const Range& range = ranges[slot];
            if (!range.buffer)
              continue;
            const auto* data = static_cast<const uint8_t*>(range.buffer->getPersistentMappedData());
            const BufferDesc& desc = range.buffer->getDesc();
            const uint64_t dataSize = desc.dataSize ? desc.dataSize : desc.size;
            if (!data || range.offset >= dataSize)
              continue;
            uint64_t size = dataSize - range.offset;
            if (range.size)
              size = (std::min)(size, uint64_t(range.size));
            size = (std::min)(size, uint64_t(8192));
            snapshot[slot].assign(data + range.offset, data + range.offset + size);
          }
          std::lock_guard<std::mutex> lock(sink->mutex);
          sink->frames.push_back(std::move(snapshot));
          sink->frameIndex.push_back(frame);
        });
      }
    }

    // DXUP's Direct3D 9 layer (DXUPWriteBuffer): bytes into a dynamic
    // buffer where the application would write them after
    // Map(WRITE_NO_OVERWRITE), written by the worker thread; the rest of the
    // last 64-byte line inside the buffer becomes zeros.
    HRESULT WriteDynamicBuffer(ID3D11Buffer* buffer, UINT offset, const void* data, UINT size) {
      DXUP_CONTEXT_MT_GUARD;
      if (m_isDeferred || !buffer || !data)
        return E_INVALIDARG;
      auto* tracked = static_cast<D3D11Buffer*>(buffer);
      const D3D11_BUFFER_DESC& desc = tracked->GetDescRef();
      if (desc.Usage != D3D11_USAGE_DYNAMIC || uint64_t(offset) + size > desc.ByteWidth)
        return E_INVALIDARG;
      IBackendBuffer* backend = getBackendBuffer(tracked);
      if (!backend)
        return E_INVALIDARG;
      const uint64_t lineEnd = (std::min)((uint64_t(offset) + size + 63) & ~uint64_t(63), uint64_t(desc.ByteWidth));
      m_backendCtx->writeMappedBuffer(backend, offset, data, size, size_t(lineEnd - offset));
      return S_OK;
    }

    // The same with the bytes from fn on the worker thread (DXUPWriteBufferWith).
    HRESULT WriteDynamicBufferWith(ID3D11Buffer* buffer, UINT offset, UINT size, IBackendContext::WriteFn fn, void* user,
                                   IBackendContext::PackFn pack, void* packUser, UINT dataSize) {
      DXUP_CONTEXT_MT_GUARD;
      if (m_isDeferred || !fn)
        return E_INVALIDARG;
      IBackendBuffer* backend = nullptr;
      if (buffer) {
        auto* tracked = static_cast<D3D11Buffer*>(buffer);
        const D3D11_BUFFER_DESC& desc = tracked->GetDescRef();
        if (desc.Usage != D3D11_USAGE_DYNAMIC || uint64_t(offset) + size > desc.ByteWidth)
          return E_INVALIDARG;
        backend = getBackendBuffer(tracked);
        if (!backend)
          return E_INVALIDARG;
      }
      m_backendCtx->writeMappedBufferWith(backend, offset, size, fn, user, pack, packUser, dataSize);
      return S_OK;
    }

    // At each Present of the swap chain (application thread).
    void NoteFramePresented() {
      DXUP_CONTEXT_MT_GUARD;
      m_upscaler = upscalerLive();
      if (upscalerNow() && !m_isDeferred && !m_injectTaa)
        m_upscalerFrames++;
      // The in-game menu's status line.
      if (!m_isDeferred) {
        UpscalerMode mode = UpscalerMode::Off;
        if (upscalerNow()) {
          if (m_gameTaaReplaced)
            mode = UpscalerMode::GameTaa;
          else if (!m_injectTaa && m_autoTaa && (m_autoTaa->sawDrawTaa() || m_autoTaa->state() == AutoTaa::State::Failed))
            mode = UpscalerMode::GameTaaKept;
          else if (m_injectTaa)
            mode = m_injectTaa->state() == InjectTaa::State::Active || m_injectTaa->stillUpscaling() ? UpscalerMode::Own
                 : m_injectTaa->state() == InjectTaa::State::Calibrating ? UpscalerMode::MeasuringCamera
                 : UpscalerMode::LookingForScene;
          else if (m_overrides.upscalerAuto)
            mode = UpscalerMode::LookingForTaa;
        }
        liveNoteUpscalerMode(mode);
        m_gameTaaReplaced = false;
      }
      if (m_historyOn && !m_isDeferred) {
        m_history.nextFrame();
        logDroppedDraws();
      }
      if (m_autoTaa)
        m_autoTaa->endFrame();
      if (m_injectTaa) {
        if (m_injectTaa->atPresent())
          runInjectedPass();
        m_injectTaa->endFrame();
        m_injectOpaqueTaken = false;
        m_injectOpaqueCaptures = 0;
        m_injectSceneTargets.clear();
      }
      nextSceneFrame();
      m_injectHudlessTaken = false;
      if (m_injectCaptureUsed)
        m_backendCtx->executeOnBackend([](IBackendContext* backend) {
          static_cast<d3d12::D3D12BackendContext*>(backend)->noteMotionFramePresented();
        });
    }

    // ---- Draw history (glitch reports) ----
    // With saved frames on (dxup_frame_dump.txt), each draw, dispatch and
    // clear of the immediate context leaves a compact record, and the last
    // frames' records stay. When the swap chain sees a frame flicker, it
    // logs the records of that frame against the frame before: draws only
    // one of them has, and draws whose shaders, targets, textures, constant
    // buffers or states changed; that names the draw behind the glitch.
    // Objects are named by their addresses, shaders by bytecode hash (as
    // the shader dumps name them).
    DrawHistory m_history;
    bool        m_historyOn = d3d11GlitchReportsEnabled();

    template <typename Shader>
    static uint64_t shaderHash(ID3D11DeviceChild* shader) {
      IBackendShader* backend = shader ? reinterpret_cast<Shader*>(shader)->GetBackendShader() : nullptr;
      return backend ? backend->getBytecodeHash() : 0;
    }

    bool prepareRecorded(RecordOp op, uint32_t count, uint32_t instances, uint32_t start, int32_t base) {
      m_dropReason = DropNone;
      // Without a topology the native runtime draws nothing.
      const bool drawsNothing = m_state.ia.topology == D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED && op != RecordOp::Dispatch;
      if (m_sceneScale && !m_isDeferred && !drawsNothing)
        prepareSceneDraw(op == RecordOp::Draw || op == RecordOp::DrawIndexed ? count * instances : UINT_MAX);
      const bool prepared = !drawsNothing && preparePipeline();
      if (drawsNothing)
        m_dropReason = DropNoTopology;
      if (m_historyOn && !m_isDeferred) {
        recordCall(op, count, instances, start, base, !prepared);
        if (!prepared)
          m_droppedDraws[m_dropReason]++;
      }
      return prepared;
    }

    // Draws not drawn (glitch reports): no vertex shader bound, a pipeline
    // that failed to compile, one still compiling (d3d11.asyncShaders).
    enum DropReason : uint32_t { DropNone, DropNoVertexShader, DropPipelineFailed, DropPipelinePending, DropNoTopology, DropReasons };
    DropReason m_dropReason = DropNone;
    uint32_t   m_droppedDraws[DropReasons] = {};
    ReportThrottle m_droppedFrames;

    // NaN and infinity the game puts into constant buffers, and NaN in GPU
    // results it reads back (glitch reports): either shows as black or
    // missing pixels, and spreads through the game's own math (exposure,
    // LOD biases) into later frames.
    uint32_t m_nonFiniteUploads = 0, m_nanReadbacks = 0;
    ReportThrottle m_nonFiniteFrames;
    std::unordered_set<ID3D11Resource*> m_nonFiniteLogged;

    void checkConstants(ID3D11Resource* buffer, const float* values, UINT count) {
      if (!values)
        return;
      for (UINT i = 0; i < count; i++) {
        if (std::isfinite(values[i]))
          continue;
        m_nonFiniteUploads++;
        if (m_nonFiniteLogged.size() < 16 && m_nonFiniteLogged.insert(buffer).second) {
          std::string which;
          for (UINT j = i; j < count && which.size() < 200; j++) {
            if (std::isfinite(values[j]))
              continue;
            char text[48];
            snprintf(text, sizeof(text), " [%u].%c=%g", j / 4, "xyzw"[j % 4], values[j]);
            which += text;
          }
          logMessage(LogLevel::Warn, "glitch: constant buffer %p written with NaN or infinity:%s", static_cast<void*>(buffer),
            which.c_str());
        }
        return;
      }
    }

    void checkReadback(ID3D11Resource* resource, const void* data, UINT rowPitch, UINT rows, UINT width, DXGI_FORMAT format,
                       bool buffer) {
      checkReadbackForNan(m_nanReadbacks, resource, data, rowPitch, rows, width, format, buffer);
    }

    // Per present (the history's frame is the present's number, as the swap
    // chain's frame dumps count them).
    void logDroppedDraws() {
      if (auto* backend = m_device->GetBackend())
        m_droppedDraws[DropPipelineFailed] += backend->takeFailedPipelineDraws();
      if (m_nonFiniteUploads) {
        if (m_nonFiniteFrames.next())
          logMessage(LogLevel::Warn, "glitch: present %u: %u constant buffer writes with NaN or infinity%s", m_history.frame(),
            m_nonFiniteUploads, m_nonFiniteFrames.suffix());
        m_nonFiniteUploads = 0;
      }
      uint32_t total = 0;
      for (uint32_t i = 1; i < DropReasons; i++)
        total += m_droppedDraws[i];
      total += m_droppedDraws[DropNone];   // dropped for another reason
      if (!total)
        return;
      if (m_droppedFrames.next()) {
        static const char* const kReasons[DropReasons] = { "other", "without vertex shader",
          "pipeline failed to compile (see the error above)", "pipeline still compiling (d3d11.asyncShaders)" };
        std::string reasons;
        for (uint32_t i = 0; i < DropReasons; i++) {
          if (!m_droppedDraws[i])
            continue;
          char text[96];
          snprintf(text, sizeof(text), "%s%u %s", reasons.empty() ? "" : ", ", m_droppedDraws[i], kReasons[i]);
          reasons += text;
        }
        logMessage(LogLevel::Warn, "glitch: present %u: %u draws not drawn (%s)%s", m_history.frame(), total, reasons.c_str(),
          m_droppedFrames.suffix());
      }
      std::memset(m_droppedDraws, 0, sizeof(m_droppedDraws));
    }

    void recordCall(RecordOp op, uint32_t count, uint32_t instances, uint32_t start, int32_t base, bool dropped) {
      DrawRecord r;
      r.op = op;
      r.dropped = dropped;
      r.count = count;
      r.instances = instances;
      r.start = start;
      r.base = base;
      const bool compute = op == RecordOp::Dispatch;
      const ShaderStageState& stage = compute ? m_state.cs : m_state.ps;
      if (compute) {
        r.ps = shaderHash<D3D11ComputeShader>(m_state.cs.shader);
      } else {
        r.vs = shaderHash<D3D11VertexShader>(m_state.vs.shader);
        r.ps = shaderHash<D3D11PixelShader>(m_state.ps.shader);
        r.targets = uint8_t(m_state.om.numRenderTargets);
        r.target = m_state.om.renderTargets[0];
        r.swapChainTarget = isSwapChainView(m_state.om.renderTargets[0]);
        r.depth = m_state.om.depthStencilView;
        describeImageView(getBackendRTV(m_state.om.renderTargets[0]), r.width, r.height, r.format);
        if (!r.width && m_state.om.depthStencilView)
          describeImageView(getBackendDSV(m_state.om.depthStencilView), r.width, r.height, r.format);
        r.cb[0] = m_state.vs.constantBuffers[0];
        r.cbFirst[0] = m_state.vs.constantBufferFirst[0];
        r.blend = m_state.om.blendState;
        r.depthState = m_state.om.depthStencilState;
        r.raster = m_state.rs.state;
        r.stencilRef = m_state.om.stencilRef;
        if (m_state.rs.numViewports) {
          r.viewport[0] = m_state.rs.viewports[0].Width;
          r.viewport[1] = m_state.rs.viewports[0].Height;
        }
      }
      r.cb[1] = stage.constantBuffers[0];
      r.cbFirst[1] = stage.constantBufferFirst[0];
      for (uint32_t slot = 0; slot < 4; slot++) {
        r.srv[slot] = stage.srvs[slot];
        describeImageView(getBackendImageSRV(stage.srvs[slot]), r.srvWidth[slot], r.srvHeight[slot], r.srvFormat[slot]);
      }
      m_history.add(r);
    }

    void recordClear(RecordOp op, ID3D11View* view, IBackendImageView* backendView, const float value[4]) {
      DrawRecord r;
      r.op = op;
      r.target = view;
      r.swapChainTarget = isSwapChainView(view);
      describeImageView(backendView, r.width, r.height, r.format);
      std::memcpy(r.value, value, sizeof(r.value));
      m_history.add(r);
    }

    // A view of a swap chain buffer (they carry kDxupSwapChainBufferGuid).
    static bool isSwapChainView(ID3D11View* view) {
      if (!view)
        return false;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(resource.GetAddressOf());
      UINT marker = 0, size = sizeof(marker);
      return resource && SUCCEEDED(resource->GetPrivateData(kDxupSwapChainBufferGuid, &size, &marker)) && marker;
    }

  public:
    // The frames' calls, for the swap chain's glitch reports.
    DrawHistory* DrawHistoryOrNull() { return m_historyOn && !m_isDeferred ? &m_history : nullptr; }

    // d3d11.upscalerInject: a draw is seen before it is recorded. Scene
    // draws get the jittered viewport and hand the camera constants over
    // once a frame; other draws may be where the upscaler goes in.
    // d3d11.upscaler, or what DXUP's in-game menu set (0 off).
    // The upscaler in use: d3d11.upscaler, or what DXUP's in-game menu set.
    // Read on every draw, so kept in m_upscaler and taken anew at each
    // Present (NoteFramePresented) and command list (FinishCommandList).
    uint32_t upscalerNow() const { return m_upscaler; }
    uint32_t upscalerLive() const {
      return uint32_t(liveInt(LiveSetting::Upscaler, int32_t(m_overrides.upscaler)));
    }

    void ensureInjectTaa() {
      if (m_injectTaa)
        return;
      m_injectTaa = std::make_unique<InjectTaa>();
      logMessage(LogLevel::Warn, "upscalerInject: looking for the scene");
      // d3d11.upscalerQuality: the render size's share of the output, and
      // as many jitter phases as cover each output pixel.
      static const float kRatios[5] = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };
      const float ratio = kRatios[(std::min)(m_overrides.upscalerQuality, 4u)];
      m_injectTaa->setJitterPhases(uint32_t(8.0f * ratio * ratio + 0.5f));
      auto coverage = m_injectTaa->replayCoverage();
      m_backendCtx->executeOnBackend([coverage](IBackendContext* backend) {
        static_cast<d3d12::D3D12BackendContext*>(backend)->setMotionCoverageSink(coverage);
      });
    }

    void injectObserveDraw() {
      ensureInjectTaa();
      if (m_injectTaa->state() == InjectTaa::State::Failed) {
        if (m_injectViewportJittered)
          setInjectJitter(false);
        setInjectCapture(false);
        return;
      }
      injectTrace("draw");
      fillInjectEvent(m_injectScratch);
      injectObserveEvent(m_injectScratch, nullptr);
      if (m_injectTraceFile)
        std::fprintf(m_injectTraceFile, "  -> state %d still %d ready %d inserted %d jitter %d capture %d\n",
          int(m_injectTaa->state()), m_injectTaa->stillUpscaling() ? 1 : 0, m_injectReady->load() ? 1 : 0,
          m_injectTaa->inserted() ? 1 : 0, m_injectViewportJittered ? 1 : 0, m_injectCapture ? 1 : 0);
    }

    // The bound draw state as the upscaler looks at it (and as deferred
    // contexts record it, recordInjectEvent).
    void fillInjectEvent(RecordedInjectEvent& e) const {
      e.kind = RecordedInjectEvent::Kind::Draw;
      auto* dsvView = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView);
      e.depth = dsvView ? dsvView->GetResourceRaw() : nullptr;
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]);
        e.targets[i] = view ? view->GetResourceRaw() : nullptr;
      }
      auto* rtv = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[0]);
      e.swapChainTarget = rtv && isSwapChainView(rtv);
      // The default state: depth test LESS, depth writes on.
      D3D11_DEPTH_STENCIL_DESC ds = {};
      ds.DepthEnable = TRUE;
      ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      ds.DepthFunc = D3D11_COMPARISON_LESS;
      if (m_state.om.depthStencilState)
        m_state.om.depthStencilState->GetDesc(&ds);
      e.depthEnable = ds.DepthEnable != FALSE;
      e.depthWrite = ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
      e.depthFunc = ds.DepthFunc;
      D3D11_BLEND_DESC blend = {};
      if (m_state.om.blendState)
        m_state.om.blendState->GetDesc(&blend);
      e.blend = blend.RenderTarget[0].BlendEnable != FALSE;
      e.hash = 0;
      if (auto* ps = static_cast<D3D11PixelShader*>(m_state.ps.shader))
        e.hash = ps->GetBackendShader() ? ps->GetBackendShader()->getBytecodeHash() : 0;
      else if (auto* vs = static_cast<D3D11VertexShader*>(m_state.vs.shader))
        e.hash = vs->GetBackendShader() ? vs->GetBackendShader()->getBytecodeHash() : 0;
      e.reads.clear();
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = m_state.ps.srvMask[word]; bits; bits &= bits - 1) {
          if (ID3D11Resource* resource = m_state.ps.srvResources[word * 64 + lowestSetBit(bits)])
            e.reads.push_back(resource);
        }
      }
    }

    static bool eventReads(const RecordedInjectEvent& e, ID3D11Resource* resource) {
      return resource && std::find(e.reads.begin(), e.reads.end(), resource) != e.reads.end();
    }

    // A draw as the upscaler sees it: the immediate context's own (decision
    // null: jitter and capture go to the bound state at once) or one a
    // command list recorded (what it gets goes into the decision, DXUP's
    // backend work into m_injectSink).
    void injectObserveEvent(const RecordedInjectEvent& e, d3d12::D3D12BackendContext::DeferredInjectDecision* decision) {
      // The frame without its interface: the back buffer before the first
      // blended draw into it after the upscaler's place (post-processing
      // writes it opaque, the interface blends). For d3d11.upscalerQuality
      // and frame generation.
      if ((upscalerQualityNow() != 0 || m_overrides.frameGeneration) && m_injectTaa->inserted())
        watchHudless(e.targets[0], e.swapChainTarget, e.blend);
      // (d3d11.upscalerQuality: the back buffer drawn with the window's size?)
      if (!decision && e.swapChainTarget && upscalerQualityNow() != 0 && !m_injectSceneSizeNoted && m_state.rs.numViewports)
        checkSceneViewport(e.targets[0]);
      const bool greater = e.depthFunc == D3D11_COMPARISON_GREATER || e.depthFunc == D3D11_COMPARISON_GREATER_EQUAL;
      const bool scene = m_injectTaa->observeDraw(e.depth, e.targets[0], e.depthEnable, greater);
      if (scene) {
        m_injectTaa->noteSceneDraw();
        // Scene-depth draws after the upscaler (interface) are not jittered,
        // except those testing for equal depth: they draw the scene's own
        // geometry again (Trine 4's glow mask) and match the jittered depth
        // only with the same jitter (else the test fails on part of the
        // pixels, a different part each frame: flickering glow).
        const bool equalDepth = e.depthFunc == D3D11_COMPARISON_EQUAL || e.depthFunc == D3D11_COMPARISON_LESS_EQUAL
          || e.depthFunc == D3D11_COMPARISON_GREATER_EQUAL;
        const bool jitter = (m_injectTaa->state() == InjectTaa::State::Active || m_injectTaa->stillUpscaling()
            || m_injectTaa->upscalingWhileMeasuring())
          && (!m_injectTaa->inserted() || (equalDepth && !e.swapChainTarget))
          && m_injectReady->load(std::memory_order_relaxed);
        // Recorded for the motion of moving objects: the jittered scene
        // draws before the upscaler's place (while the camera is measured
        // too: it is measured against them).
        const bool calibrating = m_injectTaa->state() == InjectTaa::State::Calibrating;
        const bool capture = (jitter || calibrating) && !m_injectTaa->inserted();
        if (decision) {
          decision->jittered = jitter;
          if (jitter)
            injectJitterValue(decision->jitter);
          decision->capture = capture;
          decision->frame = m_injectTaa->frame();
        } else {
          const bool scaled = m_sceneDrawScaled;
          if (jitter != m_injectViewportJittered || scaled != m_injectViewportScaled
           || (jitter && m_injectJitterFrame != m_injectTaa->frame()))
            setInjectJitter(jitter, scaled);
          setInjectCapture(capture);
        }
        if (jitter && !m_injectTaa->inserted())
          injectWatchTransparency(e);
        if (const uint32_t wanted = m_injectTaa->cameraSlotsWanted()) {
          if (decision) {
            for (const auto& camera : e.cameras) {
              if ((wanted & (1u << camera.first)) && camera.first < taa_inject::CameraStore::kSlots) {
                m_injectTaa->cameras()->put(camera.first, m_injectTaa->frame(), camera.second);
                m_injectTaa->cameraSlotTaken(camera.first);
              }
            }
          } else {
            snapshotInjectCameras(wanted);
          }
        }
        return;
      }
      ID3D11Resource* color = m_injectTaa->color();
      if (!decision) {
        setInjectCapture(false);
        if (m_injectViewportJittered || m_sceneDrawScaled != m_injectViewportScaled)
          setInjectJitter(false, m_sceneDrawScaled);
      }
      if (m_injectTaa->wantsColorReads() && eventReads(e, color))
        m_injectTaa->noteColorRead(e.hash);
      if (m_injectTaa->wantsLitWrites() && e.targets[0] && !e.swapChainTarget && eventReads(e, color))
        m_injectTaa->noteLitWrite(injectLitTarget(e.targets[0], color));
      const bool insertNow = m_injectTaa->beforeOtherEvent(e.hash);
      if (insertNow)
        runInjectedPass();
    }

    // ---- d3d11.upscalerQuality inside the game's targets (d3d11_scene_scale.h) ----

    static D3D11Texture2D* texture2DOf(ID3D11Resource* resource) {
      if (!resource)
        return nullptr;
      D3D11_RESOURCE_DIMENSION dim;
      resource->GetType(&dim);
      return dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D ? static_cast<D3D11Texture2D*>(resource) : nullptr;
    }

    // A texture's contents brought to the whole of it, or into the part the
    // scene is drawn into.
    void rescaleScene(D3D11Texture2D* texture, bool up) {
      const float factor = up ? texture->sceneFactor : m_sceneScale->factor();
      if (IBackendImage* image = factor < 1.0f ? getBackendImage(texture) : nullptr) {
        m_backendCtx->executeOnBackend([image, factor, up](IBackendContext* backend) {
          static_cast<d3d12::D3D12BackendContext*>(backend)->rescaleContents(image, factor, up);
        });
      }
      setSceneContents(texture, !up);
    }

    void setSceneContents(D3D11Texture2D* texture, bool scaled) {
      texture->sceneContents = scaled ? SceneContents::Scaled : SceneContents::Full;
      texture->sceneFactor = scaled ? m_sceneScale->factor() : 1.0f;
    }

    // Before something reads (or writes a part of) the resource as the game
    // knows it; whole: what is written replaces all of it.
    void sceneWhole(ID3D11Resource* resource, bool whole = false) {
      if (!m_sceneScale || m_isDeferred)
        return;
      D3D11Texture2D* texture = texture2DOf(resource);
      if (!texture || texture->sceneContents == SceneContents::Full)
        return;
      if (texture->sceneContents == SceneContents::Scaled && !whole)
        rescaleScene(texture, true);
      texture->sceneContents = SceneContents::Full;
    }

    template <typename View>
    void sceneCleared(const View* view) {
      if (!m_sceneScale || m_isDeferred || view->mipSlice())
        return;
      D3D11Texture2D* texture = texture2DOf(view->GetResourceRaw());
      if (texture && texture->GetDescRef().ArraySize == 1)
        texture->sceneContents = SceneContents::Uniform;
    }

    // A whole texture copied: the contents go along, except to the CPU.
    void sceneCopied(ID3D11Resource* dst, ID3D11Resource* src) {
      if (!m_sceneScale || m_isDeferred)
        return;
      D3D11Texture2D* to = texture2DOf(dst);
      D3D11Texture2D* from = texture2DOf(src);
      if (from && from->sceneContents == SceneContents::Scaled
       && (!to || to->GetDescRef().Usage != D3D11_USAGE_DEFAULT || !m_sceneScale->fits(to->GetDescRef()) || to->IsSwapChainBuffer()))
        sceneWhole(src);
      if (to) {
        to->sceneContents = from ? from->sceneContents : SceneContents::Full;
        to->sceneFactor = from ? from->sceneFactor : 1.0f;
      }
    }

    // The textures with scaled contents a stage's shader reads.
    struct SceneReads {
      std::array<D3D11Texture2D*, 32> textures = {};
      uint32_t count = 0;
    };
    template <typename Stage>
    void sceneReadsOf(const Stage& state, const IBackendShader& shader, SceneReads& reads, std::vector<d3d12::dxbc::ScaledTexture>& slots) {
      const uint64_t* declared = shader.getShaderResourceSlots();
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = state.srvMask[word] & (declared ? declared[word] : ~0ull); bits; bits &= bits - 1) {
          const UINT slot = word * 64 + lowestSetBit(bits);
          D3D11Texture2D* texture = texture2DOf(state.srvResources[slot]);
          if (!texture || texture->sceneContents != SceneContents::Scaled)
            continue;
          const auto* view = static_cast<D3D11ShaderResourceView*>(state.srvs[slot]);
          if (view->firstMip())
            continue;
          // (Drawn at a share that is not in use any more, or one too many;
          // read along with its smaller mips, which are whole.)
          if (view->manyMips() || texture->sceneFactor != m_sceneScale->factor() || reads.count == reads.textures.size()) {
            sceneWhole(texture);
            continue;
          }
          slots.push_back({ slot, texture->GetDescRef().Width, texture->GetDescRef().Height });
          reads.textures[reads.count++] = texture;
        }
      }
    }

    // The samplers of a stage that read a border color beyond a texture.
    template <typename Stage>
    static void sceneBordersOf(const Stage& state, d3d12::dxbc::ScaledSpace& space) {
      space.borderSamplers[0] = space.borderSamplers[1] = 0;
      for (UINT slot = 0; slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT && !space.reads.empty(); slot++) {
        const auto* sampler = static_cast<D3D11SamplerState*>(state.samplers[slot]);
        for (int axis = 0; sampler && axis < 2; axis++)
          space.borderSamplers[axis] |= uint32_t(sampler->readsBorder(axis)) << slot;
      }
    }

    // A full-screen pass that replaces all of a color target: what was in it
    // does not matter.
    bool sceneReplaced(UINT target, const D3D11_TEXTURE2D_DESC& desc, uint32_t vertices) const {
      if (vertices > 6 || m_state.om.depthStencilView || !m_state.rs.numViewports)
        return false;
      if (m_state.om.blendState) {
        D3D11_BLEND_DESC blend = {};
        m_state.om.blendState->GetDesc(&blend);
        const auto& rt = blend.RenderTarget[blend.IndependentBlendEnable ? target : 0];
        if (rt.BlendEnable || rt.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL)
          return false;
      }
      const auto covers = [&](float left, float top, float right, float bottom) {
        return left <= 0.0f && top <= 0.0f && right >= float(desc.Width) && bottom >= float(desc.Height);
      };
      const auto& viewport = m_state.rs.viewports[0];
      if (!covers(viewport.TopLeftX, viewport.TopLeftY, viewport.TopLeftX + viewport.Width, viewport.TopLeftY + viewport.Height))
        return false;
      if (!rasterizerScissorEnabled())
        return true;
      const auto& scissor = m_state.rs.scissorRects[0];
      return m_state.rs.numScissorRects && covers(float(scissor.left), float(scissor.top), float(scissor.right), float(scissor.bottom));
    }

    // The game's TAA pass, which DXUP's upscaler takes the place of.
    bool sceneUpscalerPass(const IBackendShader* shader) const {
      if (!shader || !upscalerNow())
        return false;
      const uint64_t hash = shader->getBytecodeHash();
      const AutoTaa::Profile* found = m_autoTaa ? m_autoTaa->profile() : nullptr;
      return (found && found->shaderHash == hash) || (m_overrides.upscalerBuiltin && findUpscaleProfile(hash, m_overrides.upscalerShader));
    }

    void setSceneShader(ShaderStage stage, const ScaledShader* shader) {
      const ScaledShader*& bound = m_sceneShaders[uint32_t(stage)];
      if (shader && !shader->shader)
        shader = nullptr;
      if (bound == shader)
        return;
      bound = shader;
      if (stage == ShaderStage::Compute)
        m_computePipelineDirty = true;
      else
        markPipelineDirty();
    }

    // (target: one of the textures drawn into.)
    void setSceneViewport(bool scaled, const D3D11_TEXTURE2D_DESC* target = nullptr) {
      const bool other = scaled && (target->Width != m_sceneTarget[0] || target->Height != m_sceneTarget[1]);
      if (other) {
        m_sceneTarget[0] = target->Width;
        m_sceneTarget[1] = target->Height;
      }
      if (scaled == m_injectViewportScaled && !other)
        return;
      m_injectScale = m_sceneScale->factor();
      setInjectJitter(m_injectViewportJittered, scaled);
      applyRasterizerScissorState();
    }

    // Before a draw's pipeline is looked up: whether it is drawn scaled, its
    // targets' contents made to fit, its shaders chosen.
    void prepareSceneDraw(uint32_t vertices) {
      SceneScale& scene = *m_sceneScale;
      const IBackendShader* ps = m_state.ps.shader ? backendShaderOf(ShaderStage::Pixel, m_state.ps.shader) : nullptr;
      if (sceneUpscalerPass(ps)) {
        for (uint32_t stage = 0; stage < uint32_t(ShaderStage::Compute); stage++)
          setSceneShader(ShaderStage(stage), nullptr);
        m_sceneDrawScaled = false;
        setSceneViewport(false);
        return;
      }
      struct Target { D3D11Texture2D* texture; UINT index; };
      std::array<Target, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT + 1> targets = {};
      uint32_t targetCount = 0;
      bool fits = true, scaled = false;
      const UINT active = getActiveRenderTargetCount();
      for (UINT i = 0; i < active; i++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]);
        D3D11Texture2D* texture = view ? texture2DOf(view->GetResourceRaw()) : nullptr;
        // A full-screen pass into a texture with mips makes the first level of
        // a pyramid: whole, as the others are.
        if (view && (!texture || texture->IsSwapChainBuffer() || !scene.fits(texture->GetDescRef()) || view->mipSlice()
         || (texture->GetDescRef().MipLevels > 1 && sceneReplaced(i, texture->GetDescRef(), vertices))))
          fits = false;
        if (!texture || view->mipSlice())
          continue;
        targets[targetCount++] = { texture, i };
        if (texture->sceneContents == SceneContents::Scaled && texture->sceneFactor != scene.factor())
          sceneWhole(texture);
        scaled |= texture->sceneContents == SceneContents::Scaled;
      }
      if (auto* dsv = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView)) {
        D3D11_DEPTH_STENCIL_DESC state = {};
        state.DepthEnable = TRUE;
        if (m_state.om.depthStencilState)
          m_state.om.depthStencilState->GetDesc(&state);
        if (state.DepthEnable || state.StencilEnable) {
          D3D11Texture2D* texture = texture2DOf(dsv->GetResourceRaw());
          if (!texture || !scene.fits(texture->GetDescRef()) || dsv->mipSlice())
            fits = false;
          if (texture && !dsv->mipSlice()) {
            targets[targetCount++] = { texture, ~0u };
            scaled |= static_cast<ID3D11Resource*>(texture) == scene.depth() || texture->sceneContents == SceneContents::Scaled;
            if (state.DepthEnable)
              scene.noteDepth(texture);
          }
        }
      }

      // What its shaders read.
      const std::array<std::pair<ShaderStage, ID3D11DeviceChild*>, 5> shaders = { {
        { ShaderStage::Vertex, m_state.vs.shader }, { ShaderStage::Hull, m_state.hs.shader }, { ShaderStage::Domain, m_state.ds.shader },
        { ShaderStage::Geometry, m_state.gs.shader }, { ShaderStage::Pixel, m_state.ps.shader } } };
      const auto stateOf = [&](ShaderStage stage) -> const ShaderStageState& {
        return stage == ShaderStage::Vertex ? m_state.vs : stage == ShaderStage::Hull ? m_state.hs : stage == ShaderStage::Domain ? m_state.ds
             : stage == ShaderStage::Geometry ? m_state.gs : m_state.ps;
      };
      std::array<SceneReads, 5> reads = {};
      std::array<d3d12::dxbc::ScaledSpace, 5>& spaces = m_sceneSpaces;
      for (uint32_t i = 0; i < shaders.size(); i++) {
        spaces[i].scale = scene.factor();
        spaces[i].reads.clear();
        spaces[i].stores.clear();
        if (const IBackendShader* shader = shaders[i].second ? backendShaderOf(shaders[i].first, shaders[i].second) : nullptr)
          sceneReadsOf(stateOf(shaders[i].first), *shader, reads[i], spaces[i].reads);
        sceneBordersOf(stateOf(shaders[i].first), spaces[i]);
        scaled |= reads[i].count != 0;
      }
      scaled = scaled && scene.drawing() && fits && targetCount;

      for (uint32_t i = 0; i < targetCount; i++) {
        D3D11Texture2D* texture = targets[i].texture;
        if (texture->sceneContents == (scaled ? SceneContents::Scaled : SceneContents::Full))
          continue;
        if (texture->sceneContents != SceneContents::Uniform
         && !(targets[i].index != ~0u && sceneReplaced(targets[i].index, texture->GetDescRef(), vertices)))
          rescaleScene(texture, !scaled);
        setSceneContents(texture, scaled);
      }
      // Unordered access views beside the targets: typed textures of the
      // scene's shape go along, others get what they hold made whole.
      if (ps && m_state.om.uavSlotEnd)
        sceneStoresOf(*ps, m_state.om.uavs, m_state.om.uavSlotEnd, scaled, spaces[4].stores);

      for (uint32_t i = 0; i < shaders.size(); i++) {
        const ScaledShader* variant = nullptr;
        const IBackendShader* shader = shaders[i].second ? backendShaderOf(shaders[i].first, shaders[i].second) : nullptr;
        spaces[i].position = scaled && shaders[i].first == ShaderStage::Pixel;
        if (spaces[i].position) {
          spaces[i].targetWidth = targets[0].texture->GetDescRef().Width;
          spaces[i].targetHeight = targets[0].texture->GetDescRef().Height;
        }
        if (shader && (!spaces[i].reads.empty() || spaces[i].position || !spaces[i].stores.empty())) {
          variant = &m_sceneShaderCache.find(m_device, *shader, spaces[i]);
          if (!variant->possible) {
            for (uint32_t r = 0; r < reads[i].count; r++)
              sceneWhole(reads[i].textures[r]);
            spaces[i].reads.clear();
            variant = spaces[i].position ? &m_sceneShaderCache.find(m_device, *shader, spaces[i]) : nullptr;
            if (variant && !variant->possible)
              scene.stop("a pixel shader's position cannot be rewritten");
          }
        }
        setSceneShader(shaders[i].first, variant);
      }
      m_sceneDrawScaled = scaled;
      setSceneViewport(scaled, scaled ? &targets[0].texture->GetDescRef() : nullptr);
    }

    // Typed textures a shader writes: with the scene (scaled) those of its
    // shape become scaled contents, others are written whole.
    template <typename Uavs>
    void sceneStoresOf(const IBackendShader& shader, const Uavs& uavs, UINT slotEnd, bool scaled, std::vector<d3d12::dxbc::ScaledTexture>& stores) {
      for (uint64_t bits = m_sceneShaderCache.typedStores(shader); bits; bits &= bits - 1) {
        const UINT slot = lowestSetBit(bits);
        if (slot >= slotEnd)
          break;
        auto* view = static_cast<D3D11UnorderedAccessView*>(uavs[slot]);
        D3D11Texture2D* texture = view && !view->mipSlice() ? texture2DOf(view->GetResourceRaw()) : nullptr;
        if (!texture)
          continue;
        const D3D11_TEXTURE2D_DESC& desc = texture->GetDescRef();
        if (scaled && !texture->IsSwapChainBuffer() && desc.MipLevels == 1 && m_sceneScale->fits(desc)) {
          if (texture->sceneContents == SceneContents::Full)
            rescaleScene(texture, false);
          setSceneContents(texture, true);
          stores.push_back({ slot, desc.Width, desc.Height });
        } else {
          sceneWhole(texture);
        }
      }
    }

    void prepareSceneDispatch() {
      SceneScale& scene = *m_sceneScale;
      const IBackendShader* shader = m_state.cs.shader ? backendShaderOf(ShaderStage::Compute, m_state.cs.shader) : nullptr;
      if (!shader || sceneUpscalerPass(shader)) {
        setSceneShader(ShaderStage::Compute, nullptr);
        return;
      }
      d3d12::dxbc::ScaledSpace& space = m_sceneSpaces[4];
      space.scale = scene.factor();
      space.position = false;
      space.reads.clear();
      space.stores.clear();
      SceneReads reads;
      sceneReadsOf(m_state.cs, *shader, reads, space.reads);
      sceneBordersOf(m_state.cs, space);
      bool scaled = reads.count != 0;
      for (uint64_t bits = m_sceneShaderCache.typedStores(*shader); bits && !scaled; bits &= bits - 1) {
        const UINT slot = lowestSetBit(bits);
        auto* view = slot < D3D11_1_UAV_SLOT_COUNT ? static_cast<D3D11UnorderedAccessView*>(m_state.cs.uavs[slot]) : nullptr;
        D3D11Texture2D* texture = view && !view->mipSlice() ? texture2DOf(view->GetResourceRaw()) : nullptr;
        scaled = texture && texture->sceneContents == SceneContents::Scaled;
      }
      sceneStoresOf(*shader, m_state.cs.uavs, D3D11_1_UAV_SLOT_COUNT, scaled && scene.drawing(), space.stores);
      const ScaledShader* variant = nullptr;
      if (!space.reads.empty() || !space.stores.empty()) {
        variant = &m_sceneShaderCache.find(m_device, *shader, space);
        if (!variant->possible) {
          for (uint32_t i = 0; i < reads.count; i++)
            sceneWhole(reads.textures[i]);
          for (const auto& store : space.stores)
            sceneWhole(static_cast<D3D11UnorderedAccessView*>(m_state.cs.uavs[store.slot])->GetResourceRaw());
          variant = nullptr;
        }
      }
      setSceneShader(ShaderStage::Compute, variant);
    }

    // The shader that runs for a bound one.
    const IBackendShader* sceneShader(ShaderStage stage, const IBackendShader* bound) const {
      const ScaledShader* scaled = m_sceneShaders[uint32_t(stage)];
      return scaled ? scaled->shader.get() : bound;
    }
    const ShaderIdentity& sceneIdentity(ShaderStage stage, const ShaderIdentity& bound) const {
      const ScaledShader* scaled = m_sceneShaders[uint32_t(stage)];
      return scaled ? scaled->identity : bound;
    }

    // The upscaler's inputs from the scene (its color, depth and velocity):
    // all scaled, or all whole. Returns whether scaled.
    bool sceneUpscalerInputs(std::initializer_list<ID3D11Resource*> inputs) {
      if (!m_sceneScale)
        return false;
      bool scaled = false;
      for (ID3D11Resource* input : inputs) {
        D3D11Texture2D* texture = texture2DOf(input);
        scaled |= texture && texture->sceneContents == SceneContents::Scaled;
      }
      for (ID3D11Resource* input : inputs) {
        D3D11Texture2D* texture = texture2DOf(input);
        if (scaled && texture && texture->sceneContents == SceneContents::Full)
          rescaleScene(texture, false);
      }
      return scaled;
    }

    // At a Present: the next frame is drawn scaled when the upscaler ran.
    void nextSceneFrame() {
      if (m_isDeferred)
        return;
      static const float kRatios[5] = { 1.0f, 1.5f, 1.7f, 2.0f, 3.0f };
      const uint32_t quality = uint32_t(liveInt(LiveSetting::UpscalerQuality, int32_t(m_overrides.upscalerQuality)));
      const float factor = 1.0f / kRatios[(std::min)(quality, 4u)];
      if (LiveBlock* block = liveBlock())
        block->sceneScaleLive.store(upscalerNow() && upscalerQualityNow() == 0 && !m_device->HasForcedMsaa() ? 1u : 0u, std::memory_order_relaxed);
      if (!m_sceneScale) {
        if (!upscalerNow() || !quality || upscalerQualityNow() != 0 || m_device->HasForcedMsaa())
          return;
        m_sceneScale = std::make_unique<SceneScale>(factor);
      }
      if (factor != m_sceneScale->factor()) {
        m_sceneScale->setFactor(factor);
        // (Upscalers made for one ratio are made anew.)
        m_gameTaaReady->store(false, std::memory_order_relaxed);
      }
      m_sceneScale->endFrame();
    }

    // A dispatch a command list recorded.
    void injectObserveRecordedDispatch(const RecordedInjectEvent& e) {
      ID3D11Resource* color = m_injectTaa->color();
      if (m_injectTaa->wantsColorReads() && eventReads(e, color))
        m_injectTaa->noteColorRead(e.hash);
      if (m_injectTaa->wantsLitWrites() && e.uav0 && eventReads(e, color))
        m_injectTaa->noteLitWrite(injectLitTarget(e.uav0, color));
      if (m_injectTaa->beforeOtherEvent(e.hash))
        runInjectedPass();
    }

    // Backend work of the upscaler's: in order now, or (while a command
    // list's events are looked at) at the recorded draw's place.
    void injectOnBackend(std::function<void(IBackendContext*)> fn) {
      if (m_injectSink)
        m_injectSink->push_back(std::move(fn));
      else
        m_backendCtx->executeOnBackend(std::move(fn));
    }

    // d3d11.upscalerAuto found a TAA pass of the game's (also a pixel shader
    // pass DXUP cannot replace).
    bool gameTaaSeen() const {
      return m_autoTaa && (m_autoTaa->state() != AutoTaa::State::Searching || m_autoTaa->sawDrawTaa());
    }

    // The game's TAA pass took over: two TAAs on top of each other are worse
    // than one (also with d3d11.upscalerInject, which older DXUP Managers
    // wrote: Kena ran the game's pass replaced by FSR and DXUP's own FSR on
    // top, one upscaler made anew for each in every frame - 26 fps).
    bool injectTakenOver() {
      if (!m_injectTaa || !gameTaaSeen())
        return false;
      if (m_injectViewportJittered)
        setInjectJitter(false);
      setInjectCapture(false);
      m_injectTaa.reset();
      logMessage(LogLevel::Warn, "upscalerInject: the game's TAA pass takes over");
      return true;
    }

    // ---- Deferred contexts: their draws for the upscaler ----

    // Whether this deferred context records what the upscaler needs.
    bool injectRecording() const {
      return m_isDeferred && upscalerNow() && (m_overrides.upscalerAuto || m_overrides.upscalerInject);
    }

    RecordedInjectEvent& newInjectEvent() {
      if (!m_injectEvents) {
        static std::atomic<uint64_t> s_serial{ 0 };
        m_injectEvents = std::make_shared<RecordedInjectEvents>();
        m_injectEvents->serial = ++s_serial;
        m_injectListCameras = 0;
      }
      m_injectEvents->events.emplace_back();
      return m_injectEvents->events.back();
    }

    // The marker of the last event: the decision taken when the list runs
    // is applied here.
    void injectEventMarker() {
      const uint64_t serial = m_injectEvents->serial;
      const uint32_t index = uint32_t(m_injectEvents->events.size() - 1);
      m_backendCtx->executeOnBackend([serial, index](IBackendContext* backend) {
        static_cast<d3d12::D3D12BackendContext*>(backend)->deferredInjectMarker(serial, index);
      });
    }

    void recordInjectDraw() {
      RecordedInjectEvent& e = newInjectEvent();
      fillInjectEvent(e);
      // The camera: the vertex shader constants of the list's first draw
      // with the depth test binding each slot (the immediate context takes
      // those it looks for from them).
      if (e.depth && e.depthEnable) {
        for (UINT slot = 0; slot < taa_inject::CameraStore::kSlots; slot++) {
          if ((m_injectListCameras & (1u << slot)) || !m_state.vs.constantBuffers[slot])
            continue;
          std::vector<uint8_t> bytes;
          if (injectCameraBytes(slot, bytes)) {
            m_injectListCameras |= 1u << slot;
            e.cameras.emplace_back(uint8_t(slot), std::move(bytes));
          }
        }
      }
      injectEventMarker();
    }

    static bool describeTextureUse(ID3D11Resource* resource, DXGI_FORMAT format, UINT slot, RecordedTextureUse& use) {
      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      if (!resource)
        return false;
      resource->GetType(&dim);
      if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return false;
      D3D11_TEXTURE2D_DESC desc = {};
      static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
      use.resource = resource;
      use.viewFormat = format;
      use.width = desc.Width;
      use.height = desc.Height;
      use.slot = slot;
      use.depth = (desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) != 0;
      return true;
    }

    // A full-screen draw's textures, for the search for a game's TAA.
    void recordInjectTaaUses(UINT count) {
      if (!m_injectEvents || m_injectEvents->events.empty() || count > 6)
        return;
      RecordedInjectEvent& e = m_injectEvents->events.back();
      e.vertexCount = count;
      const UINT srvEnd = (std::min)(m_state.ps.srvSlotEnd, UINT(16));
      for (UINT slot = 0; slot < srvEnd; slot++) {
        auto* view = static_cast<D3D11ShaderResourceView*>(m_state.ps.srvs[slot]);
        if (!view)
          continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
        view->GetDesc(&desc);
        RecordedTextureUse use;
        if (describeTextureUse(view->GetResourceRaw(), desc.Format, slot, use))
          e.srvUses.push_back(use);
      }
      for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[slot]);
        if (!view)
          continue;
        D3D11_RENDER_TARGET_VIEW_DESC desc = {};
        view->GetDesc(&desc);
        RecordedTextureUse use;
        if (describeTextureUse(view->GetResourceRaw(), desc.Format, slot, use))
          e.targetUses.push_back(use);
      }
    }

    void recordInjectDispatch() {
      RecordedInjectEvent& e = newInjectEvent();
      e.kind = RecordedInjectEvent::Kind::Dispatch;
      auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
      e.hash = cs && cs->GetBackendShader() ? cs->GetBackendShader()->getBytecodeHash() : 0;
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = m_state.cs.srvMask[word]; bits; bits &= bits - 1) {
          if (ID3D11Resource* resource = m_state.cs.srvResources[word * 64 + lowestSetBit(bits)])
            e.reads.push_back(resource);
        }
      }
      if (m_state.cs.uavs[0]) {
        ComPtr<ID3D11Resource> uavResource;
        m_state.cs.uavs[0]->GetResource(uavResource.GetAddressOf());
        e.uav0 = uavResource.Get();
      }
      if (m_overrides.upscalerAuto) {
        const UINT srvEnd = (std::min)(m_state.cs.srvSlotEnd, UINT(D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX));
        for (UINT slot = 0; slot < srvEnd; slot++) {
          auto* view = static_cast<D3D11ShaderResourceView*>(m_state.cs.srvs[slot]);
          if (!view)
            continue;
          D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
          view->GetDesc(&desc);
          RecordedTextureUse use;
          if (describeTextureUse(view->GetResourceRaw(), desc.Format, slot, use))
            e.srvUses.push_back(use);
        }
        const UINT uavEnd = (std::min)(m_state.cs.uavSlotEnd, UINT(D3D11_1_UAV_SLOT_COUNT_MAX));
        for (UINT slot = 0; slot < uavEnd; slot++) {
          auto* view = static_cast<D3D11UnorderedAccessView*>(m_state.cs.uavs[slot]);
          if (!view)
            continue;
          D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
          view->GetDesc(&desc);
          RecordedTextureUse use;
          if (describeTextureUse(view->GetResourceRaw(), desc.Format, slot, use))
            e.targetUses.push_back(use);
        }
      }
      injectEventMarker();
    }

    void recordInjectDepthClear(ID3D11Resource* depth, float value) {
      RecordedInjectEvent& e = newInjectEvent();
      e.kind = RecordedInjectEvent::Kind::ClearDepth;
      e.depth = depth;
      e.clearDepth = value;
    }

    // ExecuteCommandList on the immediate context: the list's events as if
    // they were this context's draws, in order; what each gets goes to the
    // worker with the list (null: nothing to do).
    std::shared_ptr<d3d12::D3D12BackendContext::DeferredInjectTable> runRecordedInjectEvents(
        const RecordedInjectEvents& events, const Rc<IBackendCommandList>& list) {
      // (Forced MSAA keeps its own copies of the scene: not with lists.)
      if (m_isDeferred || !upscalerNow() || m_device->HasForcedMsaa())
        return nullptr;
      auto table = std::make_shared<d3d12::D3D12BackendContext::DeferredInjectTable>();
      table->serial = events.serial;
      table->list = list;
      table->decisions.resize(events.events.size());
      bool used = false;
      for (size_t index = 0; index < events.events.size(); index++) {
        const RecordedInjectEvent& e = events.events[index];
        if (e.kind == RecordedInjectEvent::Kind::ClearDepth) {
          if (m_depthClears.size() > 64)
            m_depthClears.clear();
          m_depthClears[e.depth] = e.clearDepth;
          continue;
        }
        if (m_overrides.upscalerAuto)
          observeAutoTaaEvent(e);
        if (e.kind == RecordedInjectEvent::Kind::Dispatch) {
          if (!m_injectTaa || m_injectTaa->state() == InjectTaa::State::Failed)
            continue;
          m_injectSink = &table->decisions[index].before;
          injectObserveRecordedDispatch(e);
          m_injectSink = nullptr;
          used = true;
          continue;
        }
        if (injectTakenOver() || !(m_injectTaa || (m_overrides.upscalerInject && !gameTaaSeen()) || injectWanted()))
          continue;
        ensureInjectTaa();
        if (m_injectTaa->state() == InjectTaa::State::Failed)
          continue;
        m_injectSink = &table->decisions[index].before;
        injectObserveEvent(e, &table->decisions[index]);
        m_injectSink = nullptr;
        used = true;
      }
      return used ? table : nullptr;
    }

    // A recorded full-screen draw or dispatch for d3d11.upscalerAuto (a TAA
    // pass of the game's in a command list keeps DXUP's own TAA off).
    void observeAutoTaaEvent(const RecordedInjectEvent& e) {
      if (e.srvUses.empty() || e.targetUses.empty())
        return;
      if (!m_autoTaa)
        m_autoTaa = std::make_unique<AutoTaa>();
      if (m_autoTaa->state() != AutoTaa::State::Searching)
        return;
      std::vector<AutoTaa::TextureUse> srvs(e.srvUses.size()), targets(e.targetUses.size());
      auto convert = [](const RecordedTextureUse& from, AutoTaa::TextureUse& to) {
        to.resource = from.resource;
        to.viewFormat = from.viewFormat;
        to.width = from.width;
        to.height = from.height;
        to.slot = from.slot;
        to.depth = from.depth;
      };
      for (size_t i = 0; i < srvs.size(); i++)
        convert(e.srvUses[i], srvs[i]);
      for (size_t i = 0; i < targets.size(); i++)
        convert(e.targetUses[i], targets[i]);
      if (e.kind == RecordedInjectEvent::Kind::Dispatch)
        m_autoTaa->observeDispatch(e.hash, srvs.data(), srvs.size(), targets.data(), targets.size());
      else if (!m_autoTaa->sawDrawTaa() && srvs.size() >= 2)
        m_autoTaa->observeDraw(e.hash, srvs.data(), srvs.size(), targets.data(), targets.size());
    }

    // The target a pass reading the scene color writes (its render target
    // or, for a compute pass, its first UAV), when that looks like a deferred
    // renderer's lighting: an 8-bit color read, a float target of the same
    // size written (Trine 4 lights its G-buffer with compute passes).
    static ID3D11Resource* injectLitTarget(ID3D11Resource* target, ID3D11Resource* color) {
      if (!target || !color)
        return nullptr;
      ComPtr<ID3D11Texture2D> colorTexture, targetTexture;
      if (!target || target == color || FAILED(color->QueryInterface(IID_PPV_ARGS(&colorTexture)))
       || FAILED(target->QueryInterface(IID_PPV_ARGS(&targetTexture))))
        return nullptr;
      D3D11_TEXTURE2D_DESC colorDesc = {}, targetDesc = {};
      colorTexture->GetDesc(&colorDesc);
      targetTexture->GetDesc(&targetDesc);
      auto eightBit = [](DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_R8G8B8A8_TYPELESS
            || f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_TYPELESS
            || f == DXGI_FORMAT_R10G10B10A2_UNORM || f == DXGI_FORMAT_R10G10B10A2_TYPELESS;
      };
      auto isFloat = [](DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS
            || f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R32G32B32A32_TYPELESS;
      };
      return eightBit(colorDesc.Format) && isFloat(targetDesc.Format) && colorDesc.Width == targetDesc.Width
          && colorDesc.Height == targetDesc.Height && targetDesc.SampleDesc.Count == colorDesc.SampleDesc.Count
          ? target : nullptr;
    }

    template<typename Stage>   // ShaderStageState, declared further down
    static bool readsResource(const Stage& stage, ID3D11Resource* resource) {
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = stage.srvMask[word]; bits; bits &= bits - 1) {
          if (stage.srvResources[word * 64 + lowestSetBit(bits)] == resource)
            return true;
        }
      }
      return false;
    }

    void injectObserveDispatch() {
      if (m_injectTaa->state() == InjectTaa::State::Failed)
        return;
      injectTrace("dispatch");
      auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
      const uint64_t hash = cs && cs->GetBackendShader() ? cs->GetBackendShader()->getBytecodeHash() : 0;
      if (m_injectTaa->wantsColorReads() && readsResource(m_state.cs, m_injectTaa->color()))
        m_injectTaa->noteColorRead(hash);
      if (m_injectTaa->wantsLitWrites() && m_state.cs.uavs[0] && readsResource(m_state.cs, m_injectTaa->color())) {
        ComPtr<ID3D11Resource> uavResource;
        m_state.cs.uavs[0]->GetResource(uavResource.GetAddressOf());
        m_injectTaa->noteLitWrite(injectLitTarget(uavResource.Get(), m_injectTaa->color()));
      }
      const bool insertNow = m_injectTaa->beforeOtherEvent(hash);
      if (insertNow)
        runInjectedPass();
    }

    // The frame without its interface for frame generation (and the
    // injected upscaler's upscalerQuality): the back buffer as it is before
    // the first blended draw into it after the upscaler ran (post-processing
    // writes it opaque, the interface blends), once a frame.
    void watchHudless(D3D11RenderTargetView* rtv) {
      if (m_injectHudlessTaken || !rtv || !isSwapChainView(rtv))
        return;
      D3D11_BLEND_DESC blend = {};
      if (m_state.om.blendState)
        m_state.om.blendState->GetDesc(&blend);
      watchHudless(rtv->GetResourceRaw(), true, blend.RenderTarget[0].BlendEnable != FALSE);
    }
    void watchHudless(ID3D11Resource* target, bool swapChainTarget, bool blend) {
      if (m_injectHudlessTaken || !target || !swapChainTarget || !blend)
        return;
      m_injectHudlessTaken = true;
      readForcedMsaa(target);
      if (IBackendImage* image = getBackendImage(target))
        injectOnBackend([image](IBackendContext* backend) {
          static_cast<d3d12::D3D12BackendContext*>(backend)->captureHudless(image);
        });
    }

    // The reactive mask of transparencies (D3D12BackendContext::
    // captureOpaqueScene): the scene color copied before the first
    // transparent scene draw (blended into the scene color without depth
    // writes, reading none of the targets the scene's opaque draws wrote: a
    // deferred renderer's lights read its G-buffer). An opaque draw into the
    // scene color after it makes the copy stale (a forward renderer's decals
    // between its opaque draws); the next transparent draw copies again, at
    // most four times a frame.
    void injectWatchTransparency(const RecordedInjectEvent& e) {
      ID3D11Resource* target = e.targets[0];
      if (!target)
        return;
      if (e.depthEnable && e.depthWrite) {
        for (ID3D11Resource* resource : e.targets) {
          if (resource && m_injectSceneTargets.size() < 8
           && std::find(m_injectSceneTargets.begin(), m_injectSceneTargets.end(), resource) == m_injectSceneTargets.end())
            m_injectSceneTargets.push_back(resource);
        }
        if (m_injectOpaqueTaken && target == m_injectTaa->color()) {
          m_injectOpaqueTaken = false;
          injectOnBackend([](IBackendContext* backend) {
            static_cast<d3d12::D3D12BackendContext*>(backend)->dropOpaqueScene();
          });
        }
        return;
      }
      if (m_injectOpaqueTaken || m_injectOpaqueCaptures >= 4 || target != m_injectTaa->color() || !e.blend)
        return;
      for (ID3D11Resource* resource : m_injectSceneTargets) {
        if (resource != target && eventReads(e, resource))
          return;
      }
      IBackendImage* image = getBackendImage(target);
      if (!image)
        return;
      m_injectOpaqueTaken = true;
      m_injectOpaqueCaptures++;
      injectOnBackend([image](IBackendContext* backend) {
        static_cast<d3d12::D3D12BackendContext*>(backend)->captureOpaqueScene(image);
      });
    }

    // d3d11.upscaler alone: DXUP's own temporal anti-aliasing once ten seconds
    // or so (600 frames) showed no TAA pass of the game's (upscalerAuto finds
    // those among the compute passes; a game without any has none), at once
    // when the game's camera was measured before (camera in dxup_upscaler.txt).
    bool injectWanted() const {
      if (!m_overrides.upscalerAuto || (m_autoTaa && m_autoTaa->sawTaa()))
        return false;
      static const bool known = upscaler_cache::has("camera");
      if (known)
        return true;
      return m_autoTaa ? m_autoTaa->noTaaFor(600) : m_upscalerFrames >= 600;
    }

    // The backend records the scene's draws for the motion of moving objects
    // (D3D12BackendContext::setDrawCapture), frame by frame.
    void setInjectCapture(bool on) {
      const uint64_t frame = m_injectTaa ? m_injectTaa->frame() : 0;
      if (on == m_injectCapture && (!on || frame == m_injectCaptureFrame))
        return;
      m_injectCapture = on;
      m_injectCaptureFrame = frame;
      m_injectCaptureUsed |= on;
      m_backendCtx->executeOnBackend([on, frame](IBackendContext* backend) {
        static_cast<d3d12::D3D12BackendContext*>(backend)->setDrawCapture(on, frame);
      });
    }

    // The upscaler with the camera's motion unknown (InjectTaa::
    // upscalingWhileMeasuring): the motion vector replay's motion only.
    void runReplayOnlyUpscale(d3d12::D3D12BackendImage* colorImage, d3d12::UpscaleRequest request, bool atPresent) {
      std::memset(request.clipRows, 0, sizeof(request.clipRows));
      request.clipRows[0] = request.clipRows[5] = request.clipRows[10] = request.clipRows[15] = 1.0f;
      auto ready = m_injectReady;
      injectOnBackend([colorImage, request, ready, atPresent](IBackendContext* backend) {
        auto* d3d12Backend = static_cast<d3d12::D3D12BackendContext*>(backend);
        if (atPresent)
          d3d12Backend->deferInjectedUpscale(request, ready);
        else
          ready->store(d3d12Backend->runInjectedUpscaler(colorImage, request) || d3d12Backend->upscalerPrepared(), std::memory_order_relaxed);
      });
    }

    // d3d11.upscalerQuality while a swap chain's buffers were made smaller
    // for it (not Direct3D 9's), unless the game was seen drawing at a size
    // of its own (fullsize in dxup_upscaler.txt: the back buffer keeps its size).
    uint32_t upscalerQualityNow() const {
      static const bool fullSize = upscaler_cache::has("fullsize");
      return fullSize || !m_device->HasUpscalerQualityBuffers() ? 0u : m_overrides.upscalerQuality;
    }

    // The upscaler at Present takes the back buffer: only for a scene of the
    // back buffer's size; else DXUP's anti-aliasing runs at the scene's size
    // where it goes in, and the frame is scaled up at Present.
    bool injectSceneAtBackBufferSize(ID3D11Resource* target) {
      ComPtr<ID3D11Texture2D> texture;
      if (!target || FAILED(target->QueryInterface(IID_PPV_ARGS(&texture))))
        return false;
      D3D11_TEXTURE2D_DESC desc = {};
      texture->GetDesc(&desc);
      if (m_device->IsBackBufferSize(desc.Width, desc.Height))
        return true;
      if (!m_injectSceneSizeNoted) {
        m_injectSceneSizeNoted = true;
        logMessage(LogLevel::Warn, "d3d11.upscalerQuality: the scene is drawn at %ux%u, not at the back buffer's size - "
          "anti-aliasing at that size, the frame scaled up at Present", desc.Width, desc.Height);
      }
      return false;
    }

    // d3d11.upscalerQuality: a game that sizes its viewports itself (Trine 4
    // draws into the smaller back buffer with the window's size) shows a
    // part of its frame only; from the next start on the back buffer keeps
    // its size.
    void checkSceneViewport(ID3D11Resource* target) {
      ComPtr<ID3D11Texture2D> texture;
      if (!target || FAILED(target->QueryInterface(IID_PPV_ARGS(&texture))))
        return;
      D3D11_TEXTURE2D_DESC desc = {};
      texture->GetDesc(&desc);
      const D3D11_VIEWPORT& viewport = m_state.rs.viewports[0];
      if (viewport.TopLeftX + viewport.Width <= float(desc.Width) + 1.5f
       && viewport.TopLeftY + viewport.Height <= float(desc.Height) + 1.5f)
        return;
      m_injectSceneSizeNoted = true;
      logMessage(LogLevel::Warn, "d3d11.upscalerQuality: the game draws with a %.0fx%.0f viewport into the %ux%u back buffer - "
        "it sizes its rendering itself; from the next start on the back buffer keeps its size (fullsize in dxup_upscaler.txt)",
        viewport.Width, viewport.Height, desc.Width, desc.Height);
      char size[64];
      std::snprintf(size, sizeof(size), "%.0f %.0f", viewport.Width, viewport.Height);
      upscaler_cache::write("fullsize", size);
    }

    // This frame's jitter in render pixels. d3d11.upscalerJitterScale
    // scales the shift too (the upscaler is told the same; 0 turns DXUP's
    // jitter off for diagnostics).
    void injectJitterValue(float jitter[2]) {
      m_injectTaa->jitter(jitter);
      jitter[0] *= m_overrides.upscalerJitterScale[0];
      jitter[1] *= m_overrides.upscalerJitterScale[1];
    }

    // The bound viewports, shifted by this frame's jitter or not.
    void setInjectJitter(bool on, bool scaled = false) {
      if (!on)
        setInjectCapture(false);
      // The viewports change behind applyRasterizerScissorState's back.
      invalidateSentScissors();
      m_injectViewportJittered = on;
      if (m_injectViewportScaled != scaled) {
        m_injectViewportScaled = scaled;
        // The pixel shader's samplers with or without the scaled scene's bias.
        for (UINT slot = 0; slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX; slot++) {
          if (m_state.ps.samplers[slot])
            m_backendCtx->bindSampler(ShaderStage::Pixel, slot, stageSampler(ShaderStage::Pixel, m_state.ps.samplers[slot]));
        }
      }
      m_injectJitterFrame = m_injectTaa ? m_injectTaa->frame() : 0;
      if (!m_state.rs.numViewports)
        return;
      float jitter[2] = {};
      if (on) {
        injectJitterValue(jitter);
        for (int axis = 0; axis < 2; axis++) {
          const float start = axis ? m_state.rs.viewports[0].TopLeftY : m_state.rs.viewports[0].TopLeftX;
          m_injectSceneOrigin[axis] = start - std::floor(start);
        }
      }
      // (Scaled: the scene drawn into the top left at the quality's scale.)
      const auto edge = [&](float place, int axis) {
        return scaled ? d3d12::dxbc::scaledEdge(place, m_sceneTarget[axis], m_injectScale) : place;
      };
      Viewport viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX];
      for (UINT i = 0; i < m_state.rs.numViewports; i++) {
        const auto& viewport = m_state.rs.viewports[i];
        const float left = edge(viewport.TopLeftX, 0), top = edge(viewport.TopLeftY, 1);
        viewports[i].x        = left + jitter[0];
        viewports[i].y        = top + jitter[1];
        viewports[i].width    = scaled ? edge(viewport.TopLeftX + viewport.Width, 0) - left : viewport.Width;
        viewports[i].height   = scaled ? edge(viewport.TopLeftY + viewport.Height, 1) - top : viewport.Height;
        viewports[i].minDepth = viewport.MinDepth;
        viewports[i].maxDepth = viewport.MaxDepth;
      }
      m_backendCtx->setViewports(m_state.rs.numViewports, viewports);
    }

    // The vertex shader constant buffers as the frame's first scene draw
    // that binds each sees them, from the application thread's copy: the
    // worker may come to the draw after the next frame's camera was written.
    void snapshotInjectCameras(uint32_t wanted) {
      for (UINT slot = 0; slot < taa_inject::CameraStore::kSlots; slot++) {
        if ((wanted & (1u << slot)) && m_state.vs.constantBuffers[slot] && snapshotInjectCamera(slot))
          m_injectTaa->cameraSlotTaken(slot);
      }
    }
    bool snapshotInjectCamera(UINT slot) {
      std::vector<uint8_t> bytes;
      if (!injectCameraBytes(slot, bytes))
        return false;
      m_injectTaa->cameras()->put(slot, m_injectTaa->frame(), std::move(bytes));
      return true;
    }
    bool injectCameraBytes(UINT slot, std::vector<uint8_t>& bytes) const {
      auto* buffer = static_cast<D3D11Buffer*>(m_state.vs.constantBuffers[slot]);
      if (!buffer)
        return false;
      auto* backendBuffer = static_cast<d3d12::D3D12BackendBuffer*>(getBackendBuffer(buffer));
      // A deferred context's own contents (WRITE_DISCARD in the list) are
      // not the buffer's copy.
      const bool listContents = backendBuffer && backendBuffer != buffer->GetBackendBuffer();
      const uint8_t* data = listContents ? nullptr : buffer->GetShadowData();
      uint64_t dataSize = listContents ? 0 : buffer->GetShadowSize();
      if (!data) {
        data = backendBuffer ? static_cast<const uint8_t*>(backendBuffer->getPersistentMappedData()) : nullptr;
        if (data) {
          const BufferDesc& desc = backendBuffer->getDesc();
          dataSize = desc.dataSize ? desc.dataSize : desc.size;
        }
      }
      const UINT offset = m_state.vs.constantBufferFirst[slot] * 16;
      const UINT count = m_state.vs.constantBufferCount[slot] * 16;
      if (!data || offset >= dataSize)
        return false;
      uint64_t size = (std::min)(dataSize - offset, uint64_t(4096));
      if (count)
        size = (std::min)(size, uint64_t(count));
      bytes.assign(data + offset, data + offset + size);
      return true;
    }

    // The upscaler (or, while calibrating, the camera measurement) on the
    // scene color as it is now.
    // Diagnostics (dxup_inject_trace.txt next to the DLL): every draw and
    // dispatch of one frame 600 frames after the upscaler started, with its
    // targets and inputs, into dxup_inject_trace.log.
    static std::string injectTraceResource(ID3D11Resource* resource) {
      char text[96];
      ComPtr<ID3D11Texture2D> texture;
      if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) {
        D3D11_TEXTURE2D_DESC desc = {};
        texture->GetDesc(&desc);
        std::snprintf(text, sizeof(text), "%p:%ux%u/f%u", static_cast<void*>(resource), desc.Width, desc.Height, desc.Format);
      } else {
        std::snprintf(text, sizeof(text), "%p", static_cast<void*>(resource));
      }
      return text;
    }

    void injectTrace(const char* kind) {
      if (m_injectTraceState == 0)
        m_injectTraceState = dxupSiblingExists("dxup_inject_trace.txt") ? 1 : 3;
      if (m_injectTraceState == 3 || !m_injectTaa)
        return;
      const uint64_t frame = m_injectTaa->frame();
      if (m_injectTraceState == 1) {
        if (m_injectTaa->state() == InjectTaa::State::Active && m_injectTaa->inserted()) {
          // The marker may hold how many frames later (600 when empty).
          long long after = 600;
          if (FILE* file = dxupOpenSibling("dxup_inject_trace.txt", "rb")) {
            long long value = 0;
            if (std::fscanf(file, "%lld", &value) == 1 && value > 0)
              after = value;
            std::fclose(file);
          }
          m_injectTraceFrame = frame + uint64_t(after);
          m_injectTraceState = 2;
        }
        return;
      }
      if (frame < m_injectTraceFrame)
        return;
      if (frame > m_injectTraceFrame) {
        if (m_injectTraceFile)
          std::fclose(m_injectTraceFile);
        m_injectTraceFile = nullptr;
        m_injectTraceState = 3;
        return;
      }
      if (!m_injectTraceFile) {
        m_injectTraceFile = dxupOpenSibling("dxup_inject_trace.log", "w");
        if (!m_injectTraceFile) {
          m_injectTraceState = 3;
          return;
        }
        std::fprintf(m_injectTraceFile, "frame %llu color %s depth %s\n", static_cast<unsigned long long>(frame),
          injectTraceResource(m_injectTaa->color()).c_str(), injectTraceResource(m_injectTaa->depth()).c_str());
      }
      std::string line = std::to_string(m_injectTraceCalls++) + " " + kind;
      const bool compute = kind[0] == 'd' && kind[1] == 'i';
      if (kind[0] == 'U') {
        line += m_injectTaa->inserted() ? " (inserted)" : "";
      } else if (compute) {
        auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
        char hash[24];
        std::snprintf(hash, sizeof(hash), " cs %016llx", static_cast<unsigned long long>(cs && cs->GetBackendShader() ? cs->GetBackendShader()->getBytecodeHash() : 0));
        line += hash;
        for (UINT slot = 0; slot < 8; slot++) {
          if (m_state.cs.uavs[slot]) {
            ComPtr<ID3D11Resource> resource;
            m_state.cs.uavs[slot]->GetResource(resource.GetAddressOf());
            line += " u" + std::to_string(slot) + "=" + injectTraceResource(resource.Get());
          }
        }
      } else {
        auto* ps = static_cast<D3D11PixelShader*>(m_state.ps.shader);
        char hash[24];
        std::snprintf(hash, sizeof(hash), " ps %016llx", static_cast<unsigned long long>(ps && ps->GetBackendShader() ? ps->GetBackendShader()->getBytecodeHash() : 0));
        line += hash;
        for (UINT rt = 0; rt < m_state.om.numRenderTargets; rt++) {
          if (auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[rt]))
            line += " rt" + std::to_string(rt) + "=" + (isSwapChainView(view) ? std::string("SWAP") : injectTraceResource(view->GetResourceRaw()));
        }
        if (auto* dsv = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView)) {
          D3D11_DEPTH_STENCIL_DESC ds = {};
          ds.DepthEnable = TRUE;
          ds.DepthFunc = D3D11_COMPARISON_LESS;
          if (m_state.om.depthStencilState)
            m_state.om.depthStencilState->GetDesc(&ds);
          line += " ds=" + injectTraceResource(dsv->GetResourceRaw()) + (ds.DepthEnable ? "/test" + std::to_string(ds.DepthFunc) : std::string("/off"));
        }
        D3D11_BLEND_DESC blend = {};
        if (m_state.om.blendState)
          m_state.om.blendState->GetDesc(&blend);
        if (blend.RenderTarget[0].BlendEnable)
          line += " blend";
        if (m_state.rs.numViewports) {
          char viewport[64];
          std::snprintf(viewport, sizeof(viewport), " vp %.0fx%.0f", m_state.rs.viewports[0].Width, m_state.rs.viewports[0].Height);
          line += viewport;
        }
      }
      const auto& stage = compute ? m_state.cs : m_state.ps;
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = stage.srvMask[word]; bits; bits &= bits - 1) {
          const UINT slot = word * 64 + lowestSetBit(bits);
          line += " t" + std::to_string(slot) + "=" + injectTraceResource(stage.srvResources[slot]);
        }
      }
      line += m_injectTaa->inserted() ? " [after]" : "";
      std::fprintf(m_injectTraceFile, "%s\n", line.c_str());
      std::fflush(m_injectTraceFile);
    }

    void runInjectedPass() {
      injectTrace("UPSCALER");
      // The upscaler pass sets scissor rects of its own (the backend sets
      // ours again after it; sending them once more costs one command).
      invalidateSentScissors();
      m_injectTaa->markInserted();
      if (m_injectViewportJittered || m_injectViewportScaled)
        setInjectJitter(false);
      ID3D11Resource* color = m_injectTaa->color();
      ID3D11Resource* depth = m_injectTaa->depth();
      readForcedMsaa(color);
      readForcedMsaa(depth, false);
      auto* colorImage = static_cast<d3d12::D3D12BackendImage*>(getBackendImage(color));
      auto* depthImage = static_cast<d3d12::D3D12BackendImage*>(getBackendImage(depth));
      if (!colorImage || !depthImage)
        return;
      // A color and a depth of different sizes (a game drawing its scene at
      // a size of its own while d3d11.upscalerQuality made the back buffer
      // smaller): no anti-aliasing of DXUP's, nothing jittered.
      if (colorImage->getDesc().width != depthImage->getDesc().width
       || colorImage->getDesc().height != depthImage->getDesc().height) {
        if (!m_injectSizesDiffer) {
          m_injectSizesDiffer = true;
          logMessage(LogLevel::Warn, "upscalerInject: the scene color (%ux%u) and depth (%ux%u) differ in size - no anti-aliasing",
            colorImage->getDesc().width, colorImage->getDesc().height, depthImage->getDesc().width, depthImage->getDesc().height);
        }
        m_injectReady->store(false, std::memory_order_relaxed);
        return;
      }
      auto cameras = m_injectTaa->cameras();
      const uint64_t frame = m_injectTaa->frame();
      // A typed view of the color (typeless textures read as their usual type).
      DXGI_FORMAT colorFormat = colorImage->getDesc().format;
      switch (colorFormat) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:     colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM; break;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:     colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM; break;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: colorFormat = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:  colorFormat = DXGI_FORMAT_R10G10B10A2_UNORM; break;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: colorFormat = DXGI_FORMAT_R32G32B32A32_FLOAT; break;
        default: break;
      }
      d3d12::UpscaleRequest request;
      request.kind = static_cast<upscale::Kind>(upscalerNow());
      request.depth = depthImage;
      request.velocityMode = 2;
      request.directJitter = true;
      m_injectTaa->jitter(request.jitterValue);
      request.directClip = true;
      request.jitterScale[0] = m_overrides.upscalerJitterScale[0];
      request.jitterScale[1] = m_overrides.upscalerJitterScale[1];
      request.sharpness = liveFloat(LiveSetting::UpscalerSharpness, m_overrides.upscalerSharpness);
      request.hdr = colorFormat == DXGI_FORMAT_R16G16B16A16_FLOAT || colorFormat == DXGI_FORMAT_R11G11B10_FLOAT
                 || colorFormat == DXGI_FORMAT_R32G32B32A32_FLOAT;
      request.depthInverted = m_injectTaa->depthInverted();
      // The scene drawn scaled inside its targets: that part upscaled, the
      // depth scaled up after.
      if (sceneUpscalerInputs({ color, depth })) {
        request.directViewSize = true;
        request.contentsScale = m_sceneScale->factor();
        request.viewSizeValue[0] = float(d3d12::dxbc::scaledExtent(colorImage->getDesc().width, m_sceneScale->factor()));
        request.viewSizeValue[1] = float(d3d12::dxbc::scaledExtent(colorImage->getDesc().height, m_sceneScale->factor()));
        request.scaleDepth = depthImage;
      }
      for (int axis = 0; axis < 2; axis++)
        request.sceneOrigin[axis] = m_injectSceneOrigin[axis] * (request.directViewSize ? request.contentsScale : 1.0f);
      request.renderHint = m_sceneScale ? m_sceneScale->hint() : 0.0f;
      // What the upscaler leaves: the whole picture, its depth scaled up. The
      // next frame is drawn scaled too (not while the camera is measured on
      // whole pictures).
      const auto sceneUpscaled = [&](bool next) {
        if (!m_sceneScale)
          return;
        sceneWhole(color, true);
        sceneWhole(depth, true);
        m_sceneScale->upscalerRan(colorImage->getDesc().width, colorImage->getDesc().height,
          next && m_injectReady->load(std::memory_order_relaxed));
      };
      // Until the camera tells: no far plane where depth is inverted (as
      // engines with inverted depth make it), one where it is not.
      const int infiniteKnown = m_injectTaa->depthInfinite()->load(std::memory_order_relaxed);
      request.depthInfinite = infiniteKnown >= 0 ? infiniteKnown == 1 : request.depthInverted;
      request.reset = m_injectTaa->takeHistoryReset();
      // d3d11.upscalerQuality: the game renders smaller and the upscaler
      // takes the whole frame at Present (deferInjectedUpscale); here only
      // the depth and the request are kept.
      const bool atPresent = upscalerQualityNow() != 0 && injectSceneAtBackBufferSize(color);
      if (m_injectTaa->stillUpscaling()) {
        // The camera stands still: no motion. Every eighth frame the image
        // is compared with the one eight frames before.
        std::memset(request.clipRows, 0, sizeof(request.clipRows));
        request.clipRows[0] = request.clipRows[5] = request.clipRows[10] = request.clipRows[15] = 1.0f;
        // The camera moved in this frame: no history (no smear of the still
        // frames); the motion is measured from the next frame on.
        if (m_injectTaa->resetOnCameraChange() && taa_inject::cameraBuffersMoved(*cameras, frame) == 1)
          request.reset = true;
        auto ready = m_injectReady;
        auto probe = m_injectTaa->stillProbe();
        const bool probeFrame = m_injectTaa->stillProbeFrame();
        injectOnBackend([colorImage, colorFormat, depthImage, request, ready, probe, probeFrame, atPresent](IBackendContext* backend) {
          auto* d3d12Backend = static_cast<d3d12::D3D12BackendContext*>(backend);
          if (probeFrame && probe)
            d3d12Backend->calibrateCamera(colorImage, colorFormat, depthImage, DXGI_FORMAT_UNKNOWN, 0, nullptr, probe, 0);
          if (atPresent)
            d3d12Backend->deferInjectedUpscale(request, ready);
          else
            ready->store(d3d12Backend->runInjectedUpscaler(colorImage, request) || d3d12Backend->upscalerPrepared(), std::memory_order_relaxed);
        });
        writeForcedMsaaImage(color, true);
        if (!atPresent)
          sceneUpscaled(true);
        return;
      }
      if (m_injectTaa->state() == InjectTaa::State::Calibrating) {
        // The upscaler is made while the camera is measured.
        if (m_injectPreparedFor != color && !atPresent) {
          m_injectPreparedFor = color;
          d3d12::UpscaleRequest prepare = request;
          prepare.prepareOnly = true;
          injectOnBackend([colorImage, prepare](IBackendContext* backend) {
            static_cast<d3d12::D3D12BackendContext*>(backend)->runInjectedUpscaler(colorImage, prepare);
          });
        }
        auto candidates = m_injectTaa->calibrationCandidates();
        if (candidates.empty()) {
          if (m_injectTaa->upscalingWhileMeasuring()) {
            runReplayOnlyUpscale(colorImage, request, atPresent);
            if (!atPresent)
              sceneUpscaled(false);
          }
          return;
        }
        auto calibration = m_injectTaa->calibration();
        const uint32_t generation = calibration->generation;   // written on this thread only
        injectOnBackend([colorImage, colorFormat, depthImage, cameras, frame, candidates, calibration, generation](IBackendContext* backend) {
          std::vector<uint8_t> current, previous;
          float rows[d3d12::kCameraCandidates][16] = {};
          const size_t count = (std::min)(candidates.size(), size_t(d3d12::kCameraCandidates));
          for (size_t k = 0; k < count; k++) {
            if (!cameras->pair(candidates[k].slot, frame, current, previous)
             || !taa_inject::clipToPrevClip(current, previous, candidates[k].offset, candidates[k].layout, rows[k])) {
              std::memset(rows[k], 0, sizeof(rows[k]));
              rows[k][0] = rows[k][5] = rows[k][10] = rows[k][15] = 1.0f;
            }
          }
          static_cast<d3d12::D3D12BackendContext*>(backend)->calibrateCamera(colorImage, colorFormat, depthImage,
            DXGI_FORMAT_UNKNOWN, uint32_t(count), rows, calibration, generation);
        });
        // Most of the scene drawn again with its motion: upscaled meanwhile,
        // the camera (sky, what is not drawn again) counted as still.
        if (m_injectTaa->upscalingWhileMeasuring()) {
          runReplayOnlyUpscale(colorImage, request, atPresent);
          if (!atPresent)
            sceneUpscaled(false);
        }
        return;
      }
      const taa_inject::Candidate camera = m_injectTaa->camera();
      // The camera in use checked against the picture now and then
      // (InjectTaa::validationWanted), before the upscaler writes into it.
      if (!request.directViewSize && m_injectTaa->validationWanted()) {
        auto validation = m_injectTaa->validation();
        const uint32_t generation = validation->generation;
        injectOnBackend([colorImage, colorFormat, depthImage, cameras, frame, camera, validation, generation](IBackendContext* backend) {
          std::vector<uint8_t> current, previous;
          float rows[1][16] = {};
          if (!cameras->pair(camera.slot, frame, current, previous)
           || !taa_inject::clipToPrevClip(current, previous, camera.offset, camera.layout, rows[0]))
            return;
          // Only frames in which the camera moves say anything: standing
          // still, its motion is no motion, as good as no motion by itself
          // (moving things in the picture then make both equally wrong).
          float moved = 0.0f;
          for (int i = 0; i < 16; i++)
            moved = (std::max)(moved, std::fabs(rows[0][i] - ((i % 5) == 0 ? 1.0f : 0.0f)));
          if (moved < 1e-5f)
            return;
          static_cast<d3d12::D3D12BackendContext*>(backend)->calibrateCamera(colorImage, colorFormat, depthImage,
            DXGI_FORMAT_UNKNOWN, 1, rows, validation, generation);
        });
      }
      auto ready = m_injectReady;
      auto infinite = m_injectTaa->depthInfinite();
      injectOnBackend([colorImage, request, cameras, frame, camera, ready, atPresent, infinite](IBackendContext* backend) mutable {
        std::vector<uint8_t> current, previous;
        if (!cameras->pair(camera.slot, frame, current, previous)
         || !taa_inject::clipToPrevClip(current, previous, camera.offset, camera.layout, request.clipRows)) {
          std::memset(request.clipRows, 0, sizeof(request.clipRows));
          request.clipRows[0] = request.clipRows[5] = request.clipRows[10] = request.clipRows[15] = 1.0f;
        }
        // Near, far and field of view for the upscaler (and frame generation).
        if (!current.empty()
         && taa_inject::cameraValues(current, camera.offset, camera.layout, request.cameraNear, request.cameraFar, request.cameraFovY)) {
          int expected = -1;
          if (infinite->compare_exchange_strong(expected, request.cameraFar >= FLT_MAX ? 1 : 0))
            logMessage(LogLevel::Info, "upscalerInject: depth %s far plane (near %.3g, far %.3g)",
              request.cameraFar >= FLT_MAX ? "without a" : "with a", double(request.cameraNear), double(request.cameraFar));
          request.depthInfinite = infinite->load(std::memory_order_relaxed) == 1;
        }
        // Its place and axes for frame generation.
        if (!current.empty())
          request.cameraAxesKnown = taa_inject::cameraAxes(current, camera.offset, camera.layout, request.cameraPosition,
            request.cameraUp, request.cameraRight, request.cameraForward);
        auto* d3d12Backend = static_cast<d3d12::D3D12BackendContext*>(backend);
        if (atPresent)
          d3d12Backend->deferInjectedUpscale(request, ready);
        else
          ready->store(d3d12Backend->runInjectedUpscaler(colorImage, request) || d3d12Backend->upscalerPrepared(), std::memory_order_relaxed);
      });
      // The image holds the result now, all of it.
      writeForcedMsaaImage(color, true);
      if (!atPresent)
        sceneUpscaled(true);
    }

    static const UpscaleProfile* findUpscaleProfile(uint64_t hash, uint64_t userHash) {
      // Kena: Bridge of Spirits (UE 4.26, TAAU at 67 % screen percentage).
      static const UpscaleProfile kKena = { 0xf9954c1d5d2d2546ull, 1, 2, 3, 0, 0, 27 * 16, 28 * 16, 1, 122 * 16 };
      if (hash == kKena.shaderHash)
        return &kKena;
      // A shader the user names gets the same layout.
      static UpscaleProfile user = kKena;
      if (userHash && hash == userHash) {
        user.shaderHash = userHash;
        return &user;
      }
      return nullptr;
    }

    // A texture view's image (2D textures only) and its view format.
    d3d12::D3D12BackendImage* taaImage(ID3D11View* view, DXGI_FORMAT* format) {
      if (!view)
        return nullptr;
      ComPtr<ID3D11Resource> resource;
      view->GetResource(resource.GetAddressOf());
      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      if (resource)
        resource->GetType(&dim);
      if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return nullptr;
      if (format) {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
        static_cast<ID3D11ShaderResourceView*>(view)->GetDesc(&desc);
        *format = desc.Format;
      }
      return static_cast<d3d12::D3D12BackendImage*>(getBackendImage(resource.Get()));
    }

    // The upscaler's inputs from a TAA pass's bound textures and constants
    // (its compute or pixel shader stage), all but the output.
    template<typename Stage>
    void fillTaaRequest(const Stage& stage, const UpscaleProfile& profile, uint32_t velocityMode,
                        uint32_t velocityCandidate, d3d12::UpscaleRequest& request) {
      // Constants inside the buffer bound there only.
      auto constant = [&](UINT slot, UINT offset) {
        d3d12::UpscaleRequest::Constant result;
        ID3D11Buffer* buffer = slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? stage.constantBuffers[slot] : nullptr;
        if (buffer) {
          D3D11_BUFFER_DESC desc = {};
          buffer->GetDesc(&desc);
          const uint64_t at = uint64_t(stage.constantBufferFirst[slot]) * 16 + offset;
          if (at + 16 <= desc.ByteWidth) {
            result.buffer = static_cast<d3d12::D3D12BackendBuffer*>(getBackendBuffer(buffer));
            result.offset = UINT(at);
          }
        }
        return result;
      };
      auto srv = [&](UINT slot) -> ID3D11View* {
        return slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT ? stage.srvs[slot] : nullptr;
      };
      request.kind = static_cast<upscale::Kind>(upscalerNow());
      request.color = taaImage(srv(profile.colorSlot), nullptr);
      request.depth = taaImage(srv(profile.depthSlot), &request.depthFormat);
      request.velocity = taaImage(srv(profile.velocitySlot), &request.velocityFormat);
      if (!profile.viewSizeFromTexture)
        request.viewSize = constant(profile.paramsBuffer, profile.viewSizeOffset);
      request.jitter = constant(profile.jitterBuffer != ~0u ? profile.jitterBuffer : profile.paramsBuffer,
        profile.jitterOffset);
      request.clipToPrevClip = constant(profile.viewBuffer, profile.clipToPrevClipOffset);
      request.jitterScale[0] = m_overrides.upscalerJitterScale[0] * profile.jitterScale[0];
      request.jitterScale[1] = m_overrides.upscalerJitterScale[1] * profile.jitterScale[1];
      request.sharpness = liveFloat(LiveSetting::UpscalerSharpness, m_overrides.upscalerSharpness);
      request.velocityMode = velocityMode;
      request.velocityCandidate = velocityCandidate;
      // The game's own: HDR by the color's format, the depth's direction by
      // what the game clears it to (0 inverted; unknown: inverted, as Unreal
      // Engine 4 makes it).
      if (ID3D11View* colorView = srv(profile.colorSlot)) {
        D3D11_SHADER_RESOURCE_VIEW_DESC colorDesc = {};
        static_cast<ID3D11ShaderResourceView*>(colorView)->GetDesc(&colorDesc);
        request.hdr = colorDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || colorDesc.Format == DXGI_FORMAT_R11G11B10_FLOAT
                   || colorDesc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT;
      }
      if (ID3D11View* depthView = srv(profile.depthSlot)) {
        ComPtr<ID3D11Resource> depthResource;
        depthView->GetResource(depthResource.GetAddressOf());
        auto cleared = m_depthClears.find(depthResource.Get());
        if (cleared != m_depthClears.end())
          request.depthInverted = cleared->second < 0.5f;
      }
      request.depthInfinite = request.depthInverted;
      // The scene drawn scaled inside its targets: jitter and velocities in
      // pixels are the game's, of the whole size.
      const auto resourceOf = [&](UINT slot) -> ID3D11Resource* {
        auto* view = static_cast<D3D11ShaderResourceView*>(srv(slot));
        return view ? view->GetResourceRaw() : nullptr;
      };
      request.renderHint = m_sceneScale ? m_sceneScale->hint() : 0.0f;
      if (request.color && sceneUpscalerInputs({ resourceOf(profile.colorSlot), resourceOf(profile.depthSlot), resourceOf(profile.velocitySlot) })) {
        const float factor = m_sceneScale->factor();
        request.viewSize = {};
        request.directViewSize = true;
        request.contentsScale = factor;
        request.viewSizeValue[0] = float(d3d12::dxbc::scaledExtent(request.color->getDesc().width, factor));
        request.viewSizeValue[1] = float(d3d12::dxbc::scaledExtent(request.color->getDesc().height, factor));
        request.jitterScale[0] *= d3d12::dxbc::scaledShare(request.color->getDesc().width, factor);
        request.jitterScale[1] *= d3d12::dxbc::scaledShare(request.color->getDesc().height, factor);
        request.pixelVelocityScale = factor;
      }
    }

    // After the upscaler in place of the game's pass: its output whole, and
    // whether the next frame is drawn scaled.
    void gameTaaReplaced(const d3d12::UpscaleRequest& request, std::initializer_list<ID3D11Resource*> outputs, const ImageDesc& output) {
      if (!m_sceneScale)
        return;
      for (ID3D11Resource* resource : outputs)
        sceneWhole(resource, true);
      const ImageDesc& color = request.color->getDesc();
      m_sceneScale->upscalerRan(color.width, color.height,
        color.width == output.width && color.height == output.height && m_gameTaaReady->load(std::memory_order_relaxed));
    }

    // While the pass's float velocity is measured: the game's pass runs, its
    // color and velocity are compared on the worker.
    template<typename Stage>
    void calibrateTaaVelocity(const Stage& stage, const UpscaleProfile& profile, const d3d12::UpscaleRequest& request) {
      DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;
      taaImage(profile.colorSlot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT ? stage.srvs[profile.colorSlot] : nullptr,
        &colorFormat);
      if (!request.color || !request.velocity || colorFormat == DXGI_FORMAT_UNKNOWN)
        return;
      auto calibration = m_autoTaa->calibration();
      m_backendCtx->executeOnBackend([request, colorFormat, calibration](IBackendContext* backend) {
        auto* context = static_cast<d3d12::D3D12BackendContext*>(backend);
        float viewSize[2] = { float(request.color->getDesc().width), float(request.color->getDesc().height) };
        if (request.viewSize.buffer) {
          const auto* data = static_cast<const uint8_t*>(request.viewSize.buffer->getPersistentMappedData());
          const BufferDesc& desc = request.viewSize.buffer->getDesc();
          const uint64_t size = desc.dataSize ? desc.dataSize : desc.size;
          if (!data || request.viewSize.offset + sizeof(viewSize) > size)
            return;
          std::memcpy(viewSize, data + request.viewSize.offset, sizeof(viewSize));
        }
        context->calibrateVelocity(request.color, colorFormat, request.velocity, request.velocityFormat,
          (std::min)(viewSize[0], float(request.color->getDesc().width)),
          (std::min)(viewSize[1], float(request.color->getDesc().height)), calibration);
      });
    }

    static UpscaleProfile upscaleProfileOf(const AutoTaa::Profile& p) {
      UpscaleProfile found = { p.shaderHash, p.colorSlot, p.depthSlot, p.velocitySlot, p.outputSlot,
                               p.viewSizeBuffer, p.viewSizeOffset, p.jitterOffset, p.clipBuffer, p.clipOffset };
      found.jitterBuffer = p.jitterBuffer;
      found.jitterScale[0] = p.jitterScale[0];
      found.jitterScale[1] = p.jitterScale[1];
      found.viewSizeFromTexture = p.viewSizeFromTexture;
      return found;
    }

    // d3d11.upscalerAuto found a pixel shader TAA pass: the upscaler instead
    // of the full-screen draw, its result in the pass's render target (and
    // in other targets of the same size and kind it writes, such as a copy
    // of the history). The worker draws the game's pass when it cannot.
    bool drawUpscaler(bool indexed, UINT count, UINT first, INT baseVertex) {
      if (!m_autoTaa || m_isDeferred)
        return false;
      auto* ps = static_cast<D3D11PixelShader*>(m_state.ps.shader);
      IBackendShader* shader = ps ? ps->GetBackendShader() : nullptr;
      const uint64_t hash = shader ? shader->getBytecodeHash() : 0;
      if (!hash)
        return false;
      const bool calibrating = m_autoTaa->state() == AutoTaa::State::Calibrating
        && m_autoTaa->candidateProfile().draw && m_autoTaa->candidateProfile().shaderHash == hash;
      const AutoTaa::Profile* found = m_autoTaa->profile();
      if (!calibrating && !(found && found->draw && found->shaderHash == hash))
        return false;
      const AutoTaa::Profile& p = calibrating ? m_autoTaa->candidateProfile() : *found;
      m_autoTaa->noteProfileUsed();
      const UpscaleProfile profile = upscaleProfileOf(p);
      d3d12::UpscaleRequest request;
      fillTaaRequest(m_state.ps, profile, p.velocityMode, p.velocityCandidate, request);
      if (calibrating) {
        calibrateTaaVelocity(m_state.ps, profile, request);
        return false;
      }
      auto* rtv = p.outputSlot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT
        ? static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[p.outputSlot]) : nullptr;
      ID3D11Resource* outputResource = rtv ? rtv->GetResourceRaw() : nullptr;
      auto* output = outputResource ? static_cast<d3d12::D3D12BackendImage*>(getBackendImage(outputResource)) : nullptr;
      if (!request.color || !request.depth || !request.velocity || !output
       || (!profile.viewSizeFromTexture && !request.viewSize.buffer && !request.directViewSize) || !request.jitter.buffer
       || (p.velocityMode == 0 && !request.clipToPrevClip.buffer))
        return false;
      // The other targets of the output's size and format family.
      std::array<d3d12::D3D12BackendImage*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> copies = {};
      size_t copyCount = 0;
      const ImageDesc& outputDesc = output->getDesc();
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]);
        auto* image = view && i != p.outputSlot ? static_cast<d3d12::D3D12BackendImage*>(getBackendImage(view->GetResourceRaw())) : nullptr;
        if (image && image != output && image->getDesc().width == outputDesc.width && image->getDesc().height == outputDesc.height
         && image->getDesc().sampleCount == 1 && sameFormatFamily(image->getDesc().format, outputDesc.format))
          copies[copyCount++] = image;
      }
      readForcedMsaa(outputResource);
      m_backendCtx->executeOnBackend([request, output, copies, copyCount, indexed, count, first, baseVertex, ready = m_gameTaaReady](IBackendContext* backend) {
        auto* context = static_cast<d3d12::D3D12BackendContext*>(backend);
        const bool ran = context->runDrawUpscaler(request, output, copies.data(), copyCount);
        ready->store((ran || context->upscalerPrepared()) && context->upscaledWhole(), std::memory_order_relaxed);
        if (ran)
          return;
        if (request.directViewSize) {
          context->fillFromScaled(output, request.color, request.contentsScale);
          for (size_t i = 0; i < copyCount; i++)
            context->fillFromScaled(copies[i], request.color, request.contentsScale);
          return;
        }
        if (indexed)
          context->drawIndexed(count, 1, first, baseVertex, 0);
        else
          context->draw(count, 1, first, 0);
      });
      writeForcedMsaaImage(outputResource, true);
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
        if (auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]))
          sceneWhole(view->GetResourceRaw(), true);
      }
      gameTaaReplaced(request, { outputResource }, outputDesc);
      m_gameTaaReplaced = true;
      return true;
    }

    // Formats of one typeless group (copies between them keep the bits).
    static bool sameFormatFamily(DXGI_FORMAT a, DXGI_FORMAT b) {
      auto family = [](DXGI_FORMAT f) {
        switch (f) {
          case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return DXGI_FORMAT_R8G8B8A8_TYPELESS;
          case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return DXGI_FORMAT_B8G8R8A8_TYPELESS;
          case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DXGI_FORMAT_R16G16B16A16_TYPELESS;
          case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
            return DXGI_FORMAT_R10G10B10A2_TYPELESS;
          case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
            return DXGI_FORMAT_R32G32B32A32_TYPELESS;
          default:
            return f;
        }
      };
      return family(a) == family(b);
    }

    // Records the upscaler in place of the dispatch when the bound compute
    // shader is a known TAA pass. The worker runs the game's dispatch
    // instead when the upscaler cannot run.
    bool dispatchUpscaler(UINT x, UINT y, UINT z) {
      if (m_isDeferred)
        return false;
      auto* cs = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
      IBackendShader* shader = cs ? cs->GetBackendShader() : nullptr;
      const uint64_t hash = shader ? shader->getBytecodeHash() : 0;
      const UpscaleProfile* profile = shader && m_overrides.upscalerBuiltin
        ? findUpscaleProfile(hash, m_overrides.upscalerShader) : nullptr;
      UpscaleProfile found = {};
      uint32_t velocityMode = 0, velocityCandidate = 0;
      const bool calibrating = !profile && m_autoTaa && m_autoTaa->state() == AutoTaa::State::Calibrating
        && m_autoTaa->candidateProfile().shaderHash == hash;
      if (!profile && m_autoTaa && (calibrating || (m_autoTaa->profile() && m_autoTaa->profile()->shaderHash == hash))) {
        const AutoTaa::Profile& p = calibrating ? m_autoTaa->candidateProfile() : *m_autoTaa->profile();
        if (p.draw)
          return false;
        velocityMode = p.velocityMode;
        velocityCandidate = p.velocityCandidate;
        found = upscaleProfileOf(p);
        profile = &found;
        m_autoTaa->noteProfileUsed();
      }
      if (!profile)
        return false;

      d3d12::UpscaleRequest request;
      fillTaaRequest(m_state.cs, *profile, velocityMode, velocityCandidate, request);
      ID3D11View* outputView = profile->outputSlot < D3D11_1_UAV_SLOT_COUNT ? m_state.cs.uavs[profile->outputSlot] : nullptr;
      request.output = taaImage(outputView, nullptr);
      if (calibrating) {
        calibrateTaaVelocity(m_state.cs, *profile, request);
        return false;
      }
      if (!request.color || !request.depth || !request.velocity || !request.output
       || (!profile->viewSizeFromTexture && !request.viewSize.buffer && !request.directViewSize) || !request.jitter.buffer
       || (velocityMode == 0 && !request.clipToPrevClip.buffer))
        return false;

      m_backendCtx->executeOnBackend([request, x, y, z, ready = m_gameTaaReady](IBackendContext* backend) {
        auto* context = static_cast<d3d12::D3D12BackendContext*>(backend);
        const bool ran = context->runUpscaler(request);
        ready->store((ran || context->upscalerPrepared()) && context->upscaledWhole(), std::memory_order_relaxed);
        if (ran)
          return;
        if (request.directViewSize)
          context->fillFromScaled(request.output, request.color, request.contentsScale);
        else
          context->dispatch(x, y, z);
      });
      {
        ComPtr<ID3D11Resource> outputResource;
        outputView->GetResource(outputResource.GetAddressOf());
        gameTaaReplaced(request, { outputResource.Get() }, request.output->getDesc());
      }
      m_gameTaaReplaced = true;
      return true;
    }

    void STDMETHODCALLTYPE DispatchIndirect(
        ID3D11Buffer* pBufferForArgs,
        UINT          AlignedByteOffsetForArgs) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceDispatch(("DispatchIndirect" + traceIndirectArgs(pBufferForArgs, AlignedByteOffsetForArgs, 3)).c_str());
      if (!pBufferForArgs) return;
      if (m_sceneScale && !m_isDeferred)
        prepareSceneDispatch();
      const bool computePrepared = prepareComputePipeline();
      if (m_historyOn && !m_isDeferred)
        recordCall(RecordOp::Dispatch, 0, 0, AlignedByteOffsetForArgs, 0, !computePrepared);
      if (!computePrepared) return;
      flushPendingBufferUpdates();
      // d3d11.upscalerInject: indirect dispatches read the scene too (Trine 4
      // lights its G-buffer with them) and may be the upscaler's place.
      if (m_injectTaa)
        injectObserveDispatch();
      else if (injectRecording())
        recordInjectDispatch();
      rebindComputeDispatchState();
      IBackendBuffer* backendBuf = getBackendBuffer(pBufferForArgs);
      if (backendBuf)
        m_backendCtx->dispatchIndirect(backendBuf, AlignedByteOffsetForArgs);
    }

    // ============================================================
    // ID3D11DeviceContext - Resource Operations
    // ============================================================

    void STDMETHODCALLTYPE UpdateSubresource(
        ID3D11Resource* pDstResource,
        UINT            DstSubresource,
        const D3D11_BOX* pDstBox,
        const void*     pSrcData,
        UINT            SrcRowPitch,
        UINT            SrcDepthPitch) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pDstResource || !pSrcData) return;

      D3D11_RESOURCE_DIMENSION dim;
      pDstResource->GetType(&dim);
      if (!isUpdatableResource(pDstResource, dim))
        return;
      writeForcedMsaaImage(pDstResource, !pDstBox);
      if (!DstSubresource)
        sceneWhole(pDstResource, !pDstBox);

      if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        ID3D11Buffer* buf = static_cast<ID3D11Buffer*>(pDstResource);
        auto* trackedBuffer = static_cast<D3D11Buffer*>(buf);
        // Empty boxes (in any dimension) and ranges past the buffer do
        // nothing, as in D3D11.
        if (pDstBox && (pDstBox->right <= pDstBox->left || pDstBox->bottom <= pDstBox->top
         || pDstBox->back <= pDstBox->front || pDstBox->right > trackedBuffer->GetDescRef().ByteWidth))
          return;
        IBackendBuffer* backendBuf = getBackendBuffer(trackedBuffer);
        if (m_historyOn && !m_isDeferred && (trackedBuffer->GetDescRef().BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
          const UINT bytes = pDstBox ? pDstBox->right - pDstBox->left : trackedBuffer->GetDescRef().ByteWidth;
          checkConstants(pDstResource, static_cast<const float*>(pSrcData), bytes / 4);
        }
        if (backendBuf) {
          const auto& bufferDesc = trackedBuffer->GetDescRef();
          uint64_t offset = pDstBox ? pDstBox->left : 0;
          uint64_t size   = pDstBox ? (pDstBox->right - pDstBox->left) : 0;
          // The application's data covers the D3D11 buffer; backend
          // constant buffers are padded beyond it.
          if (!pDstBox) {
            size = bufferDesc.ByteWidth;
          }
          bool renamed = false;
          bool queued = false;
          const UINT srvUavFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
          const bool fullBufferUpdate = offset == 0 && size == bufferDesc.ByteWidth;
          // Deferred contexts record the update instead: renaming would give
          // the buffer and its views the list's contents before it runs.
          const bool renameEnabled = m_renameSrvUavUpdates && !m_isDeferred;
          const bool srvUavDefaultBuffer = bufferDesc.Usage == D3D11_USAGE_DEFAULT
                                        && bufferDesc.CPUAccessFlags == 0
                                        && (bufferDesc.BindFlags & srvUavFlags);
          if (renameEnabled
           && fullBufferUpdate
           && srvUavDefaultBuffer) {
            if (auto* backendDevice = m_device->GetBackendDevice()) {
              auto renamedBuffer = backendDevice->createBuffer(&bufferDesc, nullptr);
              // The same buffer for DXUP's motion vectors.
              if (renamedBuffer)
                static_cast<d3d12::D3D12BackendBuffer*>(renamedBuffer.get())->inheritReplayId(trackedBuffer->GetBackendBuffer());
              if (renamedBuffer) {
                IBackendBuffer* newBackendBuffer = renamedBuffer.get();
                m_backendCtx->updateBuffer(newBackendBuffer, 0, size, pSrcData);

                auto oldBackendBuffer = trackedBuffer->ReplaceBackendBuffer(std::move(renamedBuffer), m_backendCtx.get());
                void* oldBackendPtr = oldBackendBuffer.get();
                if (oldBackendBuffer)
                  m_backendCtx->retainTemporaryBuffer(std::move(oldBackendBuffer));
                rebindRenamedInputAssemblerBuffer(trackedBuffer);
                rebindBufferViewsForResource(pDstResource);

                static uint32_t s_srvUavRenameLogCount = 0;
                if (s_srvUavRenameLogCount < 64u) {
                  logMessage(
                    LogLevel::Info,
                    "UpdateSubresource-SRVUAV-rename: buf=%p oldBackend=%p newBackend=%p size=%u bind=0x%x",
                    trackedBuffer,
                    oldBackendPtr,
                    newBackendBuffer,
                    bufferDesc.ByteWidth,
                    bufferDesc.BindFlags);
                  s_srvUavRenameLogCount++;
                }
                renamed = true;
              }
            }
          }
          if (!renamed
           && m_batchSrvUavUpdates
           && !fullBufferUpdate
           && srvUavDefaultBuffer) {
            queued = queuePendingBufferUpdate(trackedBuffer, offset, size, pSrcData);
          }
          if (renameEnabled && !renamed && !queued && (bufferDesc.BindFlags & srvUavFlags)) {
            static uint32_t s_srvUavRenameSkipLogCount = 0;
            if (s_srvUavRenameSkipLogCount < 64u) {
              logMessage(
                LogLevel::Info,
                "UpdateSubresource-SRVUAV-skip: buf=%p box=%u off=%llu size=%llu byteWidth=%u usage=%u cpu=0x%x bind=0x%x full=%u",
                trackedBuffer,
                pDstBox ? 1u : 0u,
                static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(size),
                bufferDesc.ByteWidth,
                static_cast<uint32_t>(bufferDesc.Usage),
                bufferDesc.CPUAccessFlags,
                bufferDesc.BindFlags,
                fullBufferUpdate ? 1u : 0u);
              s_srvUavRenameSkipLogCount++;
            }
          }
          if (!renamed && !queued)
            m_backendCtx->updateBuffer(backendBuf, offset, size, pSrcData);
          trackedBuffer->UpdateShadowData(offset, pSrcData, size);
        }
      } else {
        // Texture subresource update
        IBackendImage* backendImg = getBackendImage(pDstResource);
        if (!backendImg) return;

        logTrackedImageMutation(
          "UpdateSubresource-tracked",
          pDstResource,
          backendImg,
          DstSubresource,
          pDstBox,
          SrcRowPitch,
          SrcDepthPitch,
          pSrcData);

        const auto& imgDesc = backendImg->getDesc();
        uint32_t mipLevel   = DstSubresource % imgDesc.mipLevels;
        uint32_t arrayLayer  = DstSubresource / imgDesc.mipLevels;
        const uint32_t layers = imgDesc.type == ImageType::Tex3D ? 1u : (std::max)(imgDesc.arraySize, 1u);
        if (arrayLayer >= layers)
          return;

        uint32_t width  = (imgDesc.width  >> mipLevel) > 0 ? (imgDesc.width  >> mipLevel) : 1;
        uint32_t height = (imgDesc.height >> mipLevel) > 0 ? (imgDesc.height >> mipLevel) : 1;
        uint32_t depth  = (imgDesc.depth  >> mipLevel) > 0 ? (imgDesc.depth  >> mipLevel) : 1;

        if (pDstBox) {
          // Empty boxes and boxes past the subresource do nothing, as in
          // D3D11; D3D12 would reject the command list. Block formats
          // address whole blocks: a mip smaller than a block takes one.
          const uint32_t block = getFormatBlockSize(imgDesc.format);
          const uint32_t blockWidth = (width + block - 1) / block * block;
          const uint32_t blockHeight = (height + block - 1) / block * block;
          if (pDstBox->right <= pDstBox->left || pDstBox->bottom <= pDstBox->top || pDstBox->back <= pDstBox->front
           || pDstBox->right > blockWidth || pDstBox->bottom > blockHeight || pDstBox->back > depth)
            return;
          width  = pDstBox->right  - pDstBox->left;
          height = pDstBox->bottom - pDstBox->top;
          depth  = pDstBox->back   - pDstBox->front;
        }

        auto* backend = m_device->GetBackend();
        if (!backend) return;

        uint32_t copyRowBytes = computeRowPitch(width, imgDesc.format);
        uint32_t numRows      = computeNumRows(height, imgDesc.format);
        // 32-bit processes: in parts, whose upload memory is kept for the
        // next (the backend keeps little there, and none above 16 MB).
        constexpr uint64_t kPart = 4ull << 20;
        if (sizeof(void*) == 4 && depth == 1 && SrcRowPitch && uint64_t(copyRowBytes) * numRows > 2 * kPart
         && !static_cast<uint32_t>(imgDesc.bindFlags & BindFlags::DepthStencil) && !d3d12::isPlanarVideoFormat(imgDesc.format)) {
          const uint32_t block = getFormatBlockSize(imgDesc.format);
          const uint32_t partRows = uint32_t(kPart / copyRowBytes);
          const UINT left = pDstBox ? pDstBox->left : 0, top = pDstBox ? pDstBox->top : 0, front = pDstBox ? pDstBox->front : 0;
          for (uint32_t row = 0; row < numRows; row += partRows) {
            const D3D11_BOX part = { left, top + row * block, front, left + width,
                                     top + (std::min)((row + partRows) * block, height), front + 1 };
            UpdateSubresource(pDstResource, DstSubresource, &part,
              static_cast<const uint8_t*>(pSrcData) + size_t(row) * SrcRowPitch, SrcRowPitch, SrcDepthPitch);
          }
          return;
        }
        UploadLayout uploadLayout = getImageUploadLayout(
          m_device->GetBackendType(),
          backend,
          backendImg,
          DstSubresource,
          copyRowBytes,
          numRows,
          depth,
          pDstBox != nullptr);
        uint64_t slicePitch = static_cast<uint64_t>(uploadLayout.rowPitch) * uploadLayout.numRows;
        uint64_t totalSize  = uploadLayout.totalSize;
        // D3D11 reads the pitches only to step between rows and slices: a
        // single row (1D textures) or slice needs none.
        if (uploadLayout.numRows <= 1 && SrcRowPitch < uploadLayout.copyRowBytes)
          SrcRowPitch = uploadLayout.copyRowBytes;
        uint64_t srcDepthPitch = SrcDepthPitch && uploadLayout.depth > 1
          ? SrcDepthPitch : uint64_t(SrcRowPitch) * uploadLayout.numRows;

        BufferDesc uploadDesc = {};
        uploadDesc.size      = uploadSizeClass(totalSize);
        uploadDesc.usage     = ResourceUsage::Dynamic;
        uploadDesc.cpuAccess = CpuAccess::Write;
        auto uploadBuf = backend->createBuffer(uploadDesc);
        if (uploadBuf) {
          void* ptr = m_backendCtx->mapBuffer(uploadBuf.get(), MapMode::Write);
          if (ptr) {
            if (depth > 1 && srcDepthPitch < uint64_t(SrcRowPitch) * uploadLayout.numRows) {
              logMessage(LogLevel::Error,
                "UpdateSubresource depth pitch too small: fmt=%d %ux%ux%u sub=%u srcDepthPitch=%u required=%llu",
                imgDesc.format,
                width,
                height,
                depth,
                DstSubresource,
                SrcDepthPitch,
                static_cast<unsigned long long>(uint64_t(SrcRowPitch) * uploadLayout.numRows));
              m_backendCtx->unmapBuffer(uploadBuf.get());
              return;
            }

            auto* dst = static_cast<uint8_t*>(ptr);
            auto* src = static_cast<const uint8_t*>(pSrcData);
            for (uint32_t z = 0; z < uploadLayout.depth; z++) {
              auto* sliceSrc = src + z * srcDepthPitch;
              auto* sliceDst = dst + z * slicePitch;
              copyUploadRows(sliceDst, uploadLayout.rowPitch, sliceSrc, SrcRowPitch,
                uploadLayout.copyRowBytes, uploadLayout.numRows, imgDesc.format);
            }
            m_backendCtx->unmapBuffer(uploadBuf.get());
            ImageSubresource subres = {};
            subres.mipLevel   = mipLevel;
            subres.arrayLayer = arrayLayer;

            if (pDstBox) {
              ImageCopyRegion region = {};
              region.x      = pDstBox->left;
              region.y      = pDstBox->top;
              region.z      = pDstBox->front;
              region.width  = width;
              region.height = height;
              region.depth  = depth;
              m_backendCtx->copyBufferToImage(backendImg, subres, uploadBuf.get(), 0, &region);
            } else {
              m_backendCtx->copyBufferToImage(backendImg, subres, uploadBuf.get(), 0);
            }

            m_backendCtx->retainTemporaryBuffer(uploadBuf);
          }
        }
      }
    }

    void STDMETHODCALLTYPE CopyResource(
        ID3D11Resource* pDstResource,
        ID3D11Resource* pSrcResource) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("CopyResource dst=%p src=%p", static_cast<void*>(pDstResource), static_cast<void*>(pSrcResource)));
      // The native runtime drops a copy onto itself or into an immutable
      // resource.
      if (!pDstResource || !pSrcResource || pDstResource == pSrcResource
       || resourceUsage(pDstResource) == D3D11_USAGE_IMMUTABLE)
        return;
      flushPendingBufferUpdates();
      if (m_autoTaa)
        m_autoTaa->noteCopy(pDstResource, pSrcResource);

      D3D11_RESOURCE_DIMENSION dstDim, srcDim;
      pDstResource->GetType(&dstDim);
      pSrcResource->GetType(&srcDim);

      if (dstDim != srcDim) return;

      if (dstDim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        auto* dstBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pDstResource));
        auto* srcBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pSrcResource));
        IBackendBuffer* dstBuf = getBackendBuffer(dstBuffer);
        IBackendBuffer* srcBuf = getBackendBuffer(srcBuffer);
        // D3D11 copies only buffers of the same size and drops the call
        // otherwise.
        if (dstBuf && srcBuf && dstBuffer->GetDescRef().ByteWidth == srcBuffer->GetDescRef().ByteWidth) {
          uint64_t size = srcBuffer->GetDescRef().ByteWidth;
          m_backendCtx->copyBuffer(dstBuf, 0, srcBuf, 0, size);
          dstBuffer->CopyShadowDataFrom(srcBuffer, 0u, 0u, size);
        }
      } else {
        IBackendImage* dstImg = getBackendImage(pDstResource);
        IBackendImage* srcImg = getBackendImage(pSrcResource);
        if (dstImg && srcImg) {
          const auto& dstDesc = dstImg->getDesc();
          const auto& srcDesc = srcImg->getDesc();
          // D3D11 copies only textures of the same layout in compatible
          // formats and drops the call otherwise; D3D12 would reject the
          // command list.
          if (dstDesc.width != srcDesc.width || dstDesc.height != srcDesc.height || dstDesc.depth != srcDesc.depth
           || dstDesc.mipLevels != srcDesc.mipLevels || dstDesc.arraySize != srcDesc.arraySize
           || dstDesc.sampleCount != srcDesc.sampleCount
           || getFormatBlockSize(dstDesc.format) != getFormatBlockSize(srcDesc.format)
           || !copyableFormats(dstDesc.format, srcDesc.format))
            return;
          sceneCopied(pDstResource, pSrcResource);
          const bool shadowAlong = forcedMsaaShadowCopyable(pDstResource, pSrcResource);
          readForcedMsaa(pSrcResource, !shadowAlong);
          writeForcedMsaaImage(pDstResource, true);
          copyForcedMsaaShadow(pDstResource, pSrcResource, shadowAlong);
          uint32_t dstMipLevels = dstDesc.mipLevels ? dstDesc.mipLevels : 1u;
          uint32_t srcMipLevels = srcDesc.mipLevels ? srcDesc.mipLevels : 1u;
          uint32_t mipLevels = (std::min)(dstMipLevels, srcMipLevels);
          uint32_t dstArrayLayers = dstDesc.type == ImageType::Tex3D ? 1u : (dstDesc.arraySize ? dstDesc.arraySize : 1u);
          uint32_t srcArrayLayers = srcDesc.type == ImageType::Tex3D ? 1u : (srcDesc.arraySize ? srcDesc.arraySize : 1u);
          uint32_t arrayLayers = (std::min)(dstArrayLayers, srcArrayLayers);

          for (uint32_t arrayLayer = 0; arrayLayer < arrayLayers; arrayLayer++) {
            for (uint32_t mipLevel = 0; mipLevel < mipLevels; mipLevel++) {
              ImageSubresource dstSub = {};
              dstSub.mipLevel = mipLevel;
              dstSub.arrayLayer = arrayLayer;

              ImageSubresource srcSub = {};
              srcSub.mipLevel = mipLevel;
              srcSub.arrayLayer = arrayLayer;

              m_backendCtx->copyImage(dstImg, dstSub, srcImg, srcSub);
            }
          }
        }
      }
    }

    void STDMETHODCALLTYPE CopySubresourceRegion(
        ID3D11Resource* pDstResource,
        UINT            DstSubresource,
        UINT            DstX,
        UINT            DstY,
        UINT            DstZ,
        ID3D11Resource* pSrcResource,
        UINT            SrcSubresource,
        const D3D11_BOX* pSrcBox) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("CopySubresourceRegion dst=%p sub=%u at %u,%u,%u src=%p sub=%u box=%d", static_cast<void*>(pDstResource), DstSubresource, DstX, DstY, DstZ, static_cast<void*>(pSrcResource), SrcSubresource, pSrcBox ? 1 : 0));
      if (!pDstResource || !pSrcResource || resourceUsage(pDstResource) == D3D11_USAGE_IMMUTABLE) return;
      flushPendingBufferUpdates();
      readForcedMsaa(pSrcResource);
      writeForcedMsaaImage(pDstResource);
      if (m_sceneScale) {
        const D3D11Texture2D* dst = texture2DOf(pDstResource);
        const D3D11Texture2D* src = texture2DOf(pSrcResource);
        if (dst && src && !pSrcBox && !DstX && !DstY && !DstZ && !DstSubresource && !SrcSubresource
         && dst->GetDescRef().Width == src->GetDescRef().Width && dst->GetDescRef().Height == src->GetDescRef().Height
         && dst->GetDescRef().ArraySize == 1) {
          sceneCopied(pDstResource, pSrcResource);
        } else {
          if (!SrcSubresource)
            sceneWhole(pSrcResource);
          if (!DstSubresource)
            sceneWhole(pDstResource);
        }
      }

      D3D11_RESOURCE_DIMENSION dstDim, srcDim;
      pDstResource->GetType(&dstDim);
      pSrcResource->GetType(&srcDim);

      if (dstDim == D3D11_RESOURCE_DIMENSION_BUFFER && srcDim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        auto* dstBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pDstResource));
        auto* srcBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pSrcResource));
        IBackendBuffer* dstBuf = getBackendBuffer(dstBuffer);
        IBackendBuffer* srcBuf = getBackendBuffer(srcBuffer);
        if (dstBuf && srcBuf) {
          // Ranges outside either buffer are cut off, as D3D11 does; D3D12
          // would reject the whole command list. Boxes empty in any
          // dimension copy nothing.
          const uint64_t srcSize = srcBuffer->GetDescRef().ByteWidth;
          const uint64_t dstSize = dstBuffer->GetDescRef().ByteWidth;
          uint64_t srcOffset = pSrcBox ? pSrcBox->left : 0;
          uint64_t srcEnd    = pSrcBox ? (std::min)(uint64_t(pSrcBox->right), srcSize) : srcSize;
          if (srcOffset >= srcEnd || DstX >= dstSize
           || (pSrcBox && (pSrcBox->bottom <= pSrcBox->top || pSrcBox->back <= pSrcBox->front)))
            return;
          uint64_t size = (std::min)(srcEnd - srcOffset, dstSize - DstX);
          if (dstBuf != srcBuf)
            m_backendCtx->copyBuffer(dstBuf, DstX, srcBuf, srcOffset, size);
          else if (DstX != srcOffset)
            copyBufferWithin(dstBuf, DstX, srcOffset, size);
          dstBuffer->CopyShadowDataFrom(srcBuffer, DstX, srcOffset, size);
        }
      } else {
        IBackendImage* dstImg = getBackendImage(pDstResource);
        IBackendImage* srcImg = getBackendImage(pSrcResource);
        if (dstImg && srcImg) {
          logTrackedImageCopy(
            "CopySubresourceRegion-tracked",
            pDstResource,
            dstImg,
            DstSubresource,
            DstX,
            DstY,
            DstZ,
            pSrcResource,
            srcImg,
            SrcSubresource,
            pSrcBox);

          ImageSubresource dstSub = {};
          uint32_t dstMipLevels = dstImg->getDesc().mipLevels ? dstImg->getDesc().mipLevels : 1u;
          dstSub.mipLevel   = DstSubresource % dstMipLevels;
          dstSub.arrayLayer = DstSubresource / dstMipLevels;
          ImageSubresource srcSub = {};
          uint32_t srcMipLevels = srcImg->getDesc().mipLevels ? srcImg->getDesc().mipLevels : 1u;
          srcSub.mipLevel   = SrcSubresource % srcMipLevels;
          srcSub.arrayLayer = SrcSubresource / srcMipLevels;

          const auto& dstDesc = dstImg->getDesc();
          const auto& srcDesc = srcImg->getDesc();
          const uint32_t dstLayers = dstDesc.type == ImageType::Tex3D ? 1u : (std::max)(dstDesc.arraySize, 1u);
          const uint32_t srcLayers = srcDesc.type == ImageType::Tex3D ? 1u : (std::max)(srcDesc.arraySize, 1u);
          if (dstSub.arrayLayer >= dstLayers || srcSub.arrayLayer >= srcLayers)
            return;

          ImageCopyRegion region = {};
          ImageCopyRegion* regionPtr = nullptr;
          if (pSrcBox) {
            region.x = pSrcBox->left;
            region.y = pSrcBox->top;
            region.z = pSrcBox->front;
            region.width = pSrcBox->right - pSrcBox->left;
            region.height = pSrcBox->bottom - pSrcBox->top;
            region.depth = pSrcBox->back - pSrcBox->front;
            regionPtr = &region;
            if (pSrcBox->right <= pSrcBox->left || pSrcBox->bottom <= pSrcBox->top || pSrcBox->back <= pSrcBox->front)
              return;
          }

          // Regions outside either subresource are cut off, as D3D11 does;
          // D3D12 would reject the whole command list. Formats of one element
          // size copy element for element, a block of a compressed format
          // for a texel of an uncompressed one: the cut is in elements.
          // D3D11 drops copies between other formats (copyableFormats).
          if (!copyableFormats(dstDesc.format, srcDesc.format))
            return;
          if (formatElementBytes(dstDesc.format) == formatElementBytes(srcDesc.format)) {
            auto extent = [](uint32_t size, uint32_t mip) { return (std::max)(size >> mip, 1u); };
            auto elements = [](uint32_t texels, uint32_t block) { return (texels + block - 1) / block; };
            const uint32_t srcBlock = getFormatBlockSize(srcDesc.format);
            const uint32_t dstBlock = getFormatBlockSize(dstDesc.format);
            const uint32_t srcW = extent(srcDesc.width, srcSub.mipLevel);
            const uint32_t srcH = extent(srcDesc.height, srcSub.mipLevel);
            const uint32_t srcD = srcDesc.type == ImageType::Tex3D ? extent(srcDesc.depth, srcSub.mipLevel) : 1u;
            const uint32_t dstW = extent(dstDesc.width, dstSub.mipLevel);
            const uint32_t dstH = extent(dstDesc.height, dstSub.mipLevel);
            const uint32_t dstD = dstDesc.type == ImageType::Tex3D ? extent(dstDesc.depth, dstSub.mipLevel) : 1u;
            if (!regionPtr) {
              region = { 0, 0, 0, srcW, srcH, srcD };
              regionPtr = &region;
            }
            const uint32_t srcX = region.x / srcBlock, srcY = region.y / srcBlock;
            const uint32_t dstX = DstX / dstBlock, dstY = DstY / dstBlock;
            if (srcX >= elements(srcW, srcBlock) || srcY >= elements(srcH, srcBlock) || region.z >= srcD
             || dstX >= elements(dstW, dstBlock) || dstY >= elements(dstH, dstBlock) || DstZ >= dstD)
              return;
            const uint32_t width = (std::min)({ elements(region.x + region.width, srcBlock) - srcX,
              elements(srcW, srcBlock) - srcX, elements(dstW, dstBlock) - dstX });
            const uint32_t height = (std::min)({ elements(region.y + region.height, srcBlock) - srcY,
              elements(srcH, srcBlock) - srcY, elements(dstH, dstBlock) - dstY });
            // In source texels; a block at the edge of the source ends there.
            region.width  = (std::min)(width * srcBlock, srcW - region.x);
            region.height = (std::min)(height * srcBlock, srcH - region.y);
            region.depth  = (std::min)({ region.depth, srcD - region.z, dstD - DstZ });
            // Whole-subresource copies keep the fast path.
            if (!pSrcBox && region.width == srcW && region.height == srcH && region.depth == srcD
             && DstX == 0 && DstY == 0 && DstZ == 0 && srcBlock == dstBlock)
              regionPtr = nullptr;
          }

          // A subresource copied onto itself (and a staging texture, whose
          // subresources share one buffer) goes through a temporary image:
          // D3D12 cannot have it in the copy source and destination states
          // at once, and D3D11 copies overlapping regions as if through one
          // (CopyWithOverlap). A region copied to where it is stays as it is.
          const bool sameSubresource = dstImg == srcImg && dstSub.mipLevel == srcSub.mipLevel
            && dstSub.arrayLayer == srcSub.arrayLayer;
          if (sameSubresource && (!regionPtr || (region.x == DstX && region.y == DstY && region.z == DstZ)))
            return;
          if (sameSubresource || (dstImg == srcImg && srcImg->isCpuAccessible())) {
            if (!regionPtr) {
              auto extent = [](uint32_t size, uint32_t mip) { return (std::max)(size >> mip, 1u); };
              region = { 0, 0, 0, extent(srcDesc.width, srcSub.mipLevel), extent(srcDesc.height, srcSub.mipLevel),
                srcDesc.type == ImageType::Tex3D ? extent(srcDesc.depth, srcSub.mipLevel) : 1u };
            }
            copyImageWithin(srcImg, dstSub, DstX, DstY, DstZ, srcSub, region);
            return;
          }

          m_backendCtx->copyImageRegion(dstImg, dstSub, DstX, DstY, DstZ, srcImg, srcSub, regionPtr);
        }
      }
    }

    void STDMETHODCALLTYPE CopyStructureCount(
        ID3D11Buffer*              pDstBuffer,
        UINT                       DstAlignedByteOffset,
        ID3D11UnorderedAccessView* pSrcView) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("CopyStructureCount dst=%p off=%u %s", static_cast<void*>(pDstBuffer), DstAlignedByteOffset, traceView(pSrcView, true).c_str()));
      if (!pDstBuffer || !pSrcView) return;
      flushPendingBufferUpdates();
      IBackendBuffer* backendDst = getBackendBuffer(pDstBuffer);
      IBackendBufferView* backendView = getBackendBufferUAV(pSrcView);
      if (backendDst && backendView)
        m_backendCtx->copyStructureCount(backendDst, DstAlignedByteOffset, backendView);
    }

    // ============================================================
    // ID3D11DeviceContext - Map / Unmap
    // ============================================================

    HRESULT STDMETHODCALLTYPE Map(
        ID3D11Resource*           pResource,
        UINT                      Subresource,
        D3D11_MAP                 MapType,
        UINT                      MapFlags,
        D3D11_MAPPED_SUBRESOURCE* pMappedResource) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pResource || !pMappedResource) return E_INVALIDARG;
      // Deferred contexts map dynamic resources for writing without reads
      // only (native runtime).
      if (m_isDeferred && (resourceUsage(pResource) != D3D11_USAGE_DYNAMIC
       || (MapType != D3D11_MAP_WRITE_DISCARD && MapType != D3D11_MAP_WRITE_NO_OVERWRITE)))
        return E_INVALIDARG;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed) && !m_probing)
        logMessage(LogLevel::Warn, "draw trace%s: Map %p sub=%u type=%u flags=0x%x",
          m_isDeferred ? " (deferred)" : "", static_cast<void*>(pResource), Subresource,
          static_cast<unsigned>(MapType), MapFlags);

      D3D11_RESOURCE_DIMENSION dim;
      pResource->GetType(&dim);

      if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        auto* trackedBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pResource));
        MapMode mode = convertMapType(MapType);
        const auto& bufferDesc = trackedBuffer->GetDescRef();

        bool renamedForDiscard = false;
        void* discardedData = nullptr;

        // WRITE_DISCARD gives the buffer new memory: in place when the
        // backend can, else a new buffer that its views follow.
        if (bufferDesc.Usage == D3D11_USAGE_DYNAMIC && mode == MapMode::WriteDiscard) {
          discardedData = m_backendCtx->discardBuffer(getBackendBuffer(trackedBuffer));
          if (discardedData) {
            // The backend binds constant buffers again at their new memory.
            if (bufferDesc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))
              rebindRenamedInputAssemblerBuffer(trackedBuffer);
            renamedForDiscard = true;
          }
          if (!discardedData) {
            if (auto* backendDevice = m_device->GetBackendDevice()) {
              auto renamedBuffer = backendDevice->createBuffer(&bufferDesc, nullptr);
              // The same buffer for DXUP's motion vectors.
              if (renamedBuffer)
                static_cast<d3d12::D3D12BackendBuffer*>(renamedBuffer.get())->inheritReplayId(trackedBuffer->GetBackendBuffer());
              if (renamedBuffer) {
                if (m_isDeferred) {
                  // Other contexts keep seeing the old contents until the
                  // command list runs, as in D3D11: the memory is this
                  // context's (its views are pointed at it in the list,
                  // see bufferSrvForBind), and the buffer gets it when the
                  // list runs on the immediate context.
                  renamedBuffer->pinnedContents = true;
                  m_backendCtx->noteListContents(renamedBuffer.get());
                  m_recordedDiscards.emplace_back(trackedBuffer, renamedBuffer);
                  m_bufferOverrides[trackedBuffer] = std::move(renamedBuffer);
                  if (bufferDesc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)
                    rebindRenamedConstantBuffer(trackedBuffer);
                  if (bufferDesc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))
                    rebindRenamedInputAssemblerBuffer(trackedBuffer);
                  if (bufferDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
                    rebindBufferViewsForResource(pResource);
                  renamedForDiscard = true;
                } else {
                  // No log here: games discard thousands of buffers a
                  // frame.
                  auto oldBackendBuffer = trackedBuffer->ReplaceBackendBuffer(std::move(renamedBuffer), m_backendCtx.get());
                  if (oldBackendBuffer)
                    m_backendCtx->retainTemporaryBuffer(std::move(oldBackendBuffer));

                  if (bufferDesc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)
                    rebindRenamedConstantBuffer(trackedBuffer);
                  if (bufferDesc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER))
                    rebindRenamedInputAssemblerBuffer(trackedBuffer);
                  if (bufferDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE)
                    rebindBufferViewsForResource(pResource);
                  renamedForDiscard = true;
                }
              }
            }
          }
        }

        IBackendBuffer* backendBuf = getBackendBuffer(trackedBuffer);
        if (!backendBuf) return E_INVALIDARG;

        // Staging buffers wait for the GPU work that uses them, as in D3D11,
        // or report that it still runs.
        if (bufferDesc.Usage == D3D11_USAGE_STAGING) {
          flushPendingBufferUpdates();
          if (!m_backendCtx->waitForGpuUse(backendBuf->gpuUse, (MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0))
            return DXGI_ERROR_WAS_STILL_DRAWING;
        } else if (mode == MapMode::Read || mode == MapMode::ReadWrite) {
          flushPendingBufferUpdates();
          m_backendCtx->synchronize();
        }

        const UINT trackedIaFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER;
        static uint32_t s_dynamicIaMapLogCount = 0;
        if ((bufferDesc.BindFlags & trackedIaFlags) && bufferDesc.ByteWidth >= (1u << 20) && s_dynamicIaMapLogCount < 128u) {
          logMessage(
            LogLevel::Info,
            "Map-dynamic-ia: buf=%p backend=%p mode=%u mapType=%u flags=0x%x size=%u bind=0x%x usage=%u cpu=0x%x",
            trackedBuffer,
            backendBuf,
            static_cast<uint32_t>(mode),
            static_cast<uint32_t>(MapType),
            MapFlags,
            bufferDesc.ByteWidth,
            bufferDesc.BindFlags,
            static_cast<uint32_t>(bufferDesc.Usage),
            bufferDesc.CPUAccessFlags);
          s_dynamicIaMapLogCount++;
        }

        MapMode backendMapMode = renamedForDiscard ? MapMode::Write : mode;
        void* ptr = discardedData ? discardedData : m_backendCtx->mapBuffer(backendBuf, backendMapMode);
        if (!ptr) {
          if (MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT)
            return DXGI_ERROR_WAS_STILL_DRAWING;
          return E_FAIL;
        }

        pMappedResource->pData      = ptr;
        pMappedResource->RowPitch   = trackedBuffer->GetDescRef().ByteWidth;
        pMappedResource->DepthPitch = 0;
        // Mapped constant buffers are write-combined memory, too slow to
        // read back: only UpdateSubresource's are checked.
        if (m_historyOn && !m_isDeferred && bufferDesc.Usage == D3D11_USAGE_STAGING
         && (mode == MapMode::Read || mode == MapMode::ReadWrite))
          checkReadback(pResource, ptr, bufferDesc.ByteWidth, 1, bufferDesc.ByteWidth, DXGI_FORMAT_R32_FLOAT, true);

        if (trackedBuffer->HasShadowData()) {
          BufferMapInfo info = {};
          info.buffer  = trackedBuffer;
          info.mapMode = mode;
          info.data    = ptr;
          m_bufferMappings[pResource] = info;
        } else if (!m_bufferMappings.empty()) {
          m_bufferMappings.erase(pResource);
        }

        return S_OK;
      }

      // Texture mapping - use a staging buffer
      {
        IBackendImage* backendImg = getBackendImage(pResource);
        if (!backendImg) return E_INVALIDARG;

        // Staging textures are CPU-visible memory: returned directly once
        // the GPU finished the work that uses them.
        if (backendImg->isCpuAccessible()) {
          // An upload the GPU still copies from gets other memory with the
          // same contents instead of waiting, as D3D11 drivers rename it.
          const bool renamed = MapType != D3D11_MAP_READ && m_backendCtx->renameStagingImage(backendImg);
          if (!renamed && !m_backendCtx->waitForGpuUse(backendImg->gpuUse, (MapFlags & D3D11_MAP_FLAG_DO_NOT_WAIT) != 0))
            return DXGI_ERROR_WAS_STILL_DRAWING;
          ImageSubresourceLayout layout;
          uint8_t* mapped = backendImg->mapStaging(Subresource, convertMapType(MapType), layout);
          if (!mapped)
            return E_INVALIDARG;
          pMappedResource->pData      = mapped;
          pMappedResource->RowPitch   = layout.rowPitch;
          pMappedResource->DepthPitch = layout.depthPitch;
          if (m_historyOn && !m_isDeferred && MapType == D3D11_MAP_READ) {
            const auto& d = backendImg->getDesc();
            const uint32_t mip = Subresource % (std::max)(1u, d.mipLevels);
            checkReadback(pResource, mapped, layout.rowPitch, (std::max)(1u, d.height >> mip),
                          (std::max)(1u, d.width >> mip), d.format, false);
          }
          return S_OK;
        }

        const auto& imgDesc = backendImg->getDesc();
        uint32_t mipLevel   = Subresource % imgDesc.mipLevels;
        uint32_t arrayLayer  = Subresource / imgDesc.mipLevels;
        uint32_t mipW = (imgDesc.width  >> mipLevel) > 0 ? (imgDesc.width  >> mipLevel) : 1;
        uint32_t mipH = (imgDesc.height >> mipLevel) > 0 ? (imgDesc.height >> mipLevel) : 1;
        uint32_t mipD = (imgDesc.depth  >> mipLevel) > 0 ? (imgDesc.depth  >> mipLevel) : 1;

        auto* backend = m_device->GetBackend();
        if (!backend) return E_FAIL;

        MapMode mode = convertMapType(MapType);
        UploadLayout uploadLayout = getImageUploadLayout(
          m_device->GetBackendType(),
          backend,
          backendImg,
          Subresource,
          computeRowPitch(mipW, imgDesc.format),
          computeNumRows(mipH, imgDesc.format),
          mipD);
        uint64_t slicePitch = static_cast<uint64_t>(uploadLayout.rowPitch) * uploadLayout.numRows;

        BufferDesc stagingDesc = {};
        stagingDesc.size      = uploadLayout.totalSize;
        stagingDesc.usage     = ResourceUsage::Staging;
        stagingDesc.cpuAccess = (mode == MapMode::Read || mode == MapMode::ReadWrite)
          ? CpuAccess::Read
          : CpuAccess::Write;
        auto stagingBuf = backend->createBuffer(stagingDesc);
        if (!stagingBuf) return E_FAIL;

        // If reading, copy image data to staging buffer first
        if (mode == MapMode::Read || mode == MapMode::ReadWrite) {
          ImageSubresource subres = {};
          subres.mipLevel   = mipLevel;
          subres.arrayLayer = arrayLayer;
          m_backendCtx->copyImageToBuffer(stagingBuf.get(), 0, backendImg, subres);
          m_backendCtx->flush();
          m_backendCtx->synchronize();
        }

        // The staging buffer is new: nothing reads it but the copy at
        // Unmap, which a discard would only move to another buffer (and
        // the backend's single staged discard map would lose it to the
        // next texture mapped).
        const bool reads = mode == MapMode::Read || mode == MapMode::ReadWrite;
        void* ptr = m_backendCtx->mapBuffer(stagingBuf.get(), reads ? mode : MapMode::Write);
        if (!ptr) return E_FAIL;

        pMappedResource->pData      = ptr;
        pMappedResource->RowPitch   = uploadLayout.rowPitch;
        pMappedResource->DepthPitch = static_cast<UINT>(slicePitch);

        // Store the staging buffer for Unmap
        m_textureStagingBuffers[pResource] = TextureStagingInfo{
          stagingBuf, backendImg, Subresource, mode,
          uploadLayout.rowPitch, static_cast<uint32_t>(slicePitch)
        };
        return S_OK;
      }
    }

    void STDMETHODCALLTYPE Unmap(
        ID3D11Resource* pResource,
        UINT            Subresource) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pResource) return;

      D3D11_RESOURCE_DIMENSION dim;
      pResource->GetType(&dim);

      if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
        auto* trackedBuffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(pResource));
        IBackendBuffer* backendBuf = getBackendBuffer(trackedBuffer);

        // Only buffers with CPU shadow copies are tracked while mapped.
        if (!m_bufferMappings.empty()) {
          auto mapIt = m_bufferMappings.find(pResource);
          if (mapIt != m_bufferMappings.end()) {
            const auto& info = mapIt->second;
            if (info.buffer && info.data && isWritableMapMode(info.mapMode))
              info.buffer->UpdateShadowData(0u, info.data, info.buffer->GetShadowSize());
            m_bufferMappings.erase(mapIt);
          }
        }

        if (backendBuf)
          m_backendCtx->unmapBuffer(backendBuf);
      } else {
        IBackendImage* image = getBackendImage(pResource);
        if (image && image->isCpuAccessible()) {
          image->unmapStaging(Subresource);
          return;
        }
        // Texture unmapping - flush staging buffer back to image if written
        auto it = m_textureStagingBuffers.find(pResource);
        if (it != m_textureStagingBuffers.end()) {
          auto& info = it->second;
          const auto& imgDesc = info.image->getDesc();
          uint32_t mipLevel   = info.subresource % imgDesc.mipLevels;
          uint32_t arrayLayer = info.subresource / imgDesc.mipLevels;
          uint32_t mipW = (imgDesc.width  >> mipLevel) > 0 ? (imgDesc.width  >> mipLevel) : 1;
          uint32_t mipH = (imgDesc.height >> mipLevel) > 0 ? (imgDesc.height >> mipLevel) : 1;
          uint32_t mipD = (imgDesc.depth  >> mipLevel) > 0 ? (imgDesc.depth  >> mipLevel) : 1;

          if (info.mapMode == MapMode::Write || info.mapMode == MapMode::ReadWrite
           || info.mapMode == MapMode::WriteDiscard
           || info.mapMode == MapMode::WriteNoOverwrite) {
            ImageSubresource subres = {};
            subres.mipLevel   = mipLevel;
            subres.arrayLayer = arrayLayer;

            auto* backend = m_device->GetBackend();
            if (!backend) {
              m_backendCtx->unmapBuffer(info.stagingBuffer.get());
              m_textureStagingBuffers.erase(it);
              return;
            }

            UploadLayout uploadLayout = getImageUploadLayout(
              m_device->GetBackendType(),
              backend,
              info.image,
              info.subresource,
              computeRowPitch(mipW, imgDesc.format),
              computeNumRows(mipH, imgDesc.format),
              mipD);

            // Unmap is not predicated: the copy back runs whatever the
            // application's predicate says.
            const bool predicated = m_state.predicate != nullptr;
            if (predicated)
              m_backendCtx->suspendPredication(true);
            if (info.stagingBuffer->getDesc().cpuAccess == CpuAccess::Read) {
              m_backendCtx->unmapBuffer(info.stagingBuffer.get());

              void* srcPtr = m_backendCtx->mapBuffer(info.stagingBuffer.get(), MapMode::Read);
              if (srcPtr) {
                BufferDesc uploadDesc = {};
                uploadDesc.size      = uploadLayout.totalSize;
                uploadDesc.usage     = ResourceUsage::Dynamic;
                uploadDesc.cpuAccess = CpuAccess::Write;

                auto uploadBuf = backend->createBuffer(uploadDesc);
                if (uploadBuf) {
                  void* dstPtr = m_backendCtx->mapBuffer(uploadBuf.get(), MapMode::Write);
                  if (dstPtr) {
                    std::memcpy(dstPtr, srcPtr, static_cast<size_t>(uploadLayout.totalSize));
                    m_backendCtx->unmapBuffer(uploadBuf.get());
                    m_backendCtx->copyBufferToImage(info.image, subres, uploadBuf.get(), 0);
                    m_backendCtx->retainTemporaryBuffer(uploadBuf);
                  }
                }

                m_backendCtx->unmapBuffer(info.stagingBuffer.get());
              }
            } else {
              m_backendCtx->unmapBuffer(info.stagingBuffer.get());
              m_backendCtx->copyBufferToImage(info.image, subres, info.stagingBuffer.get(), 0);
              m_backendCtx->retainTemporaryBuffer(info.stagingBuffer);
            }
            if (predicated)
              m_backendCtx->suspendPredication(false);
          } else {
            m_backendCtx->unmapBuffer(info.stagingBuffer.get());
          }

          m_textureStagingBuffers.erase(it);
        }
      }
    }

    // ============================================================
    // ID3D11DeviceContext - Clear Operations
    // ============================================================

    void STDMETHODCALLTYPE ClearRenderTargetView(
        ID3D11RenderTargetView* pRenderTargetView,
        const FLOAT             ColorRGBA[4]) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pRenderTargetView || !ColorRGBA) return;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed)) {
        ComPtr<ID3D11Resource> resource;
        pRenderTargetView->GetResource(resource.GetAddressOf());
        traceCall(formatTrace("ClearRenderTargetView %p %s color=%.3f,%.3f,%.3f,%.3f", static_cast<void*>(resource.Get()), describeTraceResource(resource.Get()).c_str(),
          ColorRGBA[0], ColorRGBA[1], ColorRGBA[2], ColorRGBA[3]));
      }
      IBackendImageView* backendRTV = getBackendRTV(pRenderTargetView);
      if (m_historyOn && !m_isDeferred)
        recordClear(RecordOp::ClearColor, pRenderTargetView, backendRTV, ColorRGBA);
      {
        auto* view = static_cast<D3D11RenderTargetView*>(pRenderTargetView);
        if (IBackendImageView* shadow = clearedForcedMsaaShadow(view->GetResourceRaw(), view->GetShadowView(), true))
          m_backendCtx->clearRenderTarget(shadow, ColorRGBA);
      }
      sceneCleared(static_cast<D3D11RenderTargetView*>(pRenderTargetView));
      if (backendRTV) {
        logTrackedRenderTargetClear(pRenderTargetView, backendRTV, ColorRGBA);
        m_backendCtx->clearRenderTarget(backendRTV, ColorRGBA);
      }
    }

    void STDMETHODCALLTYPE ClearDepthStencilView(
        ID3D11DepthStencilView* pDepthStencilView,
        UINT                    ClearFlags,
        FLOAT                   Depth,
        UINT8                   Stencil) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pDepthStencilView) return;
      auto* view = static_cast<D3D11DepthStencilView*>(pDepthStencilView);
      // Only planes the format has and the view writes are cleared (native
      // runtime): a clear of none does nothing, D3D12 would get an empty or
      // invalid clear.
      const UINT allPlanes = hazard_detail::hasStencil(view->GetPipelineFormat())
        ? (D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL) : D3D11_CLEAR_DEPTH;
      const UINT writtenPlanes = depthStencilWriteRange(pDepthStencilView).planes;
      ClearFlags &= ((writtenPlanes & 1u) ? D3D11_CLEAR_DEPTH : 0u) | ((writtenPlanes & 2u) ? D3D11_CLEAR_STENCIL : 0u);
      if (!ClearFlags) return;
      if (ClearFlags & D3D11_CLEAR_DEPTH)
        sceneCleared(view);
      // The depth a buffer is cleared to tells its direction (0: inverted),
      // for upscalers that take a game's TAA inputs (d3d11.upscalerAuto).
      if ((ClearFlags & D3D11_CLEAR_DEPTH) && m_overrides.upscaler) {
        if (ID3D11Resource* cleared = view->GetResourceRaw()) {
          if (m_isDeferred) {
            if (injectRecording())
              recordInjectDepthClear(cleared, Depth);
          } else {
            if (m_depthClears.size() > 64)
              m_depthClears.clear();
            m_depthClears[cleared] = Depth;
          }
        }
      }
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed)) {
        ComPtr<ID3D11Resource> resource;
        pDepthStencilView->GetResource(resource.GetAddressOf());
        traceCall(formatTrace("ClearDepthStencilView %p %s flags=%u depth=%.3f stencil=%u", static_cast<void*>(resource.Get()), describeTraceResource(resource.Get()).c_str(),
          ClearFlags, Depth, unsigned(Stencil)));
      }
      IBackendImageView* backendDSV = getBackendDSV(pDepthStencilView);
      if (m_historyOn && !m_isDeferred) {
        const float value[4] = { Depth, float(Stencil), float(ClearFlags), 0.0f };
        recordClear(RecordOp::ClearDepth, pDepthStencilView, backendDSV, value);
      }
      {
        // All of it is cleared when every plane of the format is.
        if (IBackendImageView* shadow = clearedForcedMsaaShadow(view->GetResourceRaw(), view->GetShadowView(),
              ClearFlags == allPlanes)) {
          m_backendCtx->clearDepthStencil(shadow, Depth, Stencil, ClearFlags);
          if (ClearFlags & D3D11_CLEAR_STENCIL) {
            D3D11Texture2D* texture = forcedMsaaTexture(view->GetResourceRaw());
            texture->SetMsaaImageStencilOld(false);
            texture->SetMsaaShadowStencilOld(false);
          }
        }
      }
      if (backendDSV) {
        m_backendCtx->clearDepthStencil(backendDSV, Depth, Stencil, ClearFlags);
      }
    }

    void STDMETHODCALLTYPE ClearState() override {
      DXUP_CONTEXT_MT_GUARD;
      m_backendCtx->clearState();
      releaseAllBindings();
      invalidatePipelines();
      invalidateWriteBindings();
      invalidateSentScissors();
      // The command list keeps its dynamic state: back to the defaults,
      // which later calls with default values take as unchanged.
      m_backendCtx->setBlendFactor(m_state.om.blendFactor);
      m_backendCtx->setStencilRef(m_state.om.stencilRef);
      m_backendCtx->setViewports(0, nullptr);
      m_injectViewportJittered = false;
    }

    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(
        ID3D11UnorderedAccessView* pUnorderedAccessView,
        const UINT                 Values[4]) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall("ClearUnorderedAccessViewUint " + traceView(pUnorderedAccessView, true));
      if (!pUnorderedAccessView) return;
      flushPendingBufferUpdates();
      writeForcedMsaaImage(static_cast<D3D11UnorderedAccessView*>(pUnorderedAccessView)->GetResourceRaw(), true);
      sceneCleared(static_cast<D3D11UnorderedAccessView*>(pUnorderedAccessView));
      IBackendImageView* imageView = getBackendImageUAV(pUnorderedAccessView);
      if (imageView) {
        m_backendCtx->clearUnorderedAccessViewUint(imageView, Values);
      } else {
        IBackendBufferView* bufferView = getBackendBufferUAV(pUnorderedAccessView);
        if (bufferView)
          m_backendCtx->clearUnorderedAccessViewUint(bufferView, Values);
      }
    }

    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(
        ID3D11UnorderedAccessView* pUnorderedAccessView,
        const FLOAT                Values[4]) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall("ClearUnorderedAccessViewFloat " + traceView(pUnorderedAccessView, true));
      if (!pUnorderedAccessView) return;
      flushPendingBufferUpdates();
      writeForcedMsaaImage(static_cast<D3D11UnorderedAccessView*>(pUnorderedAccessView)->GetResourceRaw(), true);
      sceneCleared(static_cast<D3D11UnorderedAccessView*>(pUnorderedAccessView));
      IBackendImageView* imageView = getBackendImageUAV(pUnorderedAccessView);
      if (imageView) {
        m_backendCtx->clearUnorderedAccessViewFloat(imageView, Values);
      } else {
        IBackendBufferView* bufferView = getBackendBufferUAV(pUnorderedAccessView);
        if (bufferView)
          m_backendCtx->clearUnorderedAccessViewFloat(bufferView, Values);
      }
    }

    // ============================================================
    // ID3D11DeviceContext - Miscellaneous
    // ============================================================

    void STDMETHODCALLTYPE GenerateMips(
        ID3D11ShaderResourceView* pShaderResourceView) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall("GenerateMips " + traceView(pShaderResourceView, false));
      if (!pShaderResourceView) return;
      // Only textures made for it get mips.
      ViewResourceInfo info;
      if (!getViewResourceInfo(static_cast<D3D11ShaderResourceView*>(pShaderResourceView)->GetResourceRaw(), info)
       || !(info.miscFlags & D3D11_RESOURCE_MISC_GENERATE_MIPS))
        return;
      flushPendingBufferUpdates();
      sceneWhole(static_cast<D3D11ShaderResourceView*>(pShaderResourceView)->GetResourceRaw());
      IBackendImageView* backendSRV = getBackendImageSRV(pShaderResourceView);
      if (backendSRV) {
        m_backendCtx->generateMips(backendSRV);
      }
    }

    void STDMETHODCALLTYPE ResolveSubresource(
        ID3D11Resource* pDstResource,
        UINT            DstSubresource,
        ID3D11Resource* pSrcResource,
        UINT            SrcSubresource,
        DXGI_FORMAT     Format) override {
      DXUP_CONTEXT_MT_GUARD;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("ResolveSubresource dst=%p sub=%u src=%p sub=%u fmt=%u", static_cast<void*>(pDstResource),
          DstSubresource, static_cast<void*>(pSrcResource), SrcSubresource, static_cast<unsigned>(Format)));
      if (!pDstResource || !pSrcResource) return;
      flushPendingBufferUpdates();
      // DXUP's own TAA: a multisampled scene is read through its resolve,
      // so the upscaler goes in before it.
      if (m_injectTaa && !m_isDeferred && pSrcResource == m_injectTaa->color() && m_injectTaa->canInsert())
        runInjectedPass();
      IBackendImage* dstImg = getBackendImage(pDstResource);
      IBackendImage* srcImg = getBackendImage(pSrcResource);
      if (!dstImg || !srcImg)
        return;
      // D3D11 resolves a multisampled subresource into a single-sampled one
      // of its size in a format both can take, and drops other calls. A
      // single-sampled source is copied, as the drivers do: Just Cause 2
      // resolves its scene into the texture its post-processing reads also
      // with anti-aliasing off.
      const auto& dstDesc = dstImg->getDesc();
      const auto& srcDesc = srcImg->getDesc();
      const uint32_t dstMips = (std::max)(dstDesc.mipLevels, 1u);
      const uint32_t srcMips = (std::max)(srcDesc.mipLevels, 1u);
      const uint32_t dstMip = DstSubresource % dstMips, srcMip = SrcSubresource % srcMips;
      auto extent = [](uint32_t size, uint32_t mip) { return (std::max)(size >> mip, 1u); };
      auto viewable = [&](DXGI_FORMAT resourceFormat) {
        return Format == resourceFormat || getFormatFamily(Format) == resourceFormat;
      };
      if (dstDesc.sampleCount != 1
       || DstSubresource / dstMips >= (std::max)(dstDesc.arraySize, 1u)
       || SrcSubresource / srcMips >= (std::max)(srcDesc.arraySize, 1u)
       || extent(dstDesc.width, dstMip) != extent(srcDesc.width, srcMip)
       || extent(dstDesc.height, dstMip) != extent(srcDesc.height, srcMip)
       || isFamilyOnlyFormat(Format) || !viewable(dstDesc.format) || !viewable(srcDesc.format))
        return;
      if (srcDesc.sampleCount <= 1) {
        if (pDstResource == pSrcResource)
          return;
        // Textures with forced copies have a single subresource: the copy
        // is one of whole textures, as in CopyResource.
        sceneWhole(pSrcResource);
        sceneWhole(pDstResource);
        const bool shadowAlong = forcedMsaaShadowCopyable(pDstResource, pSrcResource);
        readForcedMsaa(pSrcResource, !shadowAlong);
        writeForcedMsaaImage(pDstResource, true);
        copyForcedMsaaShadow(pDstResource, pSrcResource, shadowAlong);
        ImageSubresource dstSub = {};
        dstSub.mipLevel = dstMip;
        dstSub.arrayLayer = DstSubresource / dstMips;
        ImageSubresource srcSub = {};
        srcSub.mipLevel = srcMip;
        srcSub.arrayLayer = SrcSubresource / srcMips;
        m_backendCtx->copyImage(dstImg, dstSub, srcImg, srcSub);
        return;
      }
      // Textures with forced copies have a single subresource.
      writeForcedMsaaImage(pDstResource, true);
      if (!DstSubresource)
        sceneWhole(pDstResource, true);
      m_backendCtx->resolveSubresource(dstImg, DstSubresource, srcImg, SrcSubresource, Format);
    }

    void STDMETHODCALLTYPE SetResourceMinLOD(
        ID3D11Resource* pResource,
        FLOAT           MinLOD) override {
      DXUP_CONTEXT_MT_GUARD;
      // D3D11 ignores the call for textures created without RESOURCE_CLAMP,
      // and on deferred contexts, also when their command list runs (native
      // runtime): the texture's value is the immediate context's.
      IBackendImage* image = getBackendImage(pResource);
      if (m_isDeferred || !image || !(textureMiscFlags(pResource) & D3D11_RESOURCE_MISC_RESOURCE_CLAMP))
        return;
      const float clamped = MinLOD > 0.0f ? MinLOD : 0.0f;
      if (image->minLod.load(std::memory_order_relaxed) == clamped)
        return;
      image->minLod.store(clamped, std::memory_order_relaxed);
      m_backendCtx->setImageMinLod(image, clamped);
    }

    static UINT textureMiscFlags(ID3D11Resource* resource) {
      D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      resource->GetType(&dimension);
      switch (dimension) {
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
          D3D11_TEXTURE1D_DESC desc;
          static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
          return desc.MiscFlags;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
          D3D11_TEXTURE2D_DESC desc;
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
          return desc.MiscFlags;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
          D3D11_TEXTURE3D_DESC desc;
          static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
          return desc.MiscFlags;
        }
        default:
          return 0;
      }
    }

    // Bytes of a texel, or of a block of a compressed format; 0 if unknown.
    static uint32_t formatElementBytes(DXGI_FORMAT format) {
      const uint32_t blockBytes = getFormatBlockBytes(format);
      return blockBytes ? blockBytes : getFormatBpp(format);
    }

    // D3D11 copies between formats of one family, and between block
    // compressed and uncompressed formats whose texels are as large as the
    // blocks; it drops other copies (native runtime). Formats of unknown
    // element size are left to the backend.
    static bool copyableFormats(DXGI_FORMAT dst, DXGI_FORMAT src) {
      const uint32_t dstElement = formatElementBytes(dst);
      const uint32_t srcElement = formatElementBytes(src);
      if (!dstElement || !srcElement)
        return true;
      if (dstElement != srcElement)
        return false;
      return getFormatFamily(dst) == getFormatFamily(src) || !getFormatBlockBytes(dst) != !getFormatBlockBytes(src);
    }

    FLOAT STDMETHODCALLTYPE GetResourceMinLOD(
        ID3D11Resource* pResource) override {
      DXUP_CONTEXT_MT_GUARD;
      IBackendImage* image = getBackendImage(pResource);
      return image ? image->minLod.load(std::memory_order_relaxed) : 0.0f;
    }

    void STDMETHODCALLTYPE SetPredication(
        ID3D11Predicate* pPredicate,
        BOOL             PredicateValue) override {
      DXUP_CONTEXT_MT_GUARD;
      flushPendingBufferUpdates();
      ID3D11Predicate* previous = m_state.predicate;
      if (pPredicate)
        reinterpret_cast<D3D11Query*>(pPredicate)->AddRefPrivate();
      m_state.predicate      = pPredicate;
      m_state.predicateValue = PredicateValue;
      m_backendCtx->setPredication(
        pPredicate ? reinterpret_cast<D3D11Query*>(pPredicate)->GetBackendQuery() : nullptr,
        PredicateValue != FALSE);
      if (previous)
        reinterpret_cast<D3D11Query*>(previous)->ReleasePrivate();
    }

    void STDMETHODCALLTYPE GetPredication(
        ID3D11Predicate** ppPredicate,
        BOOL*             pPredicateValue) override {
      DXUP_CONTEXT_MT_GUARD;
      if (ppPredicate) {
        *ppPredicate = m_state.predicate;
        if (m_state.predicate)
          m_state.predicate->AddRef();
      }
      if (pPredicateValue) *pPredicateValue = m_state.predicate ? m_state.predicateValue : FALSE;
    }

    void STDMETHODCALLTYPE Flush() override {
      DXUP_CONTEXT_MT_GUARD;
      flushPendingBufferUpdates();
      m_backendCtx->flush();
      if (!m_isDeferred && m_device->hasSharedResources())
        m_backendCtx->waitForWorker();
    }

    // Submits the work recorded so far, then runs fn in order with it.
    void submitThen(std::function<void()> fn) {
      DXUP_CONTEXT_MT_GUARD;
      flushPendingBufferUpdates();
      m_backendCtx->flush();
      // With the submit thread, once that thread handed the work over.
      m_backendCtx->executeOnBackend([fn = std::move(fn)](IBackendContext* backend) { backend->afterSubmitted(fn); });
    }

    HRESULT STDMETHODCALLTYPE FinishCommandList(
        BOOL                 RestoreDeferredContextState,
        ID3D11CommandList**  ppCommandList) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!m_isDeferred)
        return DXGI_ERROR_INVALID_CALL;
      if (!ppCommandList)
        return E_INVALIDARG;
      // (The next list's draws: the upscaler as it is now.)
      struct RefreshUpscaler { D3D11ImmediateContext* context; ~RefreshUpscaler() { context->m_upscaler = context->upscalerLive(); } } refresh{ this };
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        logMessage(LogLevel::Warn, "draw trace (deferred): FinishCommandList restore=%d", RestoreDeferredContextState);

      flushPendingBufferUpdates();
      auto commands = m_backendCtx->finishCommandList();
      if (!commands)
        return E_FAIL;
      auto* list = new D3D11CommandList(m_device, std::move(commands), std::move(m_recordedDiscards),
        std::move(m_recordedMsaaUses));
      if (m_injectEvents)
        list->SetInjectEvents(std::move(m_injectEvents));
      m_injectEvents.reset();
      *ppCommandList = list;
      m_recordedDiscards.clear();
      m_recordedMsaaUses.clear();
      m_bufferOverrides.clear();
      m_retargetedViews.clear();

      // The next command list starts from the default state unless the
      // application keeps the current one, which then has to be recorded
      // into it again.
      if (RestoreDeferredContextState)
        reapplyBackendState();
      else
        ClearState();
      return S_OK;
    }

    void STDMETHODCALLTYPE ExecuteCommandList(
        ID3D11CommandList* pCommandList,
        BOOL               RestoreContextState) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pCommandList) return;

      auto* cmdList = static_cast<D3D11CommandList*>(pCommandList);
      const auto& commands = cmdList->GetBackendCommandList();
      if (m_sceneScale && commands)
        m_sceneScale->stop("the game draws through command lists");
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        logMessage(LogLevel::Warn, "draw trace%s: ExecuteCommandList %p restore=%d",
          m_isDeferred ? " (deferred)" : "", static_cast<void*>(pCommandList), RestoreContextState);
      if (!commands)
        return;

      flushPendingBufferUpdates();
      // The upscaler looks at the list's draws as if they were this
      // context's; what each gets runs at its place in the list.
      std::shared_ptr<d3d12::D3D12BackendContext::DeferredInjectTable> injectTable;
      if (const auto& events = cmdList->GetInjectEvents())
        injectTable = runRecordedInjectEvents(*events, commands);
      if (injectTable)
        m_backendCtx->executeOnBackend([injectTable](IBackendContext* backend) {
          static_cast<d3d12::D3D12BackendContext*>(backend)->beginDeferredInject(injectTable);
        });
      beginForcedMsaaCommandList(cmdList->GetMsaaUses());
      m_backendCtx->executeCommandList(commands);
      if (injectTable) {
        const bool capture = m_injectCapture;
        const uint64_t frame = m_injectCaptureFrame;
        m_backendCtx->executeOnBackend([capture, frame](IBackendContext* backend) {
          static_cast<d3d12::D3D12BackendContext*>(backend)->endDeferredInject(capture, frame);
        });
      }
      // The list set its own scissor rects.
      invalidateSentScissors();
      endForcedMsaaCommandList(cmdList->GetMsaaUses());

      // The contents it gave buffers stay theirs: the last of each buffer
      // counts (the command list keeps the others alive). The discards are
      // sorted by buffer, the last first, in a vector the context keeps.
      const auto& discards = cmdList->GetDiscards();
      auto& order = m_discardOrder;
      order.clear();
      for (size_t index = 0; index < discards.size(); index++)
        order.emplace_back(discards[index].buffer(), index);
      std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? std::less<D3D11Buffer*>()(a.first, b.first) : a.second > b.second;
      });
      for (size_t entry = 0; entry < order.size(); entry++) {
        if (entry && order[entry].first == order[entry - 1].first)
          continue;
        const auto& discard = discards[order[entry].second];
        D3D11Buffer* buffer = discard.buffer();
        if (getBackendBuffer(buffer) == discard.contents().get())
          continue;
        // A deferred context running a list keeps the contents to itself
        // too, until its own list runs.
        if (m_isDeferred) {
          m_backendCtx->noteListContents(discard.contents().get());
          m_recordedDiscards.emplace_back(buffer, discard.contents());
          m_bufferOverrides[buffer] = discard.contents();
          continue;
        }
        auto previous = buffer->ReplaceBackendBuffer(discard.contents(), m_backendCtx.get());
        if (previous)
          m_backendCtx->retainTemporaryBuffer(std::move(previous));
      }
      // The list pointed views wherever its own discards went.
      if (m_isDeferred)
        m_retargetedViews.clear();

      // The command list leaves its own state bound: return to ours, or to
      // the default state.
      if (RestoreContextState)
        reapplyBackendState();
      else
        ClearState();
      // Our viewports again with the frame's jitter (and scale).
      if ((m_injectViewportJittered || m_injectViewportScaled) && !m_isDeferred)
        setInjectJitter(m_injectViewportJittered, m_injectViewportScaled);
    }

    // ============================================================
    // ID3D11DeviceContext - Queries
    // ============================================================

    void STDMETHODCALLTYPE Begin(
        ID3D11Asynchronous* pAsync) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pAsync) return;
      IBackendQuery* backendQuery = getBackendQuery(pAsync);
      if (backendQuery)
        m_backendCtx->beginQuery(backendQuery);
    }

    void STDMETHODCALLTYPE End(
        ID3D11Asynchronous* pAsync) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pAsync) return;
      static_cast<D3D11Query*>(pAsync)->ResetFlushRequest();
      IBackendQuery* backendQuery = getBackendQuery(pAsync);
      if (backendQuery) {
        // Updates written with UpdateSubresource before End must be
        // recorded before it.
        flushPendingBufferUpdates();
        m_backendCtx->endQuery(backendQuery);
      }
    }

    HRESULT STDMETHODCALLTYPE GetData(
        ID3D11Asynchronous* pAsync,
        void*               pData,
        UINT                DataSize,
        UINT                GetDataFlags) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pAsync) return E_INVALIDARG;
      if (m_isDeferred) return DXGI_ERROR_INVALID_CALL;

      auto* query = static_cast<D3D11Query*>(pAsync);
      // As the native runtime: a size of 0 polls without writing, a size
      // needs data and must be the query's.
      if (DataSize && (!pData || DataSize != query->GetDataSize()))
        return E_INVALIDARG;
      if (!DataSize)
        pData = nullptr;

      IBackendQuery* backendQuery = query->GetBackendQuery();
      if (!backendQuery) return E_FAIL;

      QueryData data;
      const QueryStatus status = backendQuery->getData(data);
      if (status == QueryStatus::Invalid)
        return DXGI_ERROR_INVALID_CALL;
      if (status != QueryStatus::Ready) {
        // A flush the worker has yet to run submits this query too. Kena
        // polls ~120 queries in a row after ending them; a submission for
        // each kept the CS worker busy for 2-3 ms, and frames alternated
        // between 3 and 16 ms.
        if (status == QueryStatus::NotSubmitted
         && !(GetDataFlags & D3D11_ASYNC_GETDATA_DONOTFLUSH)
         && !m_backendCtx->flushPending()
         && query->RequestFlush())
          Flush();
        return S_FALSE;
      }

      if (!pData)
        return S_OK;

      D3D11_QUERY_DESC queryDesc;
      query->GetDesc(&queryDesc);
      switch (queryDesc.Query) {
        case D3D11_QUERY_EVENT:
          *static_cast<BOOL*>(pData) = TRUE;
          break;
        case D3D11_QUERY_OCCLUSION:
          *static_cast<UINT64*>(pData) = data.samples;
          break;
        case D3D11_QUERY_OCCLUSION_PREDICATE:
          *static_cast<BOOL*>(pData) = data.samples != 0;
          break;
        case D3D11_QUERY_TIMESTAMP:
          *static_cast<UINT64*>(pData) = data.timestamp;
          break;
        case D3D11_QUERY_TIMESTAMP_DISJOINT: {
          auto* disjoint = static_cast<D3D11_QUERY_DATA_TIMESTAMP_DISJOINT*>(pData);
          disjoint->Frequency = data.frequency;
          disjoint->Disjoint  = data.disjoint ? TRUE : FALSE;
          break;
        }
        case D3D11_QUERY_PIPELINE_STATISTICS: {
          // D3D11 and D3D12 share the counter order.
          static_assert(sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS) == sizeof(data.pipelineStatistics),
            "pipeline statistics layout");
          std::memcpy(pData, data.pipelineStatistics, sizeof(data.pipelineStatistics));
          break;
        }
        case D3D11_QUERY_SO_STATISTICS:
        case D3D11_QUERY_SO_STATISTICS_STREAM0:
        case D3D11_QUERY_SO_STATISTICS_STREAM1:
        case D3D11_QUERY_SO_STATISTICS_STREAM2:
        case D3D11_QUERY_SO_STATISTICS_STREAM3: {
          auto* stats = static_cast<D3D11_QUERY_DATA_SO_STATISTICS*>(pData);
          stats->NumPrimitivesWritten    = data.primitivesWritten;
          stats->PrimitivesStorageNeeded = data.primitivesStorageNeeded;
          break;
        }
        case D3D11_QUERY_SO_OVERFLOW_PREDICATE:
        case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0:
        case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM1:
        case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM2:
        case D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3:
          *static_cast<BOOL*>(pData) = data.primitivesStorageNeeded > data.primitivesWritten;
          break;
        default:
          return E_INVALIDARG;
      }
      return S_OK;
    }

    // ============================================================
    // Backend accessor
    // ============================================================

    IBackendContext* getBackendContext() const {
      return m_backendCtx.get();
    }

    void STDMETHODCALLTYPE CopySubresourceRegion1(
        ID3D11Resource* pDstResource,
        UINT            DstSubresource,
        UINT            DstX,
        UINT            DstY,
        UINT            DstZ,
        ID3D11Resource* pSrcResource,
        UINT            SrcSubresource,
        const D3D11_BOX* pSrcBox,
        UINT            CopyFlags) override {
      DXUP_CONTEXT_MT_GUARD;
      if (CopyFlags != 0)
        logMessage(LogLevel::Warn, "CopySubresourceRegion1 ignoring CopyFlags=0x%x", CopyFlags);
      CopySubresourceRegion(pDstResource, DstSubresource, DstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);
    }

    void STDMETHODCALLTYPE UpdateSubresource1(
        ID3D11Resource* pDstResource,
        UINT            DstSubresource,
        const D3D11_BOX* pDstBox,
        const void*     pSrcData,
        UINT            SrcRowPitch,
        UINT            SrcDepthPitch,
        UINT            CopyFlags) override {
      DXUP_CONTEXT_MT_GUARD;
      // NO_OVERWRITE and DISCARD only allow less ordering; the ordered
      // update gives the same result.
      (void)CopyFlags;
      UpdateSubresource(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
    }

    void STDMETHODCALLTYPE DiscardResource(ID3D11Resource* pResource) override {
      DXUP_CONTEXT_MT_GUARD;
      discardForcedMsaa(pResource);
    }

    void STDMETHODCALLTYPE DiscardView(ID3D11View* pResourceView) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pResourceView)
        return;
      // Views of textures with forced copies cover all of them.
      ComPtr<ID3D11Resource> resource;
      pResourceView->GetResource(resource.GetAddressOf());
      discardForcedMsaa(resource.Get());
    }

    void STDMETHODCALLTYPE DiscardView1(ID3D11View* pResourceView, const D3D11_RECT* pRect, UINT NumRects) override {
      DXUP_CONTEXT_MT_GUARD;
      (void)pRect;
      // Discarding parts leaves the rest as it is.
      if (!NumRects)
        DiscardView(pResourceView);
    }

    void STDMETHODCALLTYPE VSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Vertex, m_state.vs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE HSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Hull, m_state.hs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE DSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Domain, m_state.ds, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE GSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Geometry, m_state.gs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE PSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Pixel, m_state.ps, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE CSSetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer* const* ppConstantBuffers, const UINT* pFirstConstant, const UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      setConstantBuffers1(ShaderStage::Compute, m_state.cs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE VSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.vs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE HSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.hs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE DSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.ds, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE GSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.gs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE PSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.ps, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE CSGetConstantBuffers1(UINT StartSlot, UINT NumBuffers, ID3D11Buffer** ppConstantBuffers, UINT* pFirstConstant, UINT* pNumConstants) override {
      DXUP_CONTEXT_MT_GUARD;
      getConstantBuffers1(m_state.cs, StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
    }

    void STDMETHODCALLTYPE SwapDeviceContextState(ID3DDeviceContextState* pState, ID3DDeviceContextState** ppPreviousState) override;

    // ============================================================
    // ID3D11DeviceContext2: tiled resources map onto D3D12 reserved
    // resources and heaps; annotations are not recorded.
    // ============================================================

    TiledResourceRef tiledResourceRef(ID3D11Resource* resource) const {
      TiledResourceRef ref;
      if (!resource)
        return ref;
      D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      resource->GetType(&dimension);
      if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        ref.buffer = getBackendBuffer(static_cast<ID3D11Buffer*>(resource));
      else
        ref.image = getBackendImage(resource);
      return ref;
    }

    static TileCoordinate tileCoordinate(const D3D11_TILED_RESOURCE_COORDINATE& c) {
      return { c.X, c.Y, c.Z, c.Subresource };
    }

    static TileRegionSize tileRegionSize(const D3D11_TILE_REGION_SIZE& size) {
      return { size.NumTiles, size.bUseBox ? 1 : 0, size.Width, size.Height, size.Depth };
    }

    HRESULT STDMETHODCALLTYPE UpdateTileMappings(
        ID3D11Resource* pTiledResource, UINT NumTiledResourceRegions,
        const D3D11_TILED_RESOURCE_COORDINATE* pTiledResourceRegionStartCoordinates,
        const D3D11_TILE_REGION_SIZE* pTiledResourceRegionSizes, ID3D11Buffer* pTilePool,
        UINT NumRanges, const UINT* pRangeFlags, const UINT* pTilePoolStartOffsets,
        const UINT* pRangeTileCounts, UINT Flags) override {
      DXUP_CONTEXT_MT_GUARD;
      TileMappingUpdate update;
      update.resource = tiledResourceRef(pTiledResource);
      if (!update.resource.buffer && !update.resource.image)
        return E_INVALIDARG;
      if (NumTiledResourceRegions && !pTiledResourceRegionStartCoordinates)
        return E_INVALIDARG;
      update.tilePool = pTilePool ? getBackendBuffer(pTilePool) : nullptr;
      for (UINT i = 0; i < NumTiledResourceRegions; i++) {
        update.coordinates.push_back(tileCoordinate(pTiledResourceRegionStartCoordinates[i]));
        if (pTiledResourceRegionSizes)
          update.sizes.push_back(tileRegionSize(pTiledResourceRegionSizes[i]));
      }
      if (pRangeFlags)
        update.rangeFlags.assign(pRangeFlags, pRangeFlags + NumRanges);
      if (pTilePoolStartOffsets)
        update.poolOffsets.assign(pTilePoolStartOffsets, pTilePoolStartOffsets + NumRanges);
      if (pRangeTileCounts)
        update.rangeTileCounts.assign(pRangeTileCounts, pRangeTileCounts + NumRanges);
      // Without any array the single range covers every tile.
      if (update.rangeFlags.empty() && update.poolOffsets.empty() && update.rangeTileCounts.empty() && NumRanges > 1)
        return E_INVALIDARG;
      update.flags = Flags;
      flushPendingBufferUpdates();
      m_backendCtx->updateTileMappings(update);
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CopyTileMappings(
        ID3D11Resource* pDestTiledResource, const D3D11_TILED_RESOURCE_COORDINATE* pDestRegionStartCoordinate,
        ID3D11Resource* pSourceTiledResource, const D3D11_TILED_RESOURCE_COORDINATE* pSourceRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE* pTileRegionSize, UINT Flags) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pDestRegionStartCoordinate || !pSourceRegionStartCoordinate || !pTileRegionSize)
        return E_INVALIDARG;
      TiledResourceRef dst = tiledResourceRef(pDestTiledResource);
      TiledResourceRef src = tiledResourceRef(pSourceTiledResource);
      if ((!dst.buffer && !dst.image) || (!src.buffer && !src.image))
        return E_INVALIDARG;
      flushPendingBufferUpdates();
      m_backendCtx->copyTileMappings(dst, tileCoordinate(*pDestRegionStartCoordinate),
        src, tileCoordinate(*pSourceRegionStartCoordinate), tileRegionSize(*pTileRegionSize), Flags);
      return S_OK;
    }

    void STDMETHODCALLTYPE CopyTiles(
        ID3D11Resource* pTiledResource, const D3D11_TILED_RESOURCE_COORDINATE* pTileRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE* pTileRegionSize, ID3D11Buffer* pBuffer,
        UINT64 BufferStartOffsetInBytes, UINT Flags) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pTileRegionStartCoordinate || !pTileRegionSize || !pBuffer)
        return;
      TiledResourceRef resource = tiledResourceRef(pTiledResource);
      if (!resource.buffer && !resource.image)
        return;
      flushPendingBufferUpdates();
      m_backendCtx->copyTiles(resource, tileCoordinate(*pTileRegionStartCoordinate), tileRegionSize(*pTileRegionSize),
        getBackendBuffer(pBuffer), BufferStartOffsetInBytes, Flags);
    }

    void STDMETHODCALLTYPE UpdateTiles(
        ID3D11Resource* pDestTiledResource, const D3D11_TILED_RESOURCE_COORDINATE* pDestTileRegionStartCoordinate,
        const D3D11_TILE_REGION_SIZE* pDestTileRegionSize, const void* pSourceTileData, UINT Flags) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pDestTileRegionStartCoordinate || !pDestTileRegionSize || !pSourceTileData)
        return;
      TiledResourceRef resource = tiledResourceRef(pDestTiledResource);
      if (!resource.buffer && !resource.image)
        return;
      flushPendingBufferUpdates();
      m_backendCtx->updateTiles(resource, tileCoordinate(*pDestTileRegionStartCoordinate),
        tileRegionSize(*pDestTileRegionSize), pSourceTileData, Flags);
    }

    HRESULT STDMETHODCALLTYPE ResizeTilePool(ID3D11Buffer* pTilePool, UINT64 NewSizeInBytes) override {
      DXUP_CONTEXT_MT_GUARD;
      IBackendBuffer* pool = getBackendBuffer(pTilePool);
      if (!pool || !(pool->getDesc().miscFlags & kResourceMiscTilePool))
        return E_INVALIDARG;
      return m_backendCtx->resizeTilePool(pool, NewSizeInBytes) ? S_OK : E_OUTOFMEMORY;
    }

    void STDMETHODCALLTYPE TiledResourceBarrier(
        ID3D11DeviceChild* pTiledResourceOrViewAccessBeforeBarrier,
        ID3D11DeviceChild* pTiledResourceOrViewAccessAfterBarrier) override {
      DXUP_CONTEXT_MT_GUARD;
      (void)pTiledResourceOrViewAccessBeforeBarrier;
      (void)pTiledResourceOrViewAccessAfterBarrier;
      m_backendCtx->tiledResourceBarrier();
    }

    BOOL STDMETHODCALLTYPE IsAnnotationEnabled() override {
      DXUP_CONTEXT_MT_GUARD; return FALSE; }
    void STDMETHODCALLTYPE SetMarkerInt(LPCWSTR pLabel, INT Data) override {
      DXUP_CONTEXT_MT_GUARD; (void)pLabel; (void)Data; }
    void STDMETHODCALLTYPE BeginEventInt(LPCWSTR pLabel, INT Data) override {
      DXUP_CONTEXT_MT_GUARD; (void)pLabel; (void)Data; }
    void STDMETHODCALLTYPE EndEvent() override {
      DXUP_CONTEXT_MT_GUARD; }

    // ============================================================
    // ID3D11DeviceContext3
    // ============================================================

    // There is one queue, so every context type is flushed.
    void STDMETHODCALLTYPE Flush1(D3D11_CONTEXT_TYPE ContextType, HANDLE hEvent) override {
      DXUP_CONTEXT_MT_GUARD;
      (void)ContextType;
      if (m_isDeferred)
        return;
      flushPendingBufferUpdates();
      if (hEvent)
        m_backendCtx->notifyOnCompletion(hEvent);
      else
        m_backendCtx->flush();
    }

    void STDMETHODCALLTYPE SetHardwareProtectionState(BOOL HwProtectionEnable) override {
      DXUP_CONTEXT_MT_GUARD; (void)HwProtectionEnable; }

    void STDMETHODCALLTYPE GetHardwareProtectionState(BOOL* pHwProtectionEnable) override {
      DXUP_CONTEXT_MT_GUARD;
      if (pHwProtectionEnable)
        *pHwProtectionEnable = FALSE;
    }

    // ============================================================
    // ID3D11DeviceContext4: fences, in order with the other commands
    // ============================================================

    HRESULT STDMETHODCALLTYPE Signal(ID3D11Fence* pFence, UINT64 Value) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pFence) return E_INVALIDARG;
      if (m_isDeferred) return DXGI_ERROR_INVALID_CALL;
      flushPendingBufferUpdates();
      m_backendCtx->signalFence(static_cast<D3D11Fence*>(pFence)->GetNativeFence(), Value);
      return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Wait(ID3D11Fence* pFence, UINT64 Value) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pFence) return E_INVALIDARG;
      if (m_isDeferred) return DXGI_ERROR_INVALID_CALL;
      flushPendingBufferUpdates();
      m_backendCtx->waitFence(static_cast<D3D11Fence*>(pFence)->GetNativeFence(), Value);
      return S_OK;
    }

    void STDMETHODCALLTYPE ClearView(ID3D11View* pView, const FLOAT Color[4], const D3D11_RECT* pRect, UINT NumRects) override {
      DXUP_CONTEXT_MT_GUARD;
      if (!pView || !Color)
        return;
      if (NumRects && !pRect)
        return;
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed)) {
        ComPtr<ID3D11Resource> resource;
        pView->GetResource(resource.GetAddressOf());
        traceCall(formatTrace("ClearView %p %s color=%.3f,%.3f,%.3f,%.3f rects=%u first=%ld,%ld,%ld,%ld", static_cast<void*>(resource.Get()), describeTraceResource(resource.Get()).c_str(),
          Color[0], Color[1], Color[2], Color[3], NumRects, NumRects ? pRect[0].left : 0L, NumRects ? pRect[0].top : 0L,
          NumRects ? pRect[0].right : 0L, NumRects ? pRect[0].bottom : 0L));
      }

      std::vector<Rect> rects(NumRects);
      for (UINT i = 0; i < NumRects; i++)
        rects[i] = { pRect[i].left, pRect[i].top, pRect[i].right, pRect[i].bottom };

      // ClearView works on render target and unordered access views; depth
      // stencil views are not allowed.
      ComPtr<ID3D11RenderTargetView> rtv;
      if (SUCCEEDED(pView->QueryInterface(__uuidof(ID3D11RenderTargetView), reinterpret_cast<void**>(rtv.GetAddressOf())))) {
        auto* view = static_cast<D3D11RenderTargetView*>(rtv.Get());
        if (!view->mipSlice())
          sceneWhole(view->GetResourceRaw(), NumRects == 0);
        if (IBackendImageView* shadow = clearedForcedMsaaShadow(view->GetResourceRaw(), view->GetShadowView(), NumRects == 0))
          m_backendCtx->clearView(shadow, true, Color, NumRects, rects.data());
        if (IBackendImageView* backendRTV = getBackendRTV(rtv.Get()))
          m_backendCtx->clearView(backendRTV, true, Color, NumRects, rects.data());
        return;
      }

      ComPtr<ID3D11UnorderedAccessView> uav;
      if (SUCCEEDED(pView->QueryInterface(__uuidof(ID3D11UnorderedAccessView), reinterpret_cast<void**>(uav.GetAddressOf())))) {
        flushPendingBufferUpdates();
        writeForcedMsaaImage(static_cast<D3D11UnorderedAccessView*>(uav.Get())->GetResourceRaw(), NumRects == 0);
        if (!static_cast<D3D11UnorderedAccessView*>(uav.Get())->mipSlice())
          sceneWhole(static_cast<D3D11UnorderedAccessView*>(uav.Get())->GetResourceRaw(), NumRects == 0);
        if (IBackendImageView* imageView = getBackendImageUAV(uav.Get()))
          m_backendCtx->clearView(imageView, false, Color, NumRects, rects.data());
        else if (IBackendBufferView* bufferView = getBackendBufferUAV(uav.Get()))
          m_backendCtx->clearBufferView(bufferView, Color, NumRects, rects.data());
      }
    }

  private:

    // ============================================================
    // Internal state tracking structures
    // ============================================================

    struct ShaderStageState {
      ID3D11DeviceChild*          shader = nullptr;
      ID3D11Buffer*               constantBuffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX] = {};
      UINT                        constantBufferFirst[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX] = {};
      UINT                        constantBufferCount[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX] = {};
      ID3D11ShaderResourceView*   srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX] = {};
      // Slots that views of textures with forced multisampled copies were
      // bound to (some may hold other views since).
      uint64_t                    forcedMsaaSrvs[2] = {};
      // The slots that hold views, and the resources of those views: hazard
      // scans walk only the bound slots and compare resources without
      // touching the views. Entries of empty slots are stale.
      uint64_t                    srvMask[2] = {};
      ID3D11Resource*             srvResources[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX] = {};
      // Upper bound of the bound SRV slots. Only binding raises it; ClearState
      // resets it.
      UINT                        srvSlotEnd = 0;
      // Upper bound of the bound constant buffer slots, raised by binding.
      UINT                        cbSlotEnd = 0;
      ID3D11SamplerState*         samplers[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX] = {};
    };

    // Only the compute stage has unordered access views of its own (the
    // pixel stage's belong to the output merger).
    struct ComputeStageState : ShaderStageState {
      ID3D11UnorderedAccessView*  uavs[D3D11_1_UAV_SLOT_COUNT_MAX] = {};
      // Upper bound of the bound UAV slots, so hazard scans skip the empty
      // tail. Only binding raises it; scans shrink it.
      UINT                        uavSlotEnd = 0;
    };

    struct InputAssemblerState {
      ID3D11InputLayout*          inputLayout = nullptr;
      ID3D11Buffer*               vertexBuffers[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX] = {};
      UINT                        vertexStrides[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX] = {};
      UINT                        vertexOffsets[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX] = {};
      // The slots that hold vertex buffers (scans walk only those).
      uint32_t                    vertexBufferMask = 0;
      ID3D11Buffer*               indexBuffer  = nullptr;
      DXGI_FORMAT                 indexFormat   = DXGI_FORMAT_UNKNOWN;
      UINT                        indexOffset   = 0;
      D3D11_PRIMITIVE_TOPOLOGY    topology      = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    };

    struct OutputMergerState {
      ID3D11RenderTargetView*     renderTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX] = {};
      ID3D11DepthStencilView*     depthStencilView  = nullptr;
      UINT                        numRenderTargets   = 0;
      ID3D11BlendState*           blendState         = nullptr;
      FLOAT                       blendFactor[4]     = { 1.0f, 1.0f, 1.0f, 1.0f };
      UINT                        sampleMask         = 0xFFFFFFFF;
      ID3D11DepthStencilState*    depthStencilState  = nullptr;
      UINT                        stencilRef         = 0;
      ID3D11UnorderedAccessView*  uavs[D3D11_1_UAV_SLOT_COUNT_MAX] = {};
      // Above the highest bound UAV slot (scans stop there).
      UINT                        uavSlotEnd = 0;
    };

    struct RasterizerStageState {
      ID3D11RasterizerState*      state = nullptr;
      D3D11_VIEWPORT              viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
      UINT                        numViewports = 0;
      D3D11_RECT                  scissorRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
      UINT                        numScissorRects = 0;
    };

    struct StreamOutputState {
      ID3D11Buffer*               targets[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      UINT                        offsets[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
    };

    struct ContextState {
      InputAssemblerState   ia;
      ShaderStageState      vs;
      ShaderStageState      hs;
      ShaderStageState      ds;
      ShaderStageState      gs;
      ShaderStageState      ps;
      ComputeStageState     cs;
      OutputMergerState     om;
      RasterizerStageState  rs;
      StreamOutputState     so;
      ID3D11Predicate*      predicate = nullptr;
      BOOL                  predicateValue = FALSE;
    };

    // What a graphics pipeline takes from the output merger, as
    // buildGraphicsPipelineKey reads it: render targets that change only
    // the views (ping-pong passes, mip chains) keep the pipeline.
    struct OutputMergerPipelineState {
      DXGI_FORMAT rtvFormats[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX];
      DXGI_FORMAT dsvFormat;
      uint32_t    sampleCount;
      uint32_t    sampleQuality;
      uint32_t    renderTargetCount;
      uint32_t    hasDepthStencilView;
      uint32_t    forcedMsaa;
    };

    // Every bound object is held through a private reference: the binding
    // keeps it alive after the application releases it, as native D3D11
    // does, but does not keep the device alive.
    template<typename Impl, typename T>
    static bool replaceBinding(T*& slot, T* value) {
      if (slot == value)
        return false;

      if (value)
        static_cast<Impl*>(value)->AddRefPrivate();

      T* previous = slot;
      slot = value;

      if (previous)
        static_cast<Impl*>(previous)->ReleasePrivate();

      return true;
    }

    // Objects about to be bound in place of others: their reference count
    // lines load in parallel instead of one miss after the other.
    template<typename Impl, typename T>
    static void prefetchForBind(T* const* objects, T* const* slots, UINT start, UINT count, UINT slotCount) {
      if (!objects || count < 2)
        return;
      for (UINT i = 0; i < count && start + i < slotCount; i++) {
        T* object = objects[i];
        if (object && object != slots[start + i])
          static_cast<const Impl*>(object)->prefetchForBind();
      }
    }

    template<typename T>
    static bool replaceContextReference(T*& slot, T* value) {
      return replaceBinding<typename D3D11ImplOf<T>::Type>(slot, value);
    }

    template<typename T>
    static void clearContextReference(T*& slot) {
      replaceContextReference(slot, static_cast<T*>(nullptr));
    }

    // Binds view to an SRV slot, keeping the slot mask and resource in step.
    static bool replaceShaderResource(ShaderStageState& state, UINT slot, ID3D11ShaderResourceView* view) {
      if (!replaceContextReference(state.srvs[slot], view))
        return false;
      const uint64_t bit = 1ull << (slot & 63);
      if (view) {
        state.srvMask[slot >> 6] |= bit;
        state.srvResources[slot] = viewResource(view);
        if (slot >= state.srvSlotEnd)
          state.srvSlotEnd = slot + 1;
      } else {
        state.srvMask[slot >> 6] &= ~bit;
      }
      return true;
    }

    static void replaceVertexBuffer(InputAssemblerState& ia, UINT slot, ID3D11Buffer* buffer) {
      replaceContextReference(ia.vertexBuffers[slot], buffer);
      if (buffer)
        ia.vertexBufferMask |= 1u << slot;
      else
        ia.vertexBufferMask &= ~(1u << slot);
    }

    // Releases what a stage holds and returns it to the default state in
    // place, walking only the slots below the bound ends.
    template<typename Impl>
    static void resetShaderStage(ShaderStageState& stage) {
      replaceBinding<Impl>(stage.shader, static_cast<ID3D11DeviceChild*>(nullptr));
      for (UINT slot = 0; slot < stage.cbSlotEnd; slot++)
        clearContextReference(stage.constantBuffers[slot]);
      std::memset(stage.constantBufferFirst, 0, sizeof(stage.constantBufferFirst));
      std::memset(stage.constantBufferCount, 0, sizeof(stage.constantBufferCount));
      stage.cbSlotEnd = 0;
      for (UINT word = 0; word < 2; word++) {
        for (uint64_t bits = stage.srvMask[word]; bits; bits &= bits - 1)
          clearContextReference(stage.srvs[word * 64 + lowestSetBit(bits)]);
        stage.srvMask[word] = 0;
        stage.forcedMsaaSrvs[word] = 0;
      }
      stage.srvSlotEnd = 0;
      for (auto*& sampler : stage.samplers)
        clearContextReference(sampler);
    }

    static void resetComputeStage(ComputeStageState& stage) {
      resetShaderStage<D3D11ComputeShader>(stage);
      for (UINT slot = 0; slot < stage.uavSlotEnd; slot++)
        clearContextReference(stage.uavs[slot]);
      stage.uavSlotEnd = 0;
    }

    void releaseAllBindings() {
      releaseStateBindings(m_state);
    }

  public:
    // Context state held by an inactive ID3DDeviceContextState.
    using SavedState = ContextState;

    // Releases every binding of state and returns it to the default state
    // in place (ClearState: no 10 KB temporary, no walk over empty slots).
    static void releaseStateBindings(ContextState& state) {
      clearContextReference(state.ia.inputLayout);
      for (uint32_t bits = state.ia.vertexBufferMask; bits; bits &= bits - 1)
        clearContextReference(state.ia.vertexBuffers[lowestSetBit(bits)]);
      state.ia.vertexBufferMask = 0;
      std::memset(state.ia.vertexStrides, 0, sizeof(state.ia.vertexStrides));
      std::memset(state.ia.vertexOffsets, 0, sizeof(state.ia.vertexOffsets));
      clearContextReference(state.ia.indexBuffer);
      state.ia.indexFormat = DXGI_FORMAT_UNKNOWN;
      state.ia.indexOffset = 0;
      state.ia.topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;

      resetShaderStage<D3D11VertexShader>(state.vs);
      resetShaderStage<D3D11HullShader>(state.hs);
      resetShaderStage<D3D11DomainShader>(state.ds);
      resetShaderStage<D3D11GeometryShader>(state.gs);
      resetShaderStage<D3D11PixelShader>(state.ps);
      resetComputeStage(state.cs);

      for (auto*& rtv : state.om.renderTargets)
        clearContextReference(rtv);
      clearContextReference(state.om.depthStencilView);
      state.om.numRenderTargets = 0;
      clearContextReference(state.om.blendState);
      for (auto& factor : state.om.blendFactor)
        factor = 1.0f;
      state.om.sampleMask = 0xFFFFFFFF;
      clearContextReference(state.om.depthStencilState);
      state.om.stencilRef = 0;
      for (UINT slot = 0; slot < state.om.uavSlotEnd; slot++)
        clearContextReference(state.om.uavs[slot]);
      state.om.uavSlotEnd = 0;

      clearContextReference(state.rs.state);
      std::memset(state.rs.viewports, 0, sizeof(state.rs.viewports));
      state.rs.numViewports = 0;
      std::memset(state.rs.scissorRects, 0, sizeof(state.rs.scissorRects));
      state.rs.numScissorRects = 0;

      for (UINT i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT_MAX; i++) {
        clearContextReference(state.so.targets[i]);
        state.so.offsets[i] = 0;
      }

      if (state.predicate) {
        reinterpret_cast<D3D11Query*>(state.predicate)->ReleasePrivate();
        state.predicate = nullptr;
      }
      state.predicateValue = FALSE;
    }

  private:

    // ============================================================
    // Member variables
    // ============================================================

    std::atomic<ULONG>  m_refCount;
    D3D11Device*        m_device;
    Rc<IBackendContext>  m_backendCtx;
    ComPrivateData      m_privateData;
    ContextState        m_state;
    // The device keeps its pipelines; the context only points at them.
    IBackendPipeline*    m_currentPipeline = nullptr;
    // Graphics pipelines this context bound, found again by key.
    GraphicsPipelineLookup m_pipelineLookup;
    // The bound render target and depth views draw into forced multisampled
    // copies (see wantsForcedMsaa), and whether that is to be decided again.
    bool                 m_omForcedMsaa = false;
    bool                 m_msaaScopeDirty = false;
    // What a graphics pipeline takes from the bound output merger state
    // (see rebindOutputMergerState); invalid when the pipeline may have been
    // made for another (after ClearState, a state swap).
    OutputMergerPipelineState m_omPipelineState = {};
    bool                 m_omPipelineStateValid = false;
    bool                 m_forcedMsaaPassRan = false;
    // Deferred contexts: textures with forced multisampled copies the
    // recorded commands use.
    std::vector<RecordedMsaaUse> m_recordedMsaaUses;
    // Whether m_currentPipeline (the pipeline the backend has bound from
    // this context, null when unknown) is a compute one.
    bool                 m_currentPipelineIsCompute = false;
    // The graphics and compute pipelines of the current state, valid while
    // their dirty flag is clear: draws after dispatches (and the other way
    // round) bind them again without building a pipeline key.
    IBackendPipeline*    m_graphicsPipeline = nullptr;
    IBackendPipeline*    m_computePipeline = nullptr;
    bool                 m_graphicsPipelineDirty = true;
    bool                 m_computePipelineDirty = true;
    bool                 m_isDeferred = false;

    // ID3DUserDefinedAnnotation, counted on the context. Without a profiler
    // attached BeginEvent and EndEvent return -1, as Windows' D3D11's.
    class Annotation final : public ID3DUserDefinedAnnotation {
    public:
      explicit Annotation(ID3D11DeviceContext* context) : m_context(context) {}
      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        return m_context->QueryInterface(riid, ppvObject);
      }
      ULONG STDMETHODCALLTYPE AddRef() override { return m_context->AddRef(); }
      ULONG STDMETHODCALLTYPE Release() override { return m_context->Release(); }
      INT STDMETHODCALLTYPE BeginEvent(LPCWSTR) override { return -1; }
      INT STDMETHODCALLTYPE EndEvent() override { return -1; }
      void STDMETHODCALLTYPE SetMarker(LPCWSTR) override {}
      BOOL STDMETHODCALLTYPE GetStatus() override { return FALSE; }
    private:
      ID3D11DeviceContext* m_context;
    };
    Annotation           m_annotation{this};
    // Whether the backend can ask for the output merger state again (see
    // IBackendContext::outputMergerStateNeedsRebind).
    bool                 m_outputMergerRebinds = true;
    // d3d11InfoLoggingEnabled, read once for the draw paths.
    bool                 m_infoLogging = false;
    // dxup_rename_srv_uav_updates.txt and dxup_batch_srv_uav_updates.txt,
    // read once (UpdateSubresource of buffers).
    const bool           m_renameSrvUavUpdates = renameSrvUavUpdatesEnabled();
    const bool           m_batchSrvUavUpdates = batchSrvUavUpdatesEnabled();
    const UserOverrides& m_overrides = UserOverrides::get();
    uint32_t m_upscaler = upscalerLive();   // upscalerNow
    // d3d11.upscalerAuto (immediate context only).
    std::unique_ptr<AutoTaa> m_autoTaa;
    // d3d11.upscalerInject (immediate context only); whether the backend has
    // the viewports shifted by the jitter, and of which frame.
    std::unique_ptr<InjectTaa> m_injectTaa;
    bool     m_injectViewportJittered = false;
    float    m_injectSceneOrigin[2] = {};     // where the scene's viewports begin in their first pixel, unshifted
    uint32_t m_injectTraceState = 0;   // 0 unchecked, 1 waiting, 2 armed, 3 off/done
    uint64_t m_injectTraceFrame = 0;
    uint64_t m_injectTraceCalls = 0;
    FILE*    m_injectTraceFile = nullptr;
    bool     m_injectHudlessTaken = false;   // this frame's picture without the interface taken
    bool     m_injectCapture = false;        // the backend records scene draws (setInjectCapture)
    RecordedInjectEvent m_injectScratch;     // the bound draw as the upscaler looks at it
    bool     m_injectSceneSizeNoted = false;  // injectSceneAtBackBufferSize
    // The scene drawn smaller inside the game's targets (prepareSceneDraw).
    std::unique_ptr<SceneScale> m_sceneScale;
    ScaledShaderCache m_sceneShaderCache;
    std::array<const ScaledShader*, uint32_t(ShaderStage::Count)> m_sceneShaders = {};   // what runs instead of the bound ones
    std::array<d3d12::dxbc::ScaledSpace, 5> m_sceneSpaces;
    bool     m_sceneDrawScaled = false;
    // The upscaler ran on the whole of the game's own picture in place of its TAA.
    std::shared_ptr<std::atomic<bool>> m_gameTaaReady = std::make_shared<std::atomic<bool>>(false);
    float    m_injectScale = 1.0f;
    bool     m_injectViewportScaled = false;
    UINT     m_sceneTarget[2] = { 1, 1 };      // the size of what is drawn into, scaled
    bool     m_injectSizesDiffer = false;
    // Deferred contexts: the list's draws for the upscaler (recordInjectDraw)
    // and the vertex shader constant slots taken for the camera.
    std::shared_ptr<RecordedInjectEvents> m_injectEvents;
    uint32_t m_injectListCameras = 0;
    // A command list's events looked at: DXUP's backend work for the event.
    std::vector<std::function<void(IBackendContext*)>>* m_injectSink = nullptr;
    uint32_t m_upscalerFrames = 0;           // frames presented with an upscaler and no injected one
    bool     m_gameTaaReplaced = false;      // this frame (dispatchUpscaler)
    bool     m_injectOpaqueTaken = false;    // this frame's opaque part copied (injectWatchTransparency)
    uint32_t m_injectOpaqueCaptures = 0;
    std::vector<ID3D11Resource*> m_injectSceneTargets;   // what the scene's opaque draws wrote this frame
    bool     m_injectCaptureUsed = false;
    uint64_t m_injectCaptureFrame = 0;
    // The depth each depth buffer was last cleared to (immediate context,
    // with an upscaler): its direction (resources as identities only).
    std::unordered_map<ID3D11Resource*, float> m_depthClears;
    uint64_t m_injectJitterFrame = 0;
    // The scissor rects last sent to the backend (see sendScissorRects).
    Rect     m_sentScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
    UINT     m_sentScissorCount = 0;
    bool     m_sentScissorsValid = false;
    // The worker ran the upscaler last frame: only then are scene draws
    // jittered. The scene color the upscaler was set up for.
    std::shared_ptr<std::atomic<bool>> m_injectReady = std::make_shared<std::atomic<bool>>(false);
    ID3D11Resource* m_injectPreparedFor = nullptr;
    // Buffer contents a deferred context replaced (WRITE_DISCARD, also in
    // command lists it executed), for its command list.
    std::vector<RecordedDiscard> m_recordedDiscards;
    // Deferred contexts: buffers discarded while recording, kept alive by
    // m_recordedDiscards.
    std::unordered_map<D3D11Buffer*, Rc<IBackendBuffer>> m_bufferOverrides;
    // ExecuteCommandList: the discards of the list by buffer (kept to reuse
    // its memory).
    std::vector<std::pair<D3D11Buffer*, size_t>> m_discardOrder;
    // Deferred contexts: the memory the command list points buffer views at
    // from where it is recorded so far (see bufferSrvForBind).
    std::unordered_map<IBackendBufferView*, IBackendBuffer*> m_retargetedViews;
    // State object whose state is active; created on the first swap.
    D3D11DeviceChild<ID3DDeviceContextState>* m_activeContextState = nullptr;

  public:
    IBackendContext* getBackendCtx() const { return m_backendCtx.get(); }
  private:

    // Staging buffers for texture Map/Unmap
    struct TextureStagingInfo {
      Rc<IBackendBuffer>  stagingBuffer;
      IBackendImage*      image;
      uint32_t            subresource;
      MapMode             mapMode;
      uint32_t            rowPitch;
      uint32_t            depthPitch;
    };
    std::unordered_map<ID3D11Resource*, TextureStagingInfo> m_textureStagingBuffers;

    struct BufferMapInfo {
      D3D11Buffer* buffer = nullptr;
      MapMode      mapMode = MapMode::Read;
      void*        data = nullptr;
    };
    std::unordered_map<ID3D11Resource*, BufferMapInfo> m_bufferMappings;

    struct PendingBufferUpdateRange {
      uint64_t offset = 0;
      std::vector<uint8_t> data;
    };

    struct PendingBufferUpdate {
      D3D11Buffer* buffer = nullptr;
      std::vector<PendingBufferUpdateRange> ranges;
    };
    std::vector<PendingBufferUpdate> m_pendingBufferUpdates;
    uint64_t m_pendingBufferUpdateBytes = 0;

    // ============================================================
    // Pipeline compilation - builds D3D12 PSO from D3D11 state
    // ============================================================

    // UpdateSubresource takes default-usage resources that are neither
    // depth-stencil nor multisampled; D3D11 drops the others.
    static bool isUpdatableResource(ID3D11Resource* resource, D3D11_RESOURCE_DIMENSION dim) {
      D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
      UINT bindFlags = 0;
      UINT samples = 1;
      switch (dim) {
        case D3D11_RESOURCE_DIMENSION_BUFFER: {
          const auto& desc = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(resource))->GetDescRef();
          usage = desc.Usage;
          bindFlags = desc.BindFlags;
          break;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
          D3D11_TEXTURE1D_DESC desc = {};
          static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
          usage = desc.Usage;
          bindFlags = desc.BindFlags;
          break;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
          D3D11_TEXTURE2D_DESC desc = {};
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
          usage = desc.Usage;
          bindFlags = desc.BindFlags;
          samples = desc.SampleDesc.Count;
          break;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
          D3D11_TEXTURE3D_DESC desc = {};
          static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
          usage = desc.Usage;
          bindFlags = desc.BindFlags;
          break;
        }
        default:
          return false;
      }
      return usage == D3D11_USAGE_DEFAULT && !(bindFlags & D3D11_BIND_DEPTH_STENCIL) && samples <= 1;
    }

    // Diagnostics: the D3D11 state a draw runs with.
    // Diagnostics (dxup_frame_dump.txt): views with the part of the
    // resource they cover, and calls besides draws.
    static std::string traceView(ID3D11View* view, bool uav) {
      if (!view)
        return "null";
      ComPtr<ID3D11Resource> resource;
      view->GetResource(resource.GetAddressOf());
      char out[200];
      if (uav) {
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {};
        static_cast<ID3D11UnorderedAccessView*>(view)->GetDesc(&d);
        sprintf_s(out, "uav %p of %p fmt=%u dim=%u args=%u,%u,%u flags=0x%x", static_cast<void*>(view),
          static_cast<void*>(resource.Get()), unsigned(d.Format), unsigned(d.ViewDimension),
          d.Buffer.FirstElement, d.Buffer.NumElements, d.Texture2DArray.ArraySize, d.Buffer.Flags);
      } else {
        D3D11_SHADER_RESOURCE_VIEW_DESC d = {};
        static_cast<ID3D11ShaderResourceView*>(view)->GetDesc(&d);
        sprintf_s(out, "srv %p of %p fmt=%u dim=%u args=%u,%u,%u,%u", static_cast<void*>(view),
          static_cast<void*>(resource.Get()), unsigned(d.Format), unsigned(d.ViewDimension),
          d.Texture2DArray.MostDetailedMip, d.Texture2DArray.MipLevels, d.Texture2DArray.FirstArraySlice,
          d.Texture2DArray.ArraySize);
      }
      return out;
    }

    void traceStage(std::string& line, const char* name, const ShaderStageState& state) {
      for (UINT i = 0; i < 16; i++) {
        if (state.srvs[i])
          line += formatTrace(" %s.t%u(%s)", name, i, traceView(state.srvs[i], false).c_str());
      }
      for (UINT i = 0; i < 4; i++) {
        if (!state.samplers[i])
          continue;
        D3D11_SAMPLER_DESC d = {};
        state.samplers[i]->GetDesc(&d);
        line += formatTrace(" %s.s%u(filter=0x%x addr=%u,%u,%u aniso=%u lod=%.1f..%.1f)", name, i, unsigned(d.Filter),
          unsigned(d.AddressU), unsigned(d.AddressV), unsigned(d.AddressW), d.MaxAnisotropy, d.MinLOD, d.MaxLOD);
      }
    }

    void traceCall(const std::string& line) {
      if (m_probing)
        return;
      const uint32_t index = ++m_device->diagTraceIndex;
      logMessage(LogLevel::Warn, "draw trace%s: #%u %s", m_isDeferred ? " (deferred)" : "", index, line.c_str());
    }

    // With dxup_dump_calls.txt (trace indices), the first render target and
    // the textures the pixel shader reads are written as BMPs before each
    // listed call.
    void dumpCallTargets(uint32_t index) {
      const std::vector<uint32_t>& calls = traceCallsToDump();
      if (m_isDeferred || m_probing || std::find(calls.begin(), calls.end(), index) == calls.end())
        return;
      if (m_state.om.renderTargets[0]) {
        ComPtr<ID3D11Resource> resource;
        m_state.om.renderTargets[0]->GetResource(resource.GetAddressOf());
        dumpTraceTexture(m_device, this, m_probing, resource.Get(), formatTrace("dxup_call_%u_rt0.bmp", index).c_str());
      }
      for (UINT slot = 0; slot < 16; slot++) {
        if (!m_state.ps.srvs[slot])
          continue;
        ComPtr<ID3D11Resource> resource;
        m_state.ps.srvs[slot]->GetResource(resource.GetAddressOf());
        dumpTraceTexture(m_device, this, m_probing, resource.Get(), formatTrace("dxup_call_%u_ps%u.bmp", index, slot).c_str());
      }
    }

    // With dxup_probe_pixel.txt ("x y" in 3840x2160 coordinates), every
    // traced call also logs that pixel of the first render target: the
    // effect of the calls before it.
    void probeRenderTarget(std::string& line) {
      const POINT probe = traceProbePixel();
      if (probe.x < 0 || m_isDeferred || m_probing)
        return;
      // Full-resolution textures the pixel shader reads, at the same pixel.
      for (UINT slot = 0; slot < 16; slot++) {
        if (!m_state.ps.srvs[slot])
          continue;
        ComPtr<ID3D11Resource> srvResource;
        m_state.ps.srvs[slot]->GetResource(srvResource.GetAddressOf());
        probeTraceTexture(m_device, this, m_probing, line, formatTrace(" ps.t%u", slot).c_str(), srvResource.Get(), probe, true);
      }
      // The first texture's mips: how much data each holds.
      if (m_state.ps.srvs[0]) {
        ComPtr<ID3D11Resource> srvResource;
        m_state.ps.srvs[0]->GetResource(srvResource.GetAddressOf());
        probeTraceMips(m_device, this, m_probing, line, srvResource.Get());
      }
      if (!m_state.om.renderTargets[0])
        return;
      ComPtr<ID3D11Resource> resource;
      m_state.om.renderTargets[0]->GetResource(resource.GetAddressOf());
      probeTraceTexture(m_device, this, m_probing, line, " probe", resource.Get(), probe, false);
    }

    bool m_probing = false;

    // The arguments an indirect call finds in its buffer when it is
    // recorded (the GPU work before it finished).
    std::string traceIndirectArgs(ID3D11Buffer* buffer, UINT offset, UINT count) {
      if (!buffer || m_isDeferred || m_probing)
        return " args(?)";
      D3D11_BUFFER_DESC stagingDesc = { count * 4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
      ComPtr<ID3D11Buffer> staging;
      if (FAILED(m_device->CreateBuffer(&stagingDesc, nullptr, staging.GetAddressOf())))
        return " args(?)";
      m_probing = true;
      const D3D11_BOX box = { offset, 0, 0, offset + count * 4, 1, 1 };
      CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, buffer, 0, &box);
      std::string text = formatTrace(" args(%p+%u:", static_cast<void*>(buffer), offset);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (SUCCEEDED(Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        for (UINT i = 0; i < count; i++)
          text += formatTrace(" %d", static_cast<const int*>(mapped.pData)[i]);
        Unmap(staging.Get(), 0);
      }
      m_probing = false;
      return text + ")";
    }

    void traceDrawState(const char* kind) {
      if (m_probing)
        return;
      dumpCallTargets(m_device->diagTraceIndex.load(std::memory_order_relaxed) + 1);
      std::string line = kind;
      probeRenderTarget(line);
      char text[512];
      auto describeResource = [&](ID3D11Resource* resource) {
        if (!resource)
          return std::string("null");
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dim);
        char out[160];
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
          D3D11_TEXTURE2D_DESC d = {};
          static_cast<ID3D11Texture2D*>(resource)->GetDesc(&d);
          sprintf_s(out, "tex2d %p %ux%u fmt=%u mips=%u arr=%u usage=%u bind=0x%x%s",
            static_cast<void*>(resource), d.Width, d.Height, static_cast<unsigned>(d.Format), d.MipLevels, d.ArraySize,
            static_cast<unsigned>(d.Usage), d.BindFlags, traceContents(resource));
        } else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
          D3D11_BUFFER_DESC d = {};
          static_cast<ID3D11Buffer*>(resource)->GetDesc(&d);
          sprintf_s(out, "buf %p size=%u usage=%u bind=0x%x", static_cast<void*>(resource), d.ByteWidth,
            static_cast<unsigned>(d.Usage), d.BindFlags);
        } else {
          sprintf_s(out, "res %p dim=%u", static_cast<void*>(resource), static_cast<unsigned>(dim));
        }
        return std::string(out);
      };

      sprintf_s(text, " topo=%u il=%p vb0=%p stride=%u off=%u ib=%p ibfmt=%u",
        static_cast<unsigned>(m_state.ia.topology), static_cast<void*>(m_state.ia.inputLayout),
        static_cast<void*>(m_state.ia.vertexBuffers[0]), m_state.ia.vertexStrides[0], m_state.ia.vertexOffsets[0],
        static_cast<void*>(m_state.ia.indexBuffer), static_cast<unsigned>(m_state.ia.indexFormat));
      line += text;
      const D3D11_VIEWPORT& vp = m_state.rs.viewports[0];
      sprintf_s(text, " vp(%u)=%.0f,%.0f %.0fx%.0f z=%.2f..%.2f sc(%u)=%ld,%ld,%ld,%ld",
        m_state.rs.numViewports, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth,
        m_state.rs.numScissorRects, m_state.rs.scissorRects[0].left, m_state.rs.scissorRects[0].top,
        m_state.rs.scissorRects[0].right, m_state.rs.scissorRects[0].bottom);
      line += text;
      if (m_state.rs.state) {
        D3D11_RASTERIZER_DESC r = {};
        m_state.rs.state->GetDesc(&r);
        sprintf_s(text, " rs(cull=%u fill=%u ccw=%u scissor=%u clip=%u)", static_cast<unsigned>(r.CullMode),
          static_cast<unsigned>(r.FillMode), r.FrontCounterClockwise, r.ScissorEnable, r.DepthClipEnable);
        line += text;
      } else {
        line += " rs(default)";
      }
      if (m_state.om.blendState) {
        D3D11_BLEND_DESC b = {};
        m_state.om.blendState->GetDesc(&b);
        const auto& rt = b.RenderTarget[0];
        sprintf_s(text, " blend(en=%u src=%u dst=%u op=%u srcA=%u dstA=%u opA=%u mask=0x%x a2c=%u) factor=%.2f,%.2f,%.2f,%.2f smask=0x%x",
          rt.BlendEnable, static_cast<unsigned>(rt.SrcBlend), static_cast<unsigned>(rt.DestBlend),
          static_cast<unsigned>(rt.BlendOp), static_cast<unsigned>(rt.SrcBlendAlpha),
          static_cast<unsigned>(rt.DestBlendAlpha), static_cast<unsigned>(rt.BlendOpAlpha),
          rt.RenderTargetWriteMask, b.AlphaToCoverageEnable,
          m_state.om.blendFactor[0], m_state.om.blendFactor[1], m_state.om.blendFactor[2], m_state.om.blendFactor[3],
          m_state.om.sampleMask);
        line += text;
      } else {
        line += " blend(default)";
      }
      if (m_state.om.depthStencilState) {
        D3D11_DEPTH_STENCIL_DESC d = {};
        m_state.om.depthStencilState->GetDesc(&d);
        sprintf_s(text, " ds(depth=%u write=%u func=%u stencil=%u func=%u pass=%u ref=%u)", d.DepthEnable,
          static_cast<unsigned>(d.DepthWriteMask), static_cast<unsigned>(d.DepthFunc), d.StencilEnable,
          static_cast<unsigned>(d.FrontFace.StencilFunc), static_cast<unsigned>(d.FrontFace.StencilPassOp),
          m_state.om.stencilRef);
        line += text;
      } else {
        line += " ds(default)";
      }
      for (UINT i = 0; i < m_state.om.numRenderTargets && i < 2; i++) {
        ComPtr<ID3D11Resource> resource;
        if (m_state.om.renderTargets[i]) {
          m_state.om.renderTargets[i]->GetResource(resource.GetAddressOf());
          D3D11_RENDER_TARGET_VIEW_DESC v = {};
          m_state.om.renderTargets[i]->GetDesc(&v);
          sprintf_s(text, " rt%u(viewfmt=%u %s)", i, static_cast<unsigned>(v.Format), describeResource(resource.Get()).c_str());
        } else {
          sprintf_s(text, " rt%u(null)", i);
        }
        line += text;
      }
      if (m_state.om.depthStencilView) {
        ComPtr<ID3D11Resource> resource;
        m_state.om.depthStencilView->GetResource(resource.GetAddressOf());
        D3D11_DEPTH_STENCIL_VIEW_DESC v = {};
        m_state.om.depthStencilView->GetDesc(&v);
        sprintf_s(text, " dsv(viewfmt=%u flags=%u %s)", static_cast<unsigned>(v.Format), v.Flags,
          describeResource(resource.Get()).c_str());
        line += text;
      }
      for (UINT i = 0; i < 4; i++) {
        if (!m_state.ps.srvs[i])
          continue;
        ComPtr<ID3D11Resource> resource;
        m_state.ps.srvs[i]->GetResource(resource.GetAddressOf());
        D3D11_SHADER_RESOURCE_VIEW_DESC v = {};
        m_state.ps.srvs[i]->GetDesc(&v);
        sprintf_s(text, " ps.t%u(viewfmt=%u %s)", i, static_cast<unsigned>(v.Format), describeResource(resource.Get()).c_str());
        line += text;
      }
      for (UINT i = 0; i < 4; i++) {
        if (m_state.ps.constantBuffers[i]) {
          sprintf_s(text, " ps.cb%u(%s first=%u count=%u)", i, describeResource(m_state.ps.constantBuffers[i]).c_str(),
            m_state.ps.constantBufferFirst[i], m_state.ps.constantBufferCount[i]);
          line += text;
        }
        if (m_state.vs.constantBuffers[i]) {
          sprintf_s(text, " vs.cb%u(%s first=%u count=%u)", i, describeResource(m_state.vs.constantBuffers[i]).c_str(),
            m_state.vs.constantBufferFirst[i], m_state.vs.constantBufferCount[i]);
          line += text;
        }
      }
      traceStage(line, "vs", m_state.vs);
      traceStage(line, "ps", m_state.ps);
      for (UINT i = 0; i < D3D11_1_UAV_SLOT_COUNT_MAX; i++) {
        if (m_state.om.uavs[i])
          line += formatTrace(" om.u%u(%s)", i, traceView(m_state.om.uavs[i], true).c_str());
      }
      sprintf_s(text, " vs=%p ps=%p gs=%p pred=%p", static_cast<void*>(m_state.vs.shader),
        static_cast<void*>(m_state.ps.shader), static_cast<void*>(m_state.gs.shader),
        static_cast<void*>(m_state.predicate));
      line += text;
      traceCall(line);
    }

    // D3D11's blend, rasterizer and depth-stencil state where no state
    // object is bound.
    static void initDefaultPipelineStates(GraphicsPipelineDesc& desc) {
      desc.blendState.alphaToCoverageEnable = false;
      desc.blendState.independentBlendEnable = false;
      for (auto& renderTarget : desc.blendState.renderTargets) {
        renderTarget.blendEnable = false;
        renderTarget.srcBlend = BlendFactor::One;
        renderTarget.dstBlend = BlendFactor::Zero;
        renderTarget.blendOp = BlendOp::Add;
        renderTarget.srcBlendAlpha = BlendFactor::One;
        renderTarget.dstBlendAlpha = BlendFactor::Zero;
        renderTarget.blendOpAlpha = BlendOp::Add;
        renderTarget.writeMask = 0x0F;
      }
      desc.rasterizerState.fillMode = FillMode::Solid;
      desc.rasterizerState.cullMode = CullMode::Back;
      desc.rasterizerState.frontCounterClockwise = false;
      desc.rasterizerState.depthBias = 0;
      desc.rasterizerState.depthBiasClamp = 0.0f;
      desc.rasterizerState.slopeScaledDepthBias = 0.0f;
      desc.rasterizerState.depthClipEnable = true;
      desc.rasterizerState.scissorEnable = false;
      desc.rasterizerState.multisampleEnable = false;
      desc.rasterizerState.antialiasedLineEnable = false;
      desc.depthStencilState.depthEnable = true;
      desc.depthStencilState.depthWriteEnable = true;
      desc.depthStencilState.depthFunc = ComparisonFunc::Less;
      desc.depthStencilState.stencilEnable = false;
      desc.depthStencilState.stencilReadMask = 0xFF;
      desc.depthStencilState.stencilWriteMask = 0xFF;
      desc.depthStencilState.frontFace = StencilOpDesc{};
      desc.depthStencilState.backFace = StencilOpDesc{};
    }

    // The hashes of the default states, which never change.
    struct DefaultPipelineStateHashes {
      uint64_t blend;
      uint64_t rasterizer;
      uint64_t depthStencil;
    };

    static const DefaultPipelineStateHashes& defaultPipelineStateHashes() {
      static const DefaultPipelineStateHashes hashes = [] {
        GraphicsPipelineDesc desc = {};
        initDefaultPipelineStates(desc);
        return DefaultPipelineStateHashes{
          state_hash::blend(desc.blendState),
          state_hash::rasterizer(desc.rasterizerState),
          state_hash::depthStencil(desc.depthStencilState) };
      }();
      return hashes;
    }

    // The key of the graphics pipeline the bound state needs, made of the
    // same values preparePipeline builds the pipeline from. False without a
    // vertex shader, or with stream output, whose declaration the key does
    // not hold.
    bool buildGraphicsPipelineKey(GraphicsPipelineKey& key) const {
      key.clear();
      auto* vsObject = static_cast<D3D11VertexShader*>(m_state.vs.shader);
      if (!vsObject || !vsObject->GetBackendShader())
        return false;
      auto setShader = [&key](uint32_t index, const ShaderIdentity& identity) {
        key.shaderHashes[index] = identity.hash;
        key.shaderSizes[index] = identity.size;
      };
      setShader(0, sceneIdentity(ShaderStage::Vertex, vsObject->GetIdentity()));
      if (m_state.ps.shader)
        setShader(1, sceneIdentity(ShaderStage::Pixel, static_cast<D3D11PixelShader*>(m_state.ps.shader)->GetIdentity()));
      if (m_state.gs.shader) {
        auto* gsObject = static_cast<D3D11GeometryShader*>(m_state.gs.shader);
        if (gsObject->HasStreamOutput())
          return false;
        setShader(2, sceneIdentity(ShaderStage::Geometry, gsObject->GetIdentity()));
      }
      if (m_state.hs.shader)
        setShader(3, static_cast<D3D11HullShader*>(m_state.hs.shader)->GetIdentity());
      if (m_state.ds.shader)
        setShader(4, sceneIdentity(ShaderStage::Domain, static_cast<D3D11DomainShader*>(m_state.ds.shader)->GetIdentity()));

      if (m_state.ia.inputLayout) {
        auto* layout = static_cast<D3D11InputLayout*>(m_state.ia.inputLayout);
        key.inputLayoutHash = layout->GetContentHash();
        key.inputElementCount = static_cast<uint32_t>(layout->GetBackendElements().size());
      }

      const DefaultPipelineStateHashes& defaults = defaultPipelineStateHashes();
      key.blendHash = m_state.om.blendState
        ? static_cast<D3D11BlendState*>(m_state.om.blendState)->GetBackendHash()
        : defaults.blend;
      key.rasterizerHash = m_state.rs.state
        ? static_cast<D3D11RasterizerState*>(m_state.rs.state)->GetBackendHash()
        : defaults.rasterizer;
      key.depthStencilHash = m_state.om.depthStencilState
        ? static_cast<D3D11DepthStencilState*>(m_state.om.depthStencilState)->GetBackendHash()
        : defaults.depthStencil;
      key.sampleMask = m_state.om.sampleMask;

      const PrimitiveTopology topology = convertTopology(m_state.ia.topology);
      key.topology = static_cast<uint8_t>(topology);
      key.stripCutIndexType = static_cast<uint8_t>(stripCutIndexType(topology));

      UINT activeRenderTargetCount = m_state.om.numRenderTargets;
      while (activeRenderTargetCount && !m_state.om.renderTargets[activeRenderTargetCount - 1])
        activeRenderTargetCount--;
      key.renderTargetCount = static_cast<uint8_t>(activeRenderTargetCount);
      uint32_t sampleCount = 0;
      for (UINT i = 0; i < activeRenderTargetCount; i++) {
        if (auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i])) {
          key.rtvFormats[i] = view->GetPipelineFormat();
          if (!sampleCount) {
            sampleCount = m_omForcedMsaa ? view->GetShadowSampleCount() : view->GetSampleCount();
            key.sampleQuality = m_omForcedMsaa ? 0u : view->GetSampleQuality();
          }
        }
      }
      if (auto* view = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView)) {
        key.hasDepthStencilView = 1;
        key.dsvFormat = view->GetPipelineFormat();
        const uint32_t viewSamples = m_omForcedMsaa ? view->GetShadowSampleCount() : view->GetSampleCount();
        if (sampleCount <= 1 && viewSamples) {
          sampleCount = viewSamples;
          key.sampleQuality = m_omForcedMsaa ? 0u : view->GetSampleQuality();
        }
      }
      key.sampleCount = sampleCount ? sampleCount : 1u;
      key.sampleShading = pipelineSampleShading(key.sampleCount) ? 1u : 0u;
      return true;
    }

    // Whether dxup.conf supersamples draws of the current state: pixel
    // shaders run per sample on multisampled targets, where that changes
    // the result (inputs besides the position are interpolated) and nothing
    // else changes meaning (unordered access writes, the coverage mask). The
    // alpha mode only supersamples shaders that discard pixels; under the
    // geometry scope forced copies only supersample depth-tested geometry.
    // With a depth buffer bound, passes over the screen stay per pixel (see
    // supersamplesWithDepth).
    bool pipelineSampleShading(uint32_t sampleCount) const {
      const UserOverrides& overrides = m_overrides;
      if (overrides.sgssaa == SgssaaMode::Off || sampleCount <= 1 || !m_state.ps.shader)
        return false;
      if (m_omForcedMsaa && overrides.msaaScope == MsaaScope::Geometry && !m_state.om.depthStencilView)
        return false;
      const IBackendShader* ps = static_cast<D3D11PixelShader*>(m_state.ps.shader)->GetBackendShader();
      const uint32_t traits = ps ? ps->getPixelShaderTraits() : 0u;
      if (!(traits & PixelShaderInterpolates) || (traits & (PixelShaderWritesUavs | PixelShaderReadsCoverage)))
        return false;
      if (!(traits & PixelShaderDiscards) && m_state.om.depthStencilView && !supersamplesWithDepth())
        return false;
      return overrides.sgssaa == SgssaaMode::Full || (traits & PixelShaderDiscards);
    }

    // With a depth buffer bound, draws are supersampled when they shade
    // surfaces: they write depth, or test it without adding to the target
    // (translucency, color passes after a depth pre-pass) or add with an
    // equal test (lights drawn per surface). Draws without the depth test
    // (full-screen passes) and additive ones that do not lie on surfaces
    // (deferred light volumes, glow) read what is already resolved: per
    // sample they would compute the same color up to four times (Kena 4K,
    // 4x: 64.8 -> 72 fps, edges and textures unchanged).
    bool supersamplesWithDepth() const {
      D3D11_DEPTH_STENCIL_DESC depth = {};
      depth.DepthEnable = TRUE;
      depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
      depth.DepthFunc = D3D11_COMPARISON_LESS;
      if (m_state.om.depthStencilState)
        m_state.om.depthStencilState->GetDesc(&depth);
      if (!depth.DepthEnable)
        return false;
      if (depth.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO || depth.DepthFunc == D3D11_COMPARISON_EQUAL)
        return true;
      if (!m_state.om.blendState)
        return true;
      D3D11_BLEND_DESC blend = {};
      m_state.om.blendState->GetDesc(&blend);
      return !blend.RenderTarget[0].BlendEnable || blend.RenderTarget[0].DestBlend != D3D11_BLEND_ONE;
    }

    // Strip topologies restart at the all-ones index of the bound format.
    IndexType stripCutIndexType(PrimitiveTopology topology) const {
      switch (topology) {
        case PrimitiveTopology::LineStrip:
        case PrimitiveTopology::TriangleStrip:
        case PrimitiveTopology::LineStripAdj:
        case PrimitiveTopology::TriangleStripAdj:
          return m_state.ia.indexFormat == DXGI_FORMAT_R32_UINT
            ? IndexType::UInt32
            : IndexType::UInt16;
        default:
          return IndexType::UInt16;
      }
    }

    void bindGraphicsPipelineState(IBackendPipeline* pipeline) {
      setGraphicsPipeline(pipeline);
      m_currentPipeline = pipeline;
      m_currentPipelineIsCompute = false;
      m_backendCtx->bindGraphicsPipeline(pipeline);
    }

    // The graphics pipeline of the current state, found or made.
    void setGraphicsPipeline(IBackendPipeline* pipeline) {
      m_graphicsPipeline = pipeline;
      m_graphicsPipelineDirty = false;
    }

    // Whether the backend has a pipeline bound other than the current
    // graphics one of the context (after a dispatch, a pass with its own
    // pipeline, a reset).
    bool graphicsPipelineUnbound() const {
      return m_currentPipeline != m_graphicsPipeline || m_currentPipelineIsCompute;
    }

    bool preparePipeline() {
      // Whether the draw renders into forced copies decides its sample count.
      updateForcedMsaaScope();
      // The graphics state is unchanged: after a dispatch or a pass that
      // bound its own pipeline, the same one is bound again without looking
      // it up.
      if (!m_graphicsPipelineDirty && m_graphicsPipeline) {
        if (graphicsPipelineUnbound())
          bindGraphicsPipelineState(m_graphicsPipeline);
        return true;
      }

      // State changes mostly return to pipelines bound before: find those
      // by key instead of describing the whole pipeline again.
      GraphicsPipelineKey key;
      const bool keyed = buildGraphicsPipelineKey(key);
      const uint64_t keyHash = keyed ? key.hash() : 0;
      if (keyed) {
        if (IBackendPipeline* pipeline = m_pipelineLookup.find(key, keyHash)) {
          // State changes that keep the pipeline need no bind; passes that
          // bind pipelines of their own clear m_currentPipeline.
          if (pipeline == m_currentPipeline && !m_currentPipelineIsCompute)
            setGraphicsPipeline(pipeline);
          else
            bindGraphicsPipelineState(pipeline);
          return true;
        }
      }

      const IBackendShader* vs = m_state.vs.shader
        ? sceneShader(ShaderStage::Vertex, static_cast<D3D11VertexShader*>(m_state.vs.shader)->GetBackendShader())
        : nullptr;

      // At minimum we need a vertex shader
      if (!vs) {
        m_dropReason = DropNoVertexShader;
        return false;
      }

      const IBackendShader* ps = m_state.ps.shader
        ? sceneShader(ShaderStage::Pixel, static_cast<D3D11PixelShader*>(m_state.ps.shader)->GetBackendShader())
        : nullptr;
      const IBackendShader* gs = m_state.gs.shader
        ? sceneShader(ShaderStage::Geometry, static_cast<D3D11GeometryShader*>(m_state.gs.shader)->GetBackendShader())
        : nullptr;
      auto* hs = m_state.hs.shader
        ? static_cast<D3D11HullShader*>(m_state.hs.shader)->GetBackendShader()
        : nullptr;
      const IBackendShader* ds = m_state.ds.shader
        ? sceneShader(ShaderStage::Domain, static_cast<D3D11DomainShader*>(m_state.ds.shader)->GetBackendShader())
        : nullptr;

      GraphicsPipelineDesc desc = {};
      initDefaultPipelineStates(desc);
      const DefaultPipelineStateHashes& defaults = defaultPipelineStateHashes();
      desc.blendStateHash = defaults.blend;
      desc.rasterizerStateHash = defaults.rasterizer;
      desc.depthStencilStateHash = defaults.depthStencil;

      // Shader bytecode
      desc.vsBytecode     = vs->getBytecode();
      desc.vsBytecodeSize = vs->getBytecodeSize();
      desc.vsBytecodeHash = vs->getBytecodeHash();
      if (ps) {
        desc.psBytecode     = ps->getBytecode();
        desc.psBytecodeSize = ps->getBytecodeSize();
        desc.psBytecodeHash = ps->getBytecodeHash();
      }
      // Stream output entries (must outlive pipeline creation)
      std::vector<GraphicsPipelineDesc::SOEntry> soEntriesStorage;
      std::vector<uint32_t> soStridesStorage;

      if (gs) {
        desc.gsBytecode     = gs->getBytecode();
        desc.gsBytecodeSize = gs->getBytecodeSize();
        desc.gsBytecodeHash = gs->getBytecodeHash();

        auto* gsObj = static_cast<D3D11GeometryShader*>(m_state.gs.shader);
        if (gsObj->HasStreamOutput()) {
          auto& d3d11Entries = gsObj->GetSOEntries();
          soEntriesStorage.resize(d3d11Entries.size());
          for (size_t i = 0; i < d3d11Entries.size(); i++) {
            soEntriesStorage[i].stream         = d3d11Entries[i].Stream;
            soEntriesStorage[i].semanticName   = d3d11Entries[i].SemanticName;
            soEntriesStorage[i].semanticIndex  = d3d11Entries[i].SemanticIndex;
            soEntriesStorage[i].startComponent = static_cast<uint8_t>(d3d11Entries[i].StartComponent);
            soEntriesStorage[i].componentCount = static_cast<uint8_t>(d3d11Entries[i].ComponentCount);
            soEntriesStorage[i].outputSlot     = static_cast<uint8_t>(d3d11Entries[i].OutputSlot);
          }
          desc.soEntries    = soEntriesStorage.data();
          desc.numSOEntries = static_cast<uint32_t>(soEntriesStorage.size());

          auto& strides = gsObj->GetSOStrides();
          soStridesStorage.assign(strides.begin(), strides.end());
          desc.soBufferStrides = soStridesStorage.data();
          desc.numSOStrides    = static_cast<uint32_t>(soStridesStorage.size());
          desc.rasterizedStream = gsObj->GetRasterizedStream();
        }
      }
      if (hs) {
        desc.hsBytecode     = hs->getBytecode();
        desc.hsBytecodeSize = hs->getBytecodeSize();
        desc.hsBytecodeHash = hs->getBytecodeHash();
      }
      if (ds) {
        desc.dsBytecode     = ds->getBytecode();
        desc.dsBytecodeSize = ds->getBytecodeSize();
        desc.dsBytecodeHash = ds->getBytecodeHash();
      }

      // Input layout
      if (m_state.ia.inputLayout) {
        auto* layout = static_cast<D3D11InputLayout*>(m_state.ia.inputLayout);
        auto& elements = layout->GetBackendElements();
        desc.inputLayout.elements    = elements.data();
        desc.inputLayout.numElements = static_cast<uint32_t>(elements.size());
        desc.inputLayoutHash         = layout->GetContentHash();
      }

      // Blend state
      if (m_state.om.blendState) {
        auto* blend = static_cast<D3D11BlendState*>(m_state.om.blendState);
        desc.blendState = blend->GetBackendState();
        desc.blendStateHash = blend->GetBackendHash();
      }

      // Rasterizer state
      if (m_state.rs.state) {
        auto* rasterizer = static_cast<D3D11RasterizerState*>(m_state.rs.state);
        desc.rasterizerState = rasterizer->GetBackendState();
        desc.rasterizerStateHash = rasterizer->GetBackendHash();
      }

      // Depth stencil state
      if (m_state.om.depthStencilState) {
        auto* depthStencil = static_cast<D3D11DepthStencilState*>(m_state.om.depthStencilState);
        desc.depthStencilState = depthStencil->GetBackendState();
        desc.depthStencilStateHash = depthStencil->GetBackendHash();
      }

      desc.sampleMask = m_state.om.sampleMask;

      // Topology
      desc.topology = convertTopology(m_state.ia.topology);
      desc.stripCutIndexType = stripCutIndexType(desc.topology);

      UINT activeRenderTargetCount = m_state.om.numRenderTargets;
      while (activeRenderTargetCount && !m_state.om.renderTargets[activeRenderTargetCount - 1])
        activeRenderTargetCount--;

      // Render target formats
      desc.numRenderTargets = activeRenderTargetCount;
      for (UINT i = 0; i < activeRenderTargetCount; i++) {
        if (m_state.om.renderTargets[i]) {
          D3D11_RENDER_TARGET_VIEW_DESC rtvDesc;
          m_state.om.renderTargets[i]->GetDesc(&rtvDesc);
          DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
          bool castable = false;
          if (auto* backendRtv = boundRtv(m_state.om.renderTargets[i])) {
            if (auto* backendImage = backendRtv->getImage()) {
              resourceFormat = backendImage->getDesc().format;
              castable = (backendImage->getDesc().miscFlags & kResourceMiscCastable) != 0;
            }
          }
          desc.rtvFormats[i] = validateImageViewFormat(rtvDesc.Format, resourceFormat, castable);
        }
      }

      // DSV format
      DXGI_FORMAT dsvViewFormat = DXGI_FORMAT_UNKNOWN;
      DXGI_FORMAT dsvResourceFormat = DXGI_FORMAT_UNKNOWN;
      if (m_state.om.depthStencilView) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc;
        m_state.om.depthStencilView->GetDesc(&dsvDesc);
        dsvViewFormat = dsvDesc.Format;
        if (auto* backendDsv = boundDsv(m_state.om.depthStencilView)) {
          if (auto* backendImage = backendDsv->getImage())
            dsvResourceFormat = backendImage->getDesc().format;
        }
        desc.dsvFormat = resolveDepthStencilFormat(validateImageViewFormat(dsvViewFormat, dsvResourceFormat));
      } else {
        desc.depthStencilState.depthEnable = false;
        desc.depthStencilState.depthWriteEnable = false;
        desc.depthStencilState.stencilEnable = false;
      }

      // Sample count (from render target texture)
      desc.sampleCount = 1;
      for (UINT i = 0; i < activeRenderTargetCount; i++) {
        if (auto* backendRtv = boundRtv(m_state.om.renderTargets[i])) {
          if (auto* backendImage = backendRtv->getImage()) {
            uint32_t sampleCount = backendImage->getDesc().sampleCount;
            desc.sampleCount = sampleCount ? sampleCount : 1u;
            desc.sampleQuality = backendImage->getDesc().sampleQuality;
            break;
          }
        }
      }

      if (desc.sampleCount == 1 && m_state.om.depthStencilView) {
        if (auto* backendDsv = boundDsv(m_state.om.depthStencilView)) {
          if (auto* backendImage = backendDsv->getImage()) {
            uint32_t sampleCount = backendImage->getDesc().sampleCount;
            desc.sampleCount = sampleCount ? sampleCount : 1u;
            desc.sampleQuality = backendImage->getDesc().sampleQuality;
          }
        }
      }

      desc.sampleShading = pipelineSampleShading(desc.sampleCount);

      static int preparePipelineOmLogCount = 0;
      if (d3d11InfoLoggingEnabled()
       && (preparePipelineOmLogCount < 64
        || (m_state.om.depthStencilView && desc.dsvFormat == DXGI_FORMAT_UNKNOWN && preparePipelineOmLogCount < 512))) {
        logMessage(LogLevel::Info,
          "preparePipeline-om: tid=%lu activeRT=%u dsv=%p viewFmt=%u resFmt=%u dsvFmt=%u sample=%u dsEnable=%u dsWrite=%u dsFunc=%u stencilEnable=%u stencilReadMask=%u stencilWriteMask=%u stencilRef=%u uav0=%p uav1=%p",
          static_cast<unsigned long>(currentThreadId()),
          activeRenderTargetCount,
          m_state.om.depthStencilView,
          static_cast<uint32_t>(dsvViewFormat),
          static_cast<uint32_t>(dsvResourceFormat),
          static_cast<uint32_t>(desc.dsvFormat),
          desc.sampleCount,
          desc.depthStencilState.depthEnable ? 1u : 0u,
          desc.depthStencilState.depthWriteEnable ? 1u : 0u,
          static_cast<uint32_t>(desc.depthStencilState.depthFunc),
          desc.depthStencilState.stencilEnable ? 1u : 0u,
          static_cast<uint32_t>(desc.depthStencilState.stencilReadMask),
          static_cast<uint32_t>(desc.depthStencilState.stencilWriteMask),
          m_state.om.stencilRef,
          m_state.om.uavs[0],
          m_state.om.uavs[1]);
        preparePipelineOmLogCount++;
      }

      auto* backend = m_device->GetBackend();
      if (!backend) return false;

      if (d3d11InfoLoggingEnabled()) {
        logMessage(LogLevel::Info,
          "preparePipeline-pre-pso: vs=%p ps=%p gs=%p hs=%p ds=%p il=%p blend=%p rs=%p dss=%p topo=%u numRT=%u dsvFmt=%u sampleCount=%u",
          desc.vsBytecode, desc.psBytecode, desc.gsBytecode, desc.hsBytecode, desc.dsBytecode,
          desc.inputLayout.elements,
          m_state.om.blendState, m_state.rs.state, m_state.om.depthStencilState,
          static_cast<uint32_t>(desc.topology), desc.numRenderTargets,
          static_cast<uint32_t>(desc.dsvFormat), desc.sampleCount);
      }

      // With asyncShaders a pipeline that is not compiled yet compiles in
      // the background and its draws are skipped meanwhile. Draws with
      // lasting effects wait for it instead: command lists of deferred
      // contexts may be replayed every frame, and stream output and UAV
      // writes stay in their buffers.
      Rc<IBackendPipeline> pipeline;
      bool pending = false;
      if (backend->asyncPipelines() && !m_isDeferred && !desc.numSOEntries && !boundOmUavs())
        pipeline = backend->requestGraphicsPipeline(desc, pending);
      else
        pipeline = backend->createGraphicsPipelineDeferred(desc);
      if (!pipeline) {
        m_dropReason = pending ? DropPipelinePending : DropPipelineFailed;
        return false;
      }

      if (keyed)
        m_pipelineLookup.insert(key, keyHash, pipeline.get());
      bindGraphicsPipelineState(pipeline.get());
      return true;
    }

    bool boundOmUavs() const {
      for (UINT omSlot = 0; omSlot < m_state.om.uavSlotEnd; omSlot++) {
        auto* uav = m_state.om.uavs[omSlot];
        if (uav)
          return true;
      }
      return false;
    }

    void bindComputePipelineState(IBackendPipeline* pipeline) {
      m_computePipeline = pipeline;
      m_computePipelineDirty = false;
      m_currentPipeline = pipeline;
      m_currentPipelineIsCompute = true;
      m_backendCtx->bindComputePipeline(pipeline);
    }

    bool prepareComputePipeline() {
      // The compute shader is unchanged: after draws its pipeline is bound
      // again as it is.
      if (!m_computePipelineDirty && m_computePipeline) {
        if (m_currentPipeline != m_computePipeline || !m_currentPipelineIsCompute)
          bindComputePipelineState(m_computePipeline);
        return true;
      }

      auto* csObject = static_cast<D3D11ComputeShader*>(m_state.cs.shader);
      auto* cs = csObject ? csObject->GetBackendShader() : nullptr;

      if (!cs) return false;
      if (const ScaledShader* scaled = m_sceneShaders[uint32_t(ShaderStage::Compute)]) {
        bindComputePipelineState(scaled->compute.get());
        return true;
      }

      // The device keeps every pipeline.
      IBackendPipeline* pipeline = csObject->GetBackendPipeline().get();
      if (!pipeline)
        pipeline = csObject->GetCompiledPipeline();
      if (!pipeline) {
        ComputePipelineDesc desc = {};
        desc.csBytecode = cs->getBytecode();
        desc.csBytecodeSize = cs->getBytecodeSize();
        desc.csBytecodeHash = cs->getBytecodeHash();

        auto* backend = m_device->GetBackend();
        if (!backend) return false;

        pipeline = backend->createComputePipeline(desc).get();
        if (!pipeline) return false;
        csObject->SetCompiledPipeline(pipeline);
      }

      bindComputePipelineState(pipeline);
      return true;
    }

    // A state change that may change the graphics pipeline.
    void markPipelineDirty() {
      m_graphicsPipelineDirty = true;
    }

    // The backend no longer has a pipeline of the context bound, and the
    // state may have changed entirely (ClearState, a state swapped in or
    // recorded again).
    void invalidatePipelines() {
      m_currentPipeline = nullptr;
      m_currentPipelineIsCompute = false;
      m_graphicsPipelineDirty = true;
      m_computePipelineDirty = true;
      m_omPipelineStateValid = false;
    }

    static DWORD currentThreadId() {
      return GetCurrentThreadId();
    }

    UINT getActiveRenderTargetCount() const {
      UINT count = m_state.om.numRenderTargets;
      while (count && !m_state.om.renderTargets[count - 1])
        count--;
      return count;
    }

    static bool isTrackedFinalPassImageDesc(const ImageDesc& desc) {
      uint32_t mipLevels = desc.mipLevels ? desc.mipLevels : 1u;
      uint32_t arraySize = desc.arraySize ? desc.arraySize : 1u;
      if (mipLevels != 1u || arraySize != 1u)
        return false;

      switch (desc.format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
          return desc.width == 4u && desc.height == 4u;

        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
          return desc.width == 1560u && desc.height == 908u;

        default:
          return false;
      }
    }

    static const char* getTrackedFinalPassImageLabel(const ImageDesc& desc) {
      switch (desc.format) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
          return "final-bc1-4x4";

        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
          return "final-bc3-1560x908";

        default:
          return "untracked";
      }
    }

    static bool isPotentialPresentRenderTargetDesc(const ImageDesc& desc) {
      uint32_t mipLevels = desc.mipLevels ? desc.mipLevels : 1u;
      uint32_t arraySize = desc.arraySize ? desc.arraySize : 1u;
      if (mipLevels != 1u || arraySize != 1u)
        return false;
      if (desc.width < 1280u || desc.height < 720u)
        return false;

      switch (desc.format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
          return true;

        default:
          return false;
      }
    }

    static bool isWritableMapMode(MapMode mode) {
      return mode == MapMode::Write
          || mode == MapMode::ReadWrite
          || mode == MapMode::WriteDiscard
          || mode == MapMode::WriteNoOverwrite;
    }

    static uint64_t hashTrackedBytes(const uint8_t* data, uint64_t size) {
      uint64_t hash = 1469598103934665603ull;
      for (uint64_t i = 0; i < size; i++) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash = fnv64Multiply(hash);
      }
      return hash;
    }

    struct FinalPassConstantBufferSnapshot {
      bool     hasShadow = false;
      uint64_t size = 0;
      uint64_t hash = 0;
      uint64_t zeroCount = 0;
      uint64_t ffCount = 0;
      uint32_t dwords[8] = {};
      float    floats[4] = {};
    };

    static FinalPassConstantBufferSnapshot snapshotFinalPassConstantBuffer(ID3D11Buffer* buffer) {
      FinalPassConstantBufferSnapshot snapshot = {};
      auto* trackedBuffer = buffer ? static_cast<D3D11Buffer*>(buffer) : nullptr;
      if (!trackedBuffer || !trackedBuffer->HasShadowData())
        return snapshot;

      const uint8_t* data = trackedBuffer->GetShadowData();
      const uint64_t size = trackedBuffer->GetShadowSize();
      if (!data || !size)
        return snapshot;

      snapshot.hasShadow = true;
      snapshot.size = size;
      snapshot.hash = hashTrackedBytes(data, size);

      for (uint64_t i = 0; i < size; i++) {
        snapshot.zeroCount += data[i] == 0 ? 1ull : 0ull;
        snapshot.ffCount += data[i] == 0xff ? 1ull : 0ull;
      }

      const uint64_t dwordBytes = size >= 32u ? 32u : (size - (size % 4u));
      if (dwordBytes)
        std::memcpy(snapshot.dwords, data, static_cast<size_t>(dwordBytes));

      const uint64_t floatBytes = size >= 16u ? 16u : (size - (size % 4u));
      if (floatBytes)
        std::memcpy(snapshot.floats, data, static_cast<size_t>(floatBytes));

      return snapshot;
    }

    void logTrackedRenderTargetClear(
        ID3D11RenderTargetView* pRenderTargetView,
        IBackendImageView*      backendRtv,
        const FLOAT             color[4]) const {
      if (!d3d11FinalPassTraceEnabled())
        return;

      if (!backendRtv || !color)
        return;

      IBackendImage* image = backendRtv->getImage();
      if (!image)
        return;

      const auto& imageDesc = image->getDesc();
      if (!isPotentialPresentRenderTargetDesc(imageDesc))
        return;

      static uint32_t s_trackedClearLogCount = 0;
      if (s_trackedClearLogCount >= 96u)
        return;
      s_trackedClearLogCount++;

      void* frames[4] = {};
      USHORT frameCount = CaptureStackBackTrace(2, 4, frames, nullptr);
      logMessage(LogLevel::Info,
        "ClearRenderTargetView-tracked: tid=%lu rtv=%p rtImg=%p fmt=%u size=%ux%u color=%.3f,%.3f,%.3f,%.3f frames=%p %p %p %p",
        static_cast<unsigned long>(currentThreadId()),
        pRenderTargetView,
        image,
        static_cast<uint32_t>(imageDesc.format),
        imageDesc.width,
        imageDesc.height,
        color[0],
        color[1],
        color[2],
        color[3],
        frameCount > 0 ? frames[0] : nullptr,
        frameCount > 1 ? frames[1] : nullptr,
        frameCount > 2 ? frames[2] : nullptr,
        frameCount > 3 ? frames[3] : nullptr);
    }

    void logTrackedImageMutation(
        const char*      tag,
        ID3D11Resource*  resource,
        IBackendImage*   backendImage,
        UINT             subresource,
        const D3D11_BOX* box,
        UINT             srcRowPitch,
        UINT             srcDepthPitch,
        const void*      srcData) const {
      if (!d3d11FinalPassTraceEnabled())
        return;

      if (!backendImage)
        return;

      const auto& imageDesc = backendImage->getDesc();
      if (!isTrackedFinalPassImageDesc(imageDesc))
        return;

      void* frames[4] = {};
      USHORT frameCount = CaptureStackBackTrace(2, 4, frames, nullptr);
      logMessage(LogLevel::Info,
        "%s: tid=%lu resource=%p backendImg=%p kind=%s fmt=%u %ux%ux%u mip=%u array=%u sub=%u src=%p srcPitch=%u srcDepthPitch=%u box=%u,%u,%u-%u,%u,%u frames=%p %p %p %p",
        tag,
        static_cast<unsigned long>(currentThreadId()),
        resource,
        backendImage,
        getTrackedFinalPassImageLabel(imageDesc),
        static_cast<uint32_t>(imageDesc.format),
        imageDesc.width,
        imageDesc.height,
        imageDesc.depth,
        imageDesc.mipLevels,
        imageDesc.arraySize,
        subresource,
        srcData,
        srcRowPitch,
        srcDepthPitch,
        box ? box->left : 0u,
        box ? box->top : 0u,
        box ? box->front : 0u,
        box ? box->right : 0u,
        box ? box->bottom : 0u,
        box ? box->back : 0u,
        frameCount > 0 ? frames[0] : nullptr,
        frameCount > 1 ? frames[1] : nullptr,
        frameCount > 2 ? frames[2] : nullptr,
        frameCount > 3 ? frames[3] : nullptr);
    }

    void logTrackedImageCopy(
        const char*      tag,
        ID3D11Resource*  dstResource,
        IBackendImage*   dstImage,
        UINT             dstSubresource,
        UINT             dstX,
        UINT             dstY,
        UINT             dstZ,
        ID3D11Resource*  srcResource,
        IBackendImage*   srcImage,
        UINT             srcSubresource,
        const D3D11_BOX* srcBox) const {
      if (!d3d11FinalPassTraceEnabled())
        return;

      const bool trackedDst = dstImage && isTrackedFinalPassImageDesc(dstImage->getDesc());
      const bool trackedSrc = srcImage && isTrackedFinalPassImageDesc(srcImage->getDesc());
      if (!trackedDst && !trackedSrc)
        return;

      const auto& dstDesc = trackedDst ? dstImage->getDesc() : ImageDesc{};
      const auto& srcDesc = trackedSrc ? srcImage->getDesc() : ImageDesc{};
      void* frames[4] = {};
      USHORT frameCount = CaptureStackBackTrace(2, 4, frames, nullptr);
      logMessage(LogLevel::Info,
        "%s: tid=%lu dstRes=%p dstImg=%p dstKind=%s dstFmt=%u %ux%u dstSub=%u dstXYZ=%u,%u,%u srcRes=%p srcImg=%p srcKind=%s srcFmt=%u %ux%u srcSub=%u srcBox=%u,%u,%u-%u,%u,%u frames=%p %p %p %p",
        tag,
        static_cast<unsigned long>(currentThreadId()),
        dstResource,
        dstImage,
        trackedDst ? getTrackedFinalPassImageLabel(dstDesc) : "untracked",
        static_cast<uint32_t>(dstDesc.format),
        dstDesc.width,
        dstDesc.height,
        dstSubresource,
        dstX,
        dstY,
        dstZ,
        srcResource,
        srcImage,
        trackedSrc ? getTrackedFinalPassImageLabel(srcDesc) : "untracked",
        static_cast<uint32_t>(srcDesc.format),
        srcDesc.width,
        srcDesc.height,
        srcSubresource,
        srcBox ? srcBox->left : 0u,
        srcBox ? srcBox->top : 0u,
        srcBox ? srcBox->front : 0u,
        srcBox ? srcBox->right : 0u,
        srcBox ? srcBox->bottom : 0u,
        srcBox ? srcBox->back : 0u,
        frameCount > 0 ? frames[0] : nullptr,
        frameCount > 1 ? frames[1] : nullptr,
        frameCount > 2 ? frames[2] : nullptr,
        frameCount > 3 ? frames[3] : nullptr);
    }

    void logTrackedFinalPassConstantBuffer(
        const char*      op,
        UINT             indexCount,
        UINT             instanceCount,
        UINT             slot,
        ID3D11Buffer*    buffer,
        IBackendBuffer*  backendBuffer) const {
      if (!buffer)
        return;

      const auto snapshot = snapshotFinalPassConstantBuffer(buffer);
      logMessage(LogLevel::Info,
        "finalPass-d3d11-cb: op=%s idx=%u inst=%u slot=%u buf=%p backend=%p size=%llu shadow=%u hash=0x%016llX zero=%llu ff=%llu dwords=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X floats=%.3f,%.3f,%.3f,%.3f",
        op,
        indexCount,
        instanceCount,
        slot,
        buffer,
        backendBuffer,
        static_cast<unsigned long long>(snapshot.hasShadow ? snapshot.size : 0ull),
        snapshot.hasShadow ? 1u : 0u,
        static_cast<unsigned long long>(snapshot.hasShadow ? snapshot.hash : 0ull),
        static_cast<unsigned long long>(snapshot.hasShadow ? snapshot.zeroCount : 0ull),
        static_cast<unsigned long long>(snapshot.hasShadow ? snapshot.ffCount : 0ull),
        snapshot.dwords[0],
        snapshot.dwords[1],
        snapshot.dwords[2],
        snapshot.dwords[3],
        snapshot.dwords[4],
        snapshot.dwords[5],
        snapshot.dwords[6],
        snapshot.dwords[7],
        snapshot.floats[0],
        snapshot.floats[1],
        snapshot.floats[2],
        snapshot.floats[3]);
    }

    void logTrackedFinalPassPixelShader(ID3D11DeviceChild* shader) const {
      if (!shader)
        return;

      auto* pixelShader = reinterpret_cast<D3D11PixelShader*>(shader);
      uint64_t hash = pixelShader->GetBytecodeHash();
      static std::unordered_map<uint64_t, bool> s_loggedHashes;
      if (hash) {
        if (!s_loggedHashes.emplace(hash, true).second)
          return;
      }

      logMessage(
        LogLevel::Info,
        "finalPass-d3d11-ps: ps=%p hash=0x%016llX bindings=%s",
        shader,
        static_cast<unsigned long long>(hash),
        pixelShader->GetBindingSummary().c_str());
    }

    void logTrackedFinalPassVertexShader(ID3D11DeviceChild* shader) const {
      if (!shader)
        return;

      auto* vertexShader = reinterpret_cast<D3D11VertexShader*>(shader);
      uint64_t hash = vertexShader->GetBytecodeHash();
      static std::unordered_map<uint64_t, bool> s_loggedHashes;
      if (hash) {
        if (!s_loggedHashes.emplace(hash, true).second)
          return;
      }

      logMessage(
        LogLevel::Info,
        "finalPass-d3d11-vs: vs=%p hash=0x%016llX bindings=%s inputs=%s",
        shader,
        static_cast<unsigned long long>(hash),
        vertexShader->GetBindingSummary().c_str(),
        vertexShader->GetInputSummary().c_str());
    }

    void logTrackedFinalPassInputAssemblerState() const {
      auto* indexBuffer = m_state.ia.indexBuffer ? static_cast<D3D11Buffer*>(m_state.ia.indexBuffer) : nullptr;
      auto* vertexBuffer0 = m_state.ia.vertexBuffers[0] ? static_cast<D3D11Buffer*>(m_state.ia.vertexBuffers[0]) : nullptr;
      const UINT indexBufferBytes = indexBuffer ? indexBuffer->GetDescRef().ByteWidth : 0u;
      const UINT vertexBuffer0Bytes = vertexBuffer0 ? vertexBuffer0->GetDescRef().ByteWidth : 0u;

      logMessage(
        LogLevel::Info,
        "finalPass-d3d11-ia: il=%p topo=%u ib=%p/%u/sh%u fmt=%u off=%u vb0=%p/%u/sh%u/%u/%u vb1=%p/%u/%u vb2=%p/%u/%u vb3=%p/%u/%u",
        m_state.ia.inputLayout,
        static_cast<uint32_t>(m_state.ia.topology),
        m_state.ia.indexBuffer,
        indexBufferBytes,
        indexBuffer && indexBuffer->HasShadowData() ? 1u : 0u,
        static_cast<uint32_t>(m_state.ia.indexFormat),
        m_state.ia.indexOffset,
        m_state.ia.vertexBuffers[0],
        vertexBuffer0Bytes,
        vertexBuffer0 && vertexBuffer0->HasShadowData() ? 1u : 0u,
        m_state.ia.vertexStrides[0],
        m_state.ia.vertexOffsets[0],
        m_state.ia.vertexBuffers[1],
        m_state.ia.vertexStrides[1],
        m_state.ia.vertexOffsets[1],
        m_state.ia.vertexBuffers[2],
        m_state.ia.vertexStrides[2],
        m_state.ia.vertexOffsets[2],
        m_state.ia.vertexBuffers[3],
        m_state.ia.vertexStrides[3],
        m_state.ia.vertexOffsets[3]);

      if (indexBuffer) {
        const auto& desc = indexBuffer->GetDescRef();
        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-ib-desc: buf=%p size=%u tracked=%llu bind=0x%x usage=%u cpu=0x%x misc=0x%x stride=%u",
          indexBuffer,
          desc.ByteWidth,
          static_cast<unsigned long long>(indexBuffer->GetShadowSize()),
          desc.BindFlags,
          static_cast<uint32_t>(desc.Usage),
          desc.CPUAccessFlags,
          desc.MiscFlags,
          desc.StructureByteStride);
      }

      if (vertexBuffer0) {
        const auto& desc = vertexBuffer0->GetDescRef();
        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-vb0-desc: buf=%p size=%u tracked=%llu bind=0x%x usage=%u cpu=0x%x misc=0x%x stride=%u sameAsIb=%u",
          vertexBuffer0,
          desc.ByteWidth,
          static_cast<unsigned long long>(vertexBuffer0->GetShadowSize()),
          desc.BindFlags,
          static_cast<uint32_t>(desc.Usage),
          desc.CPUAccessFlags,
          desc.MiscFlags,
          desc.StructureByteStride,
          vertexBuffer0 == indexBuffer ? 1u : 0u);
      }

      auto* inputLayout = m_state.ia.inputLayout ? static_cast<D3D11InputLayout*>(m_state.ia.inputLayout) : nullptr;
      if (!inputLayout)
        return;

      static std::unordered_map<const void*, bool> s_loggedLayouts;
      if (!s_loggedLayouts.emplace(inputLayout, true).second)
        return;

      const auto& elements = inputLayout->GetElements();
      for (size_t i = 0; i < elements.size() && i < 8u; i++) {
        const auto& element = elements[i];
        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-ia-elem[%u]: semantic=%s%u slot=%u fmt=%u offset=%u class=%u step=%u",
          static_cast<unsigned>(i),
          element.SemanticName ? element.SemanticName : "?",
          element.SemanticIndex,
          element.InputSlot,
          static_cast<uint32_t>(element.Format),
          element.AlignedByteOffset,
          static_cast<uint32_t>(element.InputSlotClass),
          element.InstanceDataStepRate);
      }
    }

    void logTrackedFinalPassIndexBuffer(UINT indexCount) const {
      auto* indexBuffer = m_state.ia.indexBuffer ? static_cast<D3D11Buffer*>(m_state.ia.indexBuffer) : nullptr;
      if (!indexBuffer || !indexBuffer->HasShadowData())
        return;

      const auto& desc = indexBuffer->GetDescRef();
      if (!(desc.BindFlags & D3D11_BIND_INDEX_BUFFER))
        return;

      const uint8_t* data = indexBuffer->GetShadowData();
      uint64_t size = indexBuffer->GetShadowSize();
      uint64_t offset = m_state.ia.indexOffset;
      if (!data || offset >= size)
        return;

      if (m_state.ia.indexFormat == DXGI_FORMAT_R16_UINT) {
        uint16_t values[12] = {};
        uint32_t count = (std::min)(indexCount, 12u);
        uint64_t available = (size - offset) / sizeof(uint16_t);
        if (count > available)
          count = static_cast<uint32_t>(available);
        if (!count)
          return;

        std::memcpy(values, data + offset, static_cast<size_t>(count) * sizeof(uint16_t));
        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-ib: buf=%p size=%u fmt=%u off=%u count=%u values=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
          indexBuffer,
          desc.ByteWidth,
          static_cast<uint32_t>(m_state.ia.indexFormat),
          m_state.ia.indexOffset,
          count,
          values[0],
          values[1],
          values[2],
          values[3],
          values[4],
          values[5],
          values[6],
          values[7],
          values[8],
          values[9],
          values[10],
          values[11]);
      } else if (m_state.ia.indexFormat == DXGI_FORMAT_R32_UINT) {
        uint32_t values[12] = {};
        uint32_t count = (std::min)(indexCount, 12u);
        uint64_t available = (size - offset) / sizeof(uint32_t);
        if (count > available)
          count = static_cast<uint32_t>(available);
        if (!count)
          return;

        std::memcpy(values, data + offset, static_cast<size_t>(count) * sizeof(uint32_t));
        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-ib: buf=%p size=%u fmt=%u off=%u count=%u values=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
          indexBuffer,
          desc.ByteWidth,
          static_cast<uint32_t>(m_state.ia.indexFormat),
          m_state.ia.indexOffset,
          count,
          values[0],
          values[1],
          values[2],
          values[3],
          values[4],
          values[5],
          values[6],
          values[7],
          values[8],
          values[9],
          values[10],
          values[11]);
      }
    }

    void logTrackedFinalPassVertexBuffer(UINT slot, UINT instanceCount) const {
      if (slot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT_MAX)
        return;

      auto* vertexBuffer = m_state.ia.vertexBuffers[slot] ? static_cast<D3D11Buffer*>(m_state.ia.vertexBuffers[slot]) : nullptr;
      if (!vertexBuffer || !vertexBuffer->HasShadowData())
        return;

      const auto& desc = vertexBuffer->GetDescRef();
      if (!(desc.BindFlags & D3D11_BIND_VERTEX_BUFFER))
        return;

      const uint8_t* data = vertexBuffer->GetShadowData();
      uint64_t size = vertexBuffer->GetShadowSize();
      uint32_t stride = m_state.ia.vertexStrides[slot];
      uint32_t baseOffset = m_state.ia.vertexOffsets[slot];
      if (!data || !stride || baseOffset >= size)
        return;

      uint32_t recordCount = instanceCount > 1u ? (std::min)(instanceCount, 3u) : 1u;
      for (UINT record = 0; record < recordCount; record++) {
        uint64_t recordOffset = static_cast<uint64_t>(baseOffset) + static_cast<uint64_t>(record) * stride;
        if (recordOffset >= size)
          break;

        uint32_t dwords[12] = {};
        float floats[8] = {};
        uint64_t remaining = size - recordOffset;
        uint32_t dwordBytes = static_cast<uint32_t>((std::min)(remaining, uint64_t(sizeof(dwords))) & ~uint64_t(3));
        if (!dwordBytes)
          continue;

        std::memcpy(dwords, data + recordOffset, dwordBytes);
        uint32_t floatBytes = (std::min)(dwordBytes, static_cast<uint32_t>(sizeof(floats)));
        std::memcpy(floats, data + recordOffset, floatBytes);

        logMessage(
          LogLevel::Info,
          "finalPass-d3d11-vb: slot=%u buf=%p size=%u stride=%u baseOff=%u rec=%u recOff=%llu dwords=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X floats=%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f",
          slot,
          vertexBuffer,
          desc.ByteWidth,
          stride,
          baseOffset,
          record,
          static_cast<unsigned long long>(recordOffset),
          dwords[0],
          dwords[1],
          dwords[2],
          dwords[3],
          dwords[4],
          dwords[5],
          dwords[6],
          dwords[7],
          dwords[8],
          dwords[9],
          dwords[10],
          dwords[11],
          floats[0],
          floats[1],
          floats[2],
          floats[3],
          floats[4],
          floats[5],
          floats[6],
          floats[7]);
      }
    }

    void logTrackedFinalPassState(
        const char* op,
        UINT        indexCount,
        UINT        instanceCount,
        UINT        startIndexLocation,
        INT         baseVertexLocation,
        UINT        startInstanceLocation) const {
      if (!d3d11FinalPassTraceEnabled())
        return;

      if (indexCount != 6u || (instanceCount != 1u && instanceCount != 3u))
        return;

      UINT activeRenderTargetCount = getActiveRenderTargetCount();
      if (activeRenderTargetCount != 1u || m_state.om.depthStencilView)
        return;

      const BlendState* blendState = nullptr;
      if (m_state.om.blendState)
        blendState = &static_cast<D3D11BlendState*>(m_state.om.blendState)->GetBackendState();

      auto* rtv = m_state.om.renderTargets[0];
      IBackendImageView* backendRtv = rtv ? getBackendRTV(rtv) : nullptr;
      IBackendImage* rtImage = backendRtv ? backendRtv->getImage() : nullptr;
      const auto& rtDesc = rtImage ? rtImage->getDesc() : ImageDesc{};
      const D3D11_VIEWPORT viewport = m_state.rs.numViewports ? m_state.rs.viewports[0] : D3D11_VIEWPORT{};
      const D3D11_RECT scissorRect = m_state.rs.numScissorRects ? m_state.rs.scissorRects[0] : D3D11_RECT{};

      ID3D11Buffer* psCb[4] = {};
      IBackendBuffer* psBackendCb[4] = {};
      uint64_t psCbSize[4] = {};
      uint32_t psCbMask = 0u;
      for (UINT slot = 0; slot < 4u; slot++) {
        psCb[slot] = m_state.ps.constantBuffers[slot];
        psBackendCb[slot] = psCb[slot] ? getBackendBuffer(psCb[slot]) : nullptr;
        psCbSize[slot] = psBackendCb[slot] ? psBackendCb[slot]->getDesc().size : 0ull;
        if (psCb[slot])
          psCbMask |= (1u << slot);
      }

      void* frames[4] = {};
      USHORT frameCount = CaptureStackBackTrace(2, 4, frames, nullptr);
      logMessage(LogLevel::Info,
        "finalPass-d3d11: op=%s tid=%lu idx=%u inst=%u start=%u base=%d firstInst=%u ps=%p rtv=%p rtImg=%p rtFmt=%u rtSize=%ux%u blendObj=%p alphaCov=%u indep=%u blend0=%u src0=%u dst0=%u op0=%u srcA0=%u dstA0=%u opA0=%u writeMask0=0x%x sampleMask=0x%x blendFactor=%.3f,%.3f,%.3f,%.3f vpCount=%u vp0=%.1f,%.1f %.1fx%.1f z=%.3f..%.3f scCount=%u sc0=%ld,%ld-%ld,%ld psS0=%p psS1=%p psCBMask=0x%x psCB0=%p/%p/%llu psCB1=%p/%p/%llu psCB2=%p/%p/%llu psCB3=%p/%p/%llu frames=%p %p %p %p",
        op,
        static_cast<unsigned long>(currentThreadId()),
        indexCount,
        instanceCount,
        startIndexLocation,
        baseVertexLocation,
        startInstanceLocation,
        m_state.ps.shader,
        rtv,
        rtImage,
        static_cast<uint32_t>(rtDesc.format),
        rtDesc.width,
        rtDesc.height,
        m_state.om.blendState,
        blendState ? (blendState->alphaToCoverageEnable ? 1u : 0u) : 0u,
        blendState ? (blendState->independentBlendEnable ? 1u : 0u) : 0u,
        blendState ? (blendState->renderTargets[0].blendEnable ? 1u : 0u) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].srcBlend) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].dstBlend) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].blendOp) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].srcBlendAlpha) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].dstBlendAlpha) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].blendOpAlpha) : 0u,
        blendState ? static_cast<uint32_t>(blendState->renderTargets[0].writeMask) : 0u,
        m_state.om.sampleMask,
        m_state.om.blendFactor[0],
        m_state.om.blendFactor[1],
        m_state.om.blendFactor[2],
        m_state.om.blendFactor[3],
        m_state.rs.numViewports,
        viewport.TopLeftX,
        viewport.TopLeftY,
        viewport.Width,
        viewport.Height,
        viewport.MinDepth,
        viewport.MaxDepth,
        m_state.rs.numScissorRects,
        static_cast<long>(scissorRect.left),
        static_cast<long>(scissorRect.top),
        static_cast<long>(scissorRect.right),
        static_cast<long>(scissorRect.bottom),
        m_state.ps.samplers[0],
        m_state.ps.samplers[1],
        psCbMask,
        psCb[0],
        psBackendCb[0],
        static_cast<unsigned long long>(psCbSize[0]),
        psCb[1],
        psBackendCb[1],
        static_cast<unsigned long long>(psCbSize[1]),
        psCb[2],
        psBackendCb[2],
        static_cast<unsigned long long>(psCbSize[2]),
        psCb[3],
        psBackendCb[3],
        static_cast<unsigned long long>(psCbSize[3]),
        frameCount > 0 ? frames[0] : nullptr,
        frameCount > 1 ? frames[1] : nullptr,
        frameCount > 2 ? frames[2] : nullptr,
        frameCount > 3 ? frames[3] : nullptr);

      logTrackedFinalPassPixelShader(m_state.ps.shader);
      logTrackedFinalPassVertexShader(m_state.vs.shader);
      logTrackedFinalPassInputAssemblerState();
      logTrackedFinalPassVertexBuffer(0u, instanceCount);
      logTrackedFinalPassIndexBuffer(indexCount);

      for (UINT slot = 0; slot < 4u; slot++)
        logTrackedFinalPassConstantBuffer(op, indexCount, instanceCount, slot, psCb[slot], psBackendCb[slot]);
    }

    void setOutputMergerRenderTargets(
        UINT                          numViews,
        ID3D11RenderTargetView* const* renderTargetViews,
        ID3D11DepthStencilView*       depthStencilView,
        UINT                          maxRenderTargetCount) {
      const UINT clampedNumViews = (std::min)(numViews, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX));
      const UINT clampedMaxRenderTargetCount = (std::min)(maxRenderTargetCount, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX));
      const UINT storedRenderTargetCount = (std::min)(clampedNumViews, clampedMaxRenderTargetCount);

      ID3D11RenderTargetView* desiredRenderTargets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX] = {};
      for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX; slot++) {
        if (slot < storedRenderTargetCount && renderTargetViews)
          desiredRenderTargets[slot] = renderTargetViews[slot];
      }

      UINT desiredActiveRenderTargetCount = storedRenderTargetCount;
      while (desiredActiveRenderTargetCount && !desiredRenderTargets[desiredActiveRenderTargetCount - 1])
        desiredActiveRenderTargetCount--;

      bool hasOverlappingPixelUav = false;
      const UINT overlappingUavCount = (std::min)(desiredActiveRenderTargetCount, UINT(D3D11_1_UAV_SLOT_COUNT_MAX));
      for (UINT slot = 0; slot < overlappingUavCount; slot++) {
        if (m_state.om.uavs[slot]) {
          hasOverlappingPixelUav = true;
          break;
        }
      }

      bool stateUnchanged = !hasOverlappingPixelUav
        && m_state.om.depthStencilView == depthStencilView
        && m_state.om.numRenderTargets == desiredActiveRenderTargetCount;
      if (stateUnchanged) {
        for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX; slot++) {
          if (m_state.om.renderTargets[slot] != desiredRenderTargets[slot]) {
            stateUnchanged = false;
            break;
          }
        }
      }

      if (stateUnchanged)
        return;

      static int setOmRtLogCount = 0;
      if (setOmRtLogCount < 48) {
        logMessage(LogLevel::Info,
          "setOMRT: tid=%lu numViews=%u stored=%u max=%u dsv=%p rtv0=%p",
          static_cast<unsigned long>(currentThreadId()),
          numViews,
          storedRenderTargetCount,
          clampedMaxRenderTargetCount,
          depthStencilView,
          renderTargetViews ? renderTargetViews[0] : nullptr);
        setOmRtLogCount++;
      }

      for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX; slot++)
        replaceContextReference(m_state.om.renderTargets[slot], desiredRenderTargets[slot]);

      replaceContextReference(m_state.om.depthStencilView, depthStencilView);
      m_state.om.numRenderTargets = desiredActiveRenderTargetCount;
      invalidateWriteBindings();

      clearPixelUnorderedAccessViewsBefore(getActiveRenderTargetCount());
      unbindOutputMergerHazards();
      rebindOutputMergerState();
    }

    void clearPixelUnorderedAccessView(UINT slot) {
      if (slot >= D3D11_1_UAV_SLOT_COUNT_MAX)
        return;

      if (!m_state.om.uavs[slot])
        return;

      clearContextReference(m_state.om.uavs[slot]);
      invalidateWriteBindings();
      bindUnorderedAccessView(ShaderStage::Pixel, slot, nullptr);
      while (m_state.om.uavSlotEnd && !m_state.om.uavs[m_state.om.uavSlotEnd - 1])
        m_state.om.uavSlotEnd--;
    }

    void clearPixelUnorderedAccessViewsBefore(UINT slotCount) {
      const UINT clearCount = (std::min)(slotCount, UINT(D3D11_1_UAV_SLOT_COUNT_MAX));
      for (UINT slot = 0; slot < clearCount; slot++)
        clearPixelUnorderedAccessView(slot);
    }

    void truncateOutputMergerRenderTargets(UINT maxRenderTargetCount) {
      const UINT clampedCount = (std::min)(maxRenderTargetCount, UINT(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX));
      bool stateChanged = m_state.om.numRenderTargets > clampedCount;

      for (UINT slot = clampedCount; slot < m_state.om.numRenderTargets; slot++) {
        if (m_state.om.renderTargets[slot]) {
          clearContextReference(m_state.om.renderTargets[slot]);
          stateChanged = true;
        }
      }

      m_state.om.numRenderTargets = clampedCount;
      while (m_state.om.numRenderTargets && !m_state.om.renderTargets[m_state.om.numRenderTargets - 1])
        m_state.om.numRenderTargets--;

      if (stateChanged) {
        invalidateWriteBindings();
        rebindOutputMergerState();
      }
    }

    // Hazard tracking runs on every bind, so it reads a view's resource
    // without the AddRef/Release pair of the public GetResource.
    template<typename View>
    static ID3D11Resource* viewResource(View* view) {
      return view
        ? static_cast<typename D3D11ImplOf<View>::Type*>(view)->GetResourceRaw()
        : nullptr;
    }

    static UINT boundUavSlotEnd(ComputeStageState& state) {
      while (state.uavSlotEnd && !state.uavs[state.uavSlotEnd - 1])
        state.uavSlotEnd--;
      return state.uavSlotEnd;
    }

    template<typename View>
    static bool viewReferencesResource(
        View*           candidateView,
        ID3D11Resource* resource) {
      return resource && viewResource(candidateView) == resource;
    }

    static bool imageViewRangesOverlap(
        const ImageViewDesc& a,
        const ImageViewDesc& b) {
      const uint64_t aMipEnd = uint64_t(a.baseMipLevel) + a.mipLevelCount;
      const uint64_t bMipEnd = uint64_t(b.baseMipLevel) + b.mipLevelCount;
      if (a.baseMipLevel >= bMipEnd || b.baseMipLevel >= aMipEnd)
        return false;

      const uint64_t aLayerEnd = uint64_t(a.baseArrayLayer) + a.arrayLayerCount;
      const uint64_t bLayerEnd = uint64_t(b.baseArrayLayer) + b.arrayLayerCount;
      return a.baseArrayLayer < bLayerEnd && b.baseArrayLayer < aLayerEnd;
    }

    static bool shaderResourceViewOverlapsUav(
        ID3D11ShaderResourceView* srv,
        ID3D11UnorderedAccessView* uav) {
      if (!srv || !uav)
        return false;

      ID3D11Resource* srvResource = viewResource(srv);
      if (!srvResource || srvResource != viewResource(uav))
        return false;

      auto* srvImage = getBackendImageSRV(srv);
      auto* uavImage = getBackendImageUAV(uav);
      if (srvImage && uavImage)
        return imageViewRangesOverlap(srvImage->getDesc(), uavImage->getDesc());

      // Buffer views are conservatively treated as overlapping until their
      // element ranges can be normalized to bytes here.
      return true;
    }

    OutputMergerPipelineState outputMergerPipelineState(UINT activeRenderTargetCount) const {
      OutputMergerPipelineState state;
      std::memset(&state, 0, sizeof(state));
      state.renderTargetCount = activeRenderTargetCount;
      state.forcedMsaa = m_omForcedMsaa ? 1u : 0u;
      for (UINT i = 0; i < activeRenderTargetCount; i++) {
        if (auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i])) {
          state.rtvFormats[i] = view->GetPipelineFormat();
          if (!state.sampleCount) {
            state.sampleCount = m_omForcedMsaa ? view->GetShadowSampleCount() : view->GetSampleCount();
            state.sampleQuality = m_omForcedMsaa ? 0u : view->GetSampleQuality();
          }
        }
      }
      if (auto* view = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView)) {
        state.hasDepthStencilView = 1;
        state.dsvFormat = view->GetPipelineFormat();
        const uint32_t viewSamples = m_omForcedMsaa ? view->GetShadowSampleCount() : view->GetSampleCount();
        if (state.sampleCount <= 1 && viewSamples) {
          state.sampleCount = viewSamples;
          state.sampleQuality = m_omForcedMsaa ? 0u : view->GetSampleQuality();
        }
      }
      return state;
    }

    // Binds the output merger state; the graphics pipeline is looked up
    // again only when what it takes from it changed.
    void rebindOutputMergerState() {
      const UINT activeRenderTargetCount = getActiveRenderTargetCount();
      const bool forcedMsaa = !m_isDeferred && m_device->HasForcedMsaa() && wantsForcedMsaa();
      m_msaaScopeDirty = false;
      m_omForcedMsaa = forcedMsaa;
      // Compared here, once per change of the output merger, rather than
      // recorded with each pipeline: pipelines change far more often.
      const OutputMergerPipelineState pipelineState = outputMergerPipelineState(activeRenderTargetCount);
      if (!m_omPipelineStateValid || std::memcmp(&pipelineState, &m_omPipelineState, sizeof(pipelineState)) != 0) {
        m_omPipelineState = pipelineState;
        m_omPipelineStateValid = true;
        markPipelineDirty();
      }
      IBackendImageView* backendRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX] = {};
      for (UINT rtvSlot = 0; rtvSlot < activeRenderTargetCount; rtvSlot++)
        backendRTVs[rtvSlot] = boundRtv(m_state.om.renderTargets[rtvSlot]);

      IBackendImageView* backendDSV = boundDsv(m_state.om.depthStencilView);

      static int rebindOmLogCount = 0;
      if (d3d11InfoLoggingEnabled()
       && (rebindOmLogCount < 64 || (activeRenderTargetCount == 0 && m_state.om.depthStencilView && rebindOmLogCount < 512))) {
        logMessage(LogLevel::Info,
          "rebindOM: tid=%lu activeRT=%u dsv=%p backendDsv=%p rtv0=%p uav0=%p uav1=%p",
          static_cast<unsigned long>(currentThreadId()),
          activeRenderTargetCount,
          m_state.om.depthStencilView,
          backendDSV,
          activeRenderTargetCount ? m_state.om.renderTargets[0] : nullptr,
          m_state.om.uavs[0],
          m_state.om.uavs[1]);
        rebindOmLogCount++;
      }

      m_backendCtx->bindRenderTargets(activeRenderTargetCount, backendRTVs, backendDSV);
    }

    bool rasterizerScissorEnabled() const {
      return m_state.rs.state
        && static_cast<D3D11RasterizerState*>(m_state.rs.state)
          ->GetBackendState().scissorEnable;
    }

    // Sends scissor rects unless the backend has these already: rasterizer
    // state changes (and viewport changes without scissoring) send them
    // again, mostly unchanged.
    void sendScissorRects(UINT count, const Rect* rects) {
      if (m_sentScissorsValid && m_sentScissorCount == count
       && std::memcmp(m_sentScissors, rects, sizeof(Rect) * count) == 0)
        return;
      std::memcpy(m_sentScissors, rects, sizeof(Rect) * count);
      m_sentScissorCount = count;
      m_sentScissorsValid = true;
      m_backendCtx->setScissorRects(count, rects);
    }

    // Anything but sendScissorRects may have set the backend's scissor rects
    // since (a reset, a command list).
    void invalidateSentScissors() {
      m_sentScissorsValid = false;
    }

    void applyRasterizerScissorState() {
      // (The scene scaled inside its targets: the scissors with it.)
      const auto edge = [this](float place, int axis) {
        return m_injectViewportScaled ? d3d12::dxbc::scaledEdge(place, m_sceneTarget[axis], m_injectScale) : place;
      };
      if (rasterizerScissorEnabled() && m_state.rs.numScissorRects) {
        Rect backendRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
        for (UINT i = 0; i < m_state.rs.numScissorRects; i++) {
          const D3D11_RECT& rect = m_state.rs.scissorRects[i];
          backendRects[i] = { int32_t(rect.left), int32_t(rect.top), int32_t(rect.right), int32_t(rect.bottom) };
          if (m_injectViewportScaled) {
            backendRects[i] = { int32_t(edge(float(rect.left), 0)), int32_t(edge(float(rect.top), 1)),
                                int32_t(edge(float(rect.right), 0)), int32_t(edge(float(rect.bottom), 1)) };
          }
        }
        sendScissorRects(m_state.rs.numScissorRects, backendRects);
      } else if (rasterizerScissorEnabled()) {
        // Scissoring without rects: nothing is drawn (native runtime).
        Rect empty[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
        sendScissorRects((std::max)(1u, m_state.rs.numViewports), empty);
      } else if (m_state.rs.numViewports) {
        Rect backendRects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX] = {};
        for (UINT i = 0; i < m_state.rs.numViewports; i++) {
          const auto& viewport = m_state.rs.viewports[i];
          backendRects[i].left = static_cast<int32_t>(edge(viewport.TopLeftX, 0));
          backendRects[i].top = static_cast<int32_t>(edge(viewport.TopLeftY, 1));
          backendRects[i].right = static_cast<int32_t>(std::ceil(edge(viewport.TopLeftX + viewport.Width, 0)));
          backendRects[i].bottom = static_cast<int32_t>(std::ceil(edge(viewport.TopLeftY + viewport.Height, 1)));
        }
        sendScissorRects(m_state.rs.numViewports, backendRects);
      }
    }

    // Records the whole context state into the backend again, after a
    // command list replaced it.
    void reapplyBackendState() {
      m_backendCtx->clearState();
      invalidateWriteBindings();
      invalidateSentScissors();

      for (uint32_t bits = m_state.ia.vertexBufferMask; bits; bits &= bits - 1) {
        const UINT slot = lowestSetBit(bits);
        m_backendCtx->bindVertexBuffer(slot, getBackendBuffer(m_state.ia.vertexBuffers[slot]),
          m_state.ia.vertexOffsets[slot], m_state.ia.vertexStrides[slot]);
      }
      if (m_state.ia.indexBuffer) {
        m_backendCtx->bindIndexBuffer(getBackendBuffer(m_state.ia.indexBuffer), m_state.ia.indexOffset,
          m_state.ia.indexFormat == DXGI_FORMAT_R32_UINT ? IndexType::UInt32 : IndexType::UInt16);
      }
      m_backendCtx->setPrimitiveTopology(convertTopology(m_state.ia.topology));

      auto reapplyStage = [&](ShaderStage stage, ShaderStageState& state) {
        for (UINT slot = 0; slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX; slot++) {
          if (!state.constantBuffers[slot])
            continue;
          IBackendBuffer* buffer = getBackendBuffer(state.constantBuffers[slot]);
          if (state.constantBufferFirst[slot] || state.constantBufferCount[slot])
            m_backendCtx->bindConstantBufferRange(stage, slot, buffer,
              state.constantBufferFirst[slot], state.constantBufferCount[slot]);
          else
            m_backendCtx->bindConstantBuffer(stage, slot, buffer);
        }
        for (UINT slot = 0; slot < state.srvSlotEnd && slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX; slot++) {
          ID3D11ShaderResourceView* view = state.srvs[slot];
          if (!view)
            continue;
          // A command list recorded next reads the view again.
          if (m_isDeferred && m_device->HasForcedMsaa())
            readForcedMsaa(static_cast<D3D11ShaderResourceView*>(view)->GetResourceRaw());
          if (IBackendImageView* imageView = getBackendImageSRV(view))
            m_backendCtx->bindShaderResource(stage, slot, imageView);
          else
            m_backendCtx->bindShaderResource(stage, slot, bufferSrvForBind(view));
        }
        for (UINT slot = 0; slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX; slot++) {
          if (state.samplers[slot])
            m_backendCtx->bindSampler(stage, slot, stageSampler(stage, state.samplers[slot]));
        }
      };
      reapplyStage(ShaderStage::Vertex, m_state.vs);
      reapplyStage(ShaderStage::Hull, m_state.hs);
      reapplyStage(ShaderStage::Domain, m_state.ds);
      reapplyStage(ShaderStage::Geometry, m_state.gs);
      reapplyStage(ShaderStage::Pixel, m_state.ps);
      reapplyStage(ShaderStage::Compute, m_state.cs);

      auto reapplyUav = [&](ShaderStage stage, UINT slot, ID3D11UnorderedAccessView* view) {
        if (!view)
          return;
        if (IBackendImageView* imageView = getBackendImageUAV(view))
          m_backendCtx->bindUnorderedAccess(stage, slot, imageView);
        else
          m_backendCtx->bindUnorderedAccess(stage, slot, getBackendBufferUAV(view));
      };
      for (UINT slot = 0; slot < m_state.cs.uavSlotEnd && slot < D3D11_1_UAV_SLOT_COUNT_MAX; slot++)
        reapplyUav(ShaderStage::Compute, slot, m_state.cs.uavs[slot]);
      for (UINT slot = 0; slot < D3D11_1_UAV_SLOT_COUNT_MAX; slot++)
        reapplyUav(ShaderStage::Pixel, slot, m_state.om.uavs[slot]);

      rebindOutputMergerState();
      m_backendCtx->setBlendFactor(m_state.om.blendFactor);
      m_backendCtx->setStencilRef(m_state.om.stencilRef);

      if (m_state.rs.numViewports) {
        Viewport viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE_MAX];
        for (UINT i = 0; i < m_state.rs.numViewports; i++) {
          const auto& viewport = m_state.rs.viewports[i];
          viewports[i].x        = viewport.TopLeftX;
          viewports[i].y        = viewport.TopLeftY;
          viewports[i].width    = viewport.Width;
          viewports[i].height   = viewport.Height;
          viewports[i].minDepth = viewport.MinDepth;
          viewports[i].maxDepth = viewport.MaxDepth;
        }
        m_backendCtx->setViewports(m_state.rs.numViewports, viewports);
      } else {
        m_backendCtx->setViewports(0, nullptr);
      }
      m_injectViewportJittered = false;
      applyRasterizerScissorState();

      IBackendBuffer* soBuffers[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      uint32_t soOffsets[D3D11_SO_BUFFER_SLOT_COUNT_MAX] = {};
      UINT soCount = 0;
      for (UINT i = 0; i < D3D11_SO_BUFFER_SLOT_COUNT_MAX; i++) {
        if (!m_state.so.targets[i])
          continue;
        soBuffers[i] = getBackendBuffer(m_state.so.targets[i]);
        // Continue appending where the targets stopped.
        soOffsets[i] = UINT(-1);
        soCount = i + 1;
      }
      if (soCount)
        m_backendCtx->bindStreamOutputTargets(soCount, soBuffers, soOffsets);

      if (m_state.predicate) {
        m_backendCtx->setPredication(
          reinterpret_cast<D3D11Query*>(m_state.predicate)->GetBackendQuery(), m_state.predicateValue != FALSE);
      }

      // The backend no longer has our pipeline bound.
      invalidatePipelines();
    }

    // rebindGraphicsDrawState's part for the upscalers (out of line: draws
    // without one stay short).
    __declspec(noinline) void upscalerDrawState() {
      // The game's TAA pass replaced this frame: frame generation's picture
      // without the interface, as with DXUP's own TAA.
      if (m_gameTaaReplaced && m_overrides.frameGeneration && !m_injectHudlessTaken)
        watchHudless(static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[0]));
      if ((m_injectViewportJittered || m_injectViewportScaled) && !upscalerNow()) {
        // DXUP's in-game menu turned the upscaler off: no more jitter.
        setInjectJitter(false);
      }
      if (upscalerNow() && !m_isDeferred) {
        if (!injectTakenOver() && (m_injectTaa || (m_overrides.upscalerInject && !gameTaaSeen()) || injectWanted()))
          injectObserveDraw();
      } else if (injectRecording()) {
        recordInjectDraw();
      }
    }

    void rebindGraphicsDrawState() {
      // Without an upscaler (or its jitter left over) one test per draw.
      if (m_upscaler || m_injectViewportJittered || m_injectViewportScaled)
        upscalerDrawState();
      if (m_device->HasForcedMsaa()) {
        readForcedMsaaShaderResources(ShaderStage::Vertex, m_state.vs);
        readForcedMsaaShaderResources(ShaderStage::Hull, m_state.hs);
        readForcedMsaaShaderResources(ShaderStage::Domain, m_state.ds);
        readForcedMsaaShaderResources(ShaderStage::Geometry, m_state.gs);
        readForcedMsaaShaderResources(ShaderStage::Pixel, m_state.ps);
        prepareForcedMsaaDraw();
        // A pass that refilled a copy bound its own pipeline.
        if (m_forcedMsaaPassRan && m_graphicsPipeline && graphicsPipelineUnbound())
          bindGraphicsPipelineState(m_graphicsPipeline);
        m_forcedMsaaPassRan = false;
      }
      // Set* calls bind state eagerly, and the backend replays tracked dynamic
      // state after command-list resets. The device keeps every pipeline, so
      // draws hold no pipeline reference.
      // OM resources are still reasserted so Present/copy
      // transitions are returned to render-target state.

      // Perf: check atomic rebind flag first so steady-state draws skip the RT scan.
      if (m_outputMergerRebinds && m_backendCtx->outputMergerStateNeedsRebind()
       && (getActiveRenderTargetCount() || m_state.om.depthStencilView))
        rebindOutputMergerState();
    }

    void rebindRenamedConstantBuffer(ID3D11Buffer* buffer) {
      IBackendBuffer* backendBuffer = getBackendBuffer(buffer);
      if (!backendBuffer)
        return;

      auto rebindStage = [&](ShaderStage stage, const ShaderStageState& state) {
        for (UINT slot = 0; slot < state.cbSlotEnd; slot++) {
          if (state.constantBuffers[slot] != buffer)
            continue;

          const UINT first = state.constantBufferFirst[slot];
          const UINT count = state.constantBufferCount[slot];
          if (first != 0 || count != 0)
            m_backendCtx->bindConstantBufferRange(stage, slot, backendBuffer, first, count);
          else
            m_backendCtx->bindConstantBuffer(stage, slot, backendBuffer);
        }
      };

      rebindStage(ShaderStage::Vertex, m_state.vs);
      rebindStage(ShaderStage::Hull, m_state.hs);
      rebindStage(ShaderStage::Domain, m_state.ds);
      rebindStage(ShaderStage::Geometry, m_state.gs);
      rebindStage(ShaderStage::Pixel, m_state.ps);
      rebindStage(ShaderStage::Compute, m_state.cs);
    }

    void rebindRenamedInputAssemblerBuffer(ID3D11Buffer* buffer) {
      IBackendBuffer* backendBuffer = getBackendBuffer(buffer);
      if (!backendBuffer)
        return;

      // Only the occupied slots: a dynamic vertex buffer is renamed on every
      // WRITE_DISCARD.
      for (uint32_t bits = m_state.ia.vertexBufferMask; bits; bits &= bits - 1) {
        const UINT slot = lowestSetBit(bits);
        if (m_state.ia.vertexBuffers[slot] == buffer) {
          m_backendCtx->bindVertexBuffer(
            slot,
            backendBuffer,
            m_state.ia.vertexOffsets[slot],
            m_state.ia.vertexStrides[slot]);
        }
      }

      if (m_state.ia.indexBuffer == buffer) {
        IndexType indexType = m_state.ia.indexFormat == DXGI_FORMAT_R32_UINT
          ? IndexType::UInt32
          : IndexType::UInt16;
        m_backendCtx->bindIndexBuffer(backendBuffer, m_state.ia.indexOffset, indexType);
      }
    }

    void rebindComputeDispatchState() {
      // prepareComputePipeline() already bound the PSO when it changed, and
      // the device keeps every pipeline alive.
      if (m_device->HasForcedMsaa()) {
        readForcedMsaaShaderResources(ShaderStage::Compute, m_state.cs);
        for (auto* uav : m_state.cs.uavs) {
          if (uav)
            writeForcedMsaaImage(static_cast<D3D11UnorderedAccessView*>(uav)->GetResourceRaw());
        }
        if (m_forcedMsaaPassRan && m_computePipeline
         && (m_currentPipeline != m_computePipeline || !m_currentPipelineIsCompute))
          bindComputePipelineState(m_computePipeline);
        m_forcedMsaaPassRan = false;
      }
    }

    // ============================================================
    // Forced multisampling (dxup.conf d3d11.msaaForce)
    // ============================================================

  public:
    // The texture is about to be read outside the context's own commands
    // (Present): its image gets what was drawn into the multisampled copy.
    void ReadForcedMsaa(ID3D11Resource* resource) {
      DXUP_CONTEXT_MT_GUARD;
      readForcedMsaa(resource);
    }

  private:
    // The passes that refill and resolve copies bind pipelines of their own:
    // the context binds its own again before it draws or dispatches.
    void forcedMsaaPassRan() {
      m_currentPipeline = nullptr;
      m_currentPipelineIsCompute = false;
      m_forcedMsaaPassRan = true;
    }

    static D3D11Texture2D* forcedMsaaTexture(ID3D11Resource* resource) {
      if (!resource)
        return nullptr;
      D3D11_RESOURCE_DIMENSION dim;
      resource->GetType(&dim);
      if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        return nullptr;
      auto* texture = static_cast<D3D11Texture2D*>(resource);
      return texture->GetMsaaShadow() ? texture : nullptr;
    }

    // Deferred contexts draw into the textures themselves and leave the
    // order of copies and images to the command list's execution.
    void recordForcedMsaaUse(D3D11Texture2D* texture, MsaaUse use) {
      for (auto& recorded : m_recordedMsaaUses) {
        if (recorded.texture() == texture) {
          if (use != MsaaUse::Read)
            recorded.markWrite();
          return;
        }
      }
      m_recordedMsaaUses.emplace_back(texture, use);
    }

    static DXGI_FORMAT stencilReadFormat(DXGI_FORMAT format) {
      switch (format) {
        case DXGI_FORMAT_D24_UNORM_S8_UINT:    return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        default:                               return DXGI_FORMAT_UNKNOWN;
      }
    }

    // The image gets what was drawn into the copy; with stencil false a
    // depth-stencil image may keep an older stencil (readers of depth only).
    void resolveForcedMsaa(D3D11Texture2D* texture, bool stencil = true) {
      const ForcedMsaaFormats& formats = texture->GetMsaaFormats();
      if (texture->GetMsaaState() == D3D11Texture2D::MsaaState::ShadowNewer) {
        resolveForcedMsaaShadow(texture, formats);
        // The depth resolve leaves the image's stencil as it was: older,
        // unless the copy's stencil was not brought up to date either.
        if (formats.depth && stencilReadFormat(formats.typed) != DXGI_FORMAT_UNKNOWN
         && !texture->IsMsaaShadowStencilOld())
          texture->SetMsaaImageStencilOld(true);
      }
      if (stencil && texture->IsMsaaImageStencilOld()) {
        if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
          traceCall(formatTrace("forced MSAA resolve stencil %p", static_cast<void*>(static_cast<ID3D11Resource*>(texture))));
        m_backendCtx->copyStencil(texture->GetBackendImage(), texture->GetMsaaShadow(), formats.typed,
          stencilReadFormat(formats.typed));
        forcedMsaaPassRan();
        texture->SetMsaaImageStencilOld(false);
      }
    }

    // Draws with stencil into a depth-stencil copy refilled from the image:
    // the copy gets the image's stencil first.
    void refillForcedMsaaStencil(D3D11Texture2D* texture) {
      if (!texture->IsMsaaShadowStencilOld())
        return;
      const ForcedMsaaFormats& formats = texture->GetMsaaFormats();
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("forced MSAA upsample stencil %p", static_cast<void*>(static_cast<ID3D11Resource*>(texture))));
      m_backendCtx->copyStencil(texture->GetMsaaShadow(), texture->GetBackendImage(), formats.typed,
        stencilReadFormat(formats.typed));
      forcedMsaaPassRan();
      texture->SetMsaaShadowStencilOld(false);
    }

    void resolveForcedMsaaShadow(D3D11Texture2D* texture, const ForcedMsaaFormats& formats) {
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("forced MSAA resolve %p", static_cast<void*>(static_cast<ID3D11Resource*>(texture))));
      if (formats.depth) {
        m_backendCtx->resolveSampleZero(texture->GetBackendImage(), texture->GetMsaaShadow(), formats.typed, formats.depthRead);
        forcedMsaaPassRan();
      } else if (isMotionVectorFormat(formats.typed)) {
        // Velocity buffers: the average of a moving sample and a cleared one
        // is a vector nothing moved by (Kena's temporal anti-aliasing smeared
        // black over the edges of moving surfaces); one sample keeps a real one.
        m_backendCtx->resolveSampleZero(texture->GetBackendImage(), texture->GetMsaaShadow(), formats.typed, formats.typed);
        forcedMsaaPassRan();
      } else if (isFloatColorFormat(formats.typed)) {
        // A shader that is fine at the pixel center can yield NaN at
        // another sample's position (per-sample shading, centroid): one NaN
        // sample would make the averaged pixel NaN, which spreads through
        // temporal effects as black spots (Kena's water with SGSSAA).
        m_backendCtx->resolveFinite(texture->GetBackendImage(), texture->GetMsaaShadow(), formats.typed);
        forcedMsaaPassRan();
      } else
        m_backendCtx->resolveSubresource(texture->GetBackendImage(), 0, texture->GetMsaaShadow(), 0, formats.typed);
      texture->SetMsaaState(D3D11Texture2D::MsaaState::Synced);
    }

    void readForcedMsaa(ID3D11Resource* resource, bool stencil = true) {
      if (!m_device->HasForcedMsaa())
        return;
      D3D11Texture2D* texture = forcedMsaaTexture(resource);
      if (!texture)
        return;
      if (m_isDeferred)
        recordForcedMsaaUse(texture, MsaaUse::Read);
      else
        resolveForcedMsaa(texture, stencil);
    }

    // The images of textures with forced copies that the stage's shader
    // reads get what was drawn into the copies before it runs; views bound
    // to slots the shader does not declare cost nothing.
    void readForcedMsaaShaderResources(ShaderStage stage, ShaderStageState& state) {
      if (m_isDeferred || !(state.forcedMsaaSrvs[0] | state.forcedMsaaSrvs[1]) || !state.shader)
        return;
      const IBackendShader* shader = backendShaderOf(stage, state.shader);
      const uint64_t* declared = shader ? shader->getShaderResourceSlots() : nullptr;
      for (uint32_t word = 0; word < 2; word++) {
        uint64_t slots = state.forcedMsaaSrvs[word] & (declared ? declared[word] : ~0ull);
        for (uint32_t bit = 0; slots; bit++, slots >>= 1) {
          if (!(slots & 1))
            continue;
          auto* view = static_cast<D3D11ShaderResourceView*>(state.srvs[word * 64 + bit]);
          D3D11Texture2D* texture = view ? view->GetForcedMsaaTexture() : nullptr;
          if (texture)
            resolveForcedMsaa(texture, view->ReadsStencil());
          else
            state.forcedMsaaSrvs[word] &= ~(1ull << bit);
        }
      }
    }

    static const IBackendShader* backendShaderOf(ShaderStage stage, ID3D11DeviceChild* shader) {
      switch (stage) {
        case ShaderStage::Vertex:   return static_cast<D3D11VertexShader*>(shader)->GetBackendShader();
        case ShaderStage::Hull:     return static_cast<D3D11HullShader*>(shader)->GetBackendShader();
        case ShaderStage::Domain:   return static_cast<D3D11DomainShader*>(shader)->GetBackendShader();
        case ShaderStage::Geometry: return static_cast<D3D11GeometryShader*>(shader)->GetBackendShader();
        case ShaderStage::Pixel:    return static_cast<D3D11PixelShader*>(shader)->GetBackendShader();
        case ShaderStage::Compute:  return static_cast<D3D11ComputeShader*>(shader)->GetBackendShader();
        default:                    return nullptr;
      }
    }

    // The image is written by other means than the context's render target
    // views: it keeps what was drawn into the copy where it is not written,
    // unless all of it is replaced.
    void writeForcedMsaaImage(ID3D11Resource* resource, bool whole = false) {
      if (!m_device->HasForcedMsaa())
        return;
      D3D11Texture2D* texture = forcedMsaaTexture(resource);
      if (!texture)
        return;
      if (m_isDeferred) {
        recordForcedMsaaUse(texture, whole ? MsaaUse::Overwrite : MsaaUse::Write);
        return;
      }
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("forced MSAA image written %p whole=%d", static_cast<void*>(resource), whole ? 1 : 0));
      if (whole) {
        texture->ResetMsaaState(D3D11Texture2D::MsaaState::ImageNewer);
      } else {
        resolveForcedMsaa(texture);
        texture->SetMsaaState(D3D11Texture2D::MsaaState::ImageNewer);
      }
      m_msaaScopeDirty = true;
    }

    // Whether a whole-texture copy takes the source's copy along: the
    // destination was refilled after earlier copies and the two copies
    // match (decided before the source's image is brought up to date, which
    // then needs no stencil).
    bool forcedMsaaShadowCopyable(ID3D11Resource* dstResource, ID3D11Resource* srcResource) const {
      if (m_isDeferred || !m_device->HasForcedMsaa())
        return false;
      D3D11Texture2D* dst = forcedMsaaTexture(dstResource);
      D3D11Texture2D* src = forcedMsaaTexture(srcResource);
      if (!dst || !src || !dst->CopiesMsaaShadow() || src->GetMsaaState() == D3D11Texture2D::MsaaState::ImageNewer)
        return false;
      const ImageDesc& dstDesc = dst->GetMsaaShadow()->getDesc();
      const ImageDesc& srcDesc = src->GetMsaaShadow()->getDesc();
      return dstDesc.format == srcDesc.format && dstDesc.sampleCount == srcDesc.sampleCount
          && dstDesc.width == srcDesc.width && dstDesc.height == srcDesc.height;
    }

    // A whole texture was copied: the destination takes the source's copy
    // along, or notes that its image came from a copy.
    void copyForcedMsaaShadow(ID3D11Resource* dstResource, ID3D11Resource* srcResource, bool along) {
      if (m_isDeferred || !m_device->HasForcedMsaa())
        return;
      D3D11Texture2D* dst = forcedMsaaTexture(dstResource);
      if (!dst)
        return;
      if (!along) {
        dst->MarkMsaaImageCopied();
        return;
      }
      D3D11Texture2D* src = forcedMsaaTexture(srcResource);
      if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
        traceCall(formatTrace("forced MSAA copy %p -> %p", static_cast<void*>(srcResource), static_cast<void*>(dstResource)));
      m_backendCtx->copyImage(dst->GetMsaaShadow(), ImageSubresource{}, src->GetMsaaShadow(), ImageSubresource{});
      dst->CopyMsaaStateFrom(*src);
    }

    // A view of the copy is drawn into: unless all of it is written, it
    // first gets what was written into the image.
    void writeForcedMsaaShadow(D3D11Texture2D* texture, bool whole) {
      if (texture->GetMsaaState() == D3D11Texture2D::MsaaState::ImageNewer && !whole) {
        texture->MarkMsaaRefill();
        const ForcedMsaaFormats& formats = texture->GetMsaaFormats();
        if (m_device->diagTraceDraws.load(std::memory_order_relaxed))
          traceCall(formatTrace("forced MSAA upsample %p", static_cast<void*>(static_cast<ID3D11Resource*>(texture))));
        m_backendCtx->upsampleImage(texture->GetMsaaShadow(), texture->GetBackendImage(), formats.typed,
          formats.depth ? formats.depthRead : formats.typed);
        forcedMsaaPassRan();
        // The refill carries depth only.
        if (formats.depth && stencilReadFormat(formats.typed) != DXGI_FORMAT_UNKNOWN)
          texture->SetMsaaShadowStencilOld(true);
      }
      texture->SetMsaaState(D3D11Texture2D::MsaaState::ShadowNewer);
    }

    // Whether the next draw renders into the multisampled copies: every
    // bound render target and depth view has one (one sample count per
    // draw), and under the geometry scope (dxup.conf d3d11.msaaScope) a
    // depth view is bound, a target holds multisampled contents that the
    // draw adds to, or depth-tested geometry is drawn into a target at
    // other times. Targets that only post-processing and interface passes
    // draw into stay single-sampled, without copies going back and forth.
    bool depthStencilUsed() const {
      auto* state = static_cast<D3D11DepthStencilState*>(m_state.om.depthStencilState);
      return !state || state->UsesDepthStencil();
    }

    bool wantsForcedMsaa() const {
      const UINT count = getActiveRenderTargetCount();
      bool any = false;
      bool content = false;
      for (UINT i = 0; i < count; i++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]);
        if (!view)
          continue;
        if (!view->GetShadowView())
          return false;
        any = true;
        if (!content) {
          const D3D11Texture2D* texture = forcedMsaaTexture(view->GetResourceRaw());
          content = texture && (texture->IsMsaaGeometry() || (texture->HasMsaaContent()
                 && texture->GetMsaaState() != D3D11Texture2D::MsaaState::ImageNewer));
        }
      }
      auto* depthView = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView);
      if (depthView) {
        if (!depthView->GetShadowView())
          return false;
        any = true;
      }
      // Post-processing passes that leave the depth view bound but test
      // neither depth nor stencil (Heroes of the Storm: ~15 chains a frame)
      // gain nothing from samples; each 4K pass would resolve again.
      return any && ((depthView && depthStencilUsed()) || content || m_overrides.msaaScope == MsaaScope::All);
    }

    // Decides again before a draw whether it renders into the copies, after
    // clears, copies and command lists changed what the targets hold.
    void updateForcedMsaaScope() {
      if (!m_msaaScopeDirty)
        return;
      m_msaaScopeDirty = false;
      if (m_isDeferred || !m_device->HasForcedMsaa())
        return;
      if (wantsForcedMsaa() != m_omForcedMsaa)
        rebindOutputMergerState();
    }

    IBackendImageView* boundRtv(ID3D11RenderTargetView* rtv) const {
      if (!rtv)
        return nullptr;
      auto* view = static_cast<D3D11RenderTargetView*>(rtv);
      return m_omForcedMsaa && view->GetShadowView() ? view->GetShadowView() : view->GetBackendView();
    }

    IBackendImageView* boundDsv(ID3D11DepthStencilView* dsv) const {
      if (!dsv)
        return nullptr;
      auto* view = static_cast<D3D11DepthStencilView*>(dsv);
      return m_omForcedMsaa && view->GetShadowView() ? view->GetShadowView() : view->GetBackendView();
    }

    // A draw writes its targets and unordered access views.
    void prepareForcedMsaaDraw() {
      const UINT count = getActiveRenderTargetCount();
      for (UINT i = 0; i < count; i++) {
        auto* view = static_cast<D3D11RenderTargetView*>(m_state.om.renderTargets[i]);
        D3D11Texture2D* texture = view ? forcedMsaaTexture(view->GetResourceRaw()) : nullptr;
        if (!texture)
          continue;
        if (m_omForcedMsaa) {
          writeForcedMsaaShadow(texture, false);
          // The copy resolves in the format it was last drawn in.
          texture->SetMsaaColorFormat(view->GetPipelineFormat());
          if (m_state.om.depthStencilView && depthStencilUsed())
            texture->MarkMsaaGeometry();
        } else {
          writeForcedMsaaImage(texture);
        }
      }
      if (auto* view = static_cast<D3D11DepthStencilView*>(m_state.om.depthStencilView)) {
        if (D3D11Texture2D* texture = forcedMsaaTexture(view->GetResourceRaw())) {
          // Draws that cannot change depth leave the image as current as it
          // was (the depth resolve carries depth only, not stencil): Unreal
          // Engine 4's light draws test against a writable view, mark
          // stencil and read the depth as a texture, which resolved the 4K
          // depth before each light (Kena: ~100 resolves a frame).
          auto* state = static_cast<D3D11DepthStencilState*>(m_state.om.depthStencilState);
          const bool writesDepth = !view->IsDepthReadOnly() && (!state || state->WritesDepth());
          if (!m_omForcedMsaa) {
            // Single-sampled draws use the image: written, read, or not
            // touched with depth and stencil off.
            const bool writesStencil = view->HasStencil() && !view->IsStencilReadOnly() && state && state->WritesStencil();
            if (writesDepth || writesStencil)
              writeForcedMsaaImage(texture);
            else if (depthStencilUsed())
              readForcedMsaa(texture, state && state->UsesStencil());
          } else {
            if (writesDepth)
              writeForcedMsaaShadow(texture, false);
            else if (texture->GetMsaaState() == D3D11Texture2D::MsaaState::ImageNewer) {
              // Read only: the copy only needs what the image holds.
              writeForcedMsaaShadow(texture, false);
              texture->SetMsaaState(D3D11Texture2D::MsaaState::Synced);
            }
            if (state && state->UsesStencil())
              refillForcedMsaaStencil(texture);
            // Stencil written without depth leaves the image's depth as
            // current as it was, but not its stencil.
            if (view->HasStencil() && !view->IsStencilReadOnly() && state && state->WritesStencil())
              texture->SetMsaaImageStencilOld(true);
          }
        }
      }
      for (UINT omSlot = 0; omSlot < m_state.om.uavSlotEnd; omSlot++) {
        auto* uav = m_state.om.uavs[omSlot];
        if (uav)
          writeForcedMsaaImage(static_cast<D3D11UnorderedAccessView*>(uav)->GetResourceRaw());
      }
    }

    // Clears write the texture and, from the immediate context, its copy
    // alike: a clear of all of it leaves both the same, a partial one keeps
    // what was newer. The copy's view to clear as well, if any.
    IBackendImageView* clearedForcedMsaaShadow(ID3D11Resource* resource, IBackendImageView* shadowView, bool whole) {
      if (!m_device->HasForcedMsaa())
        return nullptr;
      D3D11Texture2D* texture = forcedMsaaTexture(resource);
      if (!texture)
        return nullptr;
      if (m_isDeferred || !shadowView) {
        writeForcedMsaaImage(resource, whole);
        return nullptr;
      }
      if (whole) {
        texture->ResetMsaaState(D3D11Texture2D::MsaaState::Synced);
        m_msaaScopeDirty = true;
      }
      return shadowView;
    }

    // A discarded texture's contents are undefined in both.
    void discardForcedMsaa(ID3D11Resource* resource) {
      if (m_isDeferred || !m_device->HasForcedMsaa())
        return;
      if (D3D11Texture2D* texture = forcedMsaaTexture(resource)) {
        texture->ResetMsaaState(D3D11Texture2D::MsaaState::Synced);
        m_msaaScopeDirty = true;
      }
    }

    // A command list read and wrote textures in its own order: their images
    // are brought up to date before, unless the list first replaces them,
    // and written ones are newer after.
    void beginForcedMsaaCommandList(const std::vector<RecordedMsaaUse>& uses) {
      for (const auto& use : uses) {
        if (m_isDeferred) {
          recordForcedMsaaUse(use.texture(), use.first());
          if (use.write())
            recordForcedMsaaUse(use.texture(), MsaaUse::Write);
        } else if (use.first() != MsaaUse::Overwrite) {
          resolveForcedMsaa(use.texture());
        }
      }
    }

    void endForcedMsaaCommandList(const std::vector<RecordedMsaaUse>& uses) {
      if (m_isDeferred)
        return;
      for (const auto& use : uses) {
        if (!use.write())
          continue;
        if (use.first() == MsaaUse::Overwrite)
          use.texture()->ResetMsaaState(D3D11Texture2D::MsaaState::ImageNewer);
        else
          use.texture()->SetMsaaState(D3D11Texture2D::MsaaState::ImageNewer);
        m_msaaScopeDirty = true;
      }
    }

    bool outputMergerReferencesResource(ID3D11Resource* resource) const {
      if (!resource)
        return false;

      const UINT activeRenderTargetCount = getActiveRenderTargetCount();
      for (UINT rtvSlot = 0; rtvSlot < activeRenderTargetCount; rtvSlot++) {
        if (viewReferencesResource(m_state.om.renderTargets[rtvSlot], resource))
          return true;
      }

      return viewReferencesResource(m_state.om.depthStencilView, resource);
    }

    // The render targets, the written planes of the depth-stencil view and
    // the pixel UAVs unbind what reads or writes the same parts elsewhere:
    // one pass over the bound reads for all of them.
    void unbindOutputMergerHazards() {
      D3D11ViewRange writes[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT_MAX + 1 + D3D11_1_UAV_SLOT_COUNT_MAX];
      UINT count = 0;
      for (UINT slot = 0; slot < m_state.om.numRenderTargets; slot++) {
        if (auto* rtv = m_state.om.renderTargets[slot])
          writes[count++] = renderTargetRange(rtv);
      }
      if (auto* dsv = m_state.om.depthStencilView) {
        writes[count] = depthStencilWriteRange(dsv);
        if (writes[count].planes)
          count++;
      }
      for (UINT slot = 0; slot < m_state.om.uavSlotEnd; slot++) {
        if (auto* uav = m_state.om.uavs[slot])
          writes[count++] = unorderedAccessRange(uav);
      }
      unbindForWrites(writes, count, WriteSource::OutputMerger);
    }

    // ---- Read/write hazards (d3d11_binding_hazards.h) ----

    enum class WriteSource { OutputMerger, Compute, StreamOutput };

    // A bit of a 64-bit filter per resource (objects are at least 8-byte
    // aligned: the low bits say nothing).
    static uint64_t resourceFilterBit(const void* resource) {
      const uintptr_t address = reinterpret_cast<uintptr_t>(resource);
      return 1ull << (((address >> 3) ^ (address >> 9) ^ (address >> 15)) & 63);
    }

    // The resources bound for writing (render targets, depth-stencil view,
    // pixel and compute UAVs, stream output), gathered again after the write
    // bindings changed: SRV, vertex and index buffer binds test against this
    // instead of walking the write bindings. Every change of a write binding
    // marks it dirty.
    static constexpr UINT kWriteListMax = 16;
    struct WriteBindings {
      uint64_t        filter = 0;
      ID3D11Resource* resources[kWriteListMax] = {};
      UINT            count = 0;
      bool            overflow = false;
      bool            dirty = true;
    };
    WriteBindings m_writeBindings;

    void invalidateWriteBindings() {
      m_writeBindings.dirty = true;
    }

    void rebuildWriteBindings() {
      WriteBindings& writes = m_writeBindings;
      writes.dirty = false;
      writes.filter = 0;
      writes.count = 0;
      writes.overflow = false;
      auto add = [&writes](ID3D11Resource* resource) {
        if (!resource)
          return;
        const uint64_t bit = resourceFilterBit(resource);
        if (writes.filter & bit) {
          for (UINT i = 0; i < writes.count; i++) {
            if (writes.resources[i] == resource)
              return;
          }
        }
        writes.filter |= bit;
        if (writes.count < kWriteListMax)
          writes.resources[writes.count++] = resource;
        else
          writes.overflow = true;
      };
      for (UINT slot = 0; slot < m_state.om.numRenderTargets; slot++)
        add(viewResource(m_state.om.renderTargets[slot]));
      add(viewResource(m_state.om.depthStencilView));
      for (UINT slot = 0; slot < m_state.om.uavSlotEnd; slot++)
        add(viewResource(m_state.om.uavs[slot]));
      const UINT csUavEnd = boundUavSlotEnd(m_state.cs);
      for (UINT slot = 0; slot < csUavEnd; slot++)
        add(viewResource(m_state.cs.uavs[slot]));
      for (auto* target : m_state.so.targets)
        add(target);
    }

    // Whether any part of resource is bound for writing.
    bool resourceBoundForWriting(ID3D11Resource* resource) {
      if (!resource)
        return false;
      if (m_writeBindings.dirty)
        rebuildWriteBindings();
      if (!(m_writeBindings.filter & resourceFilterBit(resource)))
        return false;
      for (UINT i = 0; i < m_writeBindings.count; i++) {
        if (m_writeBindings.resources[i] == resource)
          return true;
      }
      return m_writeBindings.overflow && resourceBoundForWritingScan(resource);
    }

    bool resourceBoundForWritingScan(ID3D11Resource* resource) {
      for (UINT slot = 0; slot < m_state.om.numRenderTargets; slot++) {
        if (viewResource(m_state.om.renderTargets[slot]) == resource)
          return true;
      }
      if (viewResource(m_state.om.depthStencilView) == resource)
        return true;
      for (UINT omSlot = 0; omSlot < m_state.om.uavSlotEnd; omSlot++) {
        if (viewResource(m_state.om.uavs[omSlot]) == resource)
          return true;
      }
      const UINT csUavEnd = boundUavSlotEnd(m_state.cs);
      for (UINT slot = 0; slot < csUavEnd; slot++) {
        if (viewResource(m_state.cs.uavs[slot]) == resource)
          return true;
      }
      for (auto* target : m_state.so.targets) {
        if (target && static_cast<ID3D11Resource*>(target) == resource)
          return true;
      }
      return false;
    }

    // Whether reading range collides with a part of its resource bound for
    // writing.
    bool readHitsWrite(const D3D11ViewRange& read) {
      ID3D11Resource* resource = read.resource;
      for (UINT slot = 0; slot < m_state.om.numRenderTargets; slot++) {
        auto* rtv = m_state.om.renderTargets[slot];
        if (viewResource(rtv) == resource && viewRangesOverlap(read, renderTargetRange(rtv)))
          return true;
      }
      auto* dsv = m_state.om.depthStencilView;
      if (viewResource(dsv) == resource && viewRangesOverlap(read, depthStencilWriteRange(dsv)))
        return true;
      for (UINT omSlot = 0; omSlot < m_state.om.uavSlotEnd; omSlot++) {
        auto* uav = m_state.om.uavs[omSlot];
        if (viewResource(uav) == resource && viewRangesOverlap(read, unorderedAccessRange(uav)))
          return true;
      }
      const UINT csUavEnd = boundUavSlotEnd(m_state.cs);
      for (UINT slot = 0; slot < csUavEnd; slot++) {
        auto* uav = m_state.cs.uavs[slot];
        if (viewResource(uav) == resource && viewRangesOverlap(read, unorderedAccessRange(uav)))
          return true;
      }
      for (auto* target : m_state.so.targets) {
        if (target && static_cast<ID3D11Resource*>(target) == resource)
          return true;
      }
      return false;
    }

    ID3D11ShaderResourceView* readableView(ID3D11ShaderResourceView* view) {
      if (view && resourceBoundForWriting(viewResource(view)) && readHitsWrite(shaderResourceRange(view)))
        return nullptr;
      return view;
    }

    ID3D11Buffer* readableBuffer(ID3D11Buffer* buffer) {
      return buffer && resourceBoundForWriting(buffer) ? nullptr : buffer;
    }

    void unbindForWrite(const D3D11ViewRange& write, WriteSource source) {
      unbindForWrites(&write, 1, source);
    }

    // Whether the view (of resource) reads a part one of the writes covers.
    static bool srvHitsWrites(ID3D11ShaderResourceView* view, ID3D11Resource* resource,
                              const D3D11ViewRange* writes, UINT count) {
      D3D11ViewRange read;
      bool haveRead = false;
      for (UINT i = 0; i < count; i++) {
        if (writes[i].resource != resource)
          continue;
        if (!haveRead) {
          read = shaderResourceRange(view);
          haveRead = true;
        }
        if (viewRangesOverlap(read, writes[i]))
          return true;
      }
      return false;
    }

    // Unbinds the reads of the parts the writes cover, in every stage, and
    // the writes of the other kinds; the writes of the binding call stay.
    // The reads are walked once for all writes, over the bound slots only.
    void unbindForWrites(const D3D11ViewRange* writes, UINT count, WriteSource source) {
      uint64_t filter = 0;
      bool anyWholeWrite = false;
      for (UINT i = 0; i < count; i++) {
        if (!writes[i].resource)
          continue;
        filter |= resourceFilterBit(writes[i].resource);
        anyWholeWrite |= writes[i].whole;
      }
      if (!filter)
        return;

      auto unbindStageSrvs = [&](ShaderStage stage, ShaderStageState& state) {
        for (UINT word = 0; word < 2; word++) {
          for (uint64_t bits = state.srvMask[word]; bits; bits &= bits - 1) {
            const UINT slot = word * 64 + lowestSetBit(bits);
            ID3D11Resource* resource = state.srvResources[slot];
            if (!(filter & resourceFilterBit(resource))
             || !srvHitsWrites(state.srvs[slot], resource, writes, count))
              continue;
            replaceShaderResource(state, slot, nullptr);
            bindShaderResourceView(stage, slot, nullptr);
          }
        }
      };
      unbindStageSrvs(ShaderStage::Vertex, m_state.vs);
      unbindStageSrvs(ShaderStage::Hull, m_state.hs);
      unbindStageSrvs(ShaderStage::Domain, m_state.ds);
      unbindStageSrvs(ShaderStage::Geometry, m_state.gs);
      unbindStageSrvs(ShaderStage::Pixel, m_state.ps);
      unbindStageSrvs(ShaderStage::Compute, m_state.cs);

      // Buffers are read as vertex and index buffers too.
      if (anyWholeWrite) {
        auto writtenWhole = [&](ID3D11Resource* resource) {
          if (!(filter & resourceFilterBit(resource)))
            return false;
          for (UINT i = 0; i < count; i++) {
            if (writes[i].whole && writes[i].resource == resource)
              return true;
          }
          return false;
        };
        for (uint32_t bits = m_state.ia.vertexBufferMask; bits; bits &= bits - 1) {
          const UINT slot = lowestSetBit(bits);
          if (writtenWhole(m_state.ia.vertexBuffers[slot])) {
            replaceVertexBuffer(m_state.ia, slot, nullptr);
            m_backendCtx->bindVertexBuffer(slot, nullptr, m_state.ia.vertexOffsets[slot], m_state.ia.vertexStrides[slot]);
          }
        }
        ID3D11Buffer* indexBuffer = m_state.ia.indexBuffer;
        if (indexBuffer && writtenWhole(indexBuffer)) {
          clearContextReference(m_state.ia.indexBuffer);
          m_backendCtx->bindIndexBuffer(nullptr, m_state.ia.indexOffset,
            m_state.ia.indexFormat == DXGI_FORMAT_R32_UINT ? IndexType::UInt32 : IndexType::UInt16);
        }
      }

      for (UINT i = 0; i < count; i++) {
        if (writes[i].resource)
          unbindOtherWrites(writes[i], source);
      }
    }

    // Unbinds the write bindings of other kinds than source that overlap
    // write.
    void unbindOtherWrites(const D3D11ViewRange& write, WriteSource source) {
      if (source != WriteSource::OutputMerger) {
        bool outputMergerDirty = false;
        for (UINT slot = 0; slot < m_state.om.numRenderTargets; slot++) {
          auto* rtv = m_state.om.renderTargets[slot];
          if (rtv && viewResource(rtv) == write.resource && viewRangesOverlap(renderTargetRange(rtv), write)) {
            clearContextReference(m_state.om.renderTargets[slot]);
            outputMergerDirty = true;
          }
        }
        auto* dsv = m_state.om.depthStencilView;
        if (dsv && viewResource(dsv) == write.resource && viewRangesOverlap(depthStencilWriteRange(dsv), write)) {
          clearContextReference(m_state.om.depthStencilView);
          outputMergerDirty = true;
        }
        for (UINT slot = 0; slot < m_state.om.uavSlotEnd; slot++) {
          auto* uav = m_state.om.uavs[slot];
          if (uav && viewResource(uav) == write.resource && viewRangesOverlap(unorderedAccessRange(uav), write))
            clearPixelUnorderedAccessView(slot);
        }
        if (outputMergerDirty) {
          UINT active = m_state.om.numRenderTargets;
          while (active && !m_state.om.renderTargets[active - 1])
            active--;
          m_state.om.numRenderTargets = active;
          invalidateWriteBindings();
          rebindOutputMergerState();
        }
      }

      if (source != WriteSource::Compute) {
        const UINT csUavEnd = boundUavSlotEnd(m_state.cs);
        for (UINT slot = 0; slot < csUavEnd; slot++) {
          auto* uav = m_state.cs.uavs[slot];
          if (uav && viewResource(uav) == write.resource && viewRangesOverlap(unorderedAccessRange(uav), write)) {
            clearContextReference(m_state.cs.uavs[slot]);
            bindUnorderedAccessView(ShaderStage::Compute, slot, nullptr);
            invalidateWriteBindings();
          }
        }
      }

      if (source != WriteSource::StreamOutput) {
        bool streamOutputDirty = false;
        for (auto*& target : m_state.so.targets) {
          if (target && static_cast<ID3D11Resource*>(target) == write.resource) {
            clearContextReference(target);
            streamOutputDirty = true;
          }
        }
        if (streamOutputDirty) {
          invalidateWriteBindings();
          rebindStreamOutputTargets();
        }
      }
    }

    void bindShaderResourceView(
        ShaderStage               stage,
        UINT                      slot,
        ID3D11ShaderResourceView* view) {
      IBackendImageView* backendImageView = getBackendImageSRV(view);
      if (backendImageView) {
        m_backendCtx->bindShaderResource(stage, slot, backendImageView);
      } else {
        m_backendCtx->bindShaderResource(stage, slot, bufferSrvForBind(view));
      }
    }

    // A deferred context's view of a buffer it discarded reads the memory
    // the discard gave the buffer: the command list points the view there
    // before it binds it. The commands of other contexts run before or
    // after the list's, and executing the list on the immediate context
    // gives the buffer that memory (with all its views) right after them.
    IBackendBufferView* bufferSrvForBind(ID3D11ShaderResourceView* view) {
      IBackendBufferView* backendView = getBackendBufferSRV(view);
      if (!backendView || m_bufferOverrides.empty())
        return backendView;
      ID3D11Resource* resource = static_cast<D3D11ShaderResourceView*>(view)->GetResourceRaw();
      auto* buffer = static_cast<D3D11Buffer*>(static_cast<ID3D11Buffer*>(resource));
      if (buffer->GetDescRef().Usage != D3D11_USAGE_DYNAMIC)
        return backendView;
      auto it = m_bufferOverrides.find(buffer);
      if (it == m_bufferOverrides.end())
        return backendView;
      IBackendBuffer*& target = m_retargetedViews[backendView];
      if (target != it->second.get()) {
        target = it->second.get();
        m_backendCtx->retargetBufferViews(target, { backendView });
      }
      return backendView;
    }

    void bindUnorderedAccessView(
        ShaderStage                stage,
        UINT                       slot,
        ID3D11UnorderedAccessView* view) {
      IBackendImageView* backendImageView = getBackendImageUAV(view);
      if (backendImageView) {
        m_backendCtx->bindUnorderedAccess(stage, slot, backendImageView);
      } else {
        IBackendBufferView* backendBufferView = getBackendBufferUAV(view);
        m_backendCtx->bindUnorderedAccess(stage, slot, backendBufferView);
      }
    }

    // Copies within one buffer through a temporary one: D3D12 cannot have a
    // buffer in the copy source and destination states at once, and D3D11
    // copies overlapping ranges as if through one (CopyWithOverlap). The
    // temporary is a buffer of its own, not a slice of the same block.
    void copyBufferWithin(IBackendBuffer* buffer, uint64_t dstOffset, uint64_t srcOffset, uint64_t size) {
      auto* backend = m_device->GetBackend();
      BufferDesc desc = {};
      desc.size = size;
      desc.usage = ResourceUsage::Default;
      desc.bindFlags = BindFlags::UnorderedAccess;
      auto temporary = backend ? backend->createBuffer(desc) : nullptr;
      if (!temporary)
        return;
      m_backendCtx->copyBuffer(temporary.get(), 0, buffer, srcOffset, size);
      m_backendCtx->copyBuffer(buffer, dstOffset, temporary.get(), 0, size);
      m_backendCtx->retainTemporaryBuffer(std::move(temporary));
    }

    // The same for a region of an image, through an image of whole blocks.
    void copyImageWithin(IBackendImage* image, const ImageSubresource& dstSub, uint32_t dstX, uint32_t dstY,
                         uint32_t dstZ, const ImageSubresource& srcSub, const ImageCopyRegion& region) {
      const ImageDesc& desc = image->getDesc();
      // Multisampled subresources are copied whole only, which onto
      // themselves leaves them as they are.
      if (desc.sampleCount > 1)
        return;
      auto* backend = m_device->GetBackend();
      const uint32_t block = getFormatBlockSize(desc.format);
      ImageDesc temporaryDesc = {};
      temporaryDesc.type = desc.type;
      temporaryDesc.width = (region.width + block - 1) / block * block;
      temporaryDesc.height = (region.height + block - 1) / block * block;
      temporaryDesc.depth = desc.type == ImageType::Tex3D ? region.depth : 1u;
      temporaryDesc.format = desc.format;
      temporaryDesc.usage = ResourceUsage::Default;
      switch (desc.format) {
        case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_R32G8X24_TYPELESS:
          temporaryDesc.bindFlags = BindFlags::DepthStencil;
          break;
        default:
          break;
      }
      auto temporary = backend ? backend->createImage(temporaryDesc) : nullptr;
      if (!temporary)
        return;
      const ImageSubresource temporarySub = {};
      const ImageCopyRegion temporaryRegion = { 0, 0, 0, region.width, region.height, region.depth };
      m_backendCtx->copyImageRegion(temporary.get(), temporarySub, 0, 0, 0, image, srcSub, &region);
      m_backendCtx->copyImageRegion(image, dstSub, dstX, dstY, dstZ, temporary.get(), temporarySub, &temporaryRegion);
      // It lives until the GPU has run the copies.
      std::vector<std::shared_ptr<void>> retired;
      retired.push_back(std::move(temporary));
      m_backendCtx->retireAfterGpu(retired);
    }

    void rebindBufferViewsForResource(ID3D11Resource* resource) {
      if (!resource)
        return;

      auto rebindStageSrvs = [&](ShaderStage stage, ShaderStageState& state) {
        for (UINT word = 0; word < 2; word++) {
          for (uint64_t bits = state.srvMask[word]; bits; bits &= bits - 1) {
            const UINT srvSlot = word * 64 + lowestSetBit(bits);
            if (state.srvResources[srvSlot] == resource)
              bindShaderResourceView(stage, srvSlot, state.srvs[srvSlot]);
          }
        }
      };

      auto rebindStageUavs = [&](ShaderStage stage, ID3D11UnorderedAccessView** stateSlots, UINT slotCount) {
        for (UINT uavSlot = 0; uavSlot < slotCount; uavSlot++) {
          auto* uav = stateSlots[uavSlot];
          if (viewReferencesResource(uav, resource))
            bindUnorderedAccessView(stage, uavSlot, uav);
        }
      };

      rebindStageSrvs(ShaderStage::Vertex, m_state.vs);
      rebindStageSrvs(ShaderStage::Hull, m_state.hs);
      rebindStageSrvs(ShaderStage::Domain, m_state.ds);
      rebindStageSrvs(ShaderStage::Geometry, m_state.gs);
      rebindStageSrvs(ShaderStage::Pixel, m_state.ps);
      rebindStageSrvs(ShaderStage::Compute, m_state.cs);

      rebindStageUavs(ShaderStage::Pixel, m_state.om.uavs, m_state.om.uavSlotEnd);
      rebindStageUavs(ShaderStage::Compute, m_state.cs.uavs, boundUavSlotEnd(m_state.cs));
    }

    bool queuePendingBufferUpdate(D3D11Buffer* buffer, uint64_t offset, uint64_t size, const void* data) {
      if (!buffer || !data || !size)
        return false;

      constexpr uint64_t kMaxQueuedUpdateSize = 256ull * 1024ull;
      constexpr uint64_t kMaxQueuedBytes = 8ull * 1024ull * 1024ull;
      if (size > kMaxQueuedUpdateSize)
        return false;

      if (m_pendingBufferUpdateBytes + size > kMaxQueuedBytes)
        flushPendingBufferUpdates();

      auto it = std::find_if(
        m_pendingBufferUpdates.begin(),
        m_pendingBufferUpdates.end(),
        [&](const PendingBufferUpdate& pending) { return pending.buffer == buffer; });

      if (it == m_pendingBufferUpdates.end()) {
        buffer->AddRefPrivate();
        PendingBufferUpdate pending = {};
        pending.buffer = buffer;
        m_pendingBufferUpdates.push_back(std::move(pending));
        it = m_pendingBufferUpdates.end() - 1;
      }

      PendingBufferUpdateRange range = {};
      range.offset = offset;
      range.data.resize(static_cast<size_t>(size));
      std::memcpy(range.data.data(), data, static_cast<size_t>(size));
      it->ranges.push_back(std::move(range));
      m_pendingBufferUpdateBytes += size;
      return true;
    }

    void flushPendingBufferUpdates() {
      if (m_pendingBufferUpdates.empty())
        return;

      flushPendingBufferUpdatesSlow();
    }

    void flushPendingBufferUpdatesSlow() {
      for (auto& pending : m_pendingBufferUpdates) {
        if (!pending.buffer || pending.ranges.empty())
          continue;

        IBackendBuffer* backendBuffer = getBackendBuffer(pending.buffer);
        if (backendBuffer) {
          std::vector<BufferUpdateRegion> regions;
          regions.reserve(pending.ranges.size());
          for (auto& range : pending.ranges) {
            if (range.data.empty())
              continue;

            BufferUpdateRegion region = {};
            region.offset = range.offset;
            region.size = range.data.size();
            region.data = range.data.data();
            regions.push_back(region);
          }

          if (!regions.empty())
            m_backendCtx->updateBufferRegions(backendBuffer, regions.data(), static_cast<uint32_t>(regions.size()));
        }

        pending.buffer->ReleasePrivate();
        pending.buffer = nullptr;
      }

      m_pendingBufferUpdates.clear();
      m_pendingBufferUpdateBytes = 0;
    }

    // ============================================================
    // Internal helpers - constant buffer binding
    // ============================================================

    void setConstantBuffers1(
        ShaderStage         stage,
        ShaderStageState&   state,
        UINT                StartSlot,
        UINT                NumBuffers,
        ID3D11Buffer* const* ppConstantBuffers,
        const UINT*         pFirstConstant,
        const UINT*         pNumConstants) {
      for (UINT i = 0; i < NumBuffers; i++) {
        UINT slot = StartSlot + i;
        if (slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX)
          break;

        ID3D11Buffer* newBuf = ppConstantBuffers ? ppConstantBuffers[i] : nullptr;
        UINT first = (pFirstConstant ? pFirstConstant[i] : 0);
        UINT count = (pNumConstants ? pNumConstants[i] : 0);
        if (state.constantBuffers[slot] == newBuf
         && state.constantBufferFirst[slot] == first
         && state.constantBufferCount[slot] == count)
          continue;

        replaceContextReference(state.constantBuffers[slot], newBuf);
        state.constantBufferFirst[slot] = first;
        state.constantBufferCount[slot] = count;
        if (newBuf && slot >= state.cbSlotEnd)
          state.cbSlotEnd = slot + 1;

        IBackendBuffer* backendBuf = getBackendBuffer(newBuf);

        if (first != 0 || count != 0) {
          m_backendCtx->bindConstantBufferRange(stage, slot, backendBuf, first, count);
        } else {
          m_backendCtx->bindConstantBuffer(stage, slot, backendBuf);
        }
      }
    }

    void getConstantBuffers1(
        const ShaderStageState& state,
        UINT                    StartSlot,
        UINT                    NumBuffers,
        ID3D11Buffer**          ppConstantBuffers,
        UINT*                   pFirstConstant,
        UINT*                   pNumConstants) {
      getConstantBuffers(
        state.constantBuffers,
        StartSlot,
        NumBuffers,
        ppConstantBuffers);

      for (UINT i = 0; i < NumBuffers; i++) {
        const UINT slot = StartSlot + i;
        if (pFirstConstant)
          pFirstConstant[i] = slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX
            ? state.constantBufferFirst[slot]
            : 0;
        if (pNumConstants)
          pNumConstants[i] = slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX
            ? state.constantBufferCount[slot]
            : 0;
      }
    }

    void setConstantBuffers(
        ShaderStage       stage,
        ShaderStageState& state,
        UINT              startSlot,
        UINT              numBuffers,
        ID3D11Buffer* const* ppBuffers) {
      prefetchForBind<D3D11Buffer>(ppBuffers, state.constantBuffers, startSlot, numBuffers,
        D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX);
      for (UINT i = 0; i < numBuffers; i++) {
        UINT slot = startSlot + i;
        if (slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX)
          break;

        ID3D11Buffer* buffer = ppBuffers ? ppBuffers[i] : nullptr;
        if (state.constantBuffers[slot] == buffer
         && state.constantBufferFirst[slot] == 0
         && state.constantBufferCount[slot] == 0)
          continue;

        replaceContextReference(state.constantBuffers[slot], buffer);
        state.constantBufferFirst[slot] = 0;
        state.constantBufferCount[slot] = 0;
        if (buffer && slot >= state.cbSlotEnd)
          state.cbSlotEnd = slot + 1;
        IBackendBuffer* backendBuf = getBackendBuffer(buffer);
        m_backendCtx->bindConstantBuffer(stage, slot, backendBuf);
      }
    }

    void getConstantBuffers(
        ID3D11Buffer* const* stateSlots,
        UINT                 startSlot,
        UINT                 numBuffers,
        ID3D11Buffer**       ppBuffers) {
      if (!ppBuffers) return;
      for (UINT i = 0; i < numBuffers; i++) {
        UINT slot = startSlot + i;
        ppBuffers[i] = (slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT_MAX)
          ? stateSlots[slot] : nullptr;
        if (ppBuffers[i])
          ppBuffers[i]->AddRef();
      }
    }

    // ============================================================
    // Internal helpers - SRV binding
    // ============================================================

    void setShaderResources(
        ShaderStage                      stage,
        ShaderStageState&                state,
        UINT                             startSlot,
        UINT                             numViews,
        ID3D11ShaderResourceView* const* ppViews) {
      prefetchForBind<D3D11ShaderResourceView>(ppViews, state.srvs, startSlot, numViews,
        D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX);
      for (UINT i = 0; i < numViews; i++) {
        UINT slot = startSlot + i;
        if (slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX)
          break;

        // A view of something bound for writing is bound as NULL. A view
        // still bound passed that test when it was bound: writes bound
        // since then unbound it otherwise.
        ID3D11ShaderResourceView* requested = ppViews ? ppViews[i] : nullptr;
        if (requested == state.srvs[slot])
          continue;
        ID3D11ShaderResourceView* view = readableView(requested);
        if (view && m_device->HasForcedMsaa()) {
          // Deferred contexts record the read; the immediate context brings
          // the image up to date when a shader that reads the slot runs.
          if (m_isDeferred)
            readForcedMsaa(static_cast<D3D11ShaderResourceView*>(view)->GetResourceRaw());
          else if (static_cast<D3D11ShaderResourceView*>(view)->GetForcedMsaaTexture())
            state.forcedMsaaSrvs[slot >> 6] |= 1ull << (slot & 63);
        }
        if (replaceShaderResource(state, slot, view))
          bindShaderResourceView(stage, slot, state.srvs[slot]);
      }
    }

    void getShaderResources(
        ID3D11ShaderResourceView** stateSlots,
        UINT                       startSlot,
        UINT                       numViews,
        ID3D11ShaderResourceView** ppViews) {
      if (!ppViews) return;
      for (UINT i = 0; i < numViews; i++) {
        UINT slot = startSlot + i;
        ppViews[i] = (slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT_MAX)
          ? stateSlots[slot] : nullptr;
        if (ppViews[i])
          ppViews[i]->AddRef();
      }
    }

    // ============================================================
    // Internal helpers - Sampler binding
    // ============================================================

    void setSamplers(
        ShaderStage                  stage,
        ID3D11SamplerState**         stateSlots,
        UINT                         startSlot,
        UINT                         numSamplers,
        ID3D11SamplerState* const*   ppSamplers) {
      for (UINT i = 0; i < numSamplers; i++) {
        UINT slot = startSlot + i;
        if (slot >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX)
          break;

        ID3D11SamplerState* sampler = ppSamplers ? ppSamplers[i] : nullptr;
        if (replaceContextReference(stateSlots[slot], sampler)) {
          IBackendSampler* backendSampler = stageSampler(stage, stateSlots[slot]);
          m_backendCtx->bindSampler(stage, slot, backendSampler);
        }
      }
    }

    void getSamplers(
        ID3D11SamplerState** stateSlots,
        UINT                 startSlot,
        UINT                 numSamplers,
        ID3D11SamplerState** ppSamplers) {
      if (!ppSamplers) return;
      for (UINT i = 0; i < numSamplers; i++) {
        UINT slot = startSlot + i;
        ppSamplers[i] = (slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT_MAX)
          ? stateSlots[slot] : nullptr;
        if (ppSamplers[i])
          ppSamplers[i]->AddRef();
      }
    }

    // ============================================================
    // Internal helpers - Backend resource extraction
    //
    // These cast the D3D11 COM wrappers to our internal types
    // to retrieve the underlying backend resource pointers.
    // The COM wrapper classes (D3D11Buffer, etc.) are expected
    // to provide a getBackend*() accessor.
    // ============================================================

    // These cast D3D11 COM wrappers to our internal types.
    // Requires d3d11_device.h to be included before this header
    // (which d3d11_main.cpp already does).
    // The memory a buffer has for this context: a deferred context sees
    // what it discarded the buffer to, other contexts only once its command
    // list runs.
    IBackendBuffer* getBackendBuffer(ID3D11Buffer* buf) const {
      if (!buf) return nullptr;
      auto* buffer = static_cast<D3D11Buffer*>(buf);
      // Only WRITE_DISCARD gives a buffer contents of the list's own, and
      // only dynamic buffers take it: the others skip the lookup.
      if (!m_bufferOverrides.empty() && buffer->GetDescRef().Usage == D3D11_USAGE_DYNAMIC) {
        auto it = m_bufferOverrides.find(buffer);
        if (it != m_bufferOverrides.end())
          return it->second.get();
      }
      return buffer->GetBackendBuffer();
    }
    static IBackendImageView* getBackendRTV(ID3D11RenderTargetView* rtv) {
      if (!rtv) return nullptr;
      return static_cast<D3D11RenderTargetView*>(rtv)->GetBackendView();
    }
    static IBackendImageView* getBackendDSV(ID3D11DepthStencilView* dsv) {
      if (!dsv) return nullptr;
      return static_cast<D3D11DepthStencilView*>(dsv)->GetBackendView();
    }
    static IBackendImageView* getBackendImageSRV(ID3D11ShaderResourceView* srv) {
      if (!srv) return nullptr;
      return static_cast<D3D11ShaderResourceView*>(srv)->GetBackendView();
    }
    static IBackendBufferView* getBackendBufferSRV(ID3D11ShaderResourceView* srv) {
      if (!srv) return nullptr;
      return static_cast<D3D11ShaderResourceView*>(srv)->GetBackendBufferView();
    }
    static IBackendImageView* getBackendImageUAV(ID3D11UnorderedAccessView* uav) {
      if (!uav) return nullptr;
      return static_cast<D3D11UnorderedAccessView*>(uav)->GetBackendView();
    }
    static IBackendBufferView* getBackendBufferUAV(ID3D11UnorderedAccessView* uav) {
      if (!uav) return nullptr;
      return static_cast<D3D11UnorderedAccessView*>(uav)->GetBackendBufferView();
    }
    static IBackendSampler* getBackendSampler(ID3D11SamplerState* sampler) {
      if (!sampler) return nullptr;
      return static_cast<D3D11SamplerState*>(sampler)->GetBackendSampler();
    }
    // Pixel shader samplers of draws scaled inside their targets: their mip
    // level of detail biased by log2 of the scale (textures as sharp as at the
    // whole size, as upscalers expect).
    IBackendSampler* stageSampler(ShaderStage stage, ID3D11SamplerState* sampler) {
      if (!sampler)
        return nullptr;
      if (stage == ShaderStage::Pixel && m_injectViewportScaled && m_injectScale < 1.0f)
        return static_cast<D3D11SamplerState*>(sampler)->GetScaledBackendSampler(std::log2(m_injectScale));
      return static_cast<D3D11SamplerState*>(sampler)->GetBackendSampler();
    }
    static IBackendImage* getBackendImage(ID3D11Resource* res) {
      if (!res) return nullptr;
      D3D11_RESOURCE_DIMENSION dim;
      res->GetType(&dim);
      switch (dim) {
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
          return static_cast<D3D11Texture1D*>(res)->GetBackendImage();
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
          return static_cast<D3D11Texture2D*>(res)->GetBackendImage();
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
          return static_cast<D3D11Texture3D*>(res)->GetBackendImage();
        default:
          return nullptr;
      }
    }
    static IBackendQuery* getBackendQuery(ID3D11Asynchronous* async) {
      if (!async) return nullptr;
      return static_cast<D3D11Query*>(async)->GetBackendQuery();
    }

    // ============================================================
    // Topology conversion
    // ============================================================

    static PrimitiveTopology convertTopology(D3D11_PRIMITIVE_TOPOLOGY topology) {
      switch (topology) {
        case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST:        return PrimitiveTopology::PointList;
        case D3D11_PRIMITIVE_TOPOLOGY_LINELIST:         return PrimitiveTopology::LineList;
        case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP:        return PrimitiveTopology::LineStrip;
        case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST:     return PrimitiveTopology::TriangleList;
        case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:    return PrimitiveTopology::TriangleStrip;
        case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:     return PrimitiveTopology::LineListAdj;
        case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:    return PrimitiveTopology::LineStripAdj;
        case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: return PrimitiveTopology::TriangleListAdj;
        case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:return PrimitiveTopology::TriangleStripAdj;
        default:
          // Patch topologies: D3D11 uses 33-64 for 1-32 control points
          if (topology >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST
           && topology <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
            uint32_t controlPointOffset = static_cast<uint32_t>(topology)
              - static_cast<uint32_t>(D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST);
            return static_cast<PrimitiveTopology>(
              static_cast<uint32_t>(PrimitiveTopology::PatchList1) + controlPointOffset);
          }
          return PrimitiveTopology::Undefined;
      }
    }
  };

  // ============================================================
  // ID3DDeviceContextState: a whole context state, swapped in and out
  // with SwapDeviceContextState. Holds its bindings like a context does.
  // ============================================================
  class D3D11DeviceContextState : public D3D11DeviceChild<ID3DDeviceContextState> {
  public:
    explicit D3D11DeviceContextState(D3D11Device* pDevice)
    : D3D11DeviceChild<ID3DDeviceContextState>(pDevice) { }

    ~D3D11DeviceContextState() override {
      D3D11ImmediateContext::releaseStateBindings(m_state);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
      if (!ppvObject) return E_POINTER;
      *ppvObject = nullptr;
      if (riid == __uuidof(IUnknown)
       || riid == __uuidof(ID3D11DeviceChild)
       || riid == __uuidof(ID3DDeviceContextState)) {
        *ppvObject = this;
        AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
    }

    D3D11ImmediateContext::SavedState m_state;
  };

  inline void STDMETHODCALLTYPE D3D11ImmediateContext::SwapDeviceContextState(
      ID3DDeviceContextState*  pState,
      ID3DDeviceContextState** ppPreviousState) {
    DXUP_CONTEXT_MT_GUARD;
    if (ppPreviousState)
      *ppPreviousState = nullptr;
    if (m_isDeferred)
      return;

    // The state the context started with belongs to an implicit object.
    if (!m_activeContextState) {
      auto* initial = new D3D11DeviceContextState(m_device);
      initial->AddRefPrivate();
      initial->Release();
      m_activeContextState = initial;
    }

    auto* previous = static_cast<D3D11DeviceContextState*>(m_activeContextState);
    if (ppPreviousState) {
      previous->AddRef();
      *ppPreviousState = previous;
    }

    auto* next = static_cast<D3D11DeviceContextState*>(pState);
    if (!next || next == previous)
      return;

    flushPendingBufferUpdates();

    // Park the current state in the previous object and take the next one;
    // the bindings keep their references while they move.
    std::swap(previous->m_state, m_state);
    std::swap(m_state, next->m_state);
    next->AddRefPrivate();
    m_activeContextState = next;
    previous->ReleasePrivate();

    reapplyBackendState();
  }

  inline void D3D11Device::submitThen(std::function<void()> fn) {
    // Without a context nothing is queued: at once.
    if (!m_immediateContext) {
      fn();
      return;
    }
    m_immediateContext->submitThen(std::move(fn));
  }

  inline void STDMETHODCALLTYPE D3D11Device::GetImmediateContext2(ID3D11DeviceContext2** ppImmediateContext) {
    GetImmediateContext(reinterpret_cast<ID3D11DeviceContext**>(ppImmediateContext));
  }

  inline void STDMETHODCALLTYPE D3D11Device::GetImmediateContext3(ID3D11DeviceContext3** ppImmediateContext) {
    GetImmediateContext(reinterpret_cast<ID3D11DeviceContext**>(ppImmediateContext));
  }

  inline HRESULT STDMETHODCALLTYPE D3D11Device::CreateDeferredContext2(UINT ContextFlags, ID3D11DeviceContext2** ppDeferredContext) {
    return CreateDeferredContext(ContextFlags, reinterpret_cast<ID3D11DeviceContext**>(ppDeferredContext));
  }

  inline HRESULT STDMETHODCALLTYPE D3D11Device::CreateDeferredContext3(UINT ContextFlags, ID3D11DeviceContext3** ppDeferredContext) {
    return CreateDeferredContext(ContextFlags, reinterpret_cast<ID3D11DeviceContext**>(ppDeferredContext));
  }

  inline HRESULT STDMETHODCALLTYPE D3D11Fence::CreateSharedHandle(
      const SECURITY_ATTRIBUTES* pAttributes,
      DWORD                      dwAccess,
      LPCWSTR                    lpName,
      HANDLE*                    pHandle) {
    ID3D12Device* device = m_device ? m_device->nativeDevice() : nullptr;
    if (!device || !pHandle)
      return E_INVALIDARG;
    // Only a fence made shared has a handle (D3D12 refuses others too, but
    // as a debug layer error).
    ComPtr<ID3D12Fence1> fence1;
    if (SUCCEEDED(m_fence.As(&fence1)) && !(fence1->GetCreationFlags() & D3D12_FENCE_FLAG_SHARED))
      return E_INVALIDARG;
    return device->CreateSharedHandle(m_fence.Get(), pAttributes, dwAccess, lpName, pHandle);
  }

  inline HRESULT STDMETHODCALLTYPE D3D11Device::CreateDeviceContextState(
      UINT                     Flags,
      const D3D_FEATURE_LEVEL* pFeatureLevels,
      UINT                     FeatureLevels,
      UINT                     SDKVersion,
      REFIID                   EmulatedInterface,
      D3D_FEATURE_LEVEL*       pChosenFeatureLevel,
      ID3DDeviceContextState** ppContextState) {
    (void)Flags;
    (void)SDKVersion;
    (void)EmulatedInterface;
    if (ppContextState)
      *ppContextState = nullptr;
    if (!pFeatureLevels || !FeatureLevels)
      return E_INVALIDARG;

    // The first requested level the hardware supports (a context state may
    // ask for more than the device was made with).
    const D3D_FEATURE_LEVEL supported = maxFeatureLevel();
    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL(0);
    for (UINT i = 0; i < FeatureLevels; i++) {
      switch (pFeatureLevels[i]) {
        case D3D_FEATURE_LEVEL_12_2: case D3D_FEATURE_LEVEL_12_1: case D3D_FEATURE_LEVEL_12_0:
        case D3D_FEATURE_LEVEL_11_1: case D3D_FEATURE_LEVEL_11_0: case D3D_FEATURE_LEVEL_10_1:
        case D3D_FEATURE_LEVEL_10_0: case D3D_FEATURE_LEVEL_9_3: case D3D_FEATURE_LEVEL_9_2:
        case D3D_FEATURE_LEVEL_9_1:
          break;
        default:
          return E_INVALIDARG;
      }
    }
    for (UINT i = 0; i < FeatureLevels; i++) {
      if (pFeatureLevels[i] <= supported) {
        chosen = pFeatureLevels[i];
        break;
      }
    }
    if (!chosen)
      return E_INVALIDARG;
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = chosen;
    if (!ppContextState)
      return S_FALSE;

    *ppContextState = new D3D11DeviceContextState(this);
    return S_OK;
  }

} // namespace dxup

#endif // _WIN32
