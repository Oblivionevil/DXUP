#pragma once

// The legacy core: what Direct3D 7 to 9 have in common (surfaces that lock,
// the fixed-function pipeline, render states, flexible vertex formats, draws
// from application memory, triangle fans), on Direct3D 11 - DXUP's own when
// its d3d11.dll is next to the front end's DLL, so the work ends in D3D12.

#include "legacy_types.h"
#include <atomic>
#include "d3d9_shader.h"
#include "legacy_direct.h"
#include "legacy_memory.h"
#include "../util/util_types.h"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace dxup::legacy {

  // The device's self-test draws (legacy_selftest.cpp): not recorded as the
  // game's shader variants.
  extern std::atomic<bool> g_selfTesting;

  // D3DCompile of d3dcompiler_47.dll (loaded once), null without it.
  using CompileFunction = HRESULT (WINAPI*)(const void*, SIZE_T, const char*, const D3D_SHADER_MACRO*, ID3DInclude*,
    const char*, const char*, UINT, UINT, ID3DBlob**, ID3DBlob**);
  CompileFunction compiler();

  class Device;

  template<typename T>
  class Ref {
  public:
    Ref() = default;
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    ~Ref() { reset(); }
    void reset() { if (m_ptr) { m_ptr->Release(); m_ptr = nullptr; } }
    T* get() const { return m_ptr; }
    T* operator->() const { return m_ptr; }
    T** put() { reset(); return &m_ptr; }
    // The reference goes to the caller.
    T* detach() { T* ptr = m_ptr; m_ptr = nullptr; return ptr; }
    explicit operator bool() const { return m_ptr != nullptr; }
  private:
    T* m_ptr = nullptr;
  };

  struct TextureDesc {
    uint32_t width  = 0;
    uint32_t height = 0;
    uint32_t depth  = 1;            // volume textures: slices
    uint32_t levels = 1;
    Format   format = FormatUnknown;
    bool     cube = false;
    bool     volume = false;
    bool     renderTarget = false;
    bool     depthStencil = false;
    bool     systemMemory = false;  // application memory only, no GPU copy
    bool     sampledDepth = false;  // depth textures shaders read
    bool     resolvedDepth = false; // multisampled depth Device::resolveDepth reads
    bool     srgb = false;          // sRGB views as well as linear ones
    bool     autoMips = false;      // mips generated from level 0
    uint32_t samples = 1;           // multisampled targets
    bool     backBuffer = false;    // a swap chain's buffer (forced multisampling covers its size)
    bool     colorKeyed = false;    // DirectDraw textures: alpha for colour-keyed texels
    // The application's copy of a level goes once it is uploaded and comes
    // back from the GPU when the level is locked again (then it stays):
    // managed textures in 32-bit processes, where Windows' copies take the
    // address space games run out of.
    bool     dropCopies = false;
  };

  struct Box { uint32_t left, top, front, right, bottom, back; };

  // A texture or surface: a D3D11 texture, and for lockable ones the data of
  // each subresource in the application's format.
  class Texture {
  public:
    Texture(Device* device, const TextureDesc& desc);
    ~Texture();

    bool valid() const { return m_valid; }
    const TextureDesc& desc() const { return m_desc; }
    uint32_t subresourceCount() const { return m_desc.levels * (m_desc.cube ? 6u : 1u); }
    uint32_t width(uint32_t subresource) const;
    uint32_t height(uint32_t subresource) const;
    uint32_t depth(uint32_t subresource) const;
    uint32_t pitch(uint32_t subresource) const;
    uint32_t slicePitch(uint32_t subresource) const;

    // Application memory of a subresource (rect or box: or null for all).
    // Discarding locks need not see what the GPU drew. Writing locks add
    // their box to Direct3D 9's dirty region unless dirtyRegion is false
    // (D3DLOCK_NO_DIRTY_UPDATE); the GPU gets what they wrote either way.
    bool lock(uint32_t subresource, const Rect* rect, bool readOnly, void** data, uint32_t* pitch, bool discard = false,
              bool dirtyRegion = true);
    bool lockBox(uint32_t subresource, const Box* box, bool readOnly, void** data, uint32_t* rowPitch, uint32_t* slicePitch,
                 bool discard = false, bool dirtyRegion = true);
    void unlock(uint32_t subresource);
    // Texels of a box (its first at data) straight to the GPU, for textures
    // the application cannot lock: no copy of theirs is kept beside. False
    // where it takes a lock after all.
    bool update(uint32_t subresource, const Box& box, const void* data, uint32_t rowPitch, uint32_t slicePitch);
    // What the GPU drew into the application's memory; false: a lock.
    bool readTo(uint32_t subresource, void* data, uint32_t rowPitch);
    bool gpuWritten() const { return m_gpuWritten; }
    bool locked(uint32_t subresource) const { return m_levels[subresource].locked; }
    // Direct3D 9's dirty region of a face (what UpdateTexture copies), in
    // level 0's texels: the boxes of writing locks of level 0, and
    // AddDirtyRect/AddDirtyBox (null box: all of it). A new texture is
    // dirty all over; UpdateTexture clears it.
    void addDirtyRegion(uint32_t face, const Box* box);
    bool dirtyRegion(uint32_t face, Box& box) const;
    void clearDirtyRegions() { m_dirtyFaces = 0; }
    // Uploads changed subresources (unlocked since the last draw), and
    // generates mips the texture generates when mips (it is sampled, not
    // drawn into).
    void flush(bool mips = true);

    void setPalette(const uint32_t* entries);
    // For texels written from now on: those before are not converted again.
    void setNextPalette(const uint32_t* entries) { std::memcpy(m_palette.data(), entries, sizeof(uint32_t) * 256); }
    const uint32_t* palette() const { return m_palette.data(); }
    // Texels of the key color become transparent (color-keyed textures):
    // the fixed-function pixel shader drops them.
    void setColorKey(bool enabled, uint32_t key);
    bool colorKeyed() const { return m_colorKeyEnabled; }

    ID3D11Texture2D*          resource() const { return m_texture.get(); }
    ID3D11Resource*           d3dResource() const;
    ID3D11ShaderResourceView* srv() const { return m_srv.get(); }
    ID3D11ShaderResourceView* srv(bool srgb);
    ID3D11ShaderResourceView* srgbSrv() const { return m_srvSrgb.get(); }   // made by srv(true)
    // The most detailed level shaders see (SetLOD): games that load the
    // small levels first name what is still empty.
    void setLod(uint32_t lod);
    uint32_t lod() const { return m_lod; }
    // A view of a copy of the texture as it is now: shaders reading a
    // texture they also draw into (null when no copy can be made).
    ID3D11ShaderResourceView* copySrv(bool srgb);
    ID3D11RenderTargetView*   rtv(uint32_t subresource, bool srgb = false);
    ID3D11DepthStencilView*   dsv() const { return m_dsv.get(); }
    // Depth and stencil read-only (depth textures shaders read), or null.
    ID3D11DepthStencilView*   readOnlyDsv() const { return m_dsvReadOnly.get(); }
    ID3D11ShaderResourceView* depthSamples() const { return m_depthSamples.get(); }
    DXGI_FORMAT dxgiFormat() const { return m_dxgiFormat; }
    // What the samples of a pixel are averaged in: Windows' Direct3D 9
    // drivers take 8-bit colors as sRGB (an edge half covered by white is
    // 188, not 128), all other formats as they are.
    DXGI_FORMAT resolveFormat() const { return hasSrgbViews() ? m_srgbFormat : m_dxgiFormat; }
    bool hasSrgbViews() const { return m_srgbFormat != DXGI_FORMAT_UNKNOWN; }
    // How a border color's channels lie for the texture's view, which reads
    // them from other channels than Direct3D 9's.
    enum class BorderOrder : uint8_t { Same, AlphaInGreen, SwapRedBlue, SwapRedGreen };
    BorderOrder borderOrder() const {
      if (m_convert || m_swapRedBlue)
        return BorderOrder::Same;
      switch (m_desc.format) {
        case FormatA8L8:        return BorderOrder::AlphaInGreen;
        case FormatA2R10G10B10: return BorderOrder::SwapRedBlue;
        case FormatATI2:        return BorderOrder::SwapRedGreen;
        default:                return BorderOrder::Same;
      }
    }
    // Whether the GPU can copy texels between the two as they are.
    bool sameTexels(const Texture& other) const {
      return m_dxgiFormat == other.m_dxgiFormat && m_swapRedBlue == other.m_swapRedBlue;
    }
    bool nullTarget() const { return m_desc.format == FormatNULL; }
    // Depth textures sampled with a comparison.
    bool shadow() const { return m_shadow; }
    // The shader's texture type: 0 none, 1 2D, 2 cube, 3 volume.
    uint32_t type() const { return m_srv ? m_kind : 0u; }

    // GPU contents changed (rendered to): locks read them back first.
    void markGpuWritten();
    // The application's copy of a subresource (empty when never locked).
    const CopyBytes& levelData(uint32_t subresource) const { return m_levels[subresource].data; }
    // Application writes or mipmaps wait for the next draw.
    bool pending() const { return m_anyDirty || m_mipsDirty; }

  private:
    struct Level {
      CopyBytes data;              // application format
      Box  changed = {};           // written since the last upload (with dirty): what upload sends
      Box  lockedBox = {};         // the open writing lock's box
      bool lockDirtyRegion = false;   // the open lock adds to Direct3D 9's dirty region
      bool dirty = false;
      bool locked = false;
      bool lockReadOnly = false;
      bool uploaded = false;       // written to the D3D11 texture before
      bool dropped = false;        // data released after the upload (TextureDesc::dropCopies)
      bool kept = false;           // locked again after a drop: the data stays
    };
    void upload(uint32_t subresource);
    void uploadConverted(uint32_t subresource, const D3D11_BOX& box);
    bool sameTexelsAsGiven(uint32_t subresource) const;
    bool readTexels(uint32_t subresource, uint8_t* data, uint32_t dstPitch);
    Box wholeBox(uint32_t subresource) const { return { 0, 0, 0, width(subresource), height(subresource), depth(subresource) }; }
    // The level changed in box (null: all of it) for the next upload.
    void markChanged(uint32_t subresource, const Box* box);
    void readBack(uint32_t subresource);
    // Whether the GPU gives a level back exactly as the application wrote
    // it, so its copy may go (TextureDesc::dropCopies).
    bool canDropCopy(uint32_t subresource) const;
    void restoreCopy(uint32_t subresource);
    void markPending();
    // CPU-visible copy of a mip level's size, kept: render targets locked
    // every frame (video frames written into the back buffer) neither
    // create one per lock nor pass whole frames through UpdateSubresource.
    // Only for levels written again or read back: each is CPU-visible
    // memory, address space in a 32-bit process.
    ID3D11Texture2D* staging(uint32_t subresource);
    void write(uint32_t subresource, const D3D11_BOX& box, const void* data, uint32_t pitch, uint32_t depthPitch);
    size_t levelSize(uint32_t subresource) const;

    Device*                m_device;
    // What binding reads (setTexture, bindTextures), together at the start:
    // games bind hundreds of textures a frame, each a cache miss per line.
    Ref<ID3D11ShaderResourceView> m_srv;
    Ref<ID3D11ShaderResourceView> m_srvSrgb;
    DXGI_FORMAT            m_srgbFormat = DXGI_FORMAT_UNKNOWN;
    bool                   m_anyDirty = false;
    bool                   m_mipsDirty = false;
    bool                   m_shadow = false;
    uint8_t                m_kind = 1;      // type() with a view: 1 2D, 2 cube, 3 volume
    uint8_t                m_lod = 0;
    TextureDesc            m_desc;
    bool                   m_valid = false;
    DXGI_FORMAT            m_dxgiFormat = DXGI_FORMAT_UNKNOWN;   // views
    bool                   m_convert = false;
    // A2R10G10B10 in R10G10B10A2 with red and blue swapped as they come and
    // go: targets, which the GPU writes in its own order. The views of other
    // textures swap them (shaderComponentMapping).
    bool                   m_swapRedBlue = false;
    Ref<ID3D11Texture2D>   m_texture;
    Ref<ID3D11Texture3D>   m_volume;
    std::unique_ptr<Ref<ID3D11ShaderResourceView>[]> m_lodViews;   // from level 1, 2, ... on; then the sRGB ones
    ID3D11ShaderResourceView* makeSrv(bool srgb, uint32_t lod, Ref<ID3D11ShaderResourceView>& view);
    Ref<ID3D11Texture2D>   m_resolved;      // multisampled targets read back
    std::unique_ptr<Texture> m_copy;        // copySrv
    bool                   m_copyFailed = false;
    Ref<ID3D11DepthStencilView>   m_dsv;
    Ref<ID3D11DepthStencilView>   m_dsvReadOnly;
    Ref<ID3D11ShaderResourceView> m_depthSamples;
    std::vector<ID3D11RenderTargetView*> m_rtvs;
    std::vector<ID3D11RenderTargetView*> m_rtvsSrgb;
    std::vector<ID3D11Texture2D*> m_staging;
    std::vector<Level>     m_levels;
    std::array<uint32_t, 256> m_palette = {};
    bool                   m_colorKeyEnabled = false;
    uint32_t               m_colorKey = 0;
    bool                   m_gpuWritten = false;
    Box                    m_dirtyRegions[6] = {};   // per face, level 0 (addDirtyRegion)
    uint8_t                m_dirtyFaces = 0;         // faces with a dirty region
  };

  // A vertex or index buffer, kept in application memory. A draw uploads
  // the part it reads, if written since: buffers locked whole and filled
  // piece by piece (no-overwrite appends) upload each piece once.
  class Buffer {
  public:
    // Dynamic buffers (rewritten between draws) stream the range each draw
    // reads through the device's rings instead of updating GPU memory.
    // dropCopy: the application's copy goes once all of it is uploaded and
    // comes back from the GPU when data() is asked for again (then it
    // stays): managed vertex buffers in 32-bit processes of 2 GB, as
    // textures (TextureDesc::dropCopies).
    Buffer(Device* device, uint32_t size, bool index, bool dynamic = false, bool dropCopy = false);
    bool dynamic() const { return m_dynamic; }
    // Its copy goes once uploaded (see dropCopy).
    bool dropsCopy() const { return m_dropCopy; }
    // A draw streamed the buffer: buffers drawn often between writes go
    // back to GPU memory (unless created dynamic).
    void noteStreamedDraw() {
      if (!m_declaredDynamic && ++m_drawsSinceWrite > 64) {
        m_dynamic = false;
        m_settled = true;
      }
    }
    ~Buffer();
    bool valid() const { return m_buffer.get() != nullptr; }
    uint32_t size() const { return m_size; }
    // Null when the copy that went cannot come back from the GPU.
    uint8_t* data() {
      if (m_dropped && !restoreCopy())
        return nullptr;
      return m_data.data();
    }
    // The application may have written [offset, offset + size) (size 0: all).
    void invalidate(uint32_t offset = 0, uint32_t size = 0);
    // Uploads what of [offset, offset + size) changed since its last upload.
    void prepare(uint32_t offset, uint32_t size);
    // All of it uploaded: draws need not know which part they read.
    bool uploaded() const { return m_uploaded; }
    ID3D11Buffer* resource() const { return m_buffer.get(); }
    // The smallest and largest of `count` indices from index `start`, kept
    // until the buffer is written again; false past the buffer's end.
    bool indexRange(uint32_t start, uint32_t count, bool index32, uint32_t& lo, uint32_t& hi);
    // Where the device's vertex ring (index ring for index buffers) holds
    // bytes of this buffer as written (version) by its last upload there
    // (generation of the ring's memory): a dynamic buffer drawn again
    // unchanged is not uploaded again.
    struct RingCopy { uint64_t begin = 0; uint32_t size = 0, offset = 0, version = 0, generation = 0; };
    RingCopy& ringCopy() { return m_ringCopy; }
    uint32_t version() const { return m_version; }
    // Discarding locks with the D3D9 worker thread (d3d9.workerThread): the
    // application writes new memory while draws recorded before read the
    // old. A spare is memory of the buffer's size the worker gave back
    // (empty when there is none; any thread).
    CopyBytes takeSpare();
    // On the worker: data becomes the buffer's memory, all of it written;
    // the old memory a spare.
    void replaceData(CopyBytes&& data);
  private:
    // What draws read, together at the start: a bound buffer's first touch
    // in a draw is a cache miss, the rest should not be.
    Ref<ID3D11Buffer>  m_buffer;
    uint32_t           m_size = 0;
    uint32_t           m_version = 0;   // counts writes
    bool               m_dynamic = false;
    bool               m_uploaded = false;    // m_clean is all of it (kept here: draws ask, the vector is a cache miss)
    bool               m_dropped = false;    // m_data released after the upload
    bool               m_declaredDynamic = false;
    uint32_t           m_drawsSinceWrite = 0;
    CopyBytes          m_data;
    RingCopy           m_ringCopy;
    Device*            m_device;
    bool               m_dropCopy = false;
    bool               m_keptCopy = false;   // asked for again after a drop: stays
    bool               m_settled = false;     // static for good
    uint32_t           m_writes = 0;
    struct IndexRange { uint32_t lo, hi; };
    std::unordered_map<uint64_t, IndexRange> m_indexRanges;   // of m_indexRangesVersion
    struct RecentRange { uint64_t key; uint32_t version, lo, hi; };
    RecentRange        m_recentRanges[8] = {};   // before the map (key 0 is never asked)
    uint32_t           m_indexRangesVersion = 0;
    bool restoreCopy();
    // After m_clean changed.
    void noteClean() { m_uploaded = m_clean.size() == 1 && m_clean[0].first == 0 && m_clean[0].second >= m_size; }
    std::vector<std::pair<uint32_t, uint32_t>> m_clean;  // sorted, disjoint [begin, end)
    std::vector<std::pair<uint32_t, uint32_t>> m_scratch;
    std::mutex m_spareMutex;
    std::vector<CopyBytes> m_spares;
  };

  // A vertex declaration (Direct3D 9) or flexible vertex format.
  // Destroyed shaders and declarations (Device::selectShaders forgets the
  // selections it kept by their addresses).
  extern std::atomic<uint32_t> g_shaderObjectGeneration;

  class VertexDecl {
  public:
    VertexDecl(const VertexElement* elements, uint32_t count, uint32_t fvf = 0);
    ~VertexDecl() { g_shaderObjectGeneration.fetch_add(1, std::memory_order_release); }
    const std::vector<VertexElement>& elements() const { return m_elements; }
    uint64_t hash() const { return m_hash; }
    uint32_t streamMask() const { return m_streamMask; }
    // The flexible vertex format it was made from, or 0.
    uint32_t fvf() const { return m_fvf; }
    // What the fixed function sees of it, as a flexible vertex format:
    // pre-transformed positions, blend weights, colors, coordinate sizes.
    uint32_t ffpFvf() const { return m_ffpFvf; }
    // Elements of a flexible vertex format.
    static std::vector<VertexElement> elementsOf(uint32_t fvf);
  private:
    std::vector<VertexElement> m_elements;
    uint64_t m_hash = 0;
    uint32_t m_streamMask = 0;
    uint32_t m_fvf = 0;
    uint32_t m_ffpFvf = 0;
  };

  // A Direct3D 8/9 shader, translated to shader model 5 per variant: vertex
  // shaders by varying count and integer inputs, pixel shaders by the
  // texture types of shader model 1, the samplers comparing depth, and
  // whether the render states' alpha test and fog are on.
  class Shader : public std::enable_shared_from_this<Shader> {
  public:
    struct Variant {
      Ref<ID3D11VertexShader> vs;
      Ref<ID3D11PixelShader>  ps;
      std::vector<uint8_t>    bytecode;   // vertex shaders: for input layouts
      ShaderInfo9             info;
      uint32_t                id = 0;
      uint8_t                 clipPlanes = 0;   // vertex: clip distances written
    };
    ~Shader() { g_shaderObjectGeneration.fetch_add(1, std::memory_order_release); }
    static std::shared_ptr<Shader> create(Device* device, const uint32_t* tokens, size_t tokenCount, std::string& error);
    // A shader of the tokens (count of them, hash as create forms it), no
    // variant compiled yet.
    static std::shared_ptr<Shader> make(ID3D11Device* d3d11, const uint32_t* tokens, size_t count, uint64_t hash,
                                        std::string& error);
    const ShaderInfo9& info() const { return m_info; }
    const std::vector<uint32_t>& tokens() const { return m_tokens; }
    bool vertex() const { return m_info.stage == ShaderStage9::Vertex; }
    uint64_t hash() const { return m_hash; }
    // Pixel shaders with variants without the alpha test: not those that
    // kill pixels or write depth themselves (nothing to gain for the depth
    // test). And without fog: shader model 3 has none.
    bool alphaTestVariants() const { return !vertex() && !m_info.kills && !m_info.writesDepth; }
    bool fogVariants() const { return !vertex() && m_info.major < 3; }
    // Null when the variant does not compile. Waits for a compile of the
    // same variant on a worker. Variants of draws are recorded and compiled
    // ahead in later runs.
    const Variant* variant(const TranslateOptions9& options, bool draw = true);
    // Compiles a variant on a worker thread (loading screens create many).
    void prepare(const TranslateOptions9& options, bool first = false);
  private:
    friend class Device;
    struct Slot {
      std::once_flag once;
      Variant        variant;
      bool           ok = false;
      bool           drawn = false;   // under m_mutex
    };
    bool compile(const TranslateOptions9& options, uint64_t key, Variant& v);
    bool createVariant(const TranslateOptions9& options, Variant& v);
    Ref<ID3D11Device>       m_d3d11;
    std::vector<uint32_t>   m_tokens;
    ShaderInfo9             m_info;
    uint16_t                m_usedSamplers = 0;   // samplers the shader reads
    uint64_t                m_hash = 0;
    bool                    m_ahead = false;   // compiled ahead (Device::takeWarmShader)
    std::mutex              m_mutex;
    std::unordered_map<uint64_t, std::shared_ptr<Slot>> m_variants;
    // The variant the last draw used (draws only, on the device's thread):
    // most draws use the one before, without the lock and the map.
    uint64_t                m_drawnKey = 0;
    const Variant*          m_drawnVariant = nullptr;
  };

  class Device {
  public:
    static std::unique_ptr<Device> create(HWND window, std::string& error);
    ~Device();

    ID3D11Device*        d3d11() const { return m_device.get(); }
    // The PCI vendor of the GPU DXUP renders on (DXUPGetVendorId), 0 unknown.
    static uint32_t vendorId();
    // The adapter it renders on.
    bool adapterDesc(DXGI_ADAPTER_DESC* desc) const;
    // On DXUP's D3D11: targets of this size are a swap chain's (dxup.conf
    // d3d11.msaaForce covers them). Before the back buffer is made.
    void noteBackBufferSize(uint32_t width, uint32_t height);
    // A texture view whose components come as the D3D12 mapping says (0 the
    // default; on DXUP's D3D11 only).
    HRESULT createShaderResourceView(ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, UINT mapping,
                                     ID3D11ShaderResourceView** view);
    // A texture has writes for the GPU: draws flush their textures.
    void noteTexturePending() { m_texturesPending = true; }
    // Its most detailed level changed.
    void noteTextureLod(const Texture* texture);
    // A bound texture's colour key turned on or off (stage constants).
    void markPixelConstantsDirty() { m_pixelConstantsDirty = true; }
    // Vertex shaders have drawn with the fixed-function pixel stage, which
    // reads all its varyings: their variants for it are compiled ahead.
    bool fixedPixelsWithShaders() const { return m_fixedPixelsWithShaders; }
    // A shader drawn in earlier runs that was compiled ahead (the game's
    // first creation of it takes it), or null.
    std::shared_ptr<Shader> takeWarmShader(uint64_t hash, const uint32_t* tokens, size_t count);
    // Compiles a new pixel shader's variants for the alpha test and fog on
    // the workers.
    void prepareStateVariants(const std::shared_ptr<Shader>& shader, const TranslateOptions9& options);
    static constexpr uint32_t kFixedPixelVaryings = 11;   // fog, two colors, eight coordinates
    ID3D11DeviceContext* context() const { return m_context.get(); }
    // A frame's draws go into the log (dxup_trace9_go.txt).
    bool tracing() const { return m_trace9; }
    // Bytes into a dynamic buffer (whole 64-byte lines), new memory first
    // for WRITE_DISCARD: on DXUP's D3D11 written at once into the memory the
    // buffer maps, without a Map or a command.
    bool writeBuffer(ID3D11Buffer* buffer, uint32_t offset, const void* data, uint32_t size, bool discard);
    // Whether textures of a format can be created directly (else converted).
    bool supports(DXGI_FORMAT format, UINT usage) const;

    // ---- Presentation ----
    // Shows a surface in the window (scaled to the window's client area).
    // gammaRamp: 3 x 256 entries (red, green, blue) or null.
    // For pictures shown in parts, around which the window keeps what it
    // shows: changed, the part of the source that differs from what was shown
    // before; targetRect, where in the window's client area the source goes.
    // latest: such parts are shown together, once per refresh of the display,
    // and the caller is not held up (by itself: not after a scene's work).
    struct PresentPart {
      const Rect* changed = nullptr;
      const Rect* targetRect = nullptr;
      bool        latest = false;
    };
    HRESULT present(Texture* source, const Rect* sourceRect, HWND window, uint32_t syncInterval,
                    const uint16_t* gammaRamp = nullptr, const PresentPart& part = {});

    // ---- Render targets ----
    // keepViewport: a new first target leaves viewport and scissor as they
    // are (Direct3D 7); else they become the whole target.
    void setRenderTarget(Texture* target, uint32_t subresource, bool keepViewport = false) {
      setRenderTarget(0, target, subresource, keepViewport);
    }
    void setRenderTarget(uint32_t index, Texture* target, uint32_t subresource, bool keepViewport = false);
    // Viewport and scissor of the whole first target.
    void resetViewport();
    void setDepthStencil(Texture* depth);
    Texture* renderTarget(uint32_t index = 0) const { return index < kMaxRenderTargets ? m_renderTargets[index] : nullptr; }
    uint32_t renderTargetSubresource(uint32_t index = 0) const { return index < kMaxRenderTargets ? m_renderTargetSubresources[index] : 0; }
    Texture* depthStencil() const { return m_depthStencil; }

    // ---- States ----
    // Games set most states to what the device holds, thousands of times a
    // frame: compared here, changes in changeRenderState/SamplerState.
    __forceinline void setRenderState(uint32_t state, uint32_t value) {
      if (state >= RsCount || m_renderStates[state] != value)
        changeRenderState(state, value);
    }
    uint32_t renderState(uint32_t state) const { return state < RsCount ? m_renderStates[state] : 0; }
    void     setTextureStageState(uint32_t stage, uint32_t type, uint32_t value);
    uint32_t textureStageState(uint32_t stage, uint32_t type) const;
    // Samplers 0-15, and 16-19 of vertex shaders.
    __forceinline void setSamplerState(uint32_t sampler, uint32_t type, uint32_t value) {
      if (sampler >= kSamplerCount || type >= SampCount || m_samplerStatesValues[sampler][type] != value)
        changeSamplerState(sampler, type, value);
    }
    uint32_t samplerState(uint32_t sampler, uint32_t type) const;
    void     setTexture(uint32_t stage, Texture* texture);
    Texture* texture(uint32_t stage) const { return stage < kSamplerCount ? m_textures[stage] : nullptr; }
    void     setTransform(uint32_t state, const float* matrix);
    void     getTransform(uint32_t state, float* matrix) const;
    void     setMaterial(const Material& material);
    const Material& material() const { return m_material; }
    // Light indices up to kMaxLights (Direct3D grows its light array to the
    // index; larger ones fail as it runs out of memory).
    static constexpr uint32_t kMaxLights = 1u << 16;
    // The largest vertex index of the device caps.
    static constexpr uint32_t kMaxVertexIndex = 0xffffff;
    bool     setLight(uint32_t index, const Light& light);
    bool     getLight(uint32_t index, Light* light) const;
    bool     lightEnable(uint32_t index, bool enable);
    bool     lightEnabled(uint32_t index) const;
    void     setViewport(const Viewport& viewport);
    const Viewport& viewport() const { return m_viewport; }
    void     setScissor(const Rect& rect);
    const Rect& scissor() const { return m_scissor; }
    // Software vertex processing (ProcessVertices): the fixed-function
    // transform, and lighting when asked, of count vertices on the CPU into
    // transformed ones (window x, y, z, 1/w). copyData: colors and texture
    // coordinates not computed are copied.
    void     processVertices(const uint8_t* src, uint32_t srcFvf, uint32_t srcStride, uint8_t* dst, uint32_t dstFvf,
                             uint32_t dstStride, uint32_t count, bool light, bool copyData) const;

    // ---- Shaders, vertex streams (Direct3D 8/9) ----
    void setVertexShader(Shader* shader);
    void setPixelShader(Shader* shader);
    Shader* vertexShader() const { return m_vertexShader; }
    Shader* pixelShader() const { return m_pixelShader; }
    void setShaderConstantF(bool pixel, uint32_t start, const float* data, uint32_t count);
    void setShaderConstantI(bool pixel, uint32_t start, const int32_t* data, uint32_t count);
    void setShaderConstantB(bool pixel, uint32_t start, const uint32_t* data, uint32_t count);
    void getShaderConstantF(bool pixel, uint32_t start, float* data, uint32_t count) const;
    void getShaderConstantI(bool pixel, uint32_t start, int32_t* data, uint32_t count) const;
    void getShaderConstantB(bool pixel, uint32_t start, uint32_t* data, uint32_t count) const;
    void setVertexDeclaration(VertexDecl* decl);
    VertexDecl* vertexDeclaration() const { return m_decl; }
    // The declaration of a flexible vertex format, kept by the device.
    VertexDecl* fvfDeclaration(uint32_t fvf);
    void setStreamSource(uint32_t stream, Buffer* buffer, uint32_t offset, uint32_t stride);
    void setStreamFrequency(uint32_t stream, uint32_t value);
    void setIndices(Buffer* buffer, bool index32);
    void setClipPlane(uint32_t index, const float* plane);

    // ---- Drawing ----
    void clear(uint32_t count, const Rect* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil);
    // Vertices (and 16- or 32-bit indices) from application memory.
    void drawUP(PrimitiveType type, uint32_t fvf, const void* vertices, uint32_t stride, uint32_t vertexCount,
                const void* indices, bool index32, uint32_t indexCount);
    // From buffers; indices relative to baseVertex.
    void draw(PrimitiveType type, uint32_t fvf, Buffer* vertices, uint32_t stride, uint32_t startVertex,
              uint32_t vertexCount, Buffer* indices, bool index32, uint32_t startIndex, uint32_t indexCount,
              int32_t baseVertex);
    // From a vertex buffer with indices from application memory.
    void drawIndexedVB(PrimitiveType type, uint32_t fvf, Buffer* vertices, uint32_t stride, int32_t baseVertex,
                       uint32_t vertexCount, const void* indices, bool index32, uint32_t indexCount);
    // With the declaration and streams set (Direct3D 8/9).
    void drawPrimitive(PrimitiveType type, uint32_t startVertex, uint32_t vertexCount);
    void drawIndexedPrimitive(PrimitiveType type, int32_t baseVertex, uint32_t minIndex, uint32_t numVertices,
                              uint32_t startIndex, uint32_t indexCount);
    // Stream 0 from application memory (and indices).
    void drawPrimitiveUP(PrimitiveType type, uint32_t vertexCount, const void* vertices, uint32_t stride);
    void drawIndexedPrimitiveUP(PrimitiveType type, uint32_t minIndex, uint32_t numVertices, uint32_t indexCount,
                                const void* indices, bool index32, const void* vertices, uint32_t stride);
    // Copies a rectangle between surfaces, scaling with point or linear
    // filtering, leaving out texels of the source color key.
    // DirectDraw's extras: clip, the part of the target drawn into; mirrored
    // pictures; underKey: only where the target has this color (without a
    // source color key).
    struct BlitExtras {
      const Rect* clip = nullptr;
      bool        mirrorX = false;
      bool        mirrorY = false;
      bool        underKey = false;
      uint32_t    underColor = 0;
    };
    void blit(Texture* dst, uint32_t dstSubresource, const Rect* dstRect, Texture* src, uint32_t srcSubresource,
              const Rect* srcRect, bool linear, bool colorKey, uint32_t keyColor, const BlitExtras& extras = {});
    // Fills a rectangle of a surface with a color in its own format.
    void fill(Texture* dst, uint32_t dstSubresource, const Rect* dstRect, uint32_t color);
    void fillTexel(Texture* dst, uint32_t dstSubresource, const Rect* dstRect, const uint8_t* texel);
    // Fills with a color given as ARGB (Direct3D 9 ColorFill).
    void fillArgb(Texture* dst, uint32_t dstSubresource, const Rect* dstRect, uint32_t argb);

    void flush() { m_context->Flush(); }
    // Everything bound on D3D11 is unknown (after foreign D3D11 calls).
    void invalidateBindings();
    // With diagnostics on: every texture format and vertex element type read
    // back as shaders read it, against what Direct3D 9 gives
    // (legacy_selftest.cpp).
    void selfTestFormats();
    void selfTestVertexTypes();
    // Direct3D 9's default states, nothing bound (Reset).
    void resetState();
    // A dxup_trace9_go.txt frame is being traced (queries log into it).
    bool tracing9() const { return m_trace9; }
    // An occlusion query's result the game read (glitch reports: a game
    // that sees nothing hides what it would draw).
    void noteOcclusionResult(uint64_t samples) {
      m_occlusion.results++;
      m_occlusion.zeros += samples == 0;
    }
    // Traced frames: the bound depth buffer's values (statistics, the probe
    // pixel, an image next to the DLL), once per frame.
    void traceDepth9(const char* when);

  private:
    Device() = default;
    bool init(HWND window, std::string& error);

    struct TransformConstants;
    struct VertexConstants;
    struct PixelConstants;
    void selectFfpPixelVariant(const PixelConstants& constants);
    void bindFfpPixelShader();
    struct ShaderFixedConstants;
    struct DrawArgs;
    struct ShaderWarmup;

    // Compiles the shaders draws used in earlier runs on workers, from the
    // device's creation on (the game creates them later).
    void startShaderWarmup();
    void stopShaderWarmup();
    std::shared_ptr<ShaderWarmup> m_shaderWarmup;

    void applyState();
    void selectShaders();
    ID3D11InputLayout* inputLayout();
    void updateVertexConstants();
    void updateTransformConstants();
    void updatePixelConstants();
    void updateShaderConstants(bool pixel);
    void bindShaderConstants(bool pixel);
    void updateShaderInts(bool pixel);
    void updateShaderFixedConstants();
    ID3D11BlendState*        blendState();
    D3D11_BLEND_DESC         blendDesc() const;
    ID3D11DepthStencilState* depthStencilState();
    ID3D11RasterizerState*   rasterizerState();
    ID3D11SamplerState*      d3dSampler(uint32_t sampler, bool compare);
    void bindTargets();
    void bindViewport();
    void updateFogDepth();
    bool preTransformed() const { return (m_ffpFvf & FvfPositionMask) == FvfXyzRhw; }
    // Where the drivers differ: AMD's, else as NVIDIA's.
    static bool amd() { return vendorId() == 0x1002; }
    // What table fog takes where the projection gives no range of w: 0 w all
    // the same, 1 the depth (AMD; transformed vertices), 2 the depth as the
    // vertex stage wrote it, before the division by w and the viewport.
    uint32_t fogDepthKind() const { return !m_fogOfDepth ? 0u : amd() || preTransformed() ? 1u : 2u; }
    // The target's depth back to that of clip space (times w then).
    void fogDepthRange(float* scaleOffset) const;
    // Pre-transformed vertices and a part of the depth range (bindViewport).
    bool needsWholeDepth() const { return preTransformed() && (m_viewport.minZ != 0.0f || m_viewport.maxZ != 1.0f); }
    void bindTextures();
    // Whether the depth buffer is bound read-only: a depth texture a sampler
    // has, with neither depth nor stencil written.
    bool depthReadOnly() const;
    // a: the caller's, changed here (no copy: its fields were just stored
    // one by one, and a wider copy would wait for them).
    void drawWith(DrawArgs& a);
    void widenVertexRange(DrawArgs& a);
    // Uploads application data into the ring buffers; returns offsets
    // (UINT32_MAX when it fails). A draw reserves room for all its vertex
    // uploads first: a wrap discards the ring, earlier uploads with it, so
    // uploadVertices writes into the reserved room only.
    bool reserveVertices(uint64_t size);
    uint32_t uploadVertices(const void* data, uint32_t size);
    uint32_t streamVertices(Buffer& buffer, uint64_t begin, uint32_t size);
    void changeRenderState(uint32_t state, uint32_t value);
    // The drivers' alpha to coverage, which Direct3D 9 has no state for:
    // AMD's point size 'A2M1' (off with 'A2M0'), NVIDIA's adaptive
    // tessellation 'ATOC' (while the alpha test is on). On multisampled
    // targets it takes the alpha test's place.
    void updateAlphaToCoverage();
    // AMD's Fetch4 (sampler state D3DSAMP_MIPMAPLODBIAS 'GET4', off with
    // 'GET1'): texld takes four texels of formats with one channel.
    void updateFetch4(uint32_t sampler);
    // AMD's depth resolve (point size 0x7fa05000, format 'RESZ'): the depth
    // buffer into the depth texture of sampler 0.
    void resolveDepth();
    void updatePixelStates();
    bool alphaTestActive() const;
    void changeSamplerState(uint32_t sampler, uint32_t type, uint32_t value);
    uint32_t uploadIndices(const void* data, uint32_t size);
    // What the callers of drawQuad bound for it themselves (drawQuad marks
    // those bindings and its own for the next draw, no others).
    enum QuadBinds : uint32_t {
      QuadTargets   = 1u << 0,   // OMSetRenderTargets
      QuadViewport  = 1u << 1,   // viewport and scissor
      QuadStates    = 1u << 2,   // blend and depth-stencil states
      QuadViews     = 1u << 3,   // pixel shader resources: all 24 null afterwards
      QuadSampler0  = 1u << 4,   // pixel sampler 0
    };
    void drawQuad(ID3D11PixelShader* shader, const float rect[4], const float texRect[4], const float color[4],
                  float depth, float keyEnabled, uint32_t binds);
    // A texture bound as a target outside bindTargets (quads): D3D11 may
    // unbind its views from the shader stages, so those slots are unknown.
    void forgetBoundViews(Texture* texture);
    void bindTopology(D3D11_PRIMITIVE_TOPOLOGY topology) {
      if (topology != m_boundTopology) {
        m_context->IASetPrimitiveTopology(topology);
        m_boundTopology = topology;
      }
    }
    void bindIndexBuffer(ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset) {
      if (buffer != m_boundIndexBuffer || format != m_boundIndexFormat || offset != m_boundIndexOffset) {
        m_context->IASetIndexBuffer(buffer, format, offset);
        m_boundIndexBuffer = buffer;
        m_boundIndexFormat = format;
        m_boundIndexOffset = offset;
      }
    }
    void markTargetsWritten();
    // Points drawn as quads (point sprites, sizes above one pixel): a
    // geometry shader per vertex output layout.
    bool expandPoints() const;
    bool fixedPointSizes() const;
    ID3D11GeometryShader* pointShader(uint32_t slots, bool clip);
    void updatePointConstants();
    // D3DRS_WRAPn: texture coordinates interpolated the short way around the
    // texture (cylindrical wrapping), which Direct3D 10 and newer lack. Four
    // bits per coordinate set; a geometry shader moves the vertices' values.
    uint64_t textureWraps() const;
    ID3D11GeometryShader* wrapShader(uint32_t slots, bool clip, bool lines, uint64_t wraps);

    // ---- D3D11 objects ----
    bool                            m_direct = false;   // on the D3D12 backend itself (legacy_direct.h)
    HMODULE                         m_d3d11Module = nullptr;
    void (WINAPI* m_noteBackBufferSize)(IUnknown*, UINT, UINT) = nullptr;   // not on Windows' d3d11.dll
    HRESULT (WINAPI* m_createMappedView)(IUnknown*, ID3D11Resource*, const D3D11_SHADER_RESOURCE_VIEW_DESC*, UINT,
                                         ID3D11ShaderResourceView**) = nullptr;   // DXUP's d3d11.dll only
    HRESULT (WINAPI* m_createSampler)(IUnknown*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**) = nullptr;
    // DXUP's D3D11 (DXUPWriteBuffer): dynamic buffers written into their mapped memory.
    HRESULT (WINAPI* m_writeBuffer)(ID3D11DeviceContext*, ID3D11Buffer*, UINT, const void*, UINT) = nullptr;
    // DXUPWriteBufferDiscard (the D3D12 backend itself; DXUP's d3d11.dll
    // once it exports it): WRITE_DISCARD and the write in one call. A null
    // buffer answers S_OK (the probe).
    HRESULT (WINAPI* m_writeBufferDiscard)(ID3D11DeviceContext*, ID3D11Buffer*, UINT, const void*, UINT) = nullptr;
    // DXUPWriteBufferWith: DXUP's D3D11 worker thread keeps a copy of each stage's
    // float constants (WorkerConstants, its own after creation) and writes
    // the windows from it; uploads pass the constants changed since the last.
    using WriteWith = void (*)(void* user, uint8_t* target, size_t size, const void* data, size_t dataSize);
    using PackWith = void (*)(void* packUser, uint8_t* data);
    HRESULT (WINAPI* m_writeBufferWith)(ID3D11DeviceContext*, ID3D11Buffer*, UINT, UINT, WriteWith, void*, PackWith, void*,
                                        UINT) = nullptr;
    struct WorkerConstants;
    struct WorkerPack;
    static void writeWorkerConstants(void* user, uint8_t* target, size_t size, const void* data, size_t dataSize);
    static void freeWorkerConstants(void* user, uint8_t* target, size_t size, const void* data, size_t dataSize);
    static void packWorkerConstants(void* packUser, uint8_t* data);
    WorkerConstants* m_workerConstants[2] = {};
    uint64_t m_changedConstants[2] = { ~0ull, ~0ull };   // groups of 4 floats changed since the last upload
    std::vector<uint8_t> m_uploadScratch;   // a constant window with def constants
    Ref<ID3D11Device>               m_device;
    Ref<ID3D11DeviceContext>        m_context;
    Ref<IDXGIFactory2>              m_factory;
    struct SwapChain {
      HWND window = nullptr;
      Ref<IDXGISwapChain1> swapChain;
      std::unique_ptr<DirectSwapChain> direct;   // in place of swapChain (d3d9.backend = d3d12)
      // Buffer 0's view (flip model: always the buffer drawn next), and the
      // buffers' size; both until a resize.
      Ref<ID3D11RenderTargetView> rtv;
      UINT bufferWidth = 0, bufferHeight = 0;
      UINT width = 0, height = 0;
      UINT appWidth = 0, appHeight = 0;   // the picture scaled up at Present (direct, 0: none)
      UINT flags = 0;
      // Pictures that change in parts (present's changed): what the buffer,
      // which keeps its contents then, holds, and the whole ones shown since.
      bool           keeps = false;
      const Texture* picture = nullptr;
      uint64_t       pictureGamma = 0;
      uint32_t       wholePresents = 0;
      bool           shown = false;   // anything so far
    };
    static constexpr uint32_t kKeepPresents = 240;   // whole ones until a chain keeps no more
    int m_tearing = -1;   // whether presents without VSync may tear (unknown: -1)
    std::vector<uint32_t> m_fanIndices;   // triangle fans drawn as lists, 16-bit strips widened
    // The indices of fans drawn vertex by vertex: the same for all of them.
    static constexpr uint32_t kFanPatternVertices = 4096;
    Ref<ID3D11Buffer> m_fanPattern;
    ID3D11Buffer* fanPattern();
    std::vector<std::unique_ptr<SwapChain>> m_swapChains;
    Ref<ID3D11VertexShader>         m_ffpVs;
    Ref<ID3D11PixelShader>          m_ffpPs;
    Ref<ID3D11PixelShader>          m_ffpFlatPs;   // D3DSHADE_FLAT
    // The fixed-function pixel shader compiled for one setup of stages, fog
    // and alpha test, by the setup's hash. m_ffpPs draws until it is done.
    struct FfpPixelVariant;
    std::unordered_map<uint64_t, std::shared_ptr<FfpPixelVariant>> m_ffpPixelVariants;
    FfpPixelVariant*                m_ffpPixelVariant = nullptr;
    uint64_t                        m_ffpPixelSetup = 0;
    Ref<ID3D11VertexShader>         m_quadVs;
    Ref<ID3D11PixelShader>          m_clearPs;
    Ref<ID3D11PixelShader>          m_clearTargetsPs;   // into every target
    Ref<ID3D11PixelShader> m_depthResolvePs;
    Ref<ID3D11DepthStencilState> m_depthResolveState;
    Ref<ID3D11PixelShader>          m_blitPs;
    Ref<ID3D11PixelShader>          m_blitUnderPs;
    // Application memory blitted onto GPU targets goes through this one.
    std::shared_ptr<Texture>        m_blitSource;
    std::shared_ptr<Texture>        m_blitCopy;    // of the texture a blit draws into
    std::shared_ptr<Texture>        m_blitUnder;    // the target below a blit with a destination color key
    Ref<ID3D11PixelShader>          m_gammaPs;
    Ref<ID3D11Texture2D>            m_gammaTexture;
    Ref<ID3D11ShaderResourceView>   m_gammaView;
    uint64_t                        m_gammaHash = 0;
    Ref<ID3D11Buffer>               m_vertexConstants;
    Ref<ID3D11Buffer>               m_transformConstants;
    Ref<ID3D11Buffer>               m_pixelConstants;
    Ref<ID3D11Buffer>               m_quadConstants;
    // Shader floats: windows of a ring per stage (vertex, pixel), bound with
    // offsets; integers and booleans in a buffer each.
    static constexpr uint32_t kConstantRingSize = 65536;
    Ref<ID3D11DeviceContext1>       m_context1;
    Ref<ID3D11Buffer>               m_constantRings[2];
    uint32_t                        m_constantRingOffsets[2] = { kConstantRingSize, kConstantRingSize };
    // The window last written per stage: bound again for another shader
    // that reads no more (the ring has not been discarded since).
    struct ConstantWindow { UINT first = 0, count = 0, floats = 0; bool valid = false; };
    ConstantWindow                  m_constantWindows[2];
    Ref<ID3D11Buffer>               m_shaderIntConstants[2];
    Ref<ID3D11Buffer>               m_shaderFixedConstants;
    Ref<ID3D11Buffer>               m_clipPlaneConstants;   // shader vertex stage, b3
    Ref<ID3D11Buffer>               m_pointConstants;
    std::unordered_map<uint32_t, ID3D11GeometryShader*> m_pointShaders;
    std::unordered_map<std::string, ID3D11GeometryShader*> m_wrapShaders;
    uint64_t                        m_wraps = 0;   // textureWraps()
    uint32_t                        m_pointSize = 0x3f800000u;   // RsPointSize without the driver's codes in it
    bool                            m_coverageAsked = false;     // 'A2M1' or 'ATOC' set
    bool                            m_alphaToCoverage = false;   // and in effect
    ID3D11GeometryShader*           m_boundGs = nullptr;
    Ref<ID3D11Buffer>               m_defaultVertex;   // missing vertex elements, stride 0
    Ref<ID3D11Buffer>               m_vertexRing;
    Ref<ID3D11Buffer>               m_indexRing;
    uint32_t                        m_vertexRingSize = 0, m_vertexRingOffset = 0;
    bool                            m_vertexRingDiscard = false;   // the next upload maps it discarded
    uint32_t                        m_vertexRingGeneration = 1;    // counts its memory (each discard)
    uint32_t                        m_indexRingSize = 0, m_indexRingOffset = 0;
    uint32_t                        m_indexRingGeneration = 1;     // counts its memory (each discard)
    Ref<ID3D11SamplerState>         m_pointSampler, m_linearSampler;
    Ref<ID3D11BlendState>           m_opaqueBlend;
    Ref<ID3D11DepthStencilState>    m_noDepth, m_depthAlways;
    Ref<ID3D11RasterizerState>      m_quadRaster;
    // Partial clears (quads): depth-stencil states by depth and stencil
    // written (bit 0 depth, bit 1 stencil), blend states by the targets
    // written. Made once each: a new state object per clear was a new
    // pipeline on the D3D12 backend too.
    Ref<ID3D11DepthStencilState>    m_clearDepthStates[4];
    Ref<ID3D11BlendState>           m_clearBlendStates[1u << kMaxRenderTargets];
    std::unordered_map<uint64_t, ID3D11InputLayout*>        m_inputLayouts;
    std::unordered_map<uint64_t, ID3D11BlendState*>         m_blendStates;   // by the states they come from
    // The states of recent draws by key, before the maps (games switch
    // among a few states draw by draw): 32 sets of two, the recent first.
    template<typename T>
    struct StateCache {
      struct Entry { uint64_t key = 0; T* state = nullptr; };
      Entry entries[64];
      Entry* set(uint64_t key) { return &entries[((uint32_t(key) ^ uint32_t(key >> 32)) * 0x9e3779b9u >> 27) * 2]; }
      T* find(uint64_t key) {
        Entry* e = set(key);
        if (e[0].state && e[0].key == key)
          return e[0].state;
        if (!e[1].state || e[1].key != key)
          return nullptr;
        std::swap(e[0], e[1]);
        return e[0].state;
      }
      void insert(uint64_t key, T* state) {
        Entry* e = set(key);
        e[1] = e[0];
        e[0] = { key, state };
      }
    };
    StateCache<ID3D11BlendState>                            m_blendCache;
    StateCache<ID3D11DepthStencilState>                     m_depthCache;
    StateCache<ID3D11RasterizerState>                       m_rasterCache;
    StateCache<ID3D11InputLayout>                           m_layoutCache;
    StateCache<ID3D11SamplerState>                          m_samplerCache;
    std::unordered_map<uint64_t, ID3D11DepthStencilState*>  m_depthStates;
    std::unordered_map<uint64_t, ID3D11RasterizerState*>    m_rasterStates;
    std::unordered_map<uint64_t, ID3D11SamplerState*>       m_samplerStates;
    std::unordered_map<uint32_t, std::unique_ptr<VertexDecl>> m_fvfDecls;
    uint32_t                        m_lastFvf = 0;
    VertexDecl*                     m_lastFvfDecl = nullptr;

    // ---- Legacy state ----
    std::array<uint32_t, RsCount> m_renderStates = {};
    std::array<std::array<uint32_t, TssCount>, kFixedStages> m_stageStates = {};
    std::array<std::array<uint32_t, SampCount>, kSamplerCount> m_samplerStatesValues = {};
    std::array<Texture*, kSamplerCount> m_textures = {};
    std::array<std::array<float, 16>, 4>  m_world = {};
    std::array<float, 16>    m_view = {};
    std::array<float, 16>    m_projection = {};
    std::array<std::array<float, 16>, 8>  m_textureTransforms = {};
    Material                 m_material = {};
    std::vector<Light>       m_lights;
    std::vector<std::array<float, 2>> m_lightCones;   // per light: cos(theta / 2), cos(phi / 2)
    std::vector<bool>        m_lightEnabled;
    Viewport                 m_viewport = {};
    Rect                     m_scissor = {};
    std::array<Texture*, kMaxRenderTargets> m_renderTargets = {};
    std::array<uint32_t, kMaxRenderTargets> m_renderTargetSubresources = {};
    Texture*                 m_depthStencil = nullptr;
    std::array<std::array<float, 4>, 6> m_clipPlanes = {};

    // Direct3D 8/9
    struct Stream {
      Buffer*  buffer = nullptr;
      uint32_t offset = 0;
      uint32_t stride = 0;
      uint32_t frequency = 1;
    };
    std::array<Stream, kMaxStreams> m_streams = {};
    Buffer*      m_indices = nullptr;
    bool         m_index32 = false;
    VertexDecl*  m_decl = nullptr;
    Shader*      m_vertexShader = nullptr;      // that draws use: null with pre-transformed vertices
    Shader*      m_setVertexShader = nullptr;   // that is set
    void chooseVertexShader();
    Shader*      m_pixelShader = nullptr;
    struct ConstantStore {
      float    f[256][4];
      int32_t  i[16][4];
      uint32_t b[16];
      uint32_t limits[4];   // the last float constant, vertex input modes (dxup_inputModes, dxup_inputWOne)
    };
    ConstantStore m_constants[2] = {};      // vertex, pixel
    // Recent shader selections: the variants of a shader pair, declaration
    // and the states the variants depend on (texture types, shadow samplers,
    // clip planes, projected stages), without reading the shaders again.
    struct ShaderSelection {
      const Shader* vs = nullptr;
      const Shader* ps = nullptr;
      const VertexDecl* decl = nullptr;
      uint32_t psTextureTypes = 0;   // when ps is shader model 1 (psTypesCompared)
      bool psTypesCompared = false;
      uint32_t states = 0;           // of these:
      uint32_t stateMask = 0;        // shadow samplers ps reads, clip planes with vs, projection with ps 1.0-1.3
      const Shader::Variant* vsVariant = nullptr;
      const Shader::Variant* psVariant = nullptr;
      uint32_t inputModes = 0, inputWOne = 0;
      uint32_t fetch4 = 0;           // m_fetch4Mask
      bool valid = false;
    };
    ShaderSelection m_selections[256];
    uint32_t m_selectionGeneration = 0;
    // The input modes of recent vertex shaders and declarations (by hashes).
    struct InputModes { uint64_t key = 0; uint32_t modes = 0, wOne = 0; };
    InputModes m_inputModes[256];
    // Float constants the application set: those below this, ever.
    uint32_t m_constantsWritten[2] = {};
    // Groups of 4 float constants holding NaN or infinity, per stage: pixel
    // shaders keep the 0 times infinity of their dot products only while
    // their draw reads such a constant (selectShaders).
    uint64_t m_nonFiniteGroups[2] = {};
    // The float constants of a draw's shader: relative reads find no more
    // than the application set and one zero constant past them (DXVK too
    // uploads no more than the highest constant set).
    uint32_t shaderFloats(bool pixel, const ShaderInfo9& info) const;
    bool uploadConstants(bool pixel, ID3D11Buffer* ring, uint32_t offset, uint32_t copied, const ShaderInfo9& info,
                         bool discard);
    bool uploadWorkerConstants(bool pixel, ID3D11Buffer* ring, uint32_t offset, uint32_t copied, const ShaderInfo9& info,
                               bool discard);
    int8_t m_constantStageKinds[2] = { -1, -1 };   // constant buffers bound for: 1 fixed function, 0 shaders
    bool m_shaderConstantsDirty[2] = { true, true };   // the floats changed
    bool m_shaderConstantsUnbound[2] = { true, true };  // b0 lost its window
    bool m_shaderIntsDirty[2] = { true, true };

    // The pipeline the bound state selects.
    const Shader::Variant* m_vsVariant = nullptr;
    const Shader::Variant* m_psVariant = nullptr;
    // Glitch reports (dxup_frame_dump.txt): shader constants that are NaN or
    // infinite turn what a shader draws black (checkConstants).
    struct NonFiniteConstants {
      uint32_t uploads = 0;        // this frame
      ReportThrottle frames;
      uint32_t presents = 0;
      bool     pixel = false;      // the first of this frame
      uint32_t reg = 0, component = 0;
      float    value = 0.0f;
      uint64_t shader = 0;
    };
    NonFiniteConstants m_nonFinite;
    void checkConstants(bool pixel, uint32_t floats);
    void logNonFiniteConstants();
    // Draws DXUP could not draw: each cause logged once with what the draw
    // lacked, and with saved frames on how many per frame (missing objects
    // leave no other trace).
    enum DropReason : uint32_t { DropDeclaration, DropVertexShader, DropPixelShader, DropInputLayout, DropUpload,
                                 DropIndices, DropReasons };
    struct DroppedDraws {
      uint32_t counts[DropReasons] = {};   // this frame
      ReportThrottle frames;
      std::vector<uint64_t> causes;        // logged once
    };
    DroppedDraws m_dropped;
    void dropDraw(DropReason reason, uint32_t bytes = 0);
    void logDroppedDraws();
    struct {
      uint32_t results = 0, zeros = 0;   // this frame
      uint32_t blindFrames = 0;          // frames in a row with nearly all zero
      bool logged = false;
    } m_occlusion;
    void logOcclusionResults();
    // dxup_trace9_go.txt next to the DLL: the draws of the next frame with
    // their shaders, declaration, streams (and first vertices), indices and
    // constants (checked every 64 presents, once per file).
    bool m_trace9 = false, m_trace9Done = false;
    uint32_t m_trace9Draw = 0;
    uint64_t m_copyMemoryTrimmed = 0;  // GetTickCount64
    uint64_t m_trace9LastCheck = 0;   // GetTickCount64
    int32_t m_trace9X = -1, m_trace9Y = -1;   // probe pixel of target 0 after each draw
    Ref<ID3D11Texture2D> m_trace9Staging;
    DXGI_FORMAT m_trace9Format = DXGI_FORMAT_UNKNOWN;
    void traceDraw9(const DrawArgs& a);
    void traceProbe9();
    void traceContents9(uint32_t sampler, Texture* texture);
    void dumpTarget9(Texture* target, const char* name);
    std::vector<uint64_t> m_trace9Dumps;
    Texture* m_trace9ProbeTarget = nullptr;
    uint64_t m_trace9ProbeValue = 0;
    bool m_trace9DepthDone = false;
    void traceDepthMean9();
    // The bound depth buffer copied to m_trace9DepthStaging and mapped (the
    // caller unmaps it): depth 0-1 of any single-sampled format.
    struct DepthReadback {
      const uint8_t* data = nullptr;
      uint32_t pitch = 0, width = 0, height = 0;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      double at(uint32_t x, uint32_t y) const;
    };
    bool readDepth9(DepthReadback& depth);
    Ref<ID3D11Texture2D> m_trace9DepthStaging;
    bool growRing(Ref<ID3D11Buffer>& ring, uint32_t& ringSize, uint32_t& ringOffset, uint32_t size, UINT bind);
    uint32_t m_rangeReports = 0;
    uint32_t m_ffpFvf = 0;                  // what the fixed function sees
    uint32_t m_psTextureTypes = 0;          // 2 bits per sampler: the bound textures' types
    uint32_t m_shadowMask = 0;              // samplers with depth textures compared
    uint32_t m_fetch4Asked = 0;             // samplers with 'GET4' set (updateFetch4)
    uint32_t m_fetch4Mask = 0;              // and those of them fetching four texels
    uint32_t m_borderMask = 0;              // samplers with a border address mode: their state depends on the texture

    // What changed since the last draw: draws set only that on D3D11.
    enum Dirty : uint32_t {
      DirtyBlend      = 1u << 0,
      DirtyDepth      = 1u << 1,
      DirtyRaster     = 1u << 2,
      DirtyStencilRef = 1u << 3,
      DirtyShaders    = 1u << 4,   // shader selection, input layout, constant buffers
      DirtyLayout     = 1u << 5,
      DirtyAll        = 0x3fu,
    };
    uint32_t m_dirty = DirtyAll;
    bool m_drawsLines = false;     // the draw's primitives (rasterizerState)
    bool m_fogOfDepth = true;      // table fog takes the depth, not w (updateFogDepth)
    bool m_boundWholeDepth = false; // the viewport for pre-transformed vertices (bindViewport)
    uint32_t m_textureDirtyMask = 0xfffff;
    uint32_t m_samplerDirtyMask = 0xfffff;
    // Samplers whose texture is a bound target: bound again each draw
    // (bindTextures copies the targets the shaders read).
    uint32_t m_feedbackMask = 0;
    bool m_vertexConstantsDirty = true;
    bool m_transformConstantsDirty = true;
    bool m_pixelConstantsDirty = true;
    bool m_shaderFixedDirty = true;
    bool m_clipPlanesDirty = true;
    bool m_targetsDirty = true;
    bool m_viewportDirty = true;   // viewport and scissor only
    ID3D11ShaderResourceView* m_boundViews[24] = {};
    ID3D11ShaderResourceView* m_samplerViews[kPixelSamplers] = {};   // shader stages: the views wanted
    ID3D11RenderTargetView*   m_boundRtvs[kMaxRenderTargets] = {};   // valid with m_targetsBound
    ID3D11DepthStencilView*   m_boundDsv = nullptr;
    bool                      m_depthReadOnly = false;   // bindTargets binds the read-only view (depthReadOnly)
    bool                      m_targetsBound = false;
    D3D11_VIEWPORT            m_boundViewport = {};   // valid with m_viewportBound
    D3D11_RECT                m_boundScissor = {};
    bool                      m_viewportBound = false;
    ID3D11ShaderResourceView* m_boundVertexViews[4] = {};
    ID3D11SamplerState*       m_boundSamplers[kSamplerCount] = {};
    ID3D11Buffer*             m_boundStreams[kMaxStreams] = {};
    UINT                      m_boundStreamOffsets[kMaxStreams] = {};
    UINT                      m_boundStreamStrides[kMaxStreams] = {};
    ID3D11InputLayout*        m_boundLayout = nullptr;
    // Shaders, topology and index buffer as bound on D3D11 (unknown after
    // invalidateBindings: values no draw binds).
    ID3D11VertexShader*       m_boundVs = nullptr;
    ID3D11PixelShader*        m_boundPs = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY  m_boundTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer*             m_boundIndexBuffer = nullptr;
    DXGI_FORMAT               m_boundIndexFormat = DXGI_FORMAT_UNKNOWN;
    UINT                      m_boundIndexOffset = 0;
    bool                      m_boundFfpPixel = true;
    bool                      m_defaultStreamBound = false;
    bool                      m_fixedPixelsWithShaders = false;
    bool                      m_texturesPending = true;
    // The alpha test and fog a pixel shader may meet, as bits of the shader
    // selection's states (selectShaders); off by default, as the states are.
    static constexpr uint32_t kStateAlphaTest = 1u << 27, kStateFog = 1u << 28, kStateFlat = 1u << 29;
    uint32_t m_pixelStates = 0;
  };

}
