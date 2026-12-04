// contract: an aliasing barrier orders the work before it on a queue against the work after it for resources that
// share memory: "a usage transition between two resources that occupy the same memory" (Microsoft Learn,
// D3D12_RESOURCE_ALIASING_BARRIER), whose before and after may be NULL, "which indicates that any placed or reserved
// resource could cause aliasing". buffers placed over the same bytes of heaps made from the application's memory
// (OpenExistingHeapFromAddress, OpenExistingHeapFromFileMapping: "Creates a special-purpose diagnostic heap in system
// memory from an address") are such resources, as are two heaps made from the same address, which share its bytes.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ns-d3d12-d3d12_resource_aliasing_barrier
// https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device3-openexistingheapfromaddress
// in each round one list writes the memory through one buffer, has the barrier, and reads it through the other,
// which the round's value must then be in: a copy writes it, or a UAV clear of the writer does; a copy reads it back,
// and an indirect dispatch reads its first words as its arguments, as a GPU-driven pass reads what an earlier one
// wrote. each round's words differ from the round before's, and every word is a number of groups the counter has room
// for: a dispatch that reads stale arguments, or the clear without the arguments copied over it, stays small.
#include "d3d12_test.hpp"

namespace {

constexpr UINT kBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, kWords = kBytes / 4, kRounds = 64;

enum class Memory { Address, TwoHeaps, FileMapping };
const char *const kMemoryNames[] = {"one heap from an address", "two heaps from one address", "a file mapping"};
enum class Write { Copy, Clear };
const char *const kWriteNames[] = {"copied", "cleared"};

// the dispatch of round r has groups(r) groups, and the rest of the round's words are value(r): each differs from the
// round before's, and from the other in the same round
UINT
groups(UINT round) {
  return round % 7 + 1;
}
UINT
value(UINT round) {
  return (round + 3) % 7 + 1;
}
constexpr UINT kMaxGroups = 8;

} // namespace

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  ComPtr<ID3D12Device3> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // the dispatch: each of its groups adds one to the word of the counter at its x. the arguments name that many
  // groups, so the counter says which arguments the dispatch read
  static const char source[] = R"(
RWStructuredBuffer<uint> counter : register(u0);
[numthreads(1, 1, 1)]
void main(uint3 group : SV_GroupID) {
  InterlockedAdd(counter[group.x], 1);
}
)";
  auto code = compiler.compile(source, "main", "cs");
  if (!expect(!code.empty(), "the kernel does not compile"))
    return verdict();
  D3D12_ROOT_PARAMETER root_parameter{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto root = root_signature(device.Get(), {1, &root_parameter});
  D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{root.Get(), bytecode(code)};
  ComPtr<ID3D12PipelineState> pipeline;
  CHECK(device->CreateComputePipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)));
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &argument};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));

  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, UINT64(kBytes) * kRounds, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback =
      buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, UINT64(kBytes) * kRounds, D3D12_RESOURCE_STATE_COPY_DEST);
  auto counters = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, kMaxGroups * 4 * kRounds,
                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto counters_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, kMaxGroups * 4 * kRounds,
                              D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && readback && counters && counters_back, "the buffers are refused"))
    return verdict();
  // round r's words: its value, and the arguments of its dispatch at the start
  UINT *words;
  CHECK(upload->Map(0, nullptr, (void **)&words));
  for (UINT round = 0; round < kRounds; round++) {
    auto of = words + UINT64(kWords) * round;
    for (UINT i = 0; i < kWords; i++)
      of[i] = value(round);
    of[0] = groups(round), of[1] = 1, of[2] = 1;
  }
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12DescriptorHeap> cpu, gpu;
  D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  CHECK(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&cpu)));
  views.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  CHECK(device->CreateDescriptorHeap(&views, IID_PPV_ARGS(&gpu)));
  const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, kBytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  const D3D12_RESOURCE_BARRIER alias{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};

  for (auto memory : {Memory::Address, Memory::TwoHeaps, Memory::FileMapping})
    for (auto write : {Write::Copy, Write::Clear}) {
      step("%s, %s", kMemoryNames[int(memory)], kWriteNames[int(write)]);
      HANDLE file = memory == Memory::FileMapping
                        ? CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kBytes, nullptr)
                        : nullptr;
      void *address = file ? MapViewOfFile(file, FILE_MAP_ALL_ACCESS, 0, 0, kBytes)
                           : VirtualAlloc(nullptr, kBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!expect(address != nullptr, "the memory is refused"))
        return verdict();
      memset(address, 0, kBytes);
      ComPtr<ID3D12Heap> heaps[2];
      ComPtr<ID3D12Resource> writer, reader;
      for (UINT i = 0; i < (memory == Memory::TwoHeaps ? 2u : 1u); i++)
        CHECK(file ? device->OpenExistingHeapFromFileMapping(file, IID_PPV_ARGS(&heaps[i]))
                   : device->OpenExistingHeapFromAddress(address, IID_PPV_ARGS(&heaps[i])));
      auto second = heaps[1] ? heaps[1].Get() : heaps[0].Get();
      CHECK(device->CreatePlacedResource(heaps[0].Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_PPV_ARGS(&writer)));
      CHECK(device->CreatePlacedResource(second, 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                         IID_PPV_ARGS(&reader)));
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
      uav.Buffer.NumElements = kWords;
      device->CreateUnorderedAccessView(writer.Get(), nullptr, &uav, cpu->GetCPUDescriptorHandleForHeapStart());
      device->CreateUnorderedAccessView(writer.Get(), nullptr, &uav, gpu->GetCPUDescriptorHandleForHeapStart());
      CHECK(forget(readback.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), nullptr));
      const UINT zero[4] = {};
      // the counters start at zero, cleared through a view of their own
      ComPtr<ID3D12DescriptorHeap> counter_cpu, counter_gpu;
      D3D12_DESCRIPTOR_HEAP_DESC counter_views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
      CHECK(device->CreateDescriptorHeap(&counter_views, IID_PPV_ARGS(&counter_cpu)));
      counter_views.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
      CHECK(device->CreateDescriptorHeap(&counter_views, IID_PPV_ARGS(&counter_gpu)));
      D3D12_UNORDERED_ACCESS_VIEW_DESC counter_uav{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
      counter_uav.Buffer.NumElements = kMaxGroups * kRounds;
      device->CreateUnorderedAccessView(counters.Get(), nullptr, &counter_uav,
                                        counter_cpu->GetCPUDescriptorHandleForHeapStart());
      device->CreateUnorderedAccessView(counters.Get(), nullptr, &counter_uav,
                                        counter_gpu->GetCPUDescriptorHandleForHeapStart());
      ID3D12DescriptorHeap *counter_heaps[] = {counter_gpu.Get()};
      list->SetDescriptorHeaps(1, counter_heaps);
      list->ClearUnorderedAccessViewUint(counter_gpu->GetGPUDescriptorHandleForHeapStart(),
                                         counter_cpu->GetCPUDescriptorHandleForHeapStart(), counters.Get(), zero, 0,
                                         nullptr);
      D3D12_RESOURCE_BARRIER counted{D3D12_RESOURCE_BARRIER_TYPE_UAV};
      counted.UAV.pResource = counters.Get();
      list->ResourceBarrier(1, &counted);
      CHECK(list->Close());
      CHECK(execute(device.Get(), queue.Get(), list.Get()));

      for (UINT round = 0; round < kRounds; round++) {
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), nullptr));
        // through the writer
        if (write == Write::Copy) {
          transition(list.Get(), writer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
          list->CopyBufferRegion(writer.Get(), 0, upload.Get(), UINT64(kBytes) * round, kBytes);
          transition(list.Get(), writer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        } else {
          // the whole buffer to the value, then the arguments copied over its start
          ID3D12DescriptorHeap *heaps_bound[] = {gpu.Get()};
          list->SetDescriptorHeaps(1, heaps_bound);
          transition(list.Get(), writer.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          const UINT cleared[4] = {value(round), value(round), value(round), value(round)};
          list->ClearUnorderedAccessViewUint(gpu->GetGPUDescriptorHandleForHeapStart(),
                                             cpu->GetCPUDescriptorHandleForHeapStart(), writer.Get(), cleared, 0,
                                             nullptr);
          transition(list.Get(), writer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
          list->CopyBufferRegion(writer.Get(), 0, upload.Get(), UINT64(kBytes) * round,
                                 sizeof(D3D12_DISPATCH_ARGUMENTS));
          transition(list.Get(), writer.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
        list->ResourceBarrier(1, &alias);
        // through the reader: its arguments, then all of it
        transition(list.Get(), reader.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        list->SetComputeRootSignature(root.Get());
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootUnorderedAccessView(0, counters->GetGPUVirtualAddress() + UINT64(kMaxGroups) * 4 * round);
        list->ExecuteIndirect(signature.Get(), 1, reader.Get(), 0, nullptr, 0);
        transition(list.Get(), reader.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(readback.Get(), UINT64(kBytes) * round, reader.Get(), 0, kBytes);
        transition(list.Get(), reader.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &alias);
        if (round + 1 == kRounds) {
          transition(list.Get(), counters.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                     D3D12_RESOURCE_STATE_COPY_SOURCE);
          list->CopyBufferRegion(counters_back.Get(), 0, counters.Get(), 0, kMaxGroups * 4 * kRounds);
          transition(list.Get(), counters.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        CHECK(list->Close());
        CHECK(execute(device.Get(), queue.Get(), list.Get()));
      }

      UINT *got, *count;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      CHECK(counters_back->Map(0, nullptr, (void **)&count));
      UINT copied_wrong = 0, dispatched_wrong = 0;
      for (UINT round = 0; round < kRounds; round++) {
        auto of = got + UINT64(kWords) * round;
        for (UINT i = 0; i < kWords; i++) {
          UINT want = i == 0 ? groups(round) : i < 3 ? 1 : value(round);
          if (of[i] != want) {
            if (!copied_wrong)
              printf("round %u: word %u read through the other buffer is %08x, want %08x\n", round, i, of[i], want);
            copied_wrong++;
            break;
          }
        }
        for (UINT g = 0; g < kMaxGroups; g++) {
          UINT want = g < groups(round);
          UINT seen = count[round * kMaxGroups + g];
          if (seen != want) {
            if (!dispatched_wrong)
              printf("round %u: group %u ran %u times, want %u (the dispatch had %u groups)\n", round, g, seen, want,
                     groups(round));
            dispatched_wrong++;
            break;
          }
        }
      }
      counters_back->Unmap(0, nullptr);
      readback->Unmap(0, nullptr);
      expect(!copied_wrong, "%u of %u rounds read stale words through the other buffer", copied_wrong, kRounds);
      expect(!dispatched_wrong, "%u of %u rounds dispatched with stale arguments", dispatched_wrong,
             kRounds);
      writer.Reset();
      reader.Reset();
      heaps[0].Reset();
      heaps[1].Reset();
      if (file) {
        UnmapViewOfFile(address);
        CloseHandle(file);
      } else
        VirtualFree(address, 0, MEM_RELEASE);
    }
  return verdict();
}
