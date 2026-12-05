// contract: view instancing at the tier the device reports (D3D12 View Instancing). a pipeline of N views
// (D3D12_VIEW_INSTANCING_DESC) runs each draw once for each view, view v at its location: the viewport
// pViewInstanceLocations[v].ViewportArrayIndex and render target array slice RenderTargetArrayIndex, added to the
// ones the shader feeding the rasterizer writes ("View Instance Locations"), every shader that reads SV_ViewID reading
// v ("SV_ViewID"). here:
// - three views at locations {viewport 1, slice 2}, {0, 0}, {1, 1}, the two viewports the halves of each slice of a
//   2D array: each view's triangle covers its half of its slice and nothing else, with its view and the draw's tag;
// - through each stage that can read SV_ViewID (the vertex, hull, domain, geometry, mesh and pixel shaders; dxil, SM
//   6.1, 6.5 for mesh); with dxbc, whose shaders cannot read it, the locations alone;
// - a geometry shader that writes slice 1 and viewport 0 moves each view one slice up;
// - with conservative rasterization, where the device has it, the same;
// - with D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING the views SetViewInstanceMask leaves draw, none for
//   the mask of a new list (0); without it every view draws whatever the mask ("SetViewInstanceMask");
// - a bundle starts with a mask of 0 and the mask it sets stays set after it ("Bundles do not inherit the view
//   instance mask in from the caller ... View instance mask state set by a bundle does leak back out");
// - ExecuteIndirect draws every view, with the list's arguments or a command's own ("ExecuteIndirect Interaction");
// - at tier 1 each view adds to the pipeline statistics as a draw of its own would ("Pipeline Statistics
//   Interaction"): IAVertices and IAPrimitives of a triangle, three or two times.
// https://microsoft.github.io/DirectX-Specs/d3d/ViewInstancing.html
#include "d3d12_test.hpp"
#include <array>
#include <functional>

static const char hlsl[] = R"hlsl(
#if VIEWS
#define VIEW_ARG uint view : SV_ViewID
#define VIEW_PARAM , VIEW_ARG
#define VIEW (view + 1)
#else
#define VIEW_ARG
#define VIEW_PARAM
#define VIEW 0
#endif
cbuffer C : register(b0) { uint tag; };
struct V { float4 pos : SV_Position; nointerpolation uint view : VIEWED; };
struct L { float4 pos : SV_Position; nointerpolation uint view : VIEWED; uint layer : SV_RenderTargetArrayIndex;
           uint viewport : SV_ViewportArrayIndex; };
float4 corner(uint id) { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1); }
V vs(uint id : SV_VertexID VIEW_PARAM) { V v; v.pos = corner(id); v.view = VIEW; return v; }
V vs_plain(uint id : SV_VertexID) { V v; v.pos = corner(id); v.view = 0; return v; }
[maxvertexcount(3)] void gs(triangle V p[3], inout TriangleStream<V> stream VIEW_PARAM) {
  for (uint i = 0; i < 3; i++) { V v = p[i]; v.view = VIEW; stream.Append(v); }
}
[maxvertexcount(3)] void gs_layer(triangle V p[3], inout TriangleStream<L> stream VIEW_PARAM) {
  for (uint i = 0; i < 3; i++) { L l; l.pos = p[i].pos; l.view = VIEW; l.layer = 1; l.viewport = 0; stream.Append(l); }
}
struct F { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; uint view : VIEWED; };
F hs_patch(VIEW_ARG) { F f; f.edges[0] = f.edges[1] = f.edges[2] = f.inside = 1; f.view = VIEW; return f; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("hs_patch")] V hs(InputPatch<V, 3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }
// the hull shader's view and its own, which must be the same
[domain("tri")] V ds(F f, float3 at : SV_DomainLocation, const OutputPatch<V, 3> patch VIEW_PARAM) {
  V v;
  v.pos = patch[0].pos * at.x + patch[1].pos * at.y + patch[2].pos * at.z;
  v.view = f.view == VIEW ? VIEW : 99;
  return v;
}
uint4 ps(V v VIEW_PARAM) : SV_Target { return uint4(tag, v.view, VIEW, 1); }
#if MESH
struct Payload { uint sent; };
[numthreads(1, 1, 1)] void as() { Payload p; p.sent = 5; DispatchMesh(1, 1, 1, p); }
[outputtopology("triangle")] [numthreads(3, 1, 1)]
void ms(uint i : SV_GroupThreadID, out vertices V verts[3], out indices uint3 tris[1] VIEW_PARAM) {
  SetMeshOutputCounts(3, 1);
  verts[i].pos = corner(i), verts[i].view = VIEW;
  if (i == 0) tris[0] = uint3(0, 1, 2);
}
[outputtopology("triangle")] [numthreads(3, 1, 1)]
void ms_amplified(uint i : SV_GroupThreadID, in payload Payload p, out vertices V verts[3], out indices uint3 tris[1]
                  VIEW_PARAM) {
  SetMeshOutputCounts(3, 1);
  verts[i].pos = corner(i), verts[i].view = p.sent == 5 ? VIEW : 99;
  if (i == 0) tris[0] = uint3(0, 1, 2);
}
#endif
)hlsl";

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T> struct alignas(void *) Subobject {
  D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
  T value{};
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const bool dxil = compiler.dxc;
  ComPtr<ID3D12Device2> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options3, sizeof(options3)));
  if (options3.ViewInstancingTier == D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED) {
    printf("skipped: the device has no view instancing\n");
    return 77;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7{};
  const bool mesh = dxil && SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))) &&
                    options7.MeshShaderTier != D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
  const std::vector<std::string> defines = {dxil ? "VIEWS=1" : "VIEWS=0", mesh ? "MESH=1" : "MESH=0"};
  auto compile = [&](const char *entry, const char *stage) {
    std::string profile = dxil ? std::string(stage) + (strcmp(stage, "ms") && strcmp(stage, "as") ? "_6_1" : "_6_5") : stage;
    auto code = compiler.compile(hlsl, entry, profile.c_str(), defines);
    expect(!code.empty(), "%s does not compile", entry);
    return code;
  };
  auto vs = compile("vs", "vs"), vs_plain = compile("vs_plain", "vs"), gs = compile("gs", "gs"),
       gs_layer = compile("gs_layer", "gs"), hs = compile("hs", "hs"), ds = compile("ds", "ds"), ps = compile("ps", "ps");
  std::string ms, as, ms_amplified;
  if (mesh)
    ms = compile("ms", "ms"), as = compile("as", "as"), ms_amplified = compile("ms_amplified", "ms");
  if (trace::wrong)
    return verdict();

  D3D12_ROOT_PARAMETER param{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  param.Constants.Num32BitValues = 1;
  auto rs = root_signature(device.Get(), {1, &param});
  CHECK(rs ? S_OK : E_FAIL);

  // the views' locations, {viewport, slice}
  const UINT width = 8, height = 2, slices = 4, views = 3;
  const D3D12_VIEW_INSTANCE_LOCATION locations[views] = {{1, 2}, {0, 0}, {1, 1}};
  struct Stream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS, D3D12_SHADER_BYTECODE> hs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS, D3D12_SHADER_BYTECODE> ds;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, D3D12_SHADER_BYTECODE> gs;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
  };
  struct MeshStream {
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature *> root;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE> as;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE> ms;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> formats;
    Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
  };
  // an absent stage's bytecode is null
  auto code = [](const std::string &shader) { return shader.empty() ? D3D12_SHADER_BYTECODE{} : bytecode(shader); };
  auto common = [&](auto &stream, bool masking) {
    stream.root.value = rs.Get();
    stream.ps.value = bytecode(ps);
    stream.raster.value = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    stream.raster.value.DepthClipEnable = TRUE;
    stream.formats.value.NumRenderTargets = 1;
    stream.formats.value.RTFormats[0] = DXGI_FORMAT_R32G32B32A32_UINT;
    stream.views.value = {views, locations,
                          masking ? D3D12_VIEW_INSTANCING_FLAG_ENABLE_VIEW_INSTANCE_MASKING : D3D12_VIEW_INSTANCING_FLAG_NONE};
  };
  auto create = [&](auto &stream) {
    D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = device->CreatePipelineState(&desc, IID_PPV_ARGS(&pso));
    expect(hr == S_OK, "the pipeline: %08lx", hr);
    return pso;
  };
  auto pipeline = [&](const std::string &v, const std::string &h, const std::string &d, const std::string &g,
                      bool masking = false, bool conservative = false) {
    Stream stream{};
    common(stream, masking);
    if (conservative)
      stream.raster.value.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_ON;
    stream.vs.value = code(v), stream.hs.value = code(h), stream.ds.value = code(d), stream.gs.value = code(g);
    stream.topology.value = h.empty() ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    return create(stream);
  };
  auto mesh_pipeline = [&](const std::string &a, const std::string &m) {
    MeshStream stream{};
    common(stream, false);
    stream.as.value = code(a), stream.ms.value = code(m);
    return create(stream);
  };
  // the next draw's pipeline, and the view its earlier stage reports where it can read SV_ViewID
  auto vertex = pipeline(vs, {}, {}, {}), masked = pipeline(vs, {}, {}, {}, true);
  if (trace::wrong)
    return verdict();

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator, bundle_allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle_allocator)));
  ComPtr<ID3D12GraphicsCommandList6> list;
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, slices, 1,
                                  DXGI_FORMAT_R32G32B32A32_UINT, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  D3D12_RENDER_TARGET_VIEW_DESC view_desc{DXGI_FORMAT_R32G32B32A32_UINT, D3D12_RTV_DIMENSION_TEXTURE2DARRAY};
  view_desc.Texture2DArray = {0, 0, slices, 0};
  device->CreateRenderTargetView(target.Get(), &view_desc, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[slices];
  UINT64 total;
  device->GetCopyableFootprints(&target_desc, 0, slices, 0, footprints, nullptr, nullptr, &total);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);

  // draw arguments for ExecuteIndirect: a draw, a constant then a draw, and a count of 1; and indices 0, 1, 2
  auto arguments = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 256, D3D12_RESOURCE_STATE_GENERIC_READ);
  {
    UINT *mapped;
    CHECK(arguments->Map(0, nullptr, (void **)&mapped));
    const UINT words[] = {3, 1, 0, 0, 13, 3, 1, 0, 0, 1, 0, 1, 2};
    memcpy(mapped, words, sizeof(words));
    arguments->Unmap(0, nullptr);
  }
  const D3D12_INDEX_BUFFER_VIEW indices{arguments->GetGPUVirtualAddress() + 10 * sizeof(UINT), 3 * sizeof(UINT),
                                        DXGI_FORMAT_R32_UINT};
  D3D12_INDIRECT_ARGUMENT_DESC draw_arg{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}, constant_args[2] = {
      {D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT}, {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}};
  constant_args[0].Constant = {0, 0, 1};
  ComPtr<ID3D12CommandSignature> draws, constant_draws;
  D3D12_COMMAND_SIGNATURE_DESC draws_desc{sizeof(D3D12_DRAW_ARGUMENTS), 1, &draw_arg},
      constant_desc{sizeof(UINT) + sizeof(D3D12_DRAW_ARGUMENTS), 2, constant_args};
  CHECK(device->CreateCommandSignature(&draws_desc, nullptr, IID_PPV_ARGS(&draws)));
  CHECK(device->CreateCommandSignature(&constant_desc, rs.Get(), IID_PPV_ARGS(&constant_draws)));

  ComPtr<ID3D12QueryHeap> queries;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS, 2};
  CHECK(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries)));
  auto statistics = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 2 * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS),
                           D3D12_RESOURCE_STATE_COPY_DEST);

  // a pass: the target cleared, the state every case starts from, the case's own calls, and every slice read back.
  // `drawn` lists the views it draws and their slice offset; `tag` is what each of their texels' x holds
  auto ok = [&](HRESULT hr, const char *what) { return expect(SUCCEEDED(hr), "%s: %08lx", what, hr); };
  auto pass = [&](const char *name, UINT tag, std::vector<UINT> drawn, UINT up, bool upstream,
                  const std::function<void()> &calls) {
    step("%s", name);
    if (!ok(forget(readback.Get()), "forget") || !ok(allocator->Reset(), "allocator reset") ||
        !ok(list->Reset(allocator.Get(), nullptr), "list reset"))
      return;
    const UINT clear_bits[4] = {};
    list->ClearRenderTargetView(rtv, (const float *)clear_bits, 0, nullptr);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRoot32BitConstant(0, tag, 0);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const D3D12_VIEWPORT viewports[2] = {{0, 0, width / 2, height, 0, 1}, {width / 2, 0, width / 2, height, 0, 1}};
    const D3D12_RECT scissors[2] = {{0, 0, width / 2, height}, {width / 2, 0, width, height}};
    list->RSSetViewports(2, viewports);
    list->RSSetScissorRects(2, scissors);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    calls();
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT s = 0; s < slices; s++) {
      D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
          src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      dst.PlacedFootprint = footprints[s], src.SubresourceIndex = s;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    BYTE *got;
    if (!ok(submit(device.Get(), queue.Get(), list.Get()), "submit") || !ok(readback->Map(0, nullptr, (void **)&got), "map"))
      return;
    for (UINT s = 0; s < slices; s++)
      for (UINT y = 0; y < height; y++)
        for (UINT x = 0; x < width; x++) {
          std::array<UINT, 4> want{}, texel;
          for (UINT v : drawn)
            if (locations[v].RenderTargetArrayIndex + up == s && locations[v].ViewportArrayIndex == x / (width / 2))
              want = {tag, upstream && dxil ? v + 1 : 0, dxil ? v + 1 : 0, 1};
          memcpy(texel.data(), got + footprints[s].Offset + y * footprints[s].Footprint.RowPitch + x * 16, 16);
          expect(texel == want, "slice %u texel %u,%u is %u,%u,%u,%u, want %u,%u,%u,%u", s, x, y, texel[0], texel[1],
                 texel[2], texel[3], want[0], want[1], want[2], want[3]);
        }
    readback->Unmap(0, nullptr);
  };
  const std::vector<UINT> all = {0, 1, 2};

  // every stage that can read the view; the list's mask, 0, ignored
  pass("vertex", 1, all, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->DrawInstanced(3, 1, 0, 0);
  });
  {
    auto geometry = pipeline(vs_plain, {}, {}, gs);
    pass("geometry", 2, all, 0, true, [&] {
      list->SetPipelineState(geometry.Get());
      list->DrawInstanced(3, 1, 0, 0);
    });
    auto layered = pipeline(vs_plain, {}, {}, gs_layer);
    pass("geometry writes slice 1 and viewport 0", 3, all, 1, true, [&] {
      list->SetPipelineState(layered.Get());
      list->DrawInstanced(3, 1, 0, 0);
    });
    auto tessellated = pipeline(vs_plain, hs, ds, {});
    pass("hull and domain", 4, all, 0, true, [&] {
      list->SetPipelineState(tessellated.Get());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
      list->DrawInstanced(3, 1, 0, 0);
    });
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
    if (options.ConservativeRasterizationTier != D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED) {
      auto conservative = pipeline(vs, {}, {}, {}, false, true);
      pass("conservative", 15, all, 0, true, [&] {
        list->SetPipelineState(conservative.Get());
        list->DrawInstanced(3, 1, 0, 0);
      });
    } else
      printf("note: conservative case not run (ConservativeRasterizationTier is NOT_SUPPORTED)\n");
    // the pixel shader alone: the vertex shader's report is the geometry shader's 0
    auto pixel = pipeline(vs_plain, {}, {}, {});
    pass("pixel", 5, all, 0, false, [&] {
      list->SetPipelineState(pixel.Get());
      list->IASetIndexBuffer(&indices);
      list->DrawIndexedInstanced(3, 1, 0, 0, 0);
    });
  }
  if (mesh) {
    auto meshes = mesh_pipeline({}, ms), amplified = mesh_pipeline(as, ms_amplified);
    pass("mesh", 6, all, 0, true, [&] {
      list->SetPipelineState(meshes.Get());
      list->DispatchMesh(1, 1, 1);
    });
    pass("amplification and mesh", 7, all, 0, true, [&] {
      list->SetPipelineState(amplified.Get());
      list->DispatchMesh(1, 1, 1);
    });
  } else
    printf("note: mesh shader cases not run (%s)\n", dxil ? "MeshShaderTier is NOT_SUPPORTED" : "dxbc has no mesh shaders");

  // the mask
  pass("masking, mask 0", 8, {}, 0, true, [&] {
    list->SetPipelineState(masked.Get());
    list->DrawInstanced(3, 1, 0, 0);
  });
  pass("masking, mask 101", 9, {0, 2}, 0, true, [&] {
    list->SetPipelineState(masked.Get());
    list->SetViewInstanceMask(0b101);
    list->DrawInstanced(3, 1, 0, 0);
  });
  pass("no masking, mask 010", 10, all, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->SetViewInstanceMask(0b010);
    list->DrawInstanced(3, 1, 0, 0);
  });
  {
    ComPtr<ID3D12GraphicsCommandList1> draw_bundle, mask_bundle;
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), nullptr,
                                    IID_PPV_ARGS(&draw_bundle)));
    draw_bundle->SetGraphicsRootSignature(rs.Get());
    draw_bundle->SetGraphicsRoot32BitConstant(0, 7, 0);
    draw_bundle->SetPipelineState(masked.Get());
    draw_bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    draw_bundle->DrawInstanced(3, 1, 0, 0);
    CHECK(draw_bundle->Close());
    CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle_allocator.Get(), nullptr,
                                    IID_PPV_ARGS(&mask_bundle)));
    mask_bundle->SetViewInstanceMask(0b010);
    CHECK(mask_bundle->Close());
    // the draw bundle's draw runs with a mask of 0; the caller's draw with the other bundle's 010
    pass("bundles", 11, {1}, 0, true, [&] {
      list->SetViewInstanceMask(0b111);
      list->ExecuteBundle(draw_bundle.Get());
      list->ExecuteBundle(mask_bundle.Get());
      list->SetGraphicsRoot32BitConstant(0, 11, 0);
      list->DrawInstanced(3, 1, 0, 0);
    });
  }

  // ExecuteIndirect: commands that only draw, as Metal's own indirect draws and with a count the GPU reads; and
  // commands that set the tag, 13
  pass("indirect", 12, all, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->ExecuteIndirect(draws.Get(), 1, arguments.Get(), 0, nullptr, 0);
  });
  pass("indirect, counted", 12, all, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->ExecuteIndirect(draws.Get(), 1, arguments.Get(), 0, arguments.Get(), 9 * sizeof(UINT));
  });
  pass("indirect, own constants", 13, all, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->SetGraphicsRoot32BitConstant(0, 0, 0);
    list->ExecuteIndirect(constant_draws.Get(), 1, arguments.Get(), 4 * sizeof(UINT), nullptr, 0);
  });

  // statistics: three views and two, a triangle each
  pass("statistics", 14, {0, 2}, 0, true, [&] {
    list->SetPipelineState(vertex.Get());
    list->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    list->DrawInstanced(3, 1, 0, 0);
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
    list->SetPipelineState(masked.Get());
    list->SetViewInstanceMask(0b101);
    list->BeginQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 1);
    list->ClearRenderTargetView(rtv, std::array<float, 4>{}.data(), 0, nullptr);
    list->DrawInstanced(3, 1, 0, 0);
    list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 1);
    list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0, 2, statistics.Get(), 0);
  });
  D3D12_QUERY_DATA_PIPELINE_STATISTICS *counts;
  CHECK(statistics->Map(0, nullptr, (void **)&counts));
  for (UINT q = 0; q < 2; q++) {
    const UINT64 drawn = q ? 2 : 3;
    expect(counts[q].IAVertices == 3 * drawn && counts[q].IAPrimitives == drawn,
           "%llu views: IAVertices %llu, IAPrimitives %llu, want %llu and %llu", drawn, counts[q].IAVertices,
           counts[q].IAPrimitives, 3 * drawn, drawn);
  }
  statistics->Unmap(0, nullptr);
  return verdict();
}
