// contract: a timestamp one queue takes can be resolved by another queue that waits for the first queue's fence. queue
// A ends a timestamp query and signals a fence, with no resolve of its own; queue B waits for that value, resolves the
// query into a readback buffer and signals a second fence. once the CPU sees the second fence, the buffer holds the
// timestamp A took: inside A's clock calibrations around the round, and not before the previous round's.
// ID3D12CommandQueue::Wait: "Queues a GPU-side wait, and returns immediately. A GPU-side wait is where the GPU waits
// until the specified fence reaches or exceeds the specified value."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-wait
// ID3D12GraphicsCommandList::ResolveQueryData: "Extracts data from a query."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-resolvequerydata
// the rounds run back to back, so B's Wait usually finds A's Signal already committed: that is the case where a Wait
// can become a GPU wait for A's command buffer, while the timestamp is written on the CPU after the buffer completes.
// the readback buffer is filled with ff bytes before each round, so a resolve that ran before the write reads them,
// or zero, or the previous round's value.
#include "d3d12_test.hpp"

int
main(int argc, char **argv) {
  step("create the device, the two queues and the query heap");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  const D3D12_COMMAND_QUEUE_DESC direct{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> a, b;
  CHECK(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&a)));
  CHECK(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&b)));
  UINT64 a_frequency = 0, b_frequency = 0;
  CHECK(a->GetTimestampFrequency(&a_frequency));
  CHECK(b->GetTimestampFrequency(&b_frequency));
  if (!expect(a_frequency == b_frequency, "the queues' timestamp frequencies differ: %llu and %llu", a_frequency,
              b_frequency))
    return verdict();

  // A takes many timestamps and B resolves the last: the CPU writes them all when A's buffer completes, which is long
  // enough for B to start before it is done
  constexpr UINT Stamps = 32768;
  ComPtr<ID3D12QueryHeap> heap;
  const D3D12_QUERY_HEAP_DESC heap_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, Stamps};
  CHECK(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(bool(readback), "the readback buffer is refused"))
    return verdict();

  ComPtr<ID3D12CommandAllocator> a_allocator, b_allocator;
  ComPtr<ID3D12GraphicsCommandList> a_list, b_list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a_allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&b_allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_allocator.Get(), nullptr,
                                  IID_PPV_ARGS(&a_list)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, b_allocator.Get(), nullptr,
                                  IID_PPV_ARGS(&b_list)));
  // A only takes the timestamp, B only resolves it
  for (UINT i = 0; i < Stamps; i++)
    a_list->EndQuery(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i);
  CHECK(a_list->Close());
  b_list->ResolveQueryData(heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, Stamps - 1, 1, readback.Get(), 0);
  CHECK(b_list->Close());

  ComPtr<ID3D12Fence> taken, resolved;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&taken)));
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&resolved)));
  HANDLE event = CreateEventA(nullptr, FALSE, FALSE, nullptr);

  step("take the timestamp on A and resolve it on B, round after round");
  constexpr UINT Rounds = 256;
  UINT64 previous = 0;
  UINT wrong = 0;
  for (UINT round = 1; round <= Rounds; round++) {
    CHECK(forget(readback.Get()));
    UINT64 before, after, cpu;
    CHECK(a->GetClockCalibration(&before, &cpu));
    ID3D12CommandList *a_lists[] = {a_list.Get()}, *b_lists[] = {b_list.Get()};
    a->ExecuteCommandLists(1, a_lists);
    CHECK(a->Signal(taken.Get(), round));
    CHECK(b->Wait(taken.Get(), round));
    b->ExecuteCommandLists(1, b_lists);
    CHECK(b->Signal(resolved.Get(), round));
    CHECK(resolved->SetEventOnCompletion(round, event));
    if (!expect(WaitForSingleObject(event, 10000) == WAIT_OBJECT_0, "round %u: B's fence did not reach %u", round,
                round))
      break;
    CHECK(a->GetClockCalibration(&after, &cpu));
    UINT64 stamp = 0;
    void *bytes;
    CHECK(readback->Map(0, nullptr, &bytes));
    memcpy(&stamp, bytes, sizeof(stamp));
    const D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    if (stamp < before || stamp > after || stamp < previous) {
      // the first few say what was read; the count says how often
      if (wrong++ < 4)
        expect(false, "round %u: B resolved %#llx, want A's timestamp inside %llu..%llu and not before %llu", round,
               stamp, before, after, previous);
    } else {
      previous = stamp;
    }
  }
  CloseHandle(event);
  expect(!wrong, "%u of %u rounds resolved something other than A's timestamp", wrong, Rounds);
  CHECK(device->GetDeviceRemovedReason());
  return verdict();
}
