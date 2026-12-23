#include "legacy_memory.h"

#include <mutex>
#include <unordered_map>

namespace dxup::legacy {

  namespace {
    constexpr size_t kSmallest = 64u << 10;   // the heap has smaller ones at hand
    constexpr size_t kLimit = sizeof(void*) == 4 ? 8u << 20 : 64u << 20;

    struct Kept {
      void*    memory;
      uint32_t round;
    };
    struct Pool {
      std::mutex mutex;
      std::unordered_map<size_t, std::vector<Kept>> blocks;   // by size
      size_t bytes = 0;
      uint32_t round = 0;
    };
    // Never destroyed: copies may go after the DLL's own objects.
    Pool& pool() {
      static Pool* instance = new Pool;
      return *instance;
    }

    // Eight sizes between powers of two (textures' are powers mostly).
    size_t blockSize(size_t bytes) {
      size_t power = kSmallest;
      while (power < bytes / 2)
        power <<= 1;
      const size_t step = power / 8;
      return (bytes + step - 1) / step * step;
    }
  }

  void* takeCopyMemory(size_t bytes) {
    if (bytes < kSmallest)
      return ::operator new(bytes);
    const size_t size = blockSize(bytes);
    {
      Pool& p = pool();
      std::lock_guard<std::mutex> lock(p.mutex);
      auto it = p.blocks.find(size);
      if (it != p.blocks.end() && !it->second.empty()) {
        void* memory = it->second.back().memory;
        it->second.pop_back();
        p.bytes -= size;
        return memory;
      }
    }
    return ::operator new(size);
  }

  void giveCopyMemory(void* memory, size_t bytes) {
    if (memory && bytes >= kSmallest) {
      const size_t size = blockSize(bytes);
      Pool& p = pool();
      std::lock_guard<std::mutex> lock(p.mutex);
      if (p.bytes + size <= kLimit) {
        p.blocks[size].push_back({ memory, p.round });
        p.bytes += size;
        return;
      }
    }
    ::operator delete(memory);
  }

  void trimCopyMemory() {
    std::vector<void*> freed;
    {
      Pool& p = pool();
      std::lock_guard<std::mutex> lock(p.mutex);
      const uint32_t round = p.round++;
      if (!p.bytes)
        return;
      for (auto it = p.blocks.begin(); it != p.blocks.end();) {
        // (Taken from the back: the front waits longest.)
        auto& kept = it->second;
        size_t old = 0;
        while (old < kept.size() && round - kept[old].round >= 1)
          freed.push_back(kept[old++].memory);
        kept.erase(kept.begin(), kept.begin() + old);
        p.bytes -= old * it->first;
        it = kept.empty() ? p.blocks.erase(it) : std::next(it);
      }
    }
    for (void* memory : freed)
      ::operator delete(memory);
  }

}
