#include "d3d12_initial_copy.h"

#ifdef _WIN32

#include "../util/util_types.h"

namespace dxup::d3d12 {

  namespace {
    // Handed in without waiting for the next frame's submission.
    constexpr uint64_t kSubmitBytes = 4ull << 20;
  }

  bool D3D12InitialCopyQueue::init(ID3D12Device* device, Recycle recycle) {
    D3D12_COMMAND_QUEUE_DESC desc = {};
    desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
    ComPtr<ID3D12CommandAllocator> allocator;
    if (FAILED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&m_queue)))
     || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))
     || FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator)))
     || FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&m_list)))
     || FAILED(m_list->Close())) {
      logMessage(LogLevel::Warn, "initial data: no copy queue, the copies stay on the frames' queue");
      m_queue = nullptr;
      return false;
    }
    m_allocators.push_back(std::move(allocator));
    m_device = device;
    m_recycle = std::move(recycle);
    return true;
  }

  D3D12InitialCopyQueue::~D3D12InitialCopyQueue() {
    if (!m_queue)
      return;
    submit();
    const uint64_t last = m_nextValue - 1;
    // A removed device completes every fence value.
    if (last && !completed(last)) {
      if (HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        if (SUCCEEDED(m_fence->SetEventOnCompletion(last, event)))
          while (WaitForSingleObject(event, 100) == WAIT_TIMEOUT && SUCCEEDED(m_device->GetDeviceRemovedReason())) { }
        CloseHandle(event);
      }
    }
  }

  bool D3D12InitialCopyQueue::begin() {
    if (m_recording.load(std::memory_order_relaxed))
      return true;
    if (m_allocators.empty()) {
      ComPtr<ID3D12CommandAllocator> allocator;
      if (FAILED(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))))
        return false;
      m_open.allocator = std::move(allocator);
    } else {
      m_open.allocator = std::move(m_allocators.back());
      m_allocators.pop_back();
      if (FAILED(m_open.allocator->Reset())) {
        m_open.allocator = nullptr;
        return false;
      }
    }
    if (FAILED(m_list->Reset(m_open.allocator.Get(), nullptr))) {
      m_open.allocator = nullptr;
      return false;
    }
    m_open.value = m_nextValue;
    m_recording.store(true, std::memory_order_release);
    return true;
  }

  uint64_t D3D12InitialCopyQueue::record(ID3D12Resource* texture, const Copy* copies, size_t count, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!begin())
      return 0;
    for (size_t i = 0; i < count; i++) {
      D3D12_TEXTURE_COPY_LOCATION dst = {};
      dst.pResource = texture;
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = copies[i].subresource;
      D3D12_TEXTURE_COPY_LOCATION src = {};
      src.pResource = copies[i].uploadResource;
      src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      src.PlacedFootprint = copies[i].footprint;
      m_list->CopyTextureRegion(&dst, 0, copies[i].top, 0, &src, nullptr);
      if (copies[i].owner)
        m_open.owners.push_back(copies[i].owner);
      else
        hold(copies[i].upload);
    }
    return noteRecorded(texture, bytes);
  }

  uint64_t D3D12InitialCopyQueue::record(ID3D12Resource* buffer, const BufferCopy* copies, size_t count, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!begin())
      return 0;
    for (size_t i = 0; i < count; i++) {
      m_list->CopyBufferRegion(buffer, copies[i].offset, copies[i].uploadResource, copies[i].uploadOffset, copies[i].size);
      hold(copies[i].upload);
    }
    return noteRecorded(buffer, bytes);
  }

  void D3D12InitialCopyQueue::hold(const Rc<IBackendBuffer>& upload) {
    if (m_open.uploads.empty() || m_open.uploads.back() != upload)
      m_open.uploads.push_back(upload);
  }

  uint64_t D3D12InitialCopyQueue::noteRecorded(ID3D12Resource* target, uint64_t bytes) {
    if (m_open.targets.empty() || m_open.targets.back().Get() != target)
      m_open.targets.push_back(target);
    m_open.bytes += bytes;
    m_bytes += bytes;
    const uint64_t value = m_open.value;
    if (m_open.bytes >= kSubmitBytes)
      submitLocked();
    return value;
  }

  void D3D12InitialCopyQueue::submit() {
    if (!m_recording.load(std::memory_order_acquire))
      return;
    std::lock_guard<std::mutex> lock(m_mutex);
    submitLocked();
  }

  void D3D12InitialCopyQueue::submitLocked() {
    if (!m_recording.load(std::memory_order_relaxed))
      return;
    const HRESULT closed = m_list->Close();
    if (SUCCEEDED(closed)) {
      ID3D12CommandList* list = m_list.Get();
      m_queue->ExecuteCommandLists(1, &list);
    } else {
      logMessage(LogLevel::Error, "initial data: Close failed (hr=0x%08x)", closed);
    }
    // Signaled either way: uses of the textures wait for it.
    m_queue->Signal(m_fence.Get(), m_open.value);
    m_nextValue = m_open.value + 1;
    m_batches.push_back(std::move(m_open));
    m_open = {};
    m_recording.store(false, std::memory_order_release);
    m_inFlight.store(true, std::memory_order_release);
  }

  void D3D12InitialCopyQueue::takeFinished(std::vector<Batch>& finished) {
    const uint64_t done = m_fence->GetCompletedValue();
    while (!m_batches.empty() && m_batches.front().value <= done) {
      Batch& batch = m_batches.front();
      m_bytes -= batch.bytes;
      m_allocators.push_back(std::move(batch.allocator));
      finished.push_back(std::move(batch));
      m_batches.pop_front();
    }
    m_inFlight.store(!m_batches.empty(), std::memory_order_release);
  }

  void D3D12InitialCopyQueue::release() {
    if (!m_inFlight.load(std::memory_order_acquire))
      return;
    std::vector<Batch> finished;
    {
      std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
      if (lock)
        takeFinished(finished);
    }
    letGo(finished);
  }

  void D3D12InitialCopyQueue::letGo(std::vector<Batch>& finished) {
    if (finished.empty())
      return;
    for (Batch& batch : finished)
      for (auto& upload : batch.uploads)
        m_recycle(std::move(upload));
    const uint64_t last = finished.back().value;
    finished.clear();
    uint64_t before = m_letGo.load(std::memory_order_relaxed);
    while (before < last && !m_letGo.compare_exchange_weak(before, last, std::memory_order_release, std::memory_order_relaxed)) { }
  }

  void D3D12InitialCopyQueue::waitForRoom(uint64_t bytes, uint64_t limit) {
    for (;;) {
      std::vector<Batch> finished;
      uint64_t value = 0;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        takeFinished(finished);
        if (m_bytes && m_bytes + bytes > limit) {
          if (m_batches.empty())
            submitLocked();
          if (!m_batches.empty())
            value = m_batches.front().value;
        }
      }
      letGo(finished);
      if (!value)
        return;
      HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!event)
        return;
      const bool armed = SUCCEEDED(m_fence->SetEventOnCompletion(value, event));
      while (armed && WaitForSingleObject(event, 100) == WAIT_TIMEOUT) {
        if (FAILED(m_device->GetDeviceRemovedReason()))
          break;
      }
      CloseHandle(event);
      if (!completed(value))
        return;
    }
  }

}

#endif
