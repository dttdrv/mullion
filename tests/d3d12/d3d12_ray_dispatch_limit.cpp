// contract: a ray dispatch runs Width x Height x Depth ray generation threads up to
// D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS (2^30), and a grid past it is out of D3D12's range (DXR spec,
// DispatchRays): Mullion runs nothing for it, one of the answers vkd3d-proton's test_raytracing_huge_dispatch takes
// (Windows drivers either drop such a grid or run it with the count wrapped to 32 bits). each case counts its threads
// into a counter of its own, through DispatchRays and through ExecuteIndirect: 64, exactly 2^30, then 2^30 + 1 along
// x, 2^30 + 2^15 over x and y, and 2^31 in two slices of 2^30, which count nothing. a second submission has the
// grids of 2^48 to 2^96 threads vkd3d-proton's test dispatches, which also count nothing, and end.
// https://microsoft.github.io/DirectX-Specs/d3d/Raytracing.html#dispatchrays
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
RWByteAddressBuffer count : register(u0);
[shader("raygeneration")] void generate() {
  count.InterlockedAdd(0, 1);
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: ray tracing libraries need DXC\n");
    return 77;
  }
  auto library = compiler.compile(hlsl, "", "lib_6_3");
  if (!expect(!library.empty(), "the library does not compile"))
    return verdict();
  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options)));
  if (options.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) {
    printf("skipped: ray tracing is not supported\n");
    return 77;
  }
  D3D12_ROOT_PARAMETER parameter{D3D12_ROOT_PARAMETER_TYPE_UAV};
  auto global = root_signature(device.Get(), {1, &parameter});
  if (!expect(!!global, "the root signature is refused"))
    return verdict();
  D3D12_DXIL_LIBRARY_DESC code{bytecode(library)};
  D3D12_GLOBAL_ROOT_SIGNATURE global_signature{global.Get()};
  D3D12_RAYTRACING_SHADER_CONFIG shader{4, 8};
  D3D12_RAYTRACING_PIPELINE_CONFIG pipeline{1};
  D3D12_STATE_SUBOBJECT subobjects[] = {
      {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &code},
      {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global_signature},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shader},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeline},
  };
  D3D12_STATE_OBJECT_DESC desc{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, (UINT)std::size(subobjects), subobjects};
  ComPtr<ID3D12StateObject> state;
  HRESULT hr = device->CreateStateObject(&desc, IID_PPV_ARGS(&state));
  if (!expect(SUCCEEDED(hr), "the pipeline is refused: %08lx", hr))
    return verdict();
  ComPtr<ID3D12StateObjectProperties> properties;
  CHECK(state.As(&properties));
  auto identifier = properties->GetShaderIdentifier(L"generate");
  if (!expect(!!identifier, "the ray generation shader has no identifier"))
    return verdict();

  struct Case {
    UINT width, height, depth;
    UINT threads;
  };
  constexpr UINT limit = D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS;
  const Case cases[] = {
      {64, 1, 1, 64},
      {limit, 1, 1, limit},
      {limit + 1, 1, 1, 0},
      {(1 << 15) + 1, 1 << 15, 1, 0},
      {1 << 15, 1 << 15, 2, 0},
  };
  // vkd3d-proton's grids: the product of two or three of these is past what 64 bits hold
  const Case huge[] = {
      {0xffff0000, 0xffff0000, 0xffff0000, 0},
      {0xffff0000, 0xffff0000, 1, 0},
      {1, 0xffff0000, 0xffff0000, 0},
      {0xffffffff, 1, 1, 0},
  };
  constexpr UINT stride = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
  constexpr UINT cases_at = stride, slots = 2 * (std::size(cases) + std::size(huge));
  // the record, then the indirect arguments of each case and each huge grid
  auto table = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, cases_at + slots / 2 * sizeof(D3D12_DISPATCH_RAYS_DESC),
                      D3D12_RESOURCE_STATE_GENERIC_READ);
  auto counts = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, slots * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, slots * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(table && counts && readback, "the buffers are refused"))
    return verdict();
  D3D12_DISPATCH_RAYS_DESC dispatch{};
  dispatch.RayGenerationShaderRecord = {table->GetGPUVirtualAddress(), D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES};
  BYTE *mapped;
  CHECK(table->Map(0, nullptr, (void **)&mapped));
  memcpy(mapped, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
  auto dims = [&](const Case &c) {
    auto d = dispatch;
    d.Width = c.width, d.Height = c.height, d.Depth = c.depth;
    return d;
  };
  for (UINT i = 0; i < std::size(cases); i++) {
    auto d = dims(cases[i]);
    memcpy(mapped + cases_at + i * sizeof(d), &d, sizeof(d));
  }
  for (UINT i = 0; i < std::size(huge); i++) {
    auto d = dims(huge[i]);
    memcpy(mapped + cases_at + (std::size(cases) + i) * sizeof(d), &d, sizeof(d));
  }
  table->Unmap(0, nullptr);
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS};
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DISPATCH_RAYS_DESC), 1, &argument};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));

  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList4> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // each case of the set counts in slot 2i through DispatchRays and in slot 2i + 1 through ExecuteIndirect
  auto run = [&](const Case *set, UINT count, UINT first, const char *what) -> int {
    step(what);
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    list->SetPipelineState1(state.Get());
    list->SetComputeRootSignature(global.Get());
    for (UINT i = 0; i < count; i++) {
      UINT slot = 2 * (first + i);
      list->SetComputeRootUnorderedAccessView(0, counts->GetGPUVirtualAddress() + slot * 4);
      auto d = dims(set[i]);
      list->DispatchRays(&d);
      list->SetComputeRootUnorderedAccessView(0, counts->GetGPUVirtualAddress() + (slot + 1) * 4);
      list->ExecuteIndirect(signature.Get(), 1, table.Get(), cases_at + (first + i) * sizeof(d), nullptr, 0);
    }
    transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, counts.Get(), 0, slots * 4);
    transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(list->Close());
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    UINT *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    for (UINT i = 0; i < count; i++)
      for (UINT indirect = 0; indirect < 2; indirect++) {
        auto &c = set[i];
        UINT value = got[2 * (first + i) + indirect];
        expect(value == c.threads, "%s %u x %u x %u: %u threads ran, want %u", indirect ? "indirect" : "direct",
               c.width, c.height, c.depth, value, c.threads);
      }
    readback->Unmap(0, nullptr);
    return 0;
  };
  if (run(cases, std::size(cases), 0, "dispatch 64 threads, 2^30, and grids just past 2^30") ||
      run(huge, std::size(huge), std::size(cases), "dispatch vkd3d-proton's huge grids"))
    return 1;
  CHECK(device->GetDeviceRemovedReason());
  return verdict();
}
