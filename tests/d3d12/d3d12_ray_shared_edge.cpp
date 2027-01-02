// contract: a ray that strikes an edge or a vertex that triangles of a structure share intersects only one of them
// (DXR functional spec, "Fixed function ray-triangle intersection specification",
// https://microsoft.github.io/DirectX-Specs/d3d/Raytracing.html#fixed-function-ray-triangle-intersection-specification:
// "A single ray striking an edge in a scene must report an intersection with only one of the incident triangles", and
// the same for a vertex), so the any hit shader of a triangle that is not opaque runs once for the shared point. which
// triangle that is the spec leaves open, and the test does not check it. triangles at another distance are hits of
// their own, on an edge as well.
// the any hit shader counts its invocations per ray and ignores each hit, so the ray meets every triangle in its way;
// a ray query of each ray counts the triangle candidates its Proceed returns, which the same rule holds for.
#include "d3d12_test.hpp"

// the ray tracing pipeline's library, or with INLINE the ray queries' compute shader. the origins are root constants:
// Metal's shader validation can zero a shader's program-scope constants (TESTING.md 6.1)
static const char hlsl[] = R"hlsl(
RaytracingAccelerationStructure scene : register(t0);
RWStructuredBuffer<uint> counts : register(u0);
cbuffer Rays : register(b0) { float4 origins[RAYS]; };
RayDesc ray_of(uint index) {
  RayDesc ray = { float3(origins[index].xy, -5), 0, float3(0, 0, 1), 100 };
  return ray;
}

#ifdef INLINE
[numthreads(1, 1, 1)]
void cs(uint3 id : SV_DispatchThreadID) {
  RayQuery<RAY_FLAG_NONE> query;
  query.TraceRayInline(scene, 0, 0xff, ray_of(id.x));
  uint candidates = 0;
  while (query.Proceed())
    candidates += query.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE;
  counts[RAYS + id.x] = candidates;
}
#else
struct Payload { uint unused; };

[shader("raygeneration")]
void raygen() {
  Payload p = { 0 };
  TraceRay(scene, 0, 0xff, 0, 1, 0, ray_of(DispatchRaysIndex().x), p);
}
[shader("miss")]
void miss(inout Payload p) {}
[shader("closesthit")]
void closest(inout Payload p, in BuiltInTriangleIntersectionAttributes a) {}
[shader("anyhit")]
void any_hit(inout Payload p, in BuiltInTriangleIntersectionAttributes a) {
  InterlockedAdd(counts[DispatchRaysIndex().x], 1);
  IgnoreHit();
}
#endif
)hlsl";

// a quad of two triangles over (0, 0) to (2, 2) whose diagonal runs from (2, 0) to (0, 2); a fan of six triangles
// around (5, 1), whose first edge runs along y = 1; and the fan again around (15, 1) at z 1 and z 2, whose candidates
// on a shared edge come at two distances
struct Scene {
  std::vector<float> vertices;
  std::vector<uint16_t> indices;
  uint16_t
  vertex(float x, float y, float z) {
    vertices.insert(vertices.end(), {x, y, z});
    return uint16_t(vertices.size() / 3 - 1);
  }
  void
  triangle(uint16_t a, uint16_t b, uint16_t c) {
    indices.insert(indices.end(), {a, b, c});
  }
  void
  fan(float x, float y, float z) {
    static const float s = 0.8660254f, outer[6][2] = {{1, 0}, {0.5f, s}, {-0.5f, s}, {-1, 0}, {-0.5f, -s}, {0.5f, -s}};
    uint16_t centre = vertex(x, y, z), first = vertex(x + outer[0][0], y + outer[0][1], z);
    for (uint16_t k = 1; k < 6; k++)
      vertex(x + outer[k][0], y + outer[k][1], z);
    for (uint16_t k = 0; k < 6; k++)
      triangle(centre, first + k, first + (k + 1) % 6);
  }
};

struct Ray {
  float x, y;
  UINT want;
  const char *what;
};
static const Ray rays[] = {
    {1, 1, 1, "the quad's diagonal at its middle"},
    {0.5f, 1.5f, 1, "the quad's diagonal"},
    {0.5f, 0.5f, 1, "inside the quad"},
    {5, 1, 1, "the fan's centre"},
    {5.5f, 1, 1, "the fan's first edge"},
    {4.75f, 1, 1, "the fan's fourth edge"},
    {15, 1, 2, "the stacked fans' centres"},
    {15.5f, 1, 2, "the stacked fans' first edges"},
    {15.25f, 1.25f, 2, "inside the stacked fans"},
    {20, 20, 0, "nothing"},
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: ray tracing libraries need DXC\n");
    return 77;
  }
  step("compile the shaders");
  const UINT count = std::size(rays);
  std::vector<std::string> defines{"RAYS=" + std::to_string(count)};
  auto library = compiler.compile(hlsl, "", "lib_6_3", defines);
  defines.push_back("INLINE=1");
  auto inline_cs = compiler.compile(hlsl, "cs", "cs_6_5", defines);
  if (library.empty() || inline_cs.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
  if (options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_0) {
    printf("skipped: no ray tracing\n");
    return 77;
  }
  // ray queries are ray tracing tier 1.1 and shader model 6.5: without them only the pipeline's rays run
  D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_5};
  bool queries = options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1 &&
                 SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
                 model.HighestShaderModel >= D3D_SHADER_MODEL_6_5;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList4> list;
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  step("build the structures");
  Scene scene;
  uint16_t a = scene.vertex(0, 0, 0), b = scene.vertex(2, 0, 0), c = scene.vertex(0, 2, 0), d = scene.vertex(2, 2, 0);
  scene.triangle(a, b, c);
  scene.triangle(d, c, b);
  scene.fan(5, 1, 0);
  scene.fan(15, 1, 1);
  scene.fan(15, 1, 2);
  // the instance, then the vertices, then the indices
  const UINT64 instance_bytes = sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
               vertex_bytes = scene.vertices.size() * sizeof(float),
               index_bytes = scene.indices.size() * sizeof(uint16_t);
  auto input = buffer(
      device.Get(), D3D12_HEAP_TYPE_UPLOAD, instance_bytes + vertex_bytes + index_bytes,
      D3D12_RESOURCE_STATE_GENERIC_READ
  );
  uint8_t *inputs;
  CHECK(input->Map(0, nullptr, (void **)&inputs));
  memcpy(inputs + instance_bytes, scene.vertices.data(), vertex_bytes);
  memcpy(inputs + instance_bytes + vertex_bytes, scene.indices.data(), index_bytes);
  auto *instance = (D3D12_RAYTRACING_INSTANCE_DESC *)inputs;
  auto at = input->GetGPUVirtualAddress();
  D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
  geometry.Triangles = {
      0,
      DXGI_FORMAT_R16_UINT,
      DXGI_FORMAT_R32G32B32_FLOAT,
      (UINT)scene.indices.size(),
      (UINT)(scene.vertices.size() / 3),
      at + instance_bytes + vertex_bytes,
      {at + instance_bytes, 3 * sizeof(float)}
  };
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS bottom{
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, 1, D3D12_ELEMENTS_LAYOUT_ARRAY
  };
  bottom.pGeometryDescs = &geometry;
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS top{
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
      1, D3D12_ELEMENTS_LAYOUT_ARRAY
  };
  top.InstanceDescs = at;
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bottom_info{}, top_info{};
  device->GetRaytracingAccelerationStructurePrebuildInfo(&bottom, &bottom_info);
  device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &top_info);
  if (!expect(bottom_info.ResultDataMaxSizeInBytes && top_info.ResultDataMaxSizeInBytes, "prebuild information"))
    return verdict();
  auto structure = [&](UINT64 bytes) {
    return buffer(
        device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
    );
  };
  auto bottom_memory = structure(bottom_info.ResultDataMaxSizeInBytes);
  auto top_memory = structure(top_info.ResultDataMaxSizeInBytes);
  auto scratch = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT,
      std::max(bottom_info.ScratchDataSizeInBytes, top_info.ScratchDataSizeInBytes),
      D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  *instance = {};
  for (UINT k = 0; k < 3; k++)
    instance->Transform[k][k] = 1;
  instance->InstanceMask = 0xff;
  instance->AccelerationStructure = bottom_memory->GetGPUVirtualAddress();
  D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{
      bottom_memory->GetGPUVirtualAddress(), bottom, 0, scratch->GetGPUVirtualAddress()
  };
  list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
  list->ResourceBarrier(1, &uav);
  build = {top_memory->GetGPUVirtualAddress(), top, 0, scratch->GetGPUVirtualAddress()};
  list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
  list->ResourceBarrier(1, &uav);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  step("create the state object");
  // the structure, the counts, and each ray's origin in a float4
  D3D12_ROOT_PARAMETER parameters[3]{
      {D3D12_ROOT_PARAMETER_TYPE_SRV}, {D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}
  };
  parameters[2].Constants = {0, 0, 4 * count};
  auto global_rs = root_signature(device.Get(), {3, parameters});
  if (!expect(!!global_rs, "root signature"))
    return verdict();
  D3D12_DXIL_LIBRARY_DESC code{bytecode(library)};
  D3D12_HIT_GROUP_DESC group{L"group", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"any_hit", L"closest"};
  D3D12_RAYTRACING_SHADER_CONFIG shader_config{sizeof(UINT), sizeof(float) * 2};
  D3D12_RAYTRACING_PIPELINE_CONFIG pipeline_config{1};
  D3D12_GLOBAL_ROOT_SIGNATURE global{global_rs.Get()};
  D3D12_STATE_SUBOBJECT subobjects[] = {
      {D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &code},
      {D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &group},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &shader_config},
      {D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pipeline_config},
      {D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global},
  };
  D3D12_STATE_OBJECT_DESC desc{D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, (UINT)std::size(subobjects), subobjects};
  ComPtr<ID3D12StateObject> state;
  CHECK(device->CreateStateObject(&desc, IID_PPV_ARGS(&state)));
  ComPtr<ID3D12StateObjectProperties> properties;
  CHECK(state.As(&properties));
  ComPtr<ID3D12PipelineState> inline_pso;
  D3D12_COMPUTE_PIPELINE_STATE_DESC inline_desc{global_rs.Get(), bytecode(inline_cs)};
  if (queries)
    CHECK(device->CreateComputePipelineState(&inline_desc, IID_PPV_ARGS(&inline_pso)));

  // the table: the ray generation, miss and hit group records
  const UINT stride = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
  auto table = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 3 * stride, D3D12_RESOURCE_STATE_GENERIC_READ);
  uint8_t *records;
  CHECK(table->Map(0, nullptr, (void **)&records));
  memset(records, 0, 3 * stride);
  const wchar_t *names[] = {L"raygen", L"miss", L"group"};
  for (UINT r = 0; r < 3; r++) {
    auto identifier = properties->GetShaderIdentifier(names[r]);
    if (!expect(!!identifier, "identifier of %ls", names[r]))
      return verdict();
    memcpy(records + r * stride, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
  }

  // the any hit shaders' counts, then the ray queries'. they start at a value neither leaves, and are cleared to zero
  // by the copy before the dispatches
  const UINT64 bytes = 2 * count * sizeof(UINT);
  auto counts = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_COPY_DEST,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto zeros = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  UINT *zero, *out;
  CHECK(zeros->Map(0, nullptr, (void **)&zero));
  memset(zero, 0, bytes);
  CHECK(readback->Map(0, nullptr, (void **)&out));
  memset(out, 0xab, bytes);

  step("trace");
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  list->CopyBufferRegion(counts.Get(), 0, zeros.Get(), 0, bytes);
  transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->SetComputeRootSignature(global_rs.Get());
  list->SetComputeRootShaderResourceView(0, top_memory->GetGPUVirtualAddress());
  list->SetComputeRootUnorderedAccessView(1, counts->GetGPUVirtualAddress());
  std::vector<float> origins;
  for (auto &r : rays)
    origins.insert(origins.end(), {r.x, r.y, 0, 0});
  list->SetComputeRoot32BitConstants(2, 4 * count, origins.data(), 0);
  list->SetPipelineState1(state.Get());
  auto record = [&](UINT r) { return table->GetGPUVirtualAddress() + r * stride; };
  D3D12_DISPATCH_RAYS_DESC dispatch{
      {record(0), stride}, {record(1), stride, stride}, {record(2), stride, stride}, {}, count, 1, 1
  };
  list->DispatchRays(&dispatch);
  if (queries) {
    list->SetPipelineState(inline_pso.Get());
    list->Dispatch(count, 1, 1);
  }
  transition(list.Get(), counts.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
  list->CopyBufferRegion(readback.Get(), 0, counts.Get(), 0, bytes);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  step("compare");
  for (UINT i = 0; i < count; i++) {
    expect(
        out[i] == rays[i].want, "ray %u through %s at %g,%g: %u any hit invocations, want %u", i, rays[i].what,
        rays[i].x, rays[i].y, out[i], rays[i].want
    );
    expect(
        !queries || out[count + i] == rays[i].want, "ray query %u through %s at %g,%g: %u triangle candidates, want %u",
        i, rays[i].what, rays[i].x, rays[i].y, out[count + i], rays[i].want
    );
  }
  // the pipeline's rays were right, and the ray queries could not run
  if (!queries && !trace::wrong) {
    printf("skipped: ray queries need ray tracing tier 1.1 and shader model 6.5\n");
    return 77;
  }
  return verdict();
}
