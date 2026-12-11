// contract: an event given to SetEventOnCompletion or SetEventOnMultipleFenceCompletion is raised once the fence
// reaches the value, at once when it already has, and once for each call.
// ID3D12Fence::SetEventOnCompletion: "hEvent: A handle to the event object."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12fence-seteventoncompletion
// ID3D12Device1::SetEventOnMultipleFenceCompletion: "hEvent: A handle to the event object."
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device1-seteventonmultiplefencecompletion
// the handle is the caller's and stays open until the event is raised, as vkd3d-proton keeps it
// (d3d12_fence_set_native_sync_handle_on_completion_explicit): a copy made per call is a wineserver round trip on
// the caller's thread.
// the fences are an unshared one, reached by a CPU and a queue Signal, and a shared one, reached through another
// object of the same fence.
#include "d3d12_test.hpp"
#include <thread>

int
main(int argc, char **argv) {
  std::thread([] {
    Sleep(60000);
    expect(false, "a fence call did not return within 60 s");
    ExitProcess(verdict());
  }).detach();
  ComPtr<ID3D12Device1> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  auto event = [] {
    HANDLE handle = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!expect(handle != nullptr, "CreateEvent: %lu", GetLastError()))
      ExitProcess(verdict());
    return handle;
  };

  enum Reach { cpu, queued, other };
  for (Reach reach : {cpu, queued, other})
    for (bool multiple : {false, true}) {
      const char *how = reach == cpu ? "a CPU Signal" : reach == queued ? "a queue Signal" : "another fence object";
      step("%s, reached by %s", multiple ? "SetEventOnMultipleFenceCompletion" : "SetEventOnCompletion", how);
      ComPtr<ID3D12Fence> fence, waited;
      CHECK(device->CreateFence(0, reach == other ? D3D12_FENCE_FLAG_SHARED : D3D12_FENCE_FLAG_NONE,
                                IID_PPV_ARGS(&fence)));
      waited = fence;
      if (reach == other) {
        HANDLE shared = nullptr;
        CHECK(device->CreateSharedHandle(fence.Get(), nullptr, GENERIC_ALL, nullptr, &shared));
        CHECK(device->OpenSharedHandle(shared, IID_PPV_ARGS(&waited)));
        CloseHandle(shared);
      }
      // auto-reset: a second raise of one call would be seen as a second wait that succeeds
      HANDLE given = event();
      auto set = [&](UINT64 value) {
        ID3D12Fence *fences[] = {waited.Get()};
        HRESULT hr = multiple ? device->SetEventOnMultipleFenceCompletion(fences, &value, 1,
                                                                          D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL, given)
                              : waited->SetEventOnCompletion(value, given);
        expect(SUCCEEDED(hr), "setting the event for %llu: %#lx", (unsigned long long)value, hr);
      };
      set(1);
      expect(WaitForSingleObject(given, 0) == WAIT_TIMEOUT, "the event was raised before the fence reached 1");
      CHECK(reach == queued ? queue->Signal(fence.Get(), 1) : fence->Signal(1));
      DWORD result = WaitForSingleObject(given, 10000);
      expect(result == WAIT_OBJECT_0, "the event was not raised when the fence reached 1 (%lu)", result);
      Sleep(100);
      result = WaitForSingleObject(given, 0);
      expect(result == WAIT_TIMEOUT, "one call raised the event twice (%lu)", result);
      set(1);
      result = WaitForSingleObject(given, 0);
      expect(result == WAIT_OBJECT_0, "the event for a value already reached was not raised at once (%lu)", result);
      CloseHandle(given);
    }
  return verdict();
}
