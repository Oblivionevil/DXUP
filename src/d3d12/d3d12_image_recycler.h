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
    // How long a resource waits, and how much memory may wait in all.
    static constexpr uint64_t kMaxAgeMs = 2000;
    static constexpr uint64_t kMaxBytes = 768ull << 20;

    // A resource of the description (as createImage asked for it), with its
    // state and lazily committed tiles; false when none waits.
    bool take(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& resource, D3D12_RESOURCE_STATES& state,
              uint32_t& lazyTiles) {
      std::lock_guard<std::mutex> lock(m_mutex);
      for (size_t i = m_entries.size(); i-- > 0;) {
        Entry& entry = m_entries[i];
        if (std::memcmp(&entry.desc, &desc, sizeof(desc)) != 0)
          continue;
        resource = std::move(entry.resource);
        state = entry.state;
        lazyTiles = entry.lazyTiles;
        m_bytes -= entry.bytes;
        m_entries.erase(m_entries.begin() + ptrdiff_t(i));
        m_hits++;
        return true;
      }
      return false;
    }

    void put(const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource> resource, D3D12_RESOURCE_STATES state,
             uint32_t lazyTiles) {
      std::vector<ComPtr<ID3D12Resource>> going;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        Entry entry;
        entry.desc = desc;
        entry.resource = std::move(resource);
        entry.state = state;
        entry.lazyTiles = lazyTiles;
        entry.bytes = estimateBytes(desc);
        const uint64_t now = GetTickCount64();
        entry.time = now;
        m_bytes += entry.bytes;
        m_entries.push_back(std::move(entry));
        evict(going, now);
      }
      // (Released outside the lock: a release costs.)
    }

    // Resources that waited too long go (at present).
    void trim() {
      std::vector<ComPtr<ID3D12Resource>> going;
      std::lock_guard<std::mutex> lock(m_mutex);
      evict(going, GetTickCount64());
    }

    void clear() {
      std::vector<Entry> going;
      std::lock_guard<std::mutex> lock(m_mutex);
      going.swap(m_entries);
      m_bytes = 0;
    }

    uint64_t hits() const { return m_hits; }

  private:
    struct Entry {
      D3D12_RESOURCE_DESC    desc = {};
      ComPtr<ID3D12Resource> resource;
      D3D12_RESOURCE_STATES  state = D3D12_RESOURCE_STATE_COMMON;
      uint32_t               lazyTiles = 0;
      uint64_t               bytes = 0;
      uint64_t               time = 0;
    };

    // Oldest first: too old, or over the memory cap.
    void evict(std::vector<ComPtr<ID3D12Resource>>& going, uint64_t now) {
      size_t drop = 0;
      uint64_t bytes = m_bytes;
      while (drop < m_entries.size()
          && (now - m_entries[drop].time > kMaxAgeMs || bytes > kMaxBytes)) {
        bytes -= m_entries[drop].bytes;
        going.push_back(std::move(m_entries[drop].resource));
        drop++;
      }
      if (drop) {
        m_entries.erase(m_entries.begin(), m_entries.begin() + ptrdiff_t(drop));
        m_bytes = bytes;
      }
    }

    // Upper bound of the memory (8 bytes a texel a sample; for the cap only).
    static uint64_t estimateBytes(const D3D12_RESOURCE_DESC& desc) {
      const uint64_t layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize
        : (desc.DepthOrArraySize ? desc.DepthOrArraySize : 1);
      const uint64_t mips = desc.MipLevels > 1 ? 2 : 1;
      return desc.Width * desc.Height * layers * (desc.SampleDesc.Count ? desc.SampleDesc.Count : 1) * 8 * mips;
    }

    std::mutex         m_mutex;
    std::vector<Entry> m_entries;
    uint64_t           m_bytes = 0;
    uint64_t           m_hits = 0;
  };

}

#endif
