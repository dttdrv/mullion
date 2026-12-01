// contract: a timestamp is the GPU clock "at the instant that the GPU is finished with all the preceding workload"
// (D3D11.3 functional specification, 20.4.3), copies too. one list stamps before and after a copy of 64 KiB, the next
// before and after a copy of 64 MiB: the second moves 1024 times the bytes of the first, so its interval is at least
// 8 times the first's, whatever the GPU's memory bandwidth and fixed costs. each copy has a list of its own: a stamp
// between two copies of one pass is the pass's end (D3D12CommandList::EndQuery). a Metal 4 compute encoder's
// timestamp does not wait for the copies before it (winemetal's metal4_stamp_after_blits): all read the same tick
#include "d3d12_test.hpp"

int
main() {
  constexpr UINT64 small = 64 << 10, large = 64 << 20;
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  UINT64 frequency = 0;
  CHECK(queue->GetTimestampFrequency(&frequency));
  if (!expect(frequency != 0, "timestamp frequency is zero"))
    return verdict();

  auto source = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, large, D3D12_RESOURCE_STATE_COPY_SOURCE);
  auto destination = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, large, D3D12_RESOURCE_STATE_COPY_DEST);
  constexpr UINT stamps = 4;
  auto clocks = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, stamps * sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(source && destination && clocks, "buffers not created"))
    return verdict();
  CHECK(forget(clocks.Get()));
  ComPtr<ID3D12QueryHeap> heap;
  const D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, stamps};
  CHECK(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap)));

  step("timestamps around copies of %llu and %llu bytes", (unsigned long long)small, (unsigned long long)large);
  for (UINT i = 0; i < 2; i++) {
    if (i) {
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
    }
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i);
    list->CopyBufferRegion(destination.Get(), 0, source.Get(), 0, i ? large : small);
    list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * i + 1);
    if (i)
      list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, stamps, clocks.Get(), 0);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
  }

  UINT64 *t = nullptr;
  CHECK(clocks->Map(0, nullptr, reinterpret_cast<void **>(&t)));
  if (expect(t[1] >= t[0] && t[2] >= t[1] && t[3] >= t[2], "timestamps went back: %llu, %llu, %llu, %llu", t[0], t[1],
             t[2], t[3]))
    expect(t[3] - t[2] >= 8 * (t[1] - t[0]) && t[3] > t[2],
           "the %llu-byte copy took %llu ticks, the %llu-byte one %llu (of %llu a second)", (unsigned long long)large,
           t[3] - t[2], (unsigned long long)small, t[1] - t[0], frequency);
  clocks->Unmap(0, nullptr);
  return verdict();
}
