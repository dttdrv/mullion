// contract: a draw or dispatch reads the samplers its table holds at submission, even when they were written after
// close. a version 1.0 table's descriptors are volatile and may change between completed executions (Microsoft Learn,
// Root Signature Version 1.1, DESCRIPTORS_VOLATILE). each list runs alone and in a batch with ordinary samplers.
// the same allocators then record the lists in reverse order. they run after the application writes a custom
// border color (D3D11.3 7.18.9.1) and again after it copies a minimum filter (D3D12_FILTER). the minimum's footprint
// is the shared edge of a 2x1 {0, 1} texture, which averages to 0.5 and reduces to 0. each list binds its pipeline in
// another way: a list and a strip, with adjacency, through a geometry shader, tessellated, inside pipeline statistics
// and occlusion queries, streaming out with and without a varying count, a dispatch, ExecuteIndirect of a draw and of
// a dispatch, a bundle shared by two lists with different tables, and a mesh grid larger than 1024 groups. a
// draw and a dispatch also read them in the two other ways that let samplers come late: a version 1.1 range that says
// DESCRIPTORS_VOLATILE, and a sampler heap indexed directly (Shader Model 6.6). the border's sampler is written in
// place, and the filter's copied from another heap
#include "d3d12_test.hpp"
#include <algorithm>
#include <functional>
#include <vector>

static const char hlsl[] = R"hlsl(
Texture2D<float> t : register(t0);
RWStructuredBuffer<float4> o : register(u0);
#ifndef HEAP
SamplerState border : register(s0);
SamplerState reduce : register(s1);
#endif
float4 read() {
#ifdef HEAP
  SamplerState border = SamplerDescriptorHeap[0], reduce = SamplerDescriptorHeap[1];
#endif
  return float4(t.SampleLevel(border, float2(-1, 0.5), 0), t.SampleLevel(reduce, float2(0.5, 0.5), 0), 0, 1);
}
struct Point { float4 p : SV_Position; };
struct Value { float4 v : VALUE; };
Point vs(uint id : SV_VertexID) {
  Point r; r.p = float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1); return r;
}
struct Factors { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
Factors factors() { Factors f; f.edges[0] = f.edges[1] = f.edges[2] = f.inside = 1; return f; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("factors")] Point hs(InputPatch<Point, 3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }
[domain("tri")] Point ds(Factors f, float3 at : SV_DomainLocation, const OutputPatch<Point, 3> patch) {
  Point r; r.p = at.x * patch[0].p + at.y * patch[1].p + at.z * patch[2].p; return r;
}
[maxvertexcount(3)] void gs(triangle Point p[3], inout TriangleStream<Point> s) {
  for (uint i = 0; i < 3; i++) s.Append(p[i]);
}
float4 ps() : SV_Target { return read(); }
[numthreads(1, 1, 1)] void cs() { o[0] = read(); }
Value vs_out() { Value r; r.v = read(); return r; }
// how many it emits depends on what it sampled
[maxvertexcount(2)] void gs_out(point Point p[1], inout PointStream<Value> s) {
  Value r; r.v = read();
  s.Append(r);
  if (r.v.y > 0.25) s.Append(r);
}
#ifdef MESH
[numthreads(1, 1, 1)] [outputtopology("triangle")] void ms(out vertices Point v[3], out indices uint3 i[1]) {
  SetMeshOutputCounts(3, 1);
  for (uint c = 0; c < 3; c++) v[c] = vs(c);
  i[0] = uint3(0, 1, 2);
}
#endif
)hlsl";

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Data> struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  Data data{};
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  step("compile the shaders");
  auto vs = compiler.compile(hlsl, "vs", "vs"), hs = compiler.compile(hlsl, "hs", "hs"),
       ds = compiler.compile(hlsl, "ds", "ds"), gs = compiler.compile(hlsl, "gs", "gs"),
       ps = compiler.compile(hlsl, "ps", "ps"), cs = compiler.compile(hlsl, "cs", "cs"),
       vs_out = compiler.compile(hlsl, "vs_out", "vs"), gs_out = compiler.compile(hlsl, "gs_out", "gs");
  for (auto code : {&vs, &hs, &ds, &gs, &ps, &cs, &vs_out, &gs_out})
    if (!expect(!code->empty(), "HLSL did not compile"))
      return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2}};
  D3D12_ROOT_PARAMETER params[3] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  auto rs = root_signature(device.Get(), {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  if (!expect(bool(rs), "root signature was not created"))
    return verdict();

  D3D12_DESCRIPTOR_RANGE1 ranges1[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE}};
  D3D12_ROOT_PARAMETER1 params1[3] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                      {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params1[0].DescriptorTable = {1, &ranges1[0]};
  params1[1].DescriptorTable = {1, &ranges1[1]};
  auto volatile_rs = root_signature1(device.Get(), {3, params1});
  if (!expect(bool(volatile_rs), "version 1.1 root signature was not created"))
    return verdict();

  step("create the pipelines, before any sampler exists");
  const DXGI_FORMAT format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.VS = bytecode(vs);
  desc.PS = bytecode(ps);
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = format;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> plain, cut, geometry, tessellated, compute, stream, stream_geometry;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&plain)));
  auto cut_desc = desc;
  cut_desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  CHECK(device->CreateGraphicsPipelineState(&cut_desc, IID_PPV_ARGS(&cut)));
  auto geometry_desc = desc;
  geometry_desc.GS = bytecode(gs);
  CHECK(device->CreateGraphicsPipelineState(&geometry_desc, IID_PPV_ARGS(&geometry)));
  auto patch_desc = desc;
  patch_desc.HS = bytecode(hs);
  patch_desc.DS = bytecode(ds);
  patch_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  CHECK(device->CreateGraphicsPipelineState(&patch_desc, IID_PPV_ARGS(&tessellated)));
  D3D12_SO_DECLARATION_ENTRY output{0, "VALUE", 0, 0, 4, 0};
  UINT stride = 16;
  auto stream_desc = desc;
  stream_desc.VS = bytecode(vs_out);
  stream_desc.PS = {};
  stream_desc.NumRenderTargets = 0;
  stream_desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  stream_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  stream_desc.StreamOutput = {&output, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
  CHECK(device->CreateGraphicsPipelineState(&stream_desc, IID_PPV_ARGS(&stream)));
  stream_desc.VS = bytecode(vs);
  stream_desc.GS = bytecode(gs_out);
  CHECK(device->CreateGraphicsPipelineState(&stream_desc, IID_PPV_ARGS(&stream_geometry)));
  D3D12_COMPUTE_PIPELINE_STATE_DESC compute_desc{rs.Get(), bytecode(cs)};
  CHECK(device->CreateComputePipelineState(&compute_desc, IID_PPV_ARGS(&compute)));

  ComPtr<ID3D12PipelineState> volatile_draw, volatile_dispatch, heap_draw, heap_dispatch;
  auto pair = [&](ID3D12RootSignature *signature, const auto &pixel, const auto &kernel, auto &draws, auto &dispatches) {
    auto graphics = desc;
    graphics.pRootSignature = signature;
    graphics.PS = bytecode(pixel);
    D3D12_COMPUTE_PIPELINE_STATE_DESC dispatch{signature, bytecode(kernel)};
    HRESULT hr = device->CreateGraphicsPipelineState(&graphics, IID_PPV_ARGS(&draws));
    return FAILED(hr) ? hr : device->CreateComputePipelineState(&dispatch, IID_PPV_ARGS(&dispatches));
  };
  CHECK(pair(volatile_rs.Get(), ps, cs, volatile_draw, volatile_dispatch));
  ComPtr<ID3D12RootSignature> heap_rs;
  D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
  if (compiler.dxc && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
      model.HighestShaderModel >= D3D_SHADER_MODEL_6_6) {
    heap_rs = root_signature1(device.Get(), {3, params1, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED});
    auto heap_ps = compiler.compile(hlsl, "ps", "ps_6_6", {"HEAP=1"}),
         heap_cs = compiler.compile(hlsl, "cs", "cs_6_6", {"HEAP=1"});
    if (!expect(heap_rs && !heap_ps.empty() && !heap_cs.empty(), "the shaders that index the heap were not made"))
      return verdict();
    CHECK(pair(heap_rs.Get(), heap_ps, heap_cs, heap_draw, heap_dispatch));
  }

  ComPtr<ID3D12PipelineState> mesh;
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
  if (compiler.dxc && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) &&
      options.MeshShaderTier) {
    auto ms = compiler.compile(hlsl, "ms", "ms_6_5", {"MESH=1"}), mesh_ps = compiler.compile(hlsl, "ps", "ps_6_5");
    if (!expect(!ms.empty() && !mesh_ps.empty(), "the mesh shader did not compile"))
      return verdict();
    struct {
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> rs;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
      Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> targets;
    } stream;
    stream.rs.data = rs.Get();
    stream.ms.data = bytecode(ms);
    stream.ps.data = bytecode(mesh_ps);
    stream.raster.data = desc.RasterizerState;
    stream.targets.data.NumRenderTargets = 1;
    stream.targets.data.RTFormats[0] = format;
    D3D12_PIPELINE_STATE_STREAM_DESC mesh_desc{sizeof(stream), &stream};
    ComPtr<ID3D12Device2> device2;
    CHECK(device.As(&device2));
    CHECK(device2->CreatePipelineState(&mesh_desc, IID_PPV_ARGS(&mesh)));
  }

  step("create the resources");
  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  const auto sampler_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  ComPtr<ID3D12DescriptorHeap> samplers, views, rtvs;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&samplers)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&views)));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtvs)));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 1, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}};
  auto target_desc = texture_desc;
  target_desc.Width = 1;
  target_desc.Format = format;
  target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> texture, target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&texture)));
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  device->CreateShaderResourceView(texture.Get(), nullptr, views->GetCPUDescriptorHandleForHeapStart());
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  // the texels, the indices of a strip and of a list with adjacency, the arguments of the indirect commands, and what
  // the buffer the shaders write holds before each: its float4, then its filled size
  struct Upload {
    alignas(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) float texels[2] = {0, 1};
    alignas(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) uint16_t strip[3] = {0, 1, 2};
    uint16_t adjacent[6] = {0, 0, 1, 1, 2, 2};
    D3D12_DRAW_ARGUMENTS draw = {3, 1, 0, 0};
    D3D12_DISPATCH_ARGUMENTS dispatch = {1, 1, 1};
    float seed[4] = {-1, -1, -1, -1};
    uint64_t filled = 0;
  } contents;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, sizeof(Upload), D3D12_RESOURCE_STATE_GENERIC_READ);
  constexpr UINT64 written_bytes = 48, filled_at = 32;
  auto written = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, written_bytes, D3D12_RESOURCE_STATE_COPY_DEST,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  constexpr UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, pitch, D3D12_RESOURCE_STATE_COPY_DEST);
  auto query_result = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && written && readback && query_result, "buffers were not created"))
    return verdict();
  void *mapped;
  CHECK(upload->Map(0, nullptr, &mapped));
  memcpy(mapped, &contents, sizeof(contents));
  upload->Unmap(0, nullptr);
  ComPtr<ID3D12QueryHeap> statistics, occlusion;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 1};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&statistics)));
  query_desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&occlusion)));
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
  ComPtr<ID3D12CommandSignature> draw_signature, dispatch_signature;
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&draw_signature)));
  argument.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
  signature_desc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&dispatch_signature)));

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  auto open = [&](ComPtr<ID3D12CommandAllocator> &allocator, ComPtr<ID3D12GraphicsCommandList> &list) {
    HRESULT hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
    return FAILED(hr) ? hr
                      : device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                                  IID_PPV_ARGS(&list));
  };
  {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK(open(allocator, list));
    D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {offsetof(Upload, texels), {DXGI_FORMAT_R32_FLOAT, 2, 1, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
  }

  // where a list leaves what its shader read
  enum Into { Target, Unordered, Streamed };
  struct Case {
    const char *name;
    ID3D12PipelineState *pipeline;
    D3D_PRIMITIVE_TOPOLOGY topology;
    Into into;
    std::function<void(ID3D12GraphicsCommandList *)> run;
    ID3D12RootSignature *signature = nullptr; // the version 1.0 one
    UINT sampler_offset = 0;
  };
  auto indexed = [&](UINT64 offset, UINT count) {
    return [&, offset, count](ID3D12GraphicsCommandList *list) {
      D3D12_INDEX_BUFFER_VIEW view{upload->GetGPUVirtualAddress() + offset, UINT(count * sizeof(uint16_t)),
                                   DXGI_FORMAT_R16_UINT};
      list->IASetIndexBuffer(&view);
      list->DrawIndexedInstanced(count, 1, 0, 0, 0);
    };
  };
  auto draw = [](UINT vertices) {
    return [vertices](ID3D12GraphicsCommandList *list) { list->DrawInstanced(vertices, 1, 0, 0); };
  };
  auto queried = [&](ID3D12QueryHeap *queries, D3D12_QUERY_TYPE type, auto inside) {
    return [&, queries, type, inside](ID3D12GraphicsCommandList *list) {
      list->BeginQuery(queries, type, 0);
      inside(list);
      list->EndQuery(queries, type, 0);
      list->ResolveQueryData(queries, type, 0, 1, query_result.Get(), 0);
    };
  };
  const auto strip = indexed(offsetof(Upload, strip), 3);
  const auto list_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, strip_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
  ComPtr<ID3D12CommandAllocator> bundle_allocator;
  ComPtr<ID3D12GraphicsCommandList> bundle;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), plain.Get(),
                                  IID_PPV_ARGS(&bundle)));
  bundle->SetGraphicsRootSignature(rs.Get());
  bundle->IASetPrimitiveTopology(list_topology);
  bundle->DrawInstanced(3, 1, 0, 0);
  CHECK(bundle->Close());
  auto draw_bundle = [&](ID3D12GraphicsCommandList *list) { list->ExecuteBundle(bundle.Get()); };
  std::vector<Case> cases = {
      {"draw", plain.Get(), list_topology, Target, draw(3)},
      {"indexed strip with a cut value", cut.Get(), strip_topology, Target, strip},
      {"draw with adjacency", plain.Get(), D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ, Target,
       indexed(offsetof(Upload, adjacent), 6)},
      {"geometry shader", geometry.Get(), list_topology, Target, draw(3)},
      {"geometry shader of a strip", geometry.Get(), strip_topology, Target, draw(3)},
      {"tessellated draw", tessellated.Get(), D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST, Target, draw(3)},
      {"draw in a pipeline statistics query", plain.Get(), list_topology, Target,
       queried(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, draw(3))},
      {"strip in a pipeline statistics query", cut.Get(), strip_topology, Target,
       queried(statistics.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, strip)},
      {"draw in an occlusion query", plain.Get(), list_topology, Target,
       queried(occlusion.Get(), D3D12_QUERY_TYPE_OCCLUSION, draw(3))},
      {"indirect draw", plain.Get(), list_topology, Target,
       [&](ID3D12GraphicsCommandList *list) {
         list->ExecuteIndirect(draw_signature.Get(), 1, upload.Get(), offsetof(Upload, draw), nullptr, 0);
       }},
      {"stream output", stream.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, Streamed, draw(1)},
      {"stream output of a varying count", stream_geometry.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, Streamed, draw(1)},
      {"dispatch", compute.Get(), D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, Unordered,
       [](ID3D12GraphicsCommandList *list) { list->Dispatch(1, 1, 1); }},
      {"indirect dispatch", compute.Get(), D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, Unordered,
       [&](ID3D12GraphicsCommandList *list) {
         list->ExecuteIndirect(dispatch_signature.Get(), 1, upload.Get(), offsetof(Upload, dispatch), nullptr, 0);
       }},
      {"draw in a bundle", nullptr, list_topology, Target, draw_bundle},
      {"same bundle with an unchanged table", nullptr, list_topology, Target, draw_bundle, nullptr, 2},
  };
  const auto group = [](ID3D12GraphicsCommandList *list) { list->Dispatch(1, 1, 1); };
  cases.push_back({"draw with a volatile range", volatile_draw.Get(), list_topology, Target, draw(3), volatile_rs.Get()});
  cases.push_back({"dispatch with a volatile range", volatile_dispatch.Get(), D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, Unordered,
                   group, volatile_rs.Get()});
  if (heap_rs) {
    cases.push_back({"draw that indexes the heap", heap_draw.Get(), list_topology, Target, draw(3), heap_rs.Get()});
    cases.push_back({"dispatch that indexes the heap", heap_dispatch.Get(), D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, Unordered,
                     group, heap_rs.Get()});
  }
  if (mesh)
    cases.push_back({"mesh shader", mesh.Get(), D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, Target,
                     [](ID3D12GraphicsCommandList *list) {
                       ComPtr<ID3D12GraphicsCommandList6> list6;
                       if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list6))))
                         list6->DispatchMesh(1100, 1, 1);
                     }});
  const UINT count = cases.size();

  std::vector<ComPtr<ID3D12CommandAllocator>> allocators(count);
  std::vector<ComPtr<ID3D12GraphicsCommandList>> lists(count);
  auto record = [&](UINT i) -> int {
    auto &c = cases[i];
    step("record: %s", c.name);
    if (lists[i]) {
      CHECK(allocators[i]->Reset());
      CHECK(lists[i]->Reset(allocators[i].Get(), nullptr));
    } else {
      CHECK(open(allocators[i], lists[i]));
    }
    auto list = lists[i].Get();
    list->ClearRenderTargetView(rtv, contents.seed, 0, nullptr);
    list->CopyBufferRegion(written.Get(), 0, upload.Get(), offsetof(Upload, seed), sizeof(contents.seed));
    list->CopyBufferRegion(written.Get(), filled_at, upload.Get(), offsetof(Upload, filled), sizeof(contents.filled));
    const auto state = c.into == Streamed ? D3D12_RESOURCE_STATE_STREAM_OUT : D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    transition(list, written.Get(), D3D12_RESOURCE_STATE_COPY_DEST, state);
    ID3D12DescriptorHeap *heaps[] = {views.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    if (c.pipeline)
      list->SetPipelineState(c.pipeline);
    const auto view_table = views->GetGPUDescriptorHandleForHeapStart();
    auto sampler_table = samplers->GetGPUDescriptorHandleForHeapStart();
    sampler_table.ptr += c.sampler_offset * sampler_stride;
    const auto signature = c.signature ? c.signature : rs.Get();
    if (c.into == Unordered) {
      list->SetComputeRootSignature(signature);
      list->SetComputeRootDescriptorTable(0, view_table);
      list->SetComputeRootDescriptorTable(1, sampler_table);
      list->SetComputeRootUnorderedAccessView(2, written->GetGPUVirtualAddress());
    } else {
      list->SetGraphicsRootSignature(signature);
      list->SetGraphicsRootDescriptorTable(0, view_table);
      list->SetGraphicsRootDescriptorTable(1, sampler_table);
      list->IASetPrimitiveTopology(c.topology);
      D3D12_VIEWPORT viewport{0, 0, 1, 1, 0, 1};
      D3D12_RECT scissor{0, 0, 1, 1};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      if (c.into == Streamed) {
        D3D12_STREAM_OUTPUT_BUFFER_VIEW view{written->GetGPUVirtualAddress(), filled_at,
                                             written->GetGPUVirtualAddress() + filled_at};
        list->SOSetTargets(0, 1, &view);
      } else {
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      }
    }
    c.run(list);
    transition(list, written.Get(), state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (c.into == Target) {
      transition(list, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
          src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      dst.PlacedFootprint = {0, {format, 1, 1, 1, pitch}};
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      transition(list, target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else {
      list->CopyBufferRegion(readback.Get(), 0, written.Get(), 0, 16);
    }
    transition(list, written.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(list->Close());
    return 0;
  };
  for (UINT i = 0; i < count; i++)
    if (record(i))
      return 1;

  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1};
  ComPtr<ID3D12DescriptorHeap> staging;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&staging)));
  auto write = [&](UINT slot, D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE mode, float red) {
    D3D12_SAMPLER_DESC sampler{filter, mode, mode, mode};
    if (red)
      std::copy_n(std::initializer_list<float>{red, 0.5f, 0.75f, 0.125f}.begin(), 4, sampler.BorderColor);
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    auto handle = samplers->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += slot * sampler_stride;
    if (!slot)
      return device->CreateSampler(&sampler, handle);
    const auto from = staging->GetCPUDescriptorHandleForHeapStart();
    device->CreateSampler(&sampler, from);
    device->CopyDescriptorsSimple(1, handle, from, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  };
  const auto clamp = D3D12_TEXTURE_ADDRESS_MODE_CLAMP, border = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
  auto run = [&](const char *when, float outside, float filtered) -> int {
    for (UINT i = 0; i < count; i++) {
      step("%s, %s", cases[i].name, when);
      CHECK(forget(readback.Get()));
      CHECK(execute(device.Get(), queue.Get(), lists[i].Get()));
      float *got;
      CHECK(readback->Map(0, nullptr, (void **)&got));
      float x = cases[i].sampler_offset ? 0 : outside, y = cases[i].sampler_offset ? 0.5f : filtered;
      expect(got[0] == x && got[1] == y, "read border %g and filtered %g, expected %g and %g", got[0], got[1], x, y);
      readback->Unmap(0, nullptr);
    }
    return 0;
  };
  write(0, D3D12_FILTER_MIN_MAG_MIP_POINT, border, 0);
  write(1, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, clamp, 0);
  write(2, D3D12_FILTER_MIN_MAG_MIP_POINT, clamp, 0);
  write(3, D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT, clamp, 0);
  if (run("ordinary samplers", 0, 0.5f))
    return 1;
  step("submit the lists together and write an unused sampler");
  ComPtr<ID3D12Fence> done;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
  std::vector<ID3D12CommandList *> all(count);
  std::ranges::transform(lists, all.begin(), [](auto &list) { return list.Get(); });
  D3D12_SAMPLER_DESC unused{D3D12_FILTER_ANISOTROPIC, clamp, clamp, clamp, 1, 4};
  unused.MaxLOD = D3D12_FLOAT32_MAX;
  auto spare = samplers->GetCPUDescriptorHandleForHeapStart();
  spare.ptr += 4 * sampler_stride;
  // a bundle can be shared, but a direct list cannot be submitted again before it completes.
  for (UINT64 round = 1; round <= 2; round++) {
    if (round == 2)
      device->CreateSampler(&unused, spare);
    queue->ExecuteCommandLists(count, all.data());
    CHECK(queue->Signal(done.Get(), round));
    CHECK(done->SetEventOnCompletion(round, nullptr));
    CHECK(device->GetDeviceRemovedReason());
  }
  if (run("submitted again after completion", 0, 0.5f))
    return 1;
  // each list becomes another's: where it bound its pipelines before, its allocator now holds other commands
  std::ranges::reverse(cases);
  for (UINT i = 0; i < count; i++)
    if (record(i))
      return 1;
  write(0, D3D12_FILTER_MIN_MAG_MIP_POINT, border, 0.25f);
  if (run("then a custom border color", 0.25f, 0.5f))
    return 1;
  write(1, D3D12_FILTER_MINIMUM_MIN_MAG_LINEAR_MIP_POINT, clamp, 0);
  if (run("then a minimum filter", 0.25f, 0))
    return 1;
  return verdict();
}
