#pragma once

// Direct3D 9 (and 9Ex) on the legacy core (src/legacy): the interface,
// the device and its objects. The device keeps the state the core does
// not (bindings as COM objects, state blocks, swap chains); drawing,
// resources and shaders are the core's.
//
// Objects count references as Direct3D 9 does: the application's count,
// and the device's own while it holds them bound (never visible to the
// application). Surfaces and volumes of textures, and back buffers of
// swap chains, count on their container.

#include <intrin.h>
#include <windows.h>
#include <d3d9.h>

#include "../legacy/legacy_device.h"
#include "../legacy/legacy_gdi.h"
#include "d3d9_worker.h"

#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace dxup::d3d9 {

  class Interface;
  class Device;
  class SwapChain;

  // Reports a method the layer does not implement, once per name.
  void logUnsupported(const char* what);
  // A call of the game that failed: each kind once (64 in all) - games
  // leave out what they could not create, which shows as missing objects.
  void logFailedCall(HRESULT hr, const char* format, ...);
  // A format as D3D9 names it (FOURCC codes as their letters).
  std::string formatName(D3DFORMAT format);

  // ---- Reference counting ----

  // Objects alive while the application or the device holds them. Both
  // counts are one atomic (public in the low half, private in the high
  // one), so the last release of either destroys the object once.
  class RefCounted {
  public:
    virtual ~RefCounted() = default;
    virtual void addRefPrivate() { m_refs.fetch_add(kPrivateOne); }
    virtual void releasePrivate() { releaseHold(); }
    // Device::hold, on the device's thread only: the frame its held set
    // last saw the object bound (0: not in the set).
    uint32_t heldEpoch = 0;
    // What a binding of it gives the core (textures: their legacy::Texture,
    // buffers their legacy::Buffer) and its flags (index buffers: 1 for
    // 32-bit indices), next to heldEpoch: binding reads one cache line of
    // the object.
    void* boundCore = nullptr;
    uint32_t boundFlags = 0;
    // Objects the application let go of while a held set keeps them, since
    // Device::releaseAbandoned last looked.
    static std::atomic<uint32_t> s_abandoned;
    bool abandoned() const { return !publicRefs(); }
  protected:
    static constexpr uint64_t kPrivateOne = uint64_t(1) << 32;
    ULONG addRefPublic() {
      const ULONG count = ULONG(m_refs.fetch_add(1) & 0xffffffffu) + 1;
      if (count == 1)
        onRevived();
      return count;
    }
    ULONG releasePublic() {
      // The last public reference turns into a private one: held while
      // letting go of what it holds, which may release it.
      uint64_t refs = m_refs.load();
      uint64_t next;
      do {
        next = (refs & 0xffffffffu) == 1 ? refs - 1 + kPrivateOne : refs - 1;
      } while (!m_refs.compare_exchange_weak(refs, next));
      const ULONG count = ULONG(refs & 0xffffffffu) - 1;
      if (count == 0) {
        if (heldEpoch)
          s_abandoned.fetch_add(1, std::memory_order_relaxed);
        onPublicReleased();
        releaseHold();
      }
      return count;
    }
    ULONG publicRefs() const { return ULONG(m_refs.load() & 0xffffffffu); }
    virtual void onRevived() {}
    virtual void onPublicReleased() {}
    virtual void destroy() { delete this; }
  private:
    void releaseHold() {
      if (m_refs.fetch_sub(kPrivateOne) == kPrivateOne)
        destroy();
    }
    std::atomic<uint64_t> m_refs{0};
  };

  // Holds a device-side reference to an object (bindings).
  template<typename T>
  class Bound {
  public:
    Bound() = default;
    Bound(const Bound&) = delete;
    Bound& operator=(const Bound&) = delete;
    ~Bound() { reset(); }
    void set(T* object) {
      if (object == m_object)
        return;
      if (object) object->addRefPrivate();
      if (m_object) m_object->releasePrivate();
      m_object = object;
    }
    void reset() { set(nullptr); }
    T* get() const { return m_object; }
    T* operator->() const { return m_object; }
    explicit operator bool() const { return m_object != nullptr; }
  private:
    T* m_object = nullptr;
  };

  // A binding whose private reference the device's held set keeps
  // (Device::hold): objects bound again and again (shaders, buffers draw by
  // draw) take no reference count each time.
  template<typename T>
  class Held {
  public:
    // Whether the binding changed (the caller holds the new object then).
    bool set(T* object) {
      if (object == m_object)
        return false;
      m_object = object;
      return true;
    }
    void reset() { m_object = nullptr; }
    T* get() const { return m_object; }
    T* operator->() const { return m_object; }
    explicit operator bool() const { return m_object != nullptr; }
  private:
    T* m_object = nullptr;
  };

  // SetPrivateData storage.
  class PrivateData {
  public:
    ~PrivateData() { clear(); }
    HRESULT set(REFGUID guid, const void* data, DWORD size, DWORD flags);
    HRESULT get(REFGUID guid, void* data, DWORD* size);
    HRESULT free(REFGUID guid);
  private:
    void clear();
    struct Entry {
      std::vector<uint8_t> data;
      IUnknown* object = nullptr;
    };
    std::map<GUID, Entry, bool(*)(const GUID&, const GUID&)> m_entries{ [](const GUID& a, const GUID& b) {
      return std::memcmp(&a, &b, sizeof(GUID)) < 0; } };
  };

  // ---- Resources ----

  template<typename Base>
  class Resource : public Base, public RefCounted {
  public:
    // owned: a container's child or the device's own, holding no reference
    // to the device (which would keep it alive forever).
    explicit Resource(Device* device, D3DPOOL pool = D3DPOOL_DEFAULT, bool owned = false);
    ~Resource() override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** device) override;
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, const void* data, DWORD size, DWORD flags) override {
      return m_privateData.set(guid, data, size, flags);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, void* data, DWORD* size) override {
      return m_privateData.get(guid, data, size);
    }
    HRESULT STDMETHODCALLTYPE FreePrivateData(REFGUID guid) override { return m_privateData.free(guid); }
    DWORD STDMETHODCALLTYPE SetPriority(DWORD priority) { const DWORD old = m_priority; m_priority = priority; return old; }
    DWORD STDMETHODCALLTYPE GetPriority() { return m_priority; }
    void STDMETHODCALLTYPE PreLoad() {}
    D3DPOOL pool() const { return m_pool; }
    Device* device() const { return m_device; }
  protected:
    Device*     m_device;
    D3DPOOL     m_pool;
    bool        m_owned;
    DWORD       m_priority = 0;
    PrivateData m_privateData;
  };

  class BaseTexture;

  // A surface: a subresource of a texture, a back buffer, or alone.
  class Surface final : public Resource<IDirect3DSurface9> {
  public:
    // container: the texture or swap chain counting for it, or null.
    Surface(Device* device, D3DPOOL pool, std::shared_ptr<legacy::Texture> texture, uint32_t subresource,
            IUnknown* container, RefCounted* containerRef, DWORD usage, D3DMULTISAMPLE_TYPE multisample, DWORD quality,
            bool owned = false);
    void addRefPrivate() override { if (m_containerRef) m_containerRef->addRefPrivate(); else RefCounted::addRefPrivate(); }
    void releasePrivate() override { if (m_containerRef) m_containerRef->releasePrivate(); else RefCounted::releasePrivate(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_SURFACE; }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** container) override;
    HRESULT STDMETHODCALLTYPE GetDesc(D3DSURFACE_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE LockRect(D3DLOCKED_RECT* locked, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect() override;
    HRESULT STDMETHODCALLTYPE GetDC(HDC* dc) override;
    HRESULT STDMETHODCALLTYPE ReleaseDC(HDC dc) override;

    legacy::Texture* texture() const { return m_texture.get(); }
    const std::shared_ptr<legacy::Texture>& sharedTexture() const { return m_texture; }
    uint32_t subresource() const { return m_subresource; }
    D3DFORMAT format() const { return D3DFORMAT(m_texture->desc().format); }
    UINT width() const { return m_texture->width(m_subresource); }
    UINT height() const { return m_texture->height(m_subresource); }
    D3DMULTISAMPLE_TYPE multisample() const { return m_multisample; }
    DWORD usage() const { return m_usage; }
    bool isContained() const { return m_container != nullptr; }
    // The container's surfaces live as long as it does.
    void destroyContained() { delete this; }
    // References of the application (also those counted on the container).
    bool heldByApplication() const { return m_container ? m_containedRefs.load() > 0 : publicRefs() > 0; }

  private:
    // The device's own surfaces (its depth buffer) are deleted by it.
    void destroy() override { if (!m_owned || m_container) delete this; }
    std::shared_ptr<legacy::Texture> m_texture;
    uint32_t            m_subresource;
    IUnknown*           m_container;
    RefCounted*         m_containerRef;
    std::atomic<LONG>   m_containedRefs{0};
    DWORD               m_usage;
    D3DMULTISAMPLE_TYPE m_multisample;
    DWORD               m_quality;
    bool                m_locked = false;
    // Between GetDC and ReleaseDC.
    std::unique_ptr<legacy::GdiCanvas> m_canvas;
  };

  class Volume final : public Resource<IDirect3DVolume9> {
  public:
    Volume(Device* device, std::shared_ptr<legacy::Texture> texture, uint32_t level, IUnknown* container,
           RefCounted* containerRef);
    void addRefPrivate() override { m_containerRef->addRefPrivate(); }
    void releasePrivate() override { m_containerRef->releasePrivate(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return m_container->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return m_container->Release(); }
    HRESULT STDMETHODCALLTYPE GetContainer(REFIID riid, void** container) override;
    HRESULT STDMETHODCALLTYPE GetDesc(D3DVOLUME_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE LockBox(D3DLOCKED_BOX* locked, const D3DBOX* box, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockBox() override;
  private:
    std::shared_ptr<legacy::Texture> m_texture;
    uint32_t  m_level;
    IUnknown* m_container;
    RefCounted* m_containerRef;
  };

  // What 2D, cube and volume textures share.
  class BaseTexture {
  public:
    virtual ~BaseTexture() = default;
    legacy::Texture* texture() const { return m_texture.get(); }
    const std::shared_ptr<legacy::Texture>& sharedTexture() const { return m_texture; }
    virtual void addRefPrivateTexture() = 0;
    virtual void releasePrivateTexture() = 0;
    virtual RefCounted& refCounted() = 0;
  protected:
    std::shared_ptr<legacy::Texture> m_texture;
    DWORD m_usage = 0;
    DWORD m_lod = 0;
    D3DTEXTUREFILTERTYPE m_autoGenFilter = D3DTEXF_LINEAR;
  };

  template<typename Base>
  class TextureCommon : public Resource<Base>, public BaseTexture {
  public:
    TextureCommon(Device* device, D3DPOOL pool) : Resource<Base>(device, pool) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return this->addRefPublic(); }
    ULONG STDMETHODCALLTYPE Release() override { return this->releasePublic(); }
    DWORD STDMETHODCALLTYPE SetLOD(DWORD lod) override;
    DWORD STDMETHODCALLTYPE GetLOD() override { return m_lod; }
    DWORD STDMETHODCALLTYPE GetLevelCount() override;
    HRESULT STDMETHODCALLTYPE SetAutoGenFilterType(D3DTEXTUREFILTERTYPE type) override { m_autoGenFilter = type; return D3D_OK; }
    D3DTEXTUREFILTERTYPE STDMETHODCALLTYPE GetAutoGenFilterType() override { return m_autoGenFilter; }
    void STDMETHODCALLTYPE GenerateMipSubLevels() override;
    void addRefPrivateTexture() override { this->addRefPrivate(); }
    void releasePrivateTexture() override { this->releasePrivate(); }
    RefCounted& refCounted() override { return *this; }
  protected:
    // AddDirtyRect/AddDirtyBox: into the source's dirty region UpdateTexture
    // copies (level 0's texels; null box: all of it).
    HRESULT addDirtyRegion(uint32_t face, const legacy::Box* box);
  };

  class Texture2D final : public TextureCommon<IDirect3DTexture9> {
  public:
    Texture2D(Device* device, std::shared_ptr<legacy::Texture> texture, D3DPOOL pool, DWORD usage);
    ~Texture2D() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_TEXTURE; }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE GetSurfaceLevel(UINT level, IDirect3DSurface9** surface) override;
    HRESULT STDMETHODCALLTYPE LockRect(UINT level, D3DLOCKED_RECT* locked, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect(UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyRect(const RECT* rect) override;
    Surface* surface(UINT level) const { return level < m_surfaces.size() ? m_surfaces[level] : nullptr; }
  private:
    std::vector<Surface*> m_surfaces;
  };

  class CubeTexture final : public TextureCommon<IDirect3DCubeTexture9> {
  public:
    CubeTexture(Device* device, std::shared_ptr<legacy::Texture> texture, D3DPOOL pool, DWORD usage);
    ~CubeTexture() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_CUBETEXTURE; }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DSURFACE_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE GetCubeMapSurface(D3DCUBEMAP_FACES face, UINT level, IDirect3DSurface9** surface) override;
    HRESULT STDMETHODCALLTYPE LockRect(D3DCUBEMAP_FACES face, UINT level, D3DLOCKED_RECT* locked, const RECT* rect, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockRect(D3DCUBEMAP_FACES face, UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyRect(D3DCUBEMAP_FACES face, const RECT* rect) override;
  private:
    std::vector<Surface*> m_surfaces;   // face * levels + level
  };

  class VolumeTexture final : public TextureCommon<IDirect3DVolumeTexture9> {
  public:
    VolumeTexture(Device* device, std::shared_ptr<legacy::Texture> texture, D3DPOOL pool, DWORD usage);
    ~VolumeTexture() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VOLUMETEXTURE; }
    HRESULT STDMETHODCALLTYPE GetLevelDesc(UINT level, D3DVOLUME_DESC* desc) override;
    HRESULT STDMETHODCALLTYPE GetVolumeLevel(UINT level, IDirect3DVolume9** volume) override;
    HRESULT STDMETHODCALLTYPE LockBox(UINT level, D3DLOCKED_BOX* locked, const D3DBOX* box, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE UnlockBox(UINT level) override;
    HRESULT STDMETHODCALLTYPE AddDirtyBox(const D3DBOX* box) override;
  private:
    std::vector<Volume*> m_volumes;
  };

  // The legacy texture behind any texture interface.
  BaseTexture* baseTextureOf(IDirect3DBaseTexture9* texture);
  // The same object's reference counts (without BaseTexture's virtual call).
  RefCounted* textureObjectOf(IDirect3DBaseTexture9* texture);

  template<typename Base, typename Desc>
  class BufferCommon : public Resource<Base> {
  public:
    BufferCommon(Device* device, std::unique_ptr<legacy::Buffer> buffer, const Desc& desc);
    ~BufferCommon() override;
    ULONG STDMETHODCALLTYPE AddRef() override { return this->addRefPublic(); }
    ULONG STDMETHODCALLTYPE Release() override { return this->releasePublic(); }
    HRESULT STDMETHODCALLTYPE Lock(UINT offset, UINT size, void** data, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE Unlock() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDesc(Desc* desc) override { if (!desc) return D3DERR_INVALIDCALL; *desc = m_desc; return D3D_OK; }
    legacy::Buffer* buffer() const { return static_cast<legacy::Buffer*>(this->boundCore); }
  protected:
    // The lock as the core makes it (with the worker: once it made what
    // was recorded before).
    HRESULT lockNow(UINT offset, UINT size, void** data, DWORD flags);
    std::unique_ptr<legacy::Buffer> m_buffer;   // boundCore
    Desc m_desc;
    // With the worker thread: the memory locks give (the worker's until a
    // discarding lock gives new memory), and memory made for such locks.
    uint8_t* m_appData = nullptr;
    size_t   m_extraMemory = 0;
  };

  class VertexBuffer final : public BufferCommon<IDirect3DVertexBuffer9, D3DVERTEXBUFFER_DESC> {
  public:
    using BufferCommon::BufferCommon;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_VERTEXBUFFER; }
  };

  class IndexBuffer final : public BufferCommon<IDirect3DIndexBuffer9, D3DINDEXBUFFER_DESC> {
  public:
    using BufferCommon::BufferCommon;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DRESOURCETYPE STDMETHODCALLTYPE GetType() override { return D3DRTYPE_INDEXBUFFER; }
    bool index32() const { return boundFlags != 0; }
  };

  // ---- Device children that are not resources ----

  template<typename Base>
  class DeviceChild : public Base, public RefCounted {
  public:
    // Objects the device keeps for itself (declarations of FVFs) hold it only
    // while the application does: a reference both ways would keep both alive.
    explicit DeviceChild(Device* device, bool keptByDevice = false);
    ~DeviceChild() override;
    ULONG STDMETHODCALLTYPE AddRef() override { return addRefPublic(); }
    ULONG STDMETHODCALLTYPE Release() override { return releasePublic(); }
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** device) override;
  protected:
    void onRevived() override;
    void onPublicReleased() override;
    Device* m_device;
    bool    m_keptByDevice;
  };

  class VertexDeclaration final : public DeviceChild<IDirect3DVertexDeclaration9> {
  public:
    VertexDeclaration(Device* device, const D3DVERTEXELEMENT9* elements, uint32_t fvf = 0, bool keptByDevice = false);
    ~VertexDeclaration() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9* elements, UINT* count) override;
    legacy::VertexDecl* decl() { return m_decl.get(); }
    uint32_t fvf() const { return m_fvf; }
  private:
    std::vector<D3DVERTEXELEMENT9> m_elements;   // with the end element
    std::unique_ptr<legacy::VertexDecl> m_decl;
    uint32_t m_fvf;
  };

  template<typename Base>
  class ShaderObject final : public DeviceChild<Base> {
  public:
    ShaderObject(Device* device, std::shared_ptr<legacy::Shader> shader) : DeviceChild<Base>(device), m_shader(std::move(shader)) {}
    ~ShaderObject() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    HRESULT STDMETHODCALLTYPE GetFunction(void* data, UINT* size) override;
    legacy::Shader* shader() const { return m_shader.get(); }
  private:
    std::shared_ptr<legacy::Shader> m_shader;
  };
  using VertexShader = ShaderObject<IDirect3DVertexShader9>;
  using PixelShader = ShaderObject<IDirect3DPixelShader9>;

  // State blocks hold what they refer to with private references (as the
  // device's bindings: the application's counts stay as Windows' D3D9
  // shows them). setHeld puts an object into a block's slot.
  inline RefCounted* refCountedOf(IDirect3DBaseTexture9* texture) { return textureObjectOf(texture); }
  inline RefCounted* refCountedOf(IDirect3DVertexBuffer9* buffer) { return static_cast<VertexBuffer*>(buffer); }
  inline RefCounted* refCountedOf(IDirect3DIndexBuffer9* buffer) { return static_cast<IndexBuffer*>(buffer); }
  inline RefCounted* refCountedOf(IDirect3DVertexDeclaration9* declaration) {
    return static_cast<VertexDeclaration*>(declaration);
  }
  inline RefCounted* refCountedOf(IDirect3DVertexShader9* shader) { return static_cast<VertexShader*>(shader); }
  inline RefCounted* refCountedOf(IDirect3DPixelShader9* shader) { return static_cast<PixelShader*>(shader); }
  template<typename T>
  void setHeld(T*& slot, T* object) {
    RefCounted* next = object ? refCountedOf(object) : nullptr;
    RefCounted* previous = slot ? refCountedOf(slot) : nullptr;
    if (next) next->addRefPrivate();
    slot = object;
    if (previous) previous->releasePrivate();
  }

  class Query final : public DeviceChild<IDirect3DQuery9> {
  public:
    Query(Device* device, D3DQUERYTYPE type);
    ~Query() override;
    bool valid() const { return m_valid; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    D3DQUERYTYPE STDMETHODCALLTYPE GetType() override { return m_type; }
    DWORD STDMETHODCALLTYPE GetDataSize() override;
    HRESULT STDMETHODCALLTYPE Issue(DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetData(void* data, DWORD size, DWORD flags) override;
  private:
    // With the worker thread: what its polls found, for the application.
    struct Results {
      std::atomic<uint32_t> done{0};       // the issue (m_issues) whose result is here
      std::atomic<bool>     polling{false};
      std::atomic<bool>     failed{false}; // the last poll failed
      uint64_t value = 0;                  // samples, the time, the timestamp frequency
      BOOL     disjoint = FALSE;
      bool     noted = false;              // the worker's: this issue's result counted for glitch reports
    };
    static HRESULT poll(legacy::Device& core, ID3D11Query* query, D3DQUERYTYPE type, UINT flags, Results& results,
                        const void* traced);
    HRESULT resultOf(const Results& results, void* data, DWORD size) const;
    D3DQUERYTYPE m_type;
    bool m_valid = false;
    bool m_issued = false;
    bool m_building = false;      // begun, not yet ended
    bool m_resultNoted = false;   // this issue's result counted for glitch reports
    uint32_t m_issues = 0;        // ends issued
    std::unique_ptr<Results> m_results;   // with the worker
    legacy::Ref<ID3D11Query> m_query;
  };

  // Which states of a kind a state block holds. Its set bits are walked word
  // by word: a recorded block usually holds a handful of the 1300 there are.
  template<size_t N>
  class StateBits {
  public:
    void set(size_t bit) { m_words[bit / 32] |= 1u << (bit % 32); }
    void set() {
      for (size_t word = 0; word < kWords; word++)
        m_words[word] = N - word * 32 >= 32 ? ~0u : (1u << (N % 32)) - 1u;
    }
    bool test(size_t bit) const { return (m_words[bit / 32] >> (bit % 32)) & 1u; }

    // fn(bit) for each set bit, in order.
    template<typename Fn>
    void forEach(Fn&& fn) const {
      for (uint32_t word = 0; word < kWords; word++) {
        for (uint32_t bits = m_words[word]; bits; bits &= bits - 1) {
          unsigned long bit;
          _BitScanForward(&bit, bits);
          fn(word * 32 + uint32_t(bit));
        }
      }
    }

    // fn(first, count) for each run of set bits, in order.
    template<typename Fn>
    void forEachRun(Fn&& fn) const {
      uint32_t first = 0, count = 0;
      forEach([&](uint32_t bit) {
        if (count && bit == first + count) {
          count++;
          return;
        }
        if (count)
          fn(first, count);
        first = bit;
        count = 1;
      });
      if (count)
        fn(first, count);
    }

  private:
    static constexpr size_t kWords = (N + 31) / 32;
    uint32_t m_words[kWords] = {};
  };

  // Everything a state block can hold, and which parts it does.
  struct StateSet {
    std::array<DWORD, 256>  renderStates = {};
    StateBits<256>        renderStatesSet;
    std::array<std::array<DWORD, 33>, 8> stageStates = {};
    std::array<StateBits<33>, 8> stageStatesSet;
    std::array<std::array<DWORD, 14>, legacy::kSamplerCount> samplerStates = {};
    std::array<StateBits<14>, legacy::kSamplerCount> samplerStatesSet;
    std::array<IDirect3DBaseTexture9*, legacy::kSamplerCount> textures = {};
    StateBits<legacy::kSamplerCount> texturesSet;
    struct Stream { IDirect3DVertexBuffer9* buffer = nullptr; UINT offset = 0, stride = 0, frequency = 1; };
    std::array<Stream, 16> streams = {};
    StateBits<16> streamsSet;
    StateBits<16> frequenciesSet;
    IDirect3DIndexBuffer9* indices = nullptr;
    bool indicesSet = false;
    IDirect3DVertexDeclaration9* declaration = nullptr;
    DWORD fvf = 0;
    bool declarationSet = false;   // declaration or FVF
    IDirect3DVertexShader9* vertexShader = nullptr;
    bool vertexShaderSet = false;
    IDirect3DPixelShader9* pixelShader = nullptr;
    bool pixelShaderSet = false;
    std::array<std::array<float, 4>, 256> vsFloats = {}, psFloats = {};
    StateBits<256> vsFloatsSet, psFloatsSet;
    std::array<std::array<int, 4>, 16> vsInts = {}, psInts = {};
    StateBits<16> vsIntsSet, psIntsSet;
    std::array<BOOL, 16> vsBools = {}, psBools = {};
    StateBits<16> vsBoolsSet, psBoolsSet;
    std::map<uint32_t, D3DMATRIX> transforms;
    D3DMATERIAL9 material = {};
    bool materialSet = false;
    std::map<uint32_t, D3DLIGHT9> lights;
    std::map<uint32_t, BOOL> lightEnables;
    D3DVIEWPORT9 viewport = {};
    bool viewportSet = false;
    RECT scissor = {};
    bool scissorSet = false;
    std::array<std::array<float, 4>, 6> clipPlanes = {};
    StateBits<6> clipPlanesSet;
  };

  class StateBlock final : public DeviceChild<IDirect3DStateBlock9> {
  public:
    // type: D3DSBT_ALL, PIXELSTATE, VERTEXSTATE; 0 for recorded blocks.
    StateBlock(Device* device, D3DSTATEBLOCKTYPE type);
    ~StateBlock() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    HRESULT STDMETHODCALLTYPE Capture() override;
    HRESULT STDMETHODCALLTYPE Apply() override;
    StateSet& set() { return m_set; }
    // Holds the objects it refers to (privately).
    void retain();
    void releaseObjects();
  private:
    StateSet m_set;
  };

  // ---- Swap chains ----

  class SwapChain final : public IDirect3DSwapChain9Ex, public RefCounted {
  public:
    SwapChain(Device* device, const D3DPRESENT_PARAMETERS& params, bool implicit);
    ~SwapChain() override;
    // The implicit swap chain counts on the device.
    void addRefPrivate() override;
    void releasePrivate() override;
    bool valid() const { return !m_backBuffers.empty(); }
    // Reset: the same swap chain with new back buffers (none when they
    // cannot be made). Old ones the application holds (Direct3D 9Ex) go
    // into retired, the device's to delete.
    void reset(const D3DPRESENT_PARAMETERS& params, std::vector<Surface*>& retired);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* sourceRect, const RECT* destRect, HWND window,
                                      const RGNDATA* dirty, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(IDirect3DSurface9* destination) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** buffer) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(D3DRASTER_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(D3DDISPLAYMODE* mode) override;
    HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9** device) override;
    HRESULT STDMETHODCALLTYPE GetPresentParameters(D3DPRESENT_PARAMETERS* params) override;
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override;
    HRESULT STDMETHODCALLTYPE GetPresentStats(D3DPRESENTSTATS* stats) override;
    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(D3DDISPLAYMODEEX* mode, D3DDISPLAYROTATION* rotation) override;

    Surface* backBuffer(UINT index = 0) const { return index < m_backBuffers.size() ? m_backBuffers[index] : nullptr; }
    // The application holds a back buffer, or the swap chain itself.
    bool buffersHeld() const {
      for (Surface* surface : m_backBuffers)
        if (surface->heldByApplication())
          return true;
      return false;
    }
    bool heldByApplication() const { return (m_implicit ? m_appRefs.load() > 0 : publicRefs() > 0) || buffersHeld(); }
    const D3DPRESENT_PARAMETERS& params() const { return m_params; }
    HWND window() const { return m_params.hDeviceWindow; }
    void setGammaRamp(const D3DGAMMARAMP& ramp) { m_gamma = ramp; }
    const D3DGAMMARAMP& gammaRamp() const { return m_gamma; }
  private:
    // Fills in the parameters' defaults and makes the back buffers.
    void createBuffers(const D3DPRESENT_PARAMETERS& params);
    void destroyBuffers();
    Device* m_device;
    bool m_implicit;
    D3DPRESENT_PARAMETERS m_params;
    std::vector<Surface*> m_backBuffers;
    std::shared_ptr<legacy::Texture> m_resolved;   // multisampled back buffers before presenting
    D3DGAMMARAMP m_gamma = {};
    UINT m_presentCount = 0;
    std::atomic<LONG> m_appRefs{0};   // the implicit swap chain's, counted on the device
  };

  // ---- The device ----

  class Device final : public IDirect3DDevice9Ex, public RefCounted {
  public:
    Device(Interface* parent, UINT adapter, D3DDEVTYPE type, HWND focusWindow, DWORD behavior, bool ex);
    ~Device() override;
    HRESULT init(D3DPRESENT_PARAMETERS* params, D3DDISPLAYMODEEX* fullscreenMode);

    legacy::Device* core() const { return m_core.get(); }

    // ---- The worker thread (d3d9.workerThread, see d3d9_worker.h) ----
    Worker* worker() const { return m_worker.get(); }
    // The worker while it records calls (null: they are made at once).
    Worker* recorder() const { return m_recorder; }
    // Calls are recorded, or may be later (d3d9.workerThread auto).
    bool mayRecord() const { return m_worker || m_autoWorker; }
    // fn(core), recorded for the worker or made now.
    template<typename Fn>
    __forceinline void run(Fn&& fn) {
      if (Worker* worker = m_recorder)
        worker->emit(std::forward<Fn>(fn));
      else
        fn(*m_core);
    }
    // fn(core, data): data a copy of bytes from source when recorded.
    template<typename Fn>
    void runData(const void* source, size_t bytes, Fn&& fn) {
      if (Worker* worker = m_recorder)
        worker->emitData(source, bytes, std::forward<Fn>(fn));
      else
        fn(*m_core, static_cast<const uint8_t*>(source));
    }
    // The core to the caller alone, for calls that read what it holds, wait
    // for it or lock memory it reads: the worker makes what was recorded
    // first, and calls are made at once until the scope ends. Locks the
    // device when multithreaded. why: for the statistics of waits.
    class Direct {
    public:
      Direct(Device* device, const char* why);
      ~Direct();
      Direct(const Direct&) = delete;
      Direct& operator=(const Direct&) = delete;
    private:
      Device* m_device;
      Worker* m_recorder;
      bool    m_locked;
    };
    // Legacy objects go once the worker made the calls recorded before them
    // (without it: now).
    template<typename T>
    void retire(T* object) {
      if (!object)
        return;
      if (m_worker)
        m_worker->retire([](void* p) { delete static_cast<T*>(p); }, object);
      else
        delete object;
    }
    void retireCom(IUnknown* object) {
      if (!object)
        return;
      if (m_worker)
        m_worker->retire([](void* p) { static_cast<IUnknown*>(p)->Release(); }, object);
      else
        object->Release();
    }
    // A legacy texture deleted through retire.
    std::shared_ptr<legacy::Texture> makeTexture(const legacy::TextureDesc& desc);
    // After a Present was recorded (the worker: the application stays a
    // frame ahead at most).
    void endFrame();

    std::recursive_mutex& mutex() { return m_mutex; }
    bool multithreaded() const { return (m_behavior & D3DCREATE_MULTITHREADED) != 0; }
    bool ex() const { return m_ex; }
    HWND focusWindow() const { return m_focusWindow; }
    // DXUP's D3D11 device under the core was removed (lost work).
    bool removed() const { return m_core && FAILED(m_core->d3d11()->GetDeviceRemovedReason()); }
    ULONG addRefInternal() { return addRefPublic(); }
    ULONG releaseInternal() { return releasePublic(); }
    // State blocks being recorded take what is set.
    StateSet* recording() { return m_recording ? &m_recording->set() : nullptr; }
    D3DCAPS9 caps() const;
    void applyState(const StateSet& set);
    void captureState(StateSet& set);
    // Lights set or enabled (others do not exist: GetLight fails, state
    // blocks leave them out).
    bool lightExists(DWORD index) const { return index < m_lightSet.size() && m_lightSet[index]; }
    const std::vector<bool>& lightsSet() const { return m_lightSet; }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return addRefPublic(); }
    ULONG STDMETHODCALLTYPE Release() override { return releasePublic(); }

    // IDirect3DDevice9
    HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override;
    UINT STDMETHODCALLTYPE GetAvailableTextureMem() override;
    HRESULT STDMETHODCALLTYPE EvictManagedResources() override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9** d3d) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9* caps) override;
    HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT swapChain, D3DDISPLAYMODE* mode) override;
    HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS* params) override;
    HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT x, UINT y, IDirect3DSurface9* bitmap) override;
    void STDMETHODCALLTYPE SetCursorPosition(int x, int y, DWORD flags) override;
    BOOL STDMETHODCALLTYPE ShowCursor(BOOL show) override;
    HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS* params, IDirect3DSwapChain9** swapChain) override;
    HRESULT STDMETHODCALLTYPE GetSwapChain(UINT index, IDirect3DSwapChain9** swapChain) override;
    UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return 1; }
    HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS* params) override;
    HRESULT STDMETHODCALLTYPE Present(const RECT* sourceRect, const RECT* destRect, HWND window, const RGNDATA* dirty) override;
    HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT swapChain, UINT index, D3DBACKBUFFER_TYPE type, IDirect3DSurface9** buffer) override;
    HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT swapChain, D3DRASTER_STATUS* status) override;
    HRESULT STDMETHODCALLTYPE SetDialogBoxMode(BOOL) override { return D3D_OK; }
    void STDMETHODCALLTYPE SetGammaRamp(UINT swapChain, DWORD flags, const D3DGAMMARAMP* ramp) override;
    void STDMETHODCALLTYPE GetGammaRamp(UINT swapChain, D3DGAMMARAMP* ramp) override;
    HRESULT STDMETHODCALLTYPE CreateTexture(UINT width, UINT height, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                            IDirect3DTexture9** texture, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT width, UINT height, UINT depth, UINT levels, DWORD usage, D3DFORMAT format,
                                                  D3DPOOL pool, IDirect3DVolumeTexture9** texture, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT edge, UINT levels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                                IDirect3DCubeTexture9** texture, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
                                                 IDirect3DVertexBuffer9** buffer, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                                IDirect3DIndexBuffer9** buffer, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE multisample,
                                                 DWORD quality, BOOL lockable, IDirect3DSurface9** surface, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE multisample,
                                                        DWORD quality, BOOL discard, IDirect3DSurface9** surface, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* destination,
                                            const POINT* destPoint) override;
    HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9* source, IDirect3DBaseTexture9* destination) override;
    HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9* renderTarget, IDirect3DSurface9* destination) override;
    HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT swapChain, IDirect3DSurface9* destination) override;
    HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9* source, const RECT* sourceRect, IDirect3DSurface9* destination,
                                          const RECT* destRect, D3DTEXTUREFILTERTYPE filter) override;
    HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9* surface, const RECT* rect, D3DCOLOR color) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool,
                                                          IDirect3DSurface9** surface, HANDLE* shared) override;
    HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD index, IDirect3DSurface9* surface) override;
    HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD index, IDirect3DSurface9** surface) override;
    HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9* surface) override;
    HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9** surface) override;
    HRESULT STDMETHODCALLTYPE BeginScene() override;
    // Whether a scene began since the last call.
    bool takeScene() { return std::exchange(m_sceneSinceShown, false); }
    HRESULT STDMETHODCALLTYPE EndScene() override;
    HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) override;
    HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX* matrix) override;
    HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE state, D3DMATRIX* matrix) override;
    HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX* matrix) override;
    HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9* viewport) override;
    HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9* viewport) override;
    HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9* material) override;
    HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9* material) override;
    HRESULT STDMETHODCALLTYPE SetLight(DWORD index, const D3DLIGHT9* light) override;
    HRESULT STDMETHODCALLTYPE GetLight(DWORD index, D3DLIGHT9* light) override;
    HRESULT STDMETHODCALLTYPE LightEnable(DWORD index, BOOL enable) override;
    HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD index, BOOL* enable) override;
    HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD index, const float* plane) override;
    HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD index, float* plane) override;
    HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE state, DWORD value) override;
    HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE state, DWORD* value) override;
    HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE type, IDirect3DStateBlock9** block) override;
    HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
    HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9** block) override;
    HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9* status) override;
    HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9* status) override;
    HRESULT STDMETHODCALLTYPE GetTexture(DWORD stage, IDirect3DBaseTexture9** texture) override;
    HRESULT STDMETHODCALLTYPE SetTexture(DWORD stage, IDirect3DBaseTexture9* texture) override;
    HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD* value) override;
    HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD stage, D3DTEXTURESTAGESTATETYPE type, DWORD value) override;
    HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD* value) override;
    HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value) override;
    HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD* passes) override;
    HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT palette, const PALETTEENTRY* entries) override;
    HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT palette, PALETTEENTRY* entries) override;
    HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT palette) override { m_currentPalette = palette; return D3D_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT* palette) override;
    HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT* rect) override;
    HRESULT STDMETHODCALLTYPE GetScissorRect(RECT* rect) override;
    HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(BOOL software) override { m_softwareVertexProcessing = software; return D3D_OK; }
    BOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return m_softwareVertexProcessing; }
    HRESULT STDMETHODCALLTYPE SetNPatchMode(float segments) override { m_nPatchSegments = segments; return D3D_OK; }
    float STDMETHODCALLTYPE GetNPatchMode() override { return m_nPatchSegments; }
    HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE type, UINT startVertex, UINT primitiveCount) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(D3DPRIMITIVETYPE type, INT baseVertex, UINT minIndex, UINT numVertices,
                                                   UINT startIndex, UINT primitiveCount) override;
    HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(D3DPRIMITIVETYPE type, UINT primitiveCount, const void* data, UINT stride) override;
    HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE type, UINT minIndex, UINT numVertices, UINT primitiveCount,
                                                     const void* indices, D3DFORMAT indexFormat, const void* vertices,
                                                     UINT stride) override;
    HRESULT STDMETHODCALLTYPE ProcessVertices(UINT srcStart, UINT destIndex, UINT count, IDirect3DVertexBuffer9* destination,
                                              IDirect3DVertexDeclaration9* declaration, DWORD flags) override;
    HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9* elements, IDirect3DVertexDeclaration9** declaration) override;
    HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9* declaration) override;
    HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9** declaration) override;
    HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override;
    HRESULT STDMETHODCALLTYPE GetFVF(DWORD* fvf) override;
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD* function, IDirect3DVertexShader9** shader) override;
    HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9* shader) override;
    HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9** shader) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT start, const float* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT start, float* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT start, const int* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT start, int* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT start, const BOOL* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT start, BOOL* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE SetStreamSource(UINT stream, IDirect3DVertexBuffer9* buffer, UINT offset, UINT stride) override;
    HRESULT STDMETHODCALLTYPE GetStreamSource(UINT stream, IDirect3DVertexBuffer9** buffer, UINT* offset, UINT* stride) override;
    HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT stream, UINT setting) override;
    HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT stream, UINT* setting) override;
    HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9* indices) override;
    HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9** indices) override;
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD* function, IDirect3DPixelShader9** shader) override;
    HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9* shader) override;
    HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9** shader) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT start, const float* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT start, float* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT start, const int* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT start, int* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT start, const BOOL* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT start, BOOL* data, UINT count) override;
    HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT, const float*, const D3DRECTPATCH_INFO*) override;
    HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT, const float*, const D3DTRIPATCH_INFO*) override;
    HRESULT STDMETHODCALLTYPE DeletePatch(UINT) override;
    HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE type, IDirect3DQuery9** query) override;

    // IDirect3DDevice9Ex
    HRESULT STDMETHODCALLTYPE SetConvolutionMonoKernel(UINT, UINT, float*, float*) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE ComposeRects(IDirect3DSurface9*, IDirect3DSurface9*, IDirect3DVertexBuffer9*, UINT,
                                           IDirect3DVertexBuffer9*, D3DCOMPOSERECTSOP, int, int) override;
    HRESULT STDMETHODCALLTYPE PresentEx(const RECT* sourceRect, const RECT* destRect, HWND window, const RGNDATA* dirty,
                                        DWORD flags) override;
    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* priority) override;
    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT priority) override;
    HRESULT STDMETHODCALLTYPE WaitForVBlank(UINT swapChain) override;
    HRESULT STDMETHODCALLTYPE CheckResourceResidency(IDirect3DResource9**, UINT32) override { return D3D_OK; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override;
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* latency) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceState(HWND) override { return removed() ? D3DERR_DEVICEREMOVED : D3D_OK; }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetEx(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE multisample,
                                                   DWORD quality, BOOL lockable, IDirect3DSurface9** surface, HANDLE* shared,
                                                   DWORD usage) override;
    HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurfaceEx(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool,
                                                            IDirect3DSurface9** surface, HANDLE* shared, DWORD usage) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilSurfaceEx(UINT width, UINT height, D3DFORMAT format,
                                                          D3DMULTISAMPLE_TYPE multisample, DWORD quality, BOOL discard,
                                                          IDirect3DSurface9** surface, HANDLE* shared, DWORD usage) override;
    HRESULT STDMETHODCALLTYPE ResetEx(D3DPRESENT_PARAMETERS* params, D3DDISPLAYMODEEX* fullscreenMode) override;
    HRESULT STDMETHODCALLTYPE GetDisplayModeEx(UINT swapChain, D3DDISPLAYMODEEX* mode, D3DDISPLAYROTATION* rotation) override;

  private:
    void onPublicReleased() override;
    HRESULT createSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool, DWORD usage, D3DMULTISAMPLE_TYPE multisample,
                          DWORD quality, IDirect3DSurface9** surface);
    HRESULT resetSwapChain(D3DPRESENT_PARAMETERS* params);
    void resetState();
    // Full screen: the window covers its monitor without a frame (its
    // style and extended style kept); windowed: they come back.
    void applyFullscreen(const D3DPRESENT_PARAMETERS& params);
    void restoreWindow();
    void markLight(DWORD index);
    legacy::PrimitiveType primitive(D3DPRIMITIVETYPE type) const { return legacy::PrimitiveType(type); }
    // StretchRect's work on the core (validated by the caller).
    void stretch(legacy::Device& core, legacy::Texture* s, uint32_t srcSub, legacy::Texture* d, uint32_t dstSub,
                 const RECT& sr, const RECT& dr, bool linear);
    void noteDirect(const char* why);

    Interface*                      m_parent;
    UINT                            m_adapter;
    D3DDEVTYPE                      m_deviceType;
    HWND                            m_focusWindow;
    DWORD                           m_behavior;
    bool                            m_ex;
    std::recursive_mutex            m_mutex;
    std::unique_ptr<legacy::Device> m_core;
    std::unique_ptr<Worker>         m_worker;
    Worker*                         m_recorder = nullptr;   // m_worker but in Direct scopes
    // d3d9.workerThread auto: the worker starts once the game's draws take
    // long, timed in one of four frames.
    bool                            m_autoWorker = false;
    bool                            m_timeDraws = false;   // this frame
    uint32_t                        m_draws = 0, m_countedFrames = 0, m_longFrames = 0;   // since the last look
    double                          m_drawMs = 0.0;
    uint64_t                        m_drawTicks = 0, m_frameStart = 0;   // of the timed frame
    int64_t                         m_frameQpc = 0;
    // A draw call's time, in a frame that is timed.
    struct DrawTimer {
      Device* device;
      uint64_t start;
      explicit DrawTimer(Device* d) : device(d), start(d->m_timeDraws ? __rdtsc() : 0) {}
      ~DrawTimer() {
        if (start) {
          device->m_drawTicks += __rdtsc() - start;
          device->m_draws++;
        }
      }
    };
    void startWorker(const char* why);
    void considerWorker();
    // Waits for the worker (Direct) by cause, logged now and then.
    std::vector<std::pair<const char*, uint32_t>> m_directWaits;
    uint32_t                        m_framesSinceWaits = 0;
    uint32_t                        m_waitReports = 0;
    // StretchRect's resolve target for multisampled sources it cannot
    // resolve into the destination, kept for the next of that size.
    std::shared_ptr<legacy::Texture> m_resolveTarget;
    SwapChain*                      m_swapChain = nullptr;   // implicit
    Surface*                        m_autoDepthStencil = nullptr;
    // Back buffers and depth buffers replaced by Reset that the application
    // still held (Direct3D 9Ex).
    std::vector<Surface*>           m_retiredSurfaces;
    // The window's style and extended style before full screen, and those
    // full screen gave it.
    HWND                            m_savedWindow = nullptr;
    LONG                            m_savedStyle = 0;
    LONG                            m_savedExStyle = 0;
    LONG                            m_fullscreenStyle = 0;
    LONG                            m_fullscreenExStyle = 0;
    std::vector<bool>               m_lightSet;

    // Bindings
    std::array<Bound<Surface>, legacy::kMaxRenderTargets> m_renderTargets;
    Bound<Surface>                  m_depthStencil;
    std::array<IDirect3DBaseTexture9*, legacy::kSamplerCount> m_textures = {};
    std::array<RefCounted*, legacy::kSamplerCount> m_textureObjects = {};   // the same (held)
    struct Stream { Held<VertexBuffer> buffer; UINT offset = 0, stride = 0, frequency = 1; };
    std::array<Stream, 16>          m_streams;
    Held<IndexBuffer>               m_indices;
    Held<VertexDeclaration>         m_declaration;
    DWORD                           m_fvf = 0;
    std::map<DWORD, VertexDeclaration*> m_fvfDeclarations;
    // The last format SetFVF looked up (Direct3D 8's SetVertexShader names
    // its format before each draw).
    DWORD                           m_lastFvf = 0;
    VertexDeclaration*              m_lastFvfDeclaration = nullptr;
    Held<VertexShader>              m_vertexShader;
    Held<PixelShader>               m_pixelShader;
    // Private references to what draws bound (textures, buffers, shaders,
    // declarations): taken when an object is first bound, given back at a
    // Present when it was neither bound nor used in the frame before.
    std::vector<RefCounted*>        m_held;
    std::vector<RefCounted*>        m_heldReleasing;
    uint32_t                        m_heldEpoch = 1;
    void hold(RefCounted* object) {
      if (object->heldEpoch) {
        object->heldEpoch = m_heldEpoch;
        return;
      }
      object->addRefPrivate();
      object->heldEpoch = m_heldEpoch;
      m_held.push_back(object);
    }
  public:
    // At a Present (all: when bindings are cleared).
    void releaseHeld(bool all);
    // Before something of bytes is created: what the application let go of
    // since the last Present goes now. Games loading a level show nothing
    // for seconds, and the old one's memory was kept beside the new one's.
    void reclaim(uint64_t bytes) {
      const uint32_t count = RefCounted::s_abandoned.load(std::memory_order_relaxed);
      if (bytes >= (1u << 20) || count >= 64)
        reclaimNow(count != 0);
    }
    void reclaimNow(bool abandoned);
    void releaseAbandoned();
  private:
    StateBlock*                     m_recording = nullptr;
    D3DCLIPSTATUS9                  m_clipStatus = {};
    UINT                            m_currentPalette = 0;
    std::map<UINT, std::array<PALETTEENTRY, 256>> m_palettes;
    BOOL                            m_softwareVertexProcessing = FALSE;
    float                           m_nPatchSegments = 0.0f;
    INT                             m_gpuThreadPriority = 0;
    UINT                            m_maximumFrameLatency = 3;
    bool                            m_inScene = false;
    bool                            m_sceneSinceShown = false;
    std::array<std::array<float, 4>, 6> m_clipPlanes = {};
    // Cursor
    HCURSOR                         m_cursor = nullptr;
    bool                            m_cursorShown = false;
  };

  // ---- The interface ----

  class Interface final : public IDirect3D9Ex {
  public:
    explicit Interface(bool ex);
    ~Interface();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void*) override { return D3D_OK; }
    UINT STDMETHODCALLTYPE GetAdapterCount() override;
    HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER9* identifier) override;
    UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT adapter, D3DFORMAT format) override;
    HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT adapter, D3DFORMAT format, UINT mode, D3DDISPLAYMODE* displayMode) override;
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT adapter, D3DDISPLAYMODE* mode) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT adapter, D3DDEVTYPE type, D3DFORMAT displayFormat, D3DFORMAT backBufferFormat,
                                              BOOL windowed) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT adapter, D3DDEVTYPE type, D3DFORMAT adapterFormat, DWORD usage,
                                                D3DRESOURCETYPE resourceType, D3DFORMAT format) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT adapter, D3DDEVTYPE type, D3DFORMAT format, BOOL windowed,
                                                         D3DMULTISAMPLE_TYPE multisample, DWORD* qualityLevels) override;
    HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT adapter, D3DDEVTYPE type, D3DFORMAT adapterFormat,
                                                     D3DFORMAT renderTargetFormat, D3DFORMAT depthStencilFormat) override;
    HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT adapter, D3DDEVTYPE type, D3DFORMAT source,
                                                          D3DFORMAT target) override;
    HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT adapter, D3DDEVTYPE type, D3DCAPS9* caps) override;
    HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT adapter) override;
    HRESULT STDMETHODCALLTYPE CreateDevice(UINT adapter, D3DDEVTYPE type, HWND focusWindow, DWORD behavior,
                                           D3DPRESENT_PARAMETERS* params, IDirect3DDevice9** device) override;
    // IDirect3D9Ex
    UINT STDMETHODCALLTYPE GetAdapterModeCountEx(UINT adapter, const D3DDISPLAYMODEFILTER* filter) override;
    HRESULT STDMETHODCALLTYPE EnumAdapterModesEx(UINT adapter, const D3DDISPLAYMODEFILTER* filter, UINT mode,
                                                 D3DDISPLAYMODEEX* displayMode) override;
    HRESULT STDMETHODCALLTYPE GetAdapterDisplayModeEx(UINT adapter, D3DDISPLAYMODEEX* mode, D3DDISPLAYROTATION* rotation) override;
    HRESULT STDMETHODCALLTYPE CreateDeviceEx(UINT adapter, D3DDEVTYPE type, HWND focusWindow, DWORD behavior,
                                             D3DPRESENT_PARAMETERS* params, D3DDISPLAYMODEEX* fullscreenMode,
                                             IDirect3DDevice9Ex** device) override;
    HRESULT STDMETHODCALLTYPE GetAdapterLUID(UINT adapter, LUID* luid) override;

    static D3DCAPS9 makeCaps(UINT adapter);
    // IDirect3DDevice9::GetAvailableTextureMem of a device on the adapter.
    UINT availableTextureMem(UINT adapter) const;
    // Display modes of an adapter (monitor), sorted, without duplicates.
    const std::vector<D3DDISPLAYMODEEX>& modes(UINT adapter);

  private:
    struct Adapter {
      std::wstring deviceName;     // \\.\DISPLAYn
      HMONITOR monitor = nullptr;
      DXGI_ADAPTER_DESC1 desc = {};
      LARGE_INTEGER driverVersion = {};
      std::vector<D3DDISPLAYMODEEX> modes;
      bool modesListed = false;
    };
    void enumerate();
    std::atomic<ULONG> m_ref{1};
    bool m_ex;
    std::vector<Adapter> m_adapters;
    std::mutex m_mutex;
  };

  // Formats: whether a usage of a format works.
  bool supportsFormat(D3DFORMAT format, DWORD usage, D3DRESOURCETYPE type);
  bool isDepthFormat(D3DFORMAT format);

}
