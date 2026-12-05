// contract: an ExecuteIndirect command signature may change root arguments before a DISPATCH_MESH argument, as before
// a draw or a dispatch: "Root constants" and "Root descriptor" changes apply to the command's own dispatch (DirectX-
// Specs, Indirect Drawing, https://microsoft.github.io/DirectX-Specs/d3d/IndirectDrawing.html; Mesh Shader,
// "ExecuteIndirect", https://microsoft.github.io/DirectX-Specs/d3d/MeshShader.html), and DispatchMesh of (x, y, z)
// runs x * y * z amplification threadgroups, each launching the mesh threadgroups it asks for. every threadgroup of
// each stage counts itself through the command's root UAV, at the command's own slot: amplification, mesh and pixel
// counts apart, so a stage that did not run, or ran with another command's arguments, shows. the pipeline has no
// render target, as vkd3d-proton's test_amplification_shader_execute_indirect_state: a 1x1 viewport, each triangle
// covering its one pixel, so the pixel count is the primitives'
#include "d3d12_test.hpp"
#include <array>

static const char hlsl[] = R"hlsl(
RWStructuredBuffer<uint> counts : register(u0);
cbuffer arguments : register(b0) { uint3 groups; uint primitives; };
struct Payload { uint primitives; };
groupshared Payload payload;
[numthreads(1, 1, 1)]
void as() {
  payload.primitives = primitives;
  InterlockedAdd(counts[0], 1);
  DispatchMesh(groups.x, groups.y, groups.z, payload);
}
[numthreads(64, 1, 1)] [outputtopology("triangle")]
void ms(uint t : SV_GroupIndex, in payload Payload p, out vertices float4 v[3] : SV_Position, out indices uint3 i[64]) {
  SetMeshOutputCounts(3, p.primitives);
  if (t < 3)
    v[t] = float4(float(t & 1) * 4 - 1, float(t & 2) * 4 - 1, 0, 1);
  if (t < p.primitives)
    i[t] = uint3(0, 1, 2);
  if (t == 0)
    InterlockedAdd(counts[1], 1);
}
void ps() {
  InterlockedAdd(counts[2], 1);
}
)hlsl";

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T> struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T data{};
};

// one command as the signature reads it: root constants (groups, primitives), the root UAV, the dispatch's tasks
#pragma pack(push, 4)
struct Command {
  UINT groups[3], primitives;
  D3D12_GPU_VIRTUAL_ADDRESS counts;
  D3D12_DISPATCH_MESH_ARGUMENTS tasks;
  UINT count;
};
#pragma pack(pop)

using Counts = std::array<UINT, 4>;

static Counts
expected_counts(const Command &c) {
  UINT tasks = c.tasks.ThreadGroupCountX * c.tasks.ThreadGroupCountY * c.tasks.ThreadGroupCountZ;
  UINT meshes = tasks * c.groups[0] * c.groups[1] * c.groups[2];
  return {tasks, meshes, meshes * c.primitives, 0};
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  if (!compiler.dxc) {
    printf("skipped: mesh shaders require DXIL\n");
    return 77;
  }
  step("compile");
  auto as = compiler.compile(hlsl, "as", "as_6_5"), ms = compiler.compile(hlsl, "ms", "ms_6_5"),
       ps = compiler.compile(hlsl, "ps", "ps_6_5");
  if (as.empty() || ms.empty() || ps.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  step("create device");
  ComPtr<ID3D12Device2> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options)));
  if (options.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
    printf("failed: mesh shaders are not supported\n");
    return 1;
  }
  D3D12_ROOT_PARAMETER params[2]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants = {0, 0, 4};
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_AMPLIFICATION;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  auto root = root_signature(device.Get(), {2, params});
  if (!expect(root != nullptr, "root signature"))
    return verdict();

  struct {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
  } stream;
  stream.rs.data = root.Get();
  stream.as.data = bytecode(as);
  stream.ms.data = bytecode(ms);
  stream.ps.data = bytecode(ps);
  stream.raster.data = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  stream.raster.data.DepthClipEnable = TRUE;
  D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof(stream), &stream};
  ComPtr<ID3D12PipelineState> pipeline;
  step("create pipeline");
  CHECK(device->CreatePipelineState(&stream_desc, IID_PPV_ARGS(&pipeline)));

  D3D12_INDIRECT_ARGUMENT_DESC arguments[3]{};
  arguments[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
  arguments[0].Constant = {0, 0, 4};
  arguments[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW;
  arguments[1].UnorderedAccessView.RootParameterIndex = 1;
  arguments[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
  ComPtr<ID3D12CommandSignature> roots_signature, plain_signature;
  D3D12_COMMAND_SIGNATURE_DESC sd{sizeof(Command), 3, arguments};
  CHECK(device->CreateCommandSignature(&sd, root.Get(), IID_PPV_ARGS(&roots_signature)));
  D3D12_COMMAND_SIGNATURE_DESC plain{sizeof(D3D12_DISPATCH_MESH_ARGUMENTS), 1, &arguments[2]};
  CHECK(device->CreateCommandSignature(&plain, nullptr, IID_PPV_ARGS(&plain_signature)));

  // slot 0 the list's own (direct, and indirect with the list's roots), slots 1.. the commands'
  const UINT slots = 8;
  const UINT64 bytes = slots * sizeof(Counts);
  auto output = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COMMON,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto zero = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  const Command commands[] = {
      {{5, 6, 7}, 3, 0, {2, 3, 4}, 2},
      {{2, 9, 4}, 11, 0, {1, 3, 9}, 0},
      {{1, 1, 1}, 1, 0, {3, 1, 1}, 0},
  };
  auto args = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(commands) + sizeof(D3D12_DISPATCH_MESH_ARGUMENTS),
                     D3D12_RESOURCE_STATE_GENERIC_READ);
  if (!expect(output && zero && readback && args, "buffers"))
    return verdict();
  void *mapped;
  CHECK(zero->Map(0, nullptr, &mapped));
  memset(mapped, 0, bytes);
  zero->Unmap(0, nullptr);
  CHECK(args->Map(0, nullptr, &mapped));
  auto *written = static_cast<Command *>(mapped);
  for (UINT i = 0; i < std::size(commands); i++) {
    written[i] = commands[i];
    written[i].counts = output->GetGPUVirtualAddress() + (i + 1) * sizeof(Counts);
  }
  const D3D12_DISPATCH_MESH_ARGUMENTS list_tasks{2, 2, 1};
  memcpy(written + std::size(commands), &list_tasks, sizeof(list_tasks));
  args->Unmap(0, nullptr);
  const UINT list_constants[4]{3, 1, 2, 5};

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList6> list;
  D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  enum Way { Direct, ListRoots, CommandRoots, CountedRoots };
  const char *names[] = {"DispatchMesh", "indirect with the list's roots", "indirect with the commands' roots",
                         "indirect with the commands' roots and a count"};
  for (Way way : {Direct, ListRoots, CommandRoots, CountedRoots}) {
    step("%s", names[way]);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipeline.Get()));
    list->CopyResource(output.Get(), zero.Get());
    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetGraphicsRootSignature(root.Get());
    list->SetGraphicsRoot32BitConstants(0, 4, list_constants, 0);
    list->SetGraphicsRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
    D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
    D3D12_RECT scissor{0, 0, 1, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    // the count's command (the first's, 2) runs the first two of the three
    UINT64 count_at = offsetof(Command, count);
    switch (way) {
    case Direct: list->DispatchMesh(list_tasks.ThreadGroupCountX, list_tasks.ThreadGroupCountY, list_tasks.ThreadGroupCountZ); break;
    case ListRoots: list->ExecuteIndirect(plain_signature.Get(), 1, args.Get(), sizeof(commands), nullptr, 0); break;
    case CommandRoots: list->ExecuteIndirect(roots_signature.Get(), std::size(commands), args.Get(), 0, nullptr, 0); break;
    case CountedRoots: list->ExecuteIndirect(roots_signature.Get(), 64, args.Get(), 0, args.Get(), count_at); break;
    }
    transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), output.Get());
    CHECK(submit(device.Get(), queue.Get(), list.Get()));

    std::vector<Counts> want(slots, Counts{});
    if (way == Direct || way == ListRoots) {
      Command c{{list_constants[0], list_constants[1], list_constants[2]}, list_constants[3], 0, list_tasks};
      want[0] = expected_counts(c);
    } else {
      UINT ran = way == CountedRoots ? commands[0].count : std::size(commands);
      for (UINT i = 0; i < ran; i++)
        want[i + 1] = expected_counts(commands[i]);
    }
    const Counts *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    for (UINT i = 0; i < slots; i++)
      expect(got[i] == want[i], "%s, slot %u: amplification %u mesh %u pixel %u, want %u %u %u", names[way], i,
             got[i][0], got[i][1], got[i][2], want[i][0], want[i][1], want[i][2]);
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
