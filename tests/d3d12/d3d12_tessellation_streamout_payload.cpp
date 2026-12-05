// contract: stream output after a tessellator (D3D11.3 14) is available for any hull shader Direct3D accepts: adding
// stream output to a pipeline whose hull shader made a pipeline without it does not make it fail. the patch is 32
// control points of 28 registers, whose payload at factor 64 is near the limit of an object threadgroup's whatever
// its constants, and the constants go through every count D3D allows past the factors (32 registers in all): at most
// of the counts, a payload without stream output's part fits where one with it does not. each pipeline with stream
// output is made, then draws one patch at factor 1, whose two triangles' six vertices are written.
#include "d3d12_test.hpp"
#include <string>

static const char shaders[] = R"hlsl(
struct CP { float4 v[28] : V; };
CP vs(uint id : SV_VertexID) {
  CP o;
  [unroll] for (uint i = 0; i < 28; i++) o.v[i] = float4(id, i, 0, 1);
  return o;
}
struct PC { float edges[4] : SV_TessFactor; float insides[2] : SV_InsideTessFactor; float extra[N] : EXTRA; };
PC pc(InputPatch<CP, 4> p) {
  PC o;
  [unroll] for (uint e = 0; e < 4; e++) o.edges[e] = 1;
  o.insides[0] = o.insides[1] = 1;
  [unroll] for (uint x = 0; x < N; x++) o.extra[x] = p[x % 4].v[x % 28].x;
  return o;
}
[domain("quad")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(32)]
[patchconstantfunc("pc")] [maxtessfactor(64)]
CP hs(InputPatch<CP, 4> p, uint i : SV_OutputControlPointID) { return p[i % 4]; }
struct DS { float4 pos : SV_Position; float4 sum : SUM; };
[domain("quad")] DS ds(PC pc, float2 uv : SV_DomainLocation, const OutputPatch<CP, 32> p) {
  DS o;
  o.pos = float4(uv, 0, 1);
  o.sum = 0;
  [unroll] for (uint x = 0; x < N; x++) o.sum.x += pc.extra[x];
  [unroll] for (uint c = 0; c < 32; c++) [unroll] for (uint r = 0; r < 28; r++) o.sum += p[c].v[r];
  return o;
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT});
  if (!expect(bool(rs), "the root signature is refused"))
    return verdict();
  const D3D12_SO_DECLARATION_ENTRY entry{0, "SUM", 0, 0, 4, 0};
  const UINT stride = sizeof(float[4]), vertices = 6;
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, stride * vertices + sizeof(UINT64), D3D12_RESOURCE_STATE_STREAM_OUT);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, sizeof(UINT64), D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(out && readback, "the buffers are refused"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  // 1 to 26 patch constants past the 6 factors, one register each
  for (unsigned extra = 1; extra <= 26; extra++) {
    step("%u patch constants past the factors", extra);
    std::vector<std::string> d = {"N=" + std::to_string(extra)};
    auto vs = compiler.compile(shaders, "vs", "vs", d), hs = compiler.compile(shaders, "hs", "hs", d),
         ds = compiler.compile(shaders, "ds", "ds", d);
    if (!expect(!vs.empty() && !hs.empty() && !ds.empty(), "HLSL did not compile"))
      return verdict();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(vs)};
    desc.HS = bytecode(hs);
    desc.DS = bytecode(ds);
    desc.StreamOutput = {&entry, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM};
    desc.SampleMask = ~0u;
    desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    desc.SampleDesc = {1, 0};
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso));
    if (!expect(SUCCEEDED(hr), "%u patch constants: the pipeline with stream output is refused: %08lx", extra, hr))
      continue;
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pso.Get()));
    list->SetGraphicsRootSignature(rs.Get());
    // the filled size starts at 0
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER zero{out->GetGPUVirtualAddress() + stride * vertices, 0};
    ComPtr<ID3D12GraphicsCommandList2> list2;
    CHECK(list.As(&list2));
    list2->WriteBufferImmediate(1, &zero, nullptr);
    D3D12_STREAM_OUTPUT_BUFFER_VIEW view{out->GetGPUVirtualAddress(), stride * vertices,
                                         out->GetGPUVirtualAddress() + stride * vertices};
    list->SOSetTargets(0, 1, &view);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
    list->DrawInstanced(4, 1, 0, 0);
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, out.Get(), stride * vertices, sizeof(UINT64));
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_STREAM_OUT);
    CHECK(list->Close());
    CHECK(execute(device.Get(), queue.Get(), list.Get()));
    UINT64 *filled;
    CHECK(readback->Map(0, nullptr, (void **)&filled));
    expect(*filled == stride * vertices, "%u patch constants: %llu bytes written, want %u", extra,
           (unsigned long long)*filled, stride * vertices);
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
