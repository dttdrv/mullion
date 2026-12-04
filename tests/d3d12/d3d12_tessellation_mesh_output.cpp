// contract: a tessellated draw draws every patch whatever its domain shader puts out, as Direct3D 12 has no limit on
// the vertices of a draw. one draw of 64 patches in 40 instances, each patch 4 control points of one register, has
// small hull outputs, while at factor 64 each patch is 65 mesh threadgroups of vertices with a position and 8 more
// registers: past the payload and mesh geometry Apple7 and Apple8 give one mesh draw, where an M1 Pro drew 2505 of
// the 2560 patches and no error when only the payload counted. each patch covers the whole target and the pixel
// shader adds 1 (blend one + one) from values its vertices carry, so every pixel reads each patch and instance once
#include "d3d12_test.hpp"

static const char hlsl[] = R"hlsl(
struct Point { float4 at : PIXEL; };
Point vs(uint id : SV_VertexID) {
  uint corner = id % 4;
  Point p;
  p.at = float4(corner % 2, corner / 2, 1, 0);
  return p;
}
struct Factors { float edges[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
Factors factors() {
  Factors f;
  f.edges[0] = f.edges[1] = f.edges[2] = f.edges[3] = f.inside[0] = f.inside[1] = 64;
  return f;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)]
[patchconstantfunc("factors")] [maxtessfactor(64.0)] Point hs(InputPatch<Point, 4> patch, uint i : SV_OutputControlPointID) {
  return patch[i];
}
struct Vertex { float4 position : SV_Position; nointerpolation float4 extra[8] : EXTRA; };
[domain("quad")] Vertex ds(Factors f, float2 uv : SV_DomainLocation, const OutputPatch<Point, 4> patch) {
  float2 at = lerp(lerp(patch[0].at.xy, patch[1].at.xy, uv.x), lerp(patch[2].at.xy, patch[3].at.xy, uv.x), uv.y);
  Vertex v;
  v.position = float4(at.x * 2 - 1, 1 - at.y * 2, 0.5, 1);
  [unroll] for (uint k = 0; k < 8; k++)
    v.extra[k] = patch[k % 4].at.z * float4(1, 2, 3, 4) * (k + 1);
  return v;
}
float ps(Vertex v) : SV_Target {
  float sum = 0;
  [unroll] for (uint k = 0; k < 8; k++)
    sum += dot(v.extra[k], 1) / (k + 1);
  return sum / 80;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), hs = compiler.compile(hlsl, "hs", "hs"),
       ds = compiler.compile(hlsl, "ds", "ds"), ps = compiler.compile(hlsl, "ps", "ps");
  if (vs.empty() || hs.empty() || ds.empty() || ps.empty()) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D12Device> device;
  CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  const UINT patches = 64, instances = 40, size = 8, vertices = 4 * patches;
  auto rs = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
  if (!rs) {
    printf("failed: root signature\n");
    return 1;
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.VS = bytecode(vs);
  desc.HS = bytecode(hs);
  desc.DS = bytecode(ds);
  desc.PS = bytecode(ps);
  auto &blend = desc.BlendState.RenderTarget[0];
  blend.BlendEnable = TRUE;
  blend.SrcBlend = blend.DestBlend = blend.SrcBlendAlpha = blend.DestBlendAlpha = D3D12_BLEND_ONE;
  blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  blend.LogicOp = D3D12_LOGIC_OP_NOOP;
  blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = UINT_MAX;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));

  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12DescriptorHeap> rtvs;
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 readback_size;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &readback_size);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, readback_size, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!readback) {
    printf("failed: buffers not created\n");
    return 1;
  }

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));

  const float zero[4] = {};
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->SetGraphicsRootSignature(rs.Get());
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
  D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->DrawInstanced(vertices, instances, 0, 0);
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  dst.PlacedFootprint = footprint;
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  HRESULT hr = submit(device.Get(), queue.Get(), list.Get());
  if (!expect(SUCCEEDED(hr), "the list ran: 0x%08x", unsigned(hr)))
    return verdict();
  BYTE *got;
  CHECK(readback->Map(0, nullptr, (void **)&got));
  const UINT want = patches * instances;
  UINT right = 0, first = UINT_MAX;
  float seen = 0;
  for (UINT y = 0; y < size; y++)
    for (UINT x = 0; x < size; x++) {
      float value = ((const float *)(got + y * footprint.Footprint.RowPitch))[x];
      if (value == float(want))
        right++;
      else if (first == UINT_MAX)
        first = y * size + x, seen = value;
    }
  readback->Unmap(0, nullptr);
  expect(right == size * size, "%u of %u pixels read %u; pixel (%u, %u) reads %g", right, size * size, want,
         first % size, first / size, seen);
  return verdict();
}
