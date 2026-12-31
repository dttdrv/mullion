// contract: a multisampled target resolved again gives what the source and the destination hold by then: the resolve
// may be left out only where nothing wrote either since the same resolve (MTLD3D12CommandQueue's FindRepeats). each
// case ends with a resolve whose texels are known. the committed target also checks reuse across calls.
// a resolve left out costs no render pass: a child process's trace counts them
#include "d3d12_test.hpp"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>

enum class Target { Placed, PlacedUAV, CommittedUAV };

// every case, or the one named
static int
run(Target kind, const char *only = nullptr) {
  const bool unordered = kind != Target::Placed, committed = kind == Target::CommittedUAV;
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12)));
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

  constexpr UINT size = 64;
  constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
  constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET, from = D3D12_RESOURCE_STATE_RESOLVE_SOURCE,
                 to = D3D12_RESOURCE_STATE_RESOLVE_DEST, copy_to = D3D12_RESOURCE_STATE_COPY_DEST,
                 copy_from = D3D12_RESOURCE_STATE_COPY_SOURCE;
  const float colors[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
  const uint32_t texels[3] = {0xff0000ff, 0xff00ff00, 0xffff0000};
  D3D12_RESOURCE_DESC desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,     0, size, size, 1, 1, format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  if (unordered)
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const D3D12_HEAP_PROPERTIES own{D3D12_HEAP_TYPE_DEFAULT};
  ComPtr<ID3D12Resource> source, other, target, alias, blue;
  ComPtr<ID3D12Heap> heap;
  if (committed) {
    CHECK(device->CreateCommittedResource(&own, D3D12_HEAP_FLAG_NONE, &desc, rt, nullptr, IID_PPV_ARGS(&target)));
  } else {
    auto info = device->GetResourceAllocationInfo(0, 1, &desc);
    const D3D12_HEAP_DESC heap_desc{
        info.SizeInBytes, own, info.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES
    };
    CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
    for (auto *texture : {target.GetAddressOf(), alias.GetAddressOf()})
      CHECK(device->CreatePlacedResource(heap.Get(), 0, &desc, rt, nullptr, IID_PPV_ARGS(texture)));
  }
  CHECK(device->CreateCommittedResource(&own, D3D12_HEAP_FLAG_NONE, &desc, rt, nullptr, IID_PPV_ARGS(&blue)));
  desc.SampleDesc.Count = committed ? 2 : 4;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  for (auto *texture : {source.GetAddressOf(), other.GetAddressOf()})
    CHECK(device->CreateCommittedResource(&own, D3D12_HEAP_FLAG_NONE, &desc, rt, nullptr, IID_PPV_ARGS(texture)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 5};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  ID3D12Resource *viewed[5] = {source.Get(), target.Get(), alias.Get(), blue.Get(), other.Get()};
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[5];
  for (UINT i = 0; i < 5; i++) {
    rtv[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
    rtv[i].ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (viewed[i])
      device->CreateRenderTargetView(viewed[i], nullptr, rtv[i]);
  }
  ComPtr<ID3D12DescriptorHeap> views[2];
  for (auto &view : views) {
    const D3D12_DESCRIPTOR_HEAP_DESC view_desc{
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
        &view == views ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE
    };
    CHECK(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&view)));
    if (unordered)
      device->CreateUnorderedAccessView(target.Get(), nullptr, nullptr, view->GetCPUDescriptorHandleForHeapStart());
  }
  const UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, pitch * size, copy_to);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, pitch * size, D3D12_RESOURCE_STATE_GENERIC_READ);
  // zero, which skips what SetPredication's EQUAL_ZERO covers
  auto zero = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 8, D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(readback && upload && zero, "%s", "a buffer is refused"))
    return verdict();
  uint32_t *bytes;
  CHECK(upload->Map(0, nullptr, (void **)&bytes));
  std::fill_n(bytes, pitch * size / 4, texels[2]);
  upload->Unmap(0, nullptr);
  CHECK(zero->Map(0, nullptr, (void **)&bytes));
  bytes[0] = bytes[1] = 0;
  zero->Unmap(0, nullptr);

  // a, b: the source cleared to the first or second color. r: the source resolved into the target. o: `other` is.
  // c: the target cleared, t: copied to, u: copied to from a buffer, all to the third color. x: the target's memory
  // cleared to it through `alias`. p: r, predicated out. d: `blue` cleared, which touches neither. =n: list n again.
  // w: the target cleared to it as an unordered access view. WV: w, split after the first barrier. e, n: w and x with
  // enhanced barriers. j: upload blue to a different resource on the same memory, in its own ExecuteCommandLists
  constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
  struct Use {
    D3D12_BARRIER_SYNC sync;
    D3D12_BARRIER_ACCESS access;
    D3D12_BARRIER_LAYOUT layout;
  };
  constexpr Use in_common{D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_LAYOUT_COMMON},
      in_unordered{
          D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS
      },
      in_target{
          D3D12_BARRIER_SYNC_RENDER_TARGET, D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_LAYOUT_RENDER_TARGET
      },
      inactive{D3D12_BARRIER_SYNC_NONE, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_LAYOUT_UNDEFINED};
  auto texture_barrier = [](ID3D12Resource *texture, const Use &before, const Use &after) {
    return D3D12_TEXTURE_BARRIER{
        before.sync,
        after.sync,
        before.access,
        after.access,
        before.layout,
        after.layout,
        texture,
        {~0u},
        before.layout == D3D12_BARRIER_LAYOUT_UNDEFINED ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD
                                                        : D3D12_TEXTURE_BARRIER_FLAG_NONE
    };
  };
  struct Case {
    const char *name;
    std::vector<const char *> lists;
    int color;
  };
  const Case cases[] = {
      {"once", {"ar"}, 0},
      {"again", {"arr"}, 0},
      {"again, past other work", {"ardrdr"}, 0},
      {"once before other work", {"ar", "d"}, 0},
      {"again in the next list", {"ar", "dr"}, 0},
      {"source cleared", {"arbr"}, 1},
      {"source cleared in the next list", {"ar", "br"}, 1},
      {"source cleared at a list's end", {"arb", "r"}, 1},
      {"target cleared", {"arcr"}, 0},
      {"target cleared at a list's end", {"arc", "r"}, 0},
      {"target copied to", {"artr"}, 0},
      {"target copied to from a buffer", {"arur"}, 0},
      {"another source resolved between", {"aror"}, 0},
      {"another source resolved last", {"arro"}, 2},
      {"memory aliased", {"arxr"}, 0},
      {"memory aliased in a list between", {"ar", "x", "r"}, 0},
      {"memory aliased between calls", {"ar", "j", "r"}, 0},
      {"target written unordered", {"arwr"}, 0},
      {"target written unordered in a list between", {"ar", "w", "r"}, 0},
      {"target written unordered at a list's end", {"arw", "r"}, 0},
      {"target written unordered after a barrier at a list's end", {"ardW", "V", "r"}, 0},
      {"target written unordered, enhanced barriers", {"arer"}, 0},
      {"memory aliased, enhanced barriers", {"arnr"}, 0},
      {"first predicated out", {"bracpr"}, 0},
      {"second predicated out", {"arbp"}, 0},
      {"twice over", {"arrbrr"}, 1},
      {"one list again, the source cleared between", {"ar", "r", "b", "=1"}, 1},
      {"one list again, the target cleared between", {"ar", "r", "c", "=1"}, 0},
      {"one list again, nothing between", {"a", "r", "=1"}, 0},
  };
  for (auto &test : cases) {
    auto uses = [&](const char *letters) {
      return std::ranges::any_of(test.lists, [&](auto commands) { return strpbrk(commands, letters); });
    };
    const bool overlap_between_calls = uses("j");
    if ((only && strcmp(only, test.name)) || (!unordered && uses("wWe")) || (unordered && overlap_between_calls) ||
        (committed && uses("xn")) || (!options12.EnhancedBarriersSupported && uses("en")))
      continue;
    step("%s%s", test.name, committed ? ", committed UAV across calls" : unordered ? ", placed UAV" : "");
    ComPtr<ID3D12Heap> backing;
    ComPtr<ID3D12Resource> placed, overlap;
    if (overlap_between_calls) {
      // neither placed resource is a render target or needs an initializing clear on activation
      auto plain = desc;
      plain.SampleDesc.Count = 1;
      plain.Flags = D3D12_RESOURCE_FLAG_NONE;
      auto allocation = device->GetResourceAllocationInfo(0, 1, &plain);
      const D3D12_HEAP_DESC memory{
          allocation.SizeInBytes, own, allocation.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
      };
      CHECK(device->CreateHeap(&memory, IID_PPV_ARGS(&backing)));
      CHECK(device->CreatePlacedResource(backing.Get(), 0, &plain, common, nullptr, IID_PPV_ARGS(&placed)));
      CHECK(device->CreatePlacedResource(backing.Get(), 0, &plain, copy_to, nullptr, IID_PPV_ARGS(&overlap)));
    }
    auto dest = overlap_between_calls ? placed.Get() : target.Get();
    auto state = overlap_between_calls ? common : rt;
    std::vector<ComPtr<ID3D12CommandAllocator>> allocators;
    std::vector<ComPtr<ID3D12GraphicsCommandList>> lists;
    auto begin = [&] {
      allocators.emplace_back();
      lists.emplace_back();
      CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(allocators.back().GetAddressOf())));
      CHECK(device->CreateCommandList(
          0, queue_desc.Type, allocators.back().Get(), nullptr, IID_PPV_ARGS(lists.back().GetAddressOf())
      ));
      return 0;
    };
    auto record = [&](ID3D12GraphicsCommandList *list, const char *commands) {
      auto resolve = [&](ID3D12Resource *samples) {
        transition(list, samples, rt, from);
        transition(list, dest, state, to);
        list->ResolveSubresource(dest, 0, samples, 0, format);
        transition(list, dest, to, state);
        transition(list, samples, from, rt);
      };
      D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
      auto write_unordered = [&] {
        auto heap = views[0].Get();
        list->SetDescriptorHeaps(1, &heap);
        list->ClearUnorderedAccessViewFloat(
            heap->GetGPUDescriptorHandleForHeapStart(), views[1]->GetCPUDescriptorHandleForHeapStart(), target.Get(),
            colors[2], 0, nullptr
        );
      };
      auto enhanced = [&](std::initializer_list<D3D12_TEXTURE_BARRIER> barriers) {
        D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_TEXTURE, UINT(barriers.size())};
        group.pTextureBarriers = barriers.begin();
        ComPtr<ID3D12GraphicsCommandList7> list7;
        if (expect(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list7))), "%s", "no ID3D12GraphicsCommandList7"))
          list7->Barrier(1, &group);
      };
      D3D12_TEXTURE_COPY_LOCATION at{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
          texture{blue.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
          texels{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      texels.PlacedFootprint.Footprint = {format, size, size, 1, pitch};
      for (auto c = commands; *c; c++)
        switch (*c) {
        case 'a':
        case 'b':
          list->ClearRenderTargetView(rtv[0], colors[*c - 'a'], 0, nullptr);
          break;
        case 'r':
          resolve(source.Get());
          break;
        case 'o':
          list->ClearRenderTargetView(rtv[4], colors[2], 0, nullptr);
          resolve(other.Get());
          break;
        case 'c':
          list->ClearRenderTargetView(rtv[1], colors[2], 0, nullptr);
          break;
        case 'd':
          list->ClearRenderTargetView(rtv[3], colors[2], 0, nullptr);
          break;
        case 't':
          list->ClearRenderTargetView(rtv[3], colors[2], 0, nullptr);
          transition(list, blue.Get(), rt, copy_from);
          transition(list, target.Get(), rt, copy_to);
          list->CopyTextureRegion(&at, 0, 0, 0, &texture, nullptr);
          transition(list, target.Get(), copy_to, rt);
          transition(list, blue.Get(), copy_from, rt);
          break;
        case 'j':
          at.pResource = overlap.Get();
          list->CopyTextureRegion(&at, 0, 0, 0, &texels, nullptr);
          break;
        case 'u':
          transition(list, target.Get(), rt, copy_to);
          list->CopyTextureRegion(&at, 0, 0, 0, &texels, nullptr);
          transition(list, target.Get(), copy_to, rt);
          break;
        case 'w':
        case 'W':
          transition(list, target.Get(), rt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
          if (*c == 'W')
            break;
          [[fallthrough]];
        case 'V':
          write_unordered();
          transition(list, target.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, rt);
          break;
        case 'e':
          transition(list, target.Get(), rt, common);
          enhanced({texture_barrier(target.Get(), in_common, in_unordered)});
          write_unordered();
          enhanced({texture_barrier(target.Get(), in_unordered, in_common)});
          transition(list, target.Get(), common, rt);
          break;
        case 'n':
          transition(list, target.Get(), rt, common);
          transition(list, alias.Get(), rt, common);
          enhanced(
              {texture_barrier(target.Get(), in_common, inactive), texture_barrier(alias.Get(), inactive, in_target)}
          );
          list->ClearRenderTargetView(rtv[2], colors[2], 0, nullptr);
          enhanced(
              {texture_barrier(alias.Get(), in_target, inactive), texture_barrier(target.Get(), inactive, in_common)}
          );
          enhanced({texture_barrier(alias.Get(), inactive, in_common)});
          transition(list, alias.Get(), common, rt);
          transition(list, target.Get(), common, rt);
          break;
        case 'x':
          barrier.Aliasing = {target.Get(), alias.Get()};
          list->ResourceBarrier(1, &barrier);
          list->ClearRenderTargetView(rtv[2], colors[2], 0, nullptr);
          barrier.Aliasing = {alias.Get(), target.Get()};
          list->ResourceBarrier(1, &barrier);
          break;
        case 'p':
          list->SetPredication(zero.Get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
          resolve(source.Get());
          list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
          break;
        }
    };
    std::vector<ID3D12CommandList *> order;
    for (auto commands : test.lists) {
      if (*commands == '=') {
        order.push_back(order[commands[1] - '0']);
        continue;
      }
      if (begin())
        return 1;
      record(lists.back().Get(), commands);
      CHECK(lists.back()->Close());
      order.push_back(lists.back().Get());
    }
    if (begin())
      return 1;
    auto list = lists.back().Get();
    transition(list, dest, state, copy_from);
    D3D12_TEXTURE_COPY_LOCATION out{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
        in{dest, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    out.PlacedFootprint.Footprint = {format, size, size, 1, pitch};
    list->CopyTextureRegion(&out, 0, 0, 0, &in, nullptr);
    transition(list, dest, copy_from, state);
    CHECK(list->Close());
    // wait for the GPU and check each run before reusing its lists
    for (int run = 1; run <= 2; run++) {
      CHECK(forget(readback.Get()));
      if (overlap_between_calls || committed) {
        // hold the worker at the second wait until the calls can share a command buffer
        ComPtr<ID3D12Fence> gate;
        CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
        CHECK(queue->Wait(gate.Get(), 1));
        auto held = queue->Wait(gate.Get(), 2);
        for (auto work : order)
          queue->ExecuteCommandLists(1, &work);
        CHECK(gate->Signal(2));
        CHECK(held);
      } else {
        queue->ExecuteCommandLists(order.size(), order.data());
      }
      CHECK(execute(device.Get(), queue.Get(), list));
      CHECK(readback->Map(0, nullptr, (void **)&bytes));
      unsigned wrong = 0;
      for (UINT y = 0; y < size; y++)
        for (UINT x = 0; x < size; x++)
          wrong += bytes[y * pitch / 4 + x] != texels[test.color];
      auto got = bytes[0];
      readback->Unmap(0, nullptr);
      expect(
          !wrong, "%s run %d: %u of %u texels are not %08x (the first is %08x)", test.name, run, wrong, size * size,
          texels[test.color], got
      );
    }
  }
  return 0;
}

// the render passes of the named case, from the trace of a child process that runs it alone
static unsigned
render_passes(const char *exe, const char *name, Target target = Target::Placed) {
  char temporary[MAX_PATH], directory[MAX_PATH];
  GetTempPathA(sizeof(temporary), temporary);
  if (!expect(
          GetTempFileNameA(temporary, "mtl", 0, directory) && DeleteFileA(directory) &&
              CreateDirectoryA(directory, nullptr),
          "%s", "no directory for the trace"
      ))
    return 0;
  SetEnvironmentVariableA("MULLION_LOG_PATH", directory);
  SetEnvironmentVariableA("MULLION_LOG_LEVEL", "info");
  SetEnvironmentVariableA("MULLION_TRACE_ENCODERS", "1");
  SetEnvironmentVariableA("MULLION_DIAG", nullptr);
  auto mode = target == Target::CommittedUAV ? "committed" : "count";
  auto command = std::string("\"") + exe + "\" " + mode + " \"" + name + "\"";
  STARTUPINFOA startup{sizeof(startup)};
  PROCESS_INFORMATION process{};
  DWORD result = 1;
  if (expect(
          CreateProcessA(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process), "%s",
          "the child does not start"
      )) {
    if (WaitForSingleObject(process.hProcess, 120000) != WAIT_OBJECT_0)
      TerminateProcess(process.hProcess, 1);
    GetExitCodeProcess(process.hProcess, &result);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }
  expect(!result, "%s: the child returns %lu", name, result);
  unsigned passes = 0;
  for (auto &entry : std::filesystem::directory_iterator(directory)) {
    std::ifstream log(entry.path());
    for (std::string line; std::getline(log, line);) {
      unsigned api, render;
      if (sscanf(line.c_str(), "info:  D3D12 encoders Metal%u: render=%u", &api, &render) == 2)
        passes += render;
    }
  }
  std::filesystem::remove_all(directory);
  return passes;
}

int
main(int argc, char **argv) {
  if (argc > 2) {
    int failed = run(!strcmp(argv[1], "committed") ? Target::CommittedUAV : Target::Placed, argv[2]);
    return failed ? failed : verdict();
  }
  for (auto kind : {Target::Placed, Target::PlacedUAV, Target::CommittedUAV})
    if (int failed = run(kind))
      return failed;
  char exe[MAX_PATH];
  CHECK(GetModuleFileNameA(nullptr, exe, sizeof(exe)) ? S_OK : E_FAIL);
  step("render passes");
  unsigned once = render_passes(exe, "once"), again = render_passes(exe, "again"),
           cleared = render_passes(exe, "source cleared");
  expect(once && again == once, "a repeated resolve costs render passes: %u, %u without it", again, once);
  expect(cleared > once, "%u render passes with a second clear and resolve, %u without", cleared, once);
  auto before = render_passes(exe, "once before other work", Target::CommittedUAV);
  auto across = render_passes(exe, "again in the next list", Target::CommittedUAV);
  expect(before && across == before, "committed UAV across calls: %u render passes, %u without the repeat", across, before);
  return verdict();
}
