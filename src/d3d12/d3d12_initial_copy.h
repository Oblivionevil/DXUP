#pragma once

#ifdef _WIN32

#include "../directx/directx_backend.h"
#include "../util/com_ptr.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

#include <d3d12.h>

namespace dxup::d3d12 {

  // The contents of new textures and large buffers, copied on a copy queue
  // of their own: on the queue the frames are drawn on, a game that streams
  // them in made each of these copies lengthen a frame.
  //
  // The resource stays in the COMMON state all the way, as Direct3D 12 wants
  // it between queues. Its first use on the frames' queue waits for the
  // copies (takeCopyFence), which one that was loaded ahead has behind it by
  // then. The copies are recorded whole, once, before anything else can use
  // the resource.
  class D3D12InitialCopyQueue {
  public:
    struct Copy {
      Rc<IBackendBuffer>                 upload;
      ID3D12Resource*                    uploadResource;
      uint32_t                           subresource;
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;   // in the buffer's resource
      std::shared_ptr<void>              owner;       // instead of upload: someone else recycles the buffer
      uint32_t                           top = 0;     // the row of the subresource the footprint goes to
    };
    struct BufferCopy {
      Rc<IBackendBuffer> upload;
      ID3D12Resource*    uploadResource;
      uint64_t           uploadOffset;   // in the buffer's resource
      uint64_t           offset;         // in the target's
      uint64_t           size;
    };

    // recycle takes the upload buffers of finished copies. False: no copy
    // queue, the copies stay on the frames' queue.
    using Recycle = std::function<void(Rc<IBackendBuffer>)>;
    bool init(ID3D12Device* device, Recycle recycle);
    ~D3D12InitialCopyQueue();

    // Records copies into a texture and returns the fence value that says
    // they are done (0: not recorded). bytes counts for waitForRoom.
    uint64_t record(ID3D12Resource* texture, const Copy* copies, size_t count, uint64_t bytes);
    uint64_t record(ID3D12Resource* buffer, const BufferCopy* copies, size_t count, uint64_t bytes);
    // Hands in what is recorded.
    void submit();
    // Waits until bytes more fit into the limit of what is on its way.
    void waitForRoom(uint64_t bytes, uint64_t limit);
    // Lets go of what finished copies held.
    void release();

    ID3D12Fence* fence() const { return m_fence.Get(); }
    bool completed(uint64_t value) const { return m_fence->GetCompletedValue() >= value; }
    // Whether the queue no longer holds the owners of that value's copies.
    bool letGoOf(uint64_t value) const { return m_letGo.load(std::memory_order_acquire) >= value; }

  private:
    struct Batch {
      uint64_t                               value = 0;
      uint64_t                               bytes = 0;
      ComPtr<ID3D12CommandAllocator>         allocator;
      std::vector<ComPtr<ID3D12Resource>>    targets;
      std::vector<Rc<IBackendBuffer>>        uploads;
      std::vector<std::shared_ptr<void>>     owners;
    };
    bool begin();
    void hold(const Rc<IBackendBuffer>& upload);
    uint64_t noteRecorded(ID3D12Resource* target, uint64_t bytes);
    void submitLocked();
    // Finished batches, for the caller to let go of without the lock.
    void takeFinished(std::vector<Batch>& finished);
    void letGo(std::vector<Batch>& finished);

    Recycle                           m_recycle;
    ComPtr<ID3D12Device>              m_device;
    ComPtr<ID3D12CommandQueue>        m_queue;
    ComPtr<ID3D12Fence>               m_fence;
    ComPtr<ID3D12GraphicsCommandList> m_list;
    std::mutex                        m_mutex;
    std::atomic<bool>                 m_recording{false};
    std::atomic<bool>                 m_inFlight{false};
    std::atomic<uint64_t>             m_letGo{0};
    Batch                             m_open;
    std::deque<Batch>                 m_batches;      // handed in, in order
    std::vector<ComPtr<ID3D12CommandAllocator>> m_allocators;   // free
    uint64_t                          m_bytes = 0;    // open and handed in
    uint64_t                          m_nextValue = 1;
  };

}

#endif
