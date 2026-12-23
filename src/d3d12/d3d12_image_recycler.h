#pragma once

// Render targets and depth buffers an application makes and drops again
// every frame (What Remains of Edith Finch: about 40 a frame, several of them
// 4K): a D3D12 resource each costs a kernel allocation, for large targets
// tile mappings on the first write, and a release, where a D3D11 driver hands
// out the memory it just got back. A dropped image's resource waits here a
// little and goes to the next image of the same description, in the state it
// was left in. As in D3D11, a new texture without initial data has undefined
// contents.

#ifdef _WIN32

#include <d3d12.h>
#include "../util/com_ptr.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace dxup::d3d12 {

  class D3D12ImageRecycler {
  public:
    // How long a resource waits, and how much memory may wait in all: what
    // the frames on their way hold comes back at once when the GPU finished
    // one, so less than that lets every frame make some of its targets anew
    // (Edith Finch in 4K: 5 of 40). The device sets the limit from the video
    // memory left (D3D12BackendDevice::trimImageRecycler).
    // Those that waited too long go one a frame: a release costs a third of
    // a millisecond, and all at once made a frame three times as long, which
    // left more of them over for the next time.
    static constexpr uint64_t kMaxAgeMs = 10000;
    // Past this age only one that went round this often is handed out: its
    // game makes targets every frame and draws them whole. Any other may
    // count on a new target being black, as new memory is.
    static constexpr uint64_t kFreshMs = 2000;
    static constexpr uint32_t kProvenRounds = 8;
    static constexpr uint64_t kDefaultLimit = 768ull << 20;
    static constexpr uint64_t kMinLimit = 256ull << 20, kMaxLimit = 3072ull << 20;
    void setLimit(uint64_t bytes) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_limit = bytes < kMinLimit ? kMinLimit : bytes > kMaxLimit ? kMaxLimit : bytes;
    }

    // The state a resource was left in: one, or one of each subresource
    // (mip chains drawn level by level).
    struct States {
      D3D12_RESOURCE_STATES              all = D3D12_RESOURCE_STATE_COMMON;
      std::vector<D3D12_RESOURCE_STATES> each;   // empty: all
      uint32_t                           rounds = 0;   // times it was handed out again
    };

    // A resource of the description (as createImage asked for it), with its
    // states and lazily committed tiles; false when none waits.
    bool take(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& resource, States& states, uint32_t& lazyTiles) {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_asked++;
      const uint64_t now = GetTickCount64();
      for (size_t i = m_entries.size(); i-- > 0;) {
        Entry& entry = m_entries[i];
        if (std::memcmp(&entry.desc, &desc, sizeof(desc)) != 0
         || (now - entry.time > kFreshMs && entry.states.rounds < kProvenRounds))
          continue;
        resource = std::move(entry.resource);
        states = std::move(entry.states);
        states.rounds++;
        lazyTiles = entry.lazyTiles;
        m_bytes -= entry.bytes;
        m_entries.erase(m_entries.begin() + ptrdiff_t(i));
        m_hits++;
        return true;
      }
      return false;
    }

    void put(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource> resource, States states, uint32_t lazyTiles) {
      std::vector<ComPtr<ID3D12Resource>> going;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        Entry entry;
        entry.desc = desc;
        entry.resource = std::move(resource);
        entry.states = std::move(states);
        entry.lazyTiles = lazyTiles;
        entry.bytes = estimateBytes(desc);
        entry.time = GetTickCount64();
        m_bytes += entry.bytes;
        m_entries.push_back(std::move(entry));
        evict(going, false);
      }
      // (Released outside the lock: a release costs.)
    }

    // The resource waiting longest goes when it waited too long (at present).
    void trim() {
      std::vector<ComPtr<ID3D12Resource>> going;
      std::lock_guard<std::mutex> lock(m_mutex);
      evict(going, true);
    }

    void clear() {
      std::vector<Entry> going;
      std::lock_guard<std::mutex> lock(m_mutex);
      going.swap(m_entries);
      m_bytes = 0;
    }

    uint64_t hits() const { return m_hits; }
    uint64_t asked() const { return m_asked; }
    uint64_t evicted() const { return m_evicted; }
    uint64_t bytes() const {
      std::lock_guard<std::mutex> lock(m_mutex);
      return m_bytes;
    }

  private:
    struct Entry {
      D3D12_RESOURCE_DESC    desc = {};
      ComPtr<ID3D12Resource> resource;
      States                 states;
      uint32_t               lazyTiles = 0;
      uint64_t               bytes = 0;
      uint64_t               time = 0;
    };

    // Oldest first: over the memory limit, or the oldest when it is too old.
    void evict(std::vector<ComPtr<ID3D12Resource>>& going, bool aged) {
      size_t drop = 0;
      uint64_t bytes = m_bytes;
      while (drop < m_entries.size()
          && (bytes > m_limit || (aged && !drop && GetTickCount64() - m_entries[drop].time > kMaxAgeMs))) {
        bytes -= m_entries[drop].bytes;
        going.push_back(std::move(m_entries[drop].resource));
        drop++;
        m_evicted++;
      }
      if (drop) {
        m_entries.erase(m_entries.begin(), m_entries.begin() + ptrdiff_t(drop));
        m_bytes = bytes;
      }
    }

    // Bits of a texel of the formats targets have, 64 for any other.
    static uint32_t texelBits(DXGI_FORMAT format) {
      const auto f = uint32_t(format);
      if (f >= 1 && f <= 4) return 128;
      if (f >= 5 && f <= 8) return 96;
      if (f >= 23 && f <= 47) return 32;     // R10G10B10A2 to R24G8
      if (f >= 48 && f <= 59) return 16;     // R8G8, R16
      if (f >= 60 && f <= 65) return 8;      // R8, A8
      if (f == 85 || f == 86 || f == 115) return 16;
      if (f == 67 || (f >= 87 && f <= 93)) return 32;   // B8G8R8A8, B8G8R8X8
      return 64;
    }

    // About the memory of a resource (for the limit only).
    static uint64_t estimateBytes(const D3D12_RESOURCE_DESC& desc) {
      const uint64_t layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize
        : (desc.DepthOrArraySize ? desc.DepthOrArraySize : 1);
      const uint64_t mips = desc.MipLevels > 1 ? 2 : 1;
      return desc.Width * desc.Height * layers * (desc.SampleDesc.Count ? desc.SampleDesc.Count : 1) * mips * texelBits(desc.Format) / 8;
    }

    mutable std::mutex m_mutex;
    uint64_t           m_limit = kDefaultLimit;
    std::vector<Entry> m_entries;
    uint64_t           m_bytes = 0;
    uint64_t           m_hits = 0;
    uint64_t           m_asked = 0;
    uint64_t           m_evicted = 0;
  };

}

#endif
