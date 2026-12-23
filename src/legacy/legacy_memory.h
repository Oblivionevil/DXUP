#pragma once

// Memory of the application's copies of textures and buffers. Large blocks
// of ones that went are kept a while for the next: memory fresh from Windows
// comes page by page as it is first touched, which took as long as copying a
// new texture into it.

#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace dxup::legacy {

  // From any thread.
  void* takeCopyMemory(size_t bytes);
  void giveCopyMemory(void* memory, size_t bytes);
  // Frees what nobody took since the call before the last; now and then.
  void trimCopyMemory();

  template<typename T>
  struct CopyAllocator {
    using value_type = T;
    CopyAllocator() = default;
    template<typename U>
    CopyAllocator(const CopyAllocator<U>&) {}
    T* allocate(size_t count) { return static_cast<T*>(takeCopyMemory(count * sizeof(T))); }
    void deallocate(T* memory, size_t count) { giveCopyMemory(memory, count * sizeof(T)); }
    template<typename U>
    bool operator==(const CopyAllocator<U>&) const { return true; }
    template<typename U>
    bool operator!=(const CopyAllocator<U>&) const { return false; }
  };

  using CopyBytes = std::vector<uint8_t, CopyAllocator<uint8_t>>;

  // Memory for one conversion, not zeroed.
  template<typename T>
  class Scratch {
  public:
    explicit Scratch(size_t count) : m_data(static_cast<T*>(takeCopyMemory(count * sizeof(T)))), m_size(count) {}
    ~Scratch() { giveCopyMemory(m_data, m_size * sizeof(T)); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    T* data() const { return m_data; }
    size_t size() const { return m_size; }
  private:
    T* m_data;
    size_t m_size;
  };

}
