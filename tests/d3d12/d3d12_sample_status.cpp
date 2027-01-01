// contract: a shader whose texture samples ignore the residency status result still reads the texture, in every form
// the converter emits: one sample, independent samples, samples in branches and loops, an implicit-derivative sample
// after a discard in divergent control flow, comparison sampling, array sampling, and a vertex shader's sample.
// a minimum filter sampler before the pipelines makes the device emulate minimum and maximum filters, the shape Metal
// 26 refuses indirect command buffers for (AGXMetal Code=3) and miscompiles when the AIR sample's i8 status is unused;
// the converter keeps the status live (AIRBuilder::KeepSampleStatus). MULLION_AIRCONV_SKIP=sample-status leaves the
// workaround out.
#include "d3d12_test.hpp"
#include <array>
#include <functional>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { uint mode; };
Texture2D<float4> tex : register(t0);
Texture2D<float> cmpTex : register(t1);
Texture2DArray<float4> arr : register(t2);
SamplerState samp : register(s0);
SamplerComparisonState cmpSamp : register(s1);
struct Varying { float4 position : SV_Position; float2 uv : TEXCOORD0; };
#if CASE == 7
Varying vs(uint id : SV_VertexID) {
  Varying o;
  float2 p = float2((id << 1) & 2, id & 2);
  o.position = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = tex.SampleLevel(samp, float2(0.25, 0.25), 0).rg;
  return o;
}
float4 ps(Varying i) : SV_Target { return float4(i.uv, 0.0, 1.0); }
#else
Varying vs(uint id : SV_VertexID) {
  Varying o;
  float2 p = float2((id << 1) & 2, id & 2);
  o.position = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
  o.uv = float2(0.25, 0.25);
  return o;
}
float4 ps(Varying i) : SV_Target {
#if CASE == 0
  return tex.Sample(samp, float2(0.25, 0.25));
#elif CASE == 1
  float4 a = tex.Sample(samp, float2(0.25, 0.25));
  float4 b = tex.Sample(samp, float2(0.75, 0.25));
  return float4(a.r, b.g, a.b, 1.0);
#elif CASE == 2
  if (mode)
    return tex.Sample(samp, float2(0.25, 0.25));
  return tex.Sample(samp, float2(0.75, 0.75));
#elif CASE == 3
  float4 sum = 0;
  for (uint k = 0; k < 4; k++)
    sum += tex.SampleLevel(samp, float2((k & 1) ? 0.75 : 0.25, k < 2 ? 0.25 : 0.75), 0);
  return sum * 0.25;
#elif CASE == 4
  if (i.position.x < 2.0 && i.position.y < 2.0)
    discard;
  return tex.Sample(samp, float2(0.25, 0.25));
#elif CASE == 5
  float low = cmpTex.SampleCmpLevelZero(cmpSamp, float2(0.5, 0.5), 0.75);
  float high = cmpTex.SampleCmpLevelZero(cmpSamp, float2(0.5, 0.5), 0.25);
  return float4(low, high, 0.5, 1.0);
#elif CASE == 6
  return arr.SampleLevel(samp, float3(0.5, 0.5, 1.0), 0);
#elif CASE == 8
  uint status;
  float4 v = tex.SampleGrad(samp, float2(0.25, 0.25), float2(1, 0), float2(0, 1), int2(0, 0), 0.0, status);
  return float4(v.rgb, CheckAccessFullyMapped(status) ? 1.0 : 0.0);
#elif CASE == 9
  uint status;
  float4 v = tex.SampleLevel(samp, float2(0.25, 0.25), 0, int2(0, 0), status);
  return float4(v.rgb, CheckAccessFullyMapped(status) ? 1.0 : 0.0);
#elif CASE == 10
  float4 v = tex.SampleLevel(samp, float2(0.25, 0.25), 0, int2(0, 0));
  return float4(v.rgb, 1.0);
#endif
}
#endif
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  // a sampler with a minimum filter makes the device's pipelines emulate minimum and maximum filters
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_DESCRIPTOR_RANGE ranges[2]{
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 2, 0, 0}
  };
  D3D12_ROOT_PARAMETER params[3]{};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[0].Constants = {0, 0, 1};
  params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  for (UINT i = 1; i < 3; i++) {
    params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[i].DescriptorTable = {1, &ranges[i - 1]};
    params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  auto rs = root_signature(device.Get(), {3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
  if (!expect(rs != nullptr, "root signature"))
    return verdict();

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC texture_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 2, 2, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE
  };
  ComPtr<ID3D12Resource> texture, cmp_tex, array_tex, target, readback;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&texture)));
  auto cmp_desc = texture_desc;
  cmp_desc.Width = cmp_desc.Height = 1;
  cmp_desc.Format = DXGI_FORMAT_R32_FLOAT;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &cmp_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&cmp_tex)));
  auto array_desc = texture_desc;
  array_desc.Width = array_desc.Height = 1;
  array_desc.DepthOrArraySize = 2;
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &array_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                        nullptr, IID_PPV_ARGS(&array_tex)));
  const UINT side = 4;
  D3D12_RESOURCE_DESC target_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                        nullptr, IID_PPV_ARGS(&target)));
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
  UINT64 readback_size = 0;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &readback_size);
  readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, readback_size, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(readback != nullptr, "readback buffer"))
    return verdict();

  D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                       D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  ComPtr<ID3D12DescriptorHeap> srvs, samplers, rtvs;
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&srvs)));
  const auto srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto srv_at = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{srvs->GetCPUDescriptorHandleForHeapStart().ptr + srv_step * i};
  };
  device->CreateShaderResourceView(texture.Get(), nullptr, srv_at(0));
  device->CreateShaderResourceView(cmp_tex.Get(), nullptr, srv_at(1));
  D3D12_SHADER_RESOURCE_VIEW_DESC array_view{};
  array_view.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  array_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  array_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  array_view.Texture2DArray = {0, 1, 0, 2, 0};
  device->CreateShaderResourceView(array_tex.Get(), &array_view, srv_at(2));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&samplers)));
  const auto sampler_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  auto sampler_at = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{samplers->GetCPUDescriptorHandleForHeapStart().ptr + sampler_step * i};
  };
  D3D12_SAMPLER_DESC point{};
  point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  point.AddressU = point.AddressV = point.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  point.MaxLOD = D3D12_FLOAT32_MAX;
  device->CreateSampler(&point, sampler_at(0));
  D3D12_SAMPLER_DESC compare = point;
  compare.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
  compare.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
  device->CreateSampler(&compare, sampler_at(1));
  heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  {
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ComPtr<ID3D12DescriptorHeap> minmax;
    CHECK(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&minmax)));
    D3D12_SAMPLER_DESC minimum{};
    minimum.Filter = D3D12_FILTER_MINIMUM_MIN_LINEAR_MAG_MIP_POINT;
    minimum.AddressU = minimum.AddressV = minimum.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    minimum.MaxLOD = D3D12_FLOAT32_MAX;
    minimum.MaxAnisotropy = 1;
    device->CreateSampler(&minimum, minmax->GetCPUDescriptorHandleForHeapStart());
  }
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
  desc.SampleDesc = {1, 0};
  std::array<ComPtr<ID3D12PipelineState>, 11> pipelines;
  for (UINT c = 0; c < pipelines.size(); c++) {
    step("create the CASE=%u pipeline", c);
    auto vs = compiler.compile(hlsl, "vs", "vs", {"CASE=" + std::to_string(c)});
    auto ps = compiler.compile(hlsl, "ps", "ps", {"CASE=" + std::to_string(c)});
    if (!expect(!vs.empty() && !ps.empty(), "CASE=%u did not compile", c))
      return verdict();
    desc.VS = bytecode(vs);
    desc.PS = bytecode(ps);
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipelines[c])));
  }

  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  constexpr UINT pitch = 256;
  {
    auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 4 * pitch, D3D12_RESOURCE_STATE_GENERIC_READ);
    void *mapped;
    CHECK(upload->Map(0, nullptr, &mapped));
    memset(mapped, 0, 4 * pitch);
    float *rows = static_cast<float *>(mapped);
    memcpy(rows, std::array<float, 8>{0.25f, 0.5f, 0.75f, 1.0f, 0.5f, 0.25f, 1.0f, 1.0f}.data(), 8 * sizeof(float));
    memcpy(rows + pitch / sizeof(float),
           std::array<float, 8>{0.75f, 1.0f, 0.25f, 1.0f, 1.0f, 0.75f, 0.5f, 1.0f}.data(), 8 * sizeof(float));
    *(float *)((char *)mapped + 2 * pitch) = 0.5f;
    memcpy((char *)mapped + 3 * pitch, std::array<float, 4>{0.6f, 0.4f, 0.2f, 1.0f}.data(), 4 * sizeof(float));
    upload->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {0, {DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 2, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    dst = {cmp_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.PlacedFootprint = {2 * pitch, {DXGI_FORMAT_R32_FLOAT, 1, 1, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    dst = {array_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 1;
    src.PlacedFootprint = {3 * pitch, {DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 1, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), cmp_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), array_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!expect(submit(device.Get(), queue.Get(), list.Get()) == S_OK, "texture initialization"))
      return verdict();
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
  }

  using Expected = std::function<std::array<float, 4>(UINT, UINT)>;
  auto check_case = [&](const char *name, ID3D12PipelineState *pso, UINT mode, Expected expected) -> int {
    step("%s", name);
    list->SetDescriptorHeaps(0, nullptr);
    ID3D12DescriptorHeap *heaps[] = {srvs.Get(), samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRoot32BitConstants(0, 1, &mode, 0);
    list->SetGraphicsRootDescriptorTable(1, srvs->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(2, samplers->GetGPUDescriptorHandleForHeapStart());
    const D3D12_VIEWPORT viewport{0, 0, (float)side, (float)side, 0, 1};
    const D3D12_RECT scissor{0, 0, (LONG)side, (LONG)side};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float zero[4] = {};
    list->ClearRenderTargetView(rtv, zero, 0, nullptr);
    list->SetPipelineState(pso);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
        src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (!expect(submit(device.Get(), queue.Get(), list.Get()) == S_OK, "%s ran", name))
      return 1;
    void *bytes;
    CHECK(readback->Map(0, nullptr, &bytes));
    for (UINT y = 0; y < side; y++)
      for (UINT x = 0; x < side; x++) {
        const float *pixel =
            reinterpret_cast<const float *>(static_cast<const char *>(bytes) + y * footprint.Footprint.RowPitch) +
            x * 4;
        auto want = expected(x, y);
        expect(pixel[0] == want[0] && pixel[1] == want[1] && pixel[2] == want[2] && pixel[3] == want[3],
               "%s pixel %u,%u: %g, %g, %g, %g, want %g, %g, %g, %g", name, x, y, pixel[0], pixel[1], pixel[2],
               pixel[3], want[0], want[1], want[2], want[3]);
      }
    readback->Unmap(0, nullptr);
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), nullptr));
    return 0;
  };
  const std::array<float, 4> t00{0.25f, 0.5f, 0.75f, 1.0f}, t11{1.0f, 0.75f, 0.5f, 1.0f};
  auto uniform = [&](const std::array<float, 4> &color) {
    return [color](UINT, UINT) { return color; };
  };
  if (check_case("one sample", pipelines[0].Get(), 0, uniform(t00)) ||
      check_case("independent samples", pipelines[1].Get(), 0, uniform(std::array<float, 4>{0.25f, 0.25f, 0.75f, 1.0f})) ||
      check_case("sample in a taken branch", pipelines[2].Get(), 1, uniform(t00)) ||
      check_case("sample in the other branch", pipelines[2].Get(), 0, uniform(t11)) ||
      check_case("samples in a loop", pipelines[3].Get(), 0, uniform(std::array<float, 4>{0.625f, 0.625f, 0.625f, 1.0f})) ||
      check_case("implicit sample after a divergent discard", pipelines[4].Get(), 0, [&](UINT x, UINT y) {
        return x < 2 && y < 2 ? std::array<float, 4>{0, 0, 0, 0} : t00;
      }) ||
      check_case("comparison samples", pipelines[5].Get(), 0, uniform(std::array<float, 4>{0.0f, 1.0f, 0.5f, 1.0f})) ||
      check_case("array sample", pipelines[6].Get(), 0, uniform(std::array<float, 4>{0.6f, 0.4f, 0.2f, 1.0f})) ||
      check_case("vertex shader sample", pipelines[7].Get(), 0, uniform(std::array<float, 4>{0.25f, 0.5f, 0.0f, 1.0f})) ||
      check_case("gradient sample with status", pipelines[8].Get(), 0, uniform(t00)) ||
      check_case("level sample with status", pipelines[9].Get(), 0, uniform(t00)) ||
      check_case("level sample without status", pipelines[10].Get(), 0, uniform(t00)))
    return 1;
  return verdict();
}
