#ifdef _WIN32
#include "d3d12_reflex.h"

#include "../util/util_types.h"

#include <algorithm>
#include <cwchar>

// The parts of NVIDIA's NVAPI (MIT license, github.com/NVIDIA/nvapi) that
// Reflex needs, as nvapi.h and nvapi_interface.h lay them out.
namespace dxup::d3d12 {

  namespace {
    constexpr uint32_t kInitialize       = 0x0150e828;
    constexpr uint32_t kSetSleepMode     = 0xac1ca9e0;
    constexpr uint32_t kSleep            = 0x852cd1d2;
    constexpr uint32_t kSetLatencyMarker = 0xd9984c05;

#pragma pack(push, 8)
    struct SleepModeParams {
      uint32_t version;
      uint8_t  lowLatencyMode;
      uint8_t  lowLatencyBoost;
      uint32_t minimumIntervalUs;
      uint8_t  useMarkersToOptimize;
      uint8_t  useMinQueueTime;
      uint8_t  reserved[30];
    };
    struct LatencyMarkerParams {
      uint32_t version;
      uint64_t frameId;
      uint32_t type;
      uint64_t reserved0;
      uint8_t  reserved[56];
    };
#pragma pack(pop)
    static_assert(sizeof(SleepModeParams) == 44 && sizeof(LatencyMarkerParams) == 88);

    template<typename T>
    constexpr uint32_t version1() { return uint32_t(sizeof(T)) | (1u << 16); }

    using QueryInterface   = void* (__cdecl*)(uint32_t);
    using Initialize       = int32_t (__cdecl*)();
    using SetSleepMode     = int32_t (__cdecl*)(IUnknown*, SleepModeParams*);
    using Sleep            = int32_t (__cdecl*)(IUnknown*);
    using SetLatencyMarker = int32_t (__cdecl*)(IUnknown*, LatencyMarkerParams*);

    // Windows' nvapi64.dll (nvapi.dll in 32-bit processes).
    QueryInterface nvapi() {
      static const QueryInterface query = [] {
        wchar_t path[MAX_PATH] = {};
        if (!GetSystemDirectoryW(path, MAX_PATH) || wcscat_s(path, sizeof(void*) == 8 ? L"\\nvapi64.dll" : L"\\nvapi.dll") != 0)
          return static_cast<QueryInterface>(nullptr);
        HMODULE library = LoadLibraryW(path);
        return library ? reinterpret_cast<QueryInterface>(GetProcAddress(library, "nvapi_QueryInterface")) : nullptr;
      }();
      return query;
    }
  }

  namespace {

    class NvapiReflex final : public Reflex {
    public:
      bool start(ID3D12Device* device, bool boost) {
        const QueryInterface query = nvapi();
        const auto initialize = query ? reinterpret_cast<Initialize>(query(kInitialize)) : nullptr;
        const int32_t status = initialize ? initialize() : -1;
        if (!status) {
          m_setSleepMode = reinterpret_cast<SetSleepMode>(query(kSetSleepMode));
          m_sleep = reinterpret_cast<Sleep>(query(kSleep));
          m_setMarker = reinterpret_cast<SetLatencyMarker>(query(kSetLatencyMarker));
        }
        if (status || !m_setSleepMode || !m_sleep || !m_setMarker) {
          logMessage(LogLevel::Warn, "dxgi.reflex: not in this driver (NvAPI_Initialize %d)", status);
          return false;
        }
        m_device = device;
        m_boost = boost;
        return setMode(0.0);
      }

      // (The device outlives it.)
      ~NvapiReflex() override {
        if (m_device) {
          SleepModeParams off = {};
          off.version = version1<SleepModeParams>();
          m_setSleepMode(m_device, &off);
        }
      }

      void sleep(double framesPerSecond, uint64_t) override {
        if (framesPerSecond != m_framesPerSecond)
          setMode(framesPerSecond);
        m_sleep(m_device);
      }

      void marker(Marker type, uint64_t frame) override {
        LatencyMarkerParams params = {};
        params.version = version1<LatencyMarkerParams>();
        params.frameId = frame;
        params.type = uint32_t(type);
        m_setMarker(m_device, &params);
      }

    private:
      bool setMode(double framesPerSecond) {
        SleepModeParams mode = {};
        mode.version = version1<SleepModeParams>();
        mode.lowLatencyMode = 1;
        mode.lowLatencyBoost = m_boost ? 1 : 0;
        mode.minimumIntervalUs = framesPerSecond > 0.0 ? uint32_t(1000000.0 / framesPerSecond) : 0u;
        mode.useMarkersToOptimize = 1;
        const int32_t status = m_setSleepMode(m_device, &mode);
        logMessage(LogLevel::Warn, "dxgi.reflex: NVIDIA Reflex %s%s, a frame at most every %u us (%d)", status ? "refused" : "on",
          m_boost ? " with boost" : "", mode.minimumIntervalUs, status);
        m_framesPerSecond = framesPerSecond;
        return status == 0;
      }

      ID3D12Device*    m_device = nullptr;
      SetSleepMode     m_setSleepMode = nullptr;
      Sleep            m_sleep = nullptr;
      SetLatencyMarker m_setMarker = nullptr;
      bool             m_boost = false;
      double           m_framesPerSecond = 0.0;
    };

  }

  std::shared_ptr<Reflex> createReflex(ID3D12Device* device, bool boost) {
    auto reflex = std::make_shared<NvapiReflex>();
    if (!reflex->start(device, boost))
      return nullptr;
    return reflex;
  }

}
#endif
