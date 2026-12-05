// contract: SM 6.7's integer sampling: "Values from unsigned integer formats can now be used by texture retrieval
// intrinsics" with point filters (D3D12_FILTER_MIN_MAG_MIP_POINT and its MINIMUM_ and MAXIMUM_ forms), and a sampler of
// D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR gives its UintBorderColor as integers; "For signed texture formats, the border
// color values are treated as 32-bit signed integers" (HLSL_SM_6_7_Advanced_Texture_Ops, Integer Sampling). what a
// format narrower than 32 bits makes of a border value it cannot hold is undefined, so its borders here fit it.
// https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_7_Advanced_Texture_Ops.html#integer-sampling
// a point sample reads texel floor(u * width) (D3D11.3 7.18.7, point sampling), a gather the 2x2 texels about
// u * width - 0.5 in the order bottom left, bottom right, top right, top left (22.4.1), and an address outside the
// texture reads the border color with D3D12_TEXTURE_ADDRESS_MODE_BORDER or the nearest edge texel with CLAMP (7.18.9).
// integer sampling sets no shader flag (DXC, DxilShaderFlags.cpp), so it needs no optional capability.
// ID3D12Device11 is declared here as the Agility SDK's d3d12.h (DirectX-Headers, d3d12.idl) declares it, for a
// toolchain whose d3d12.h ends at ID3D12Device10.
#include "d3d12_test.hpp"
#include <algorithm>
#include <array>
#include <optional>
#include <climits>
#include <cmath>

#ifndef __ID3D12Device11_INTERFACE_DEFINED__
#define __ID3D12Device11_INTERFACE_DEFINED__
typedef enum D3D12_SAMPLER_FLAGS {
  D3D12_SAMPLER_FLAG_NONE = 0,
  D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR = 1
} D3D12_SAMPLER_FLAGS;
typedef struct D3D12_SAMPLER_DESC2 {
  D3D12_FILTER Filter;
  D3D12_TEXTURE_ADDRESS_MODE AddressU, AddressV, AddressW;
  FLOAT MipLODBias;
  UINT MaxAnisotropy;
  D3D12_COMPARISON_FUNC ComparisonFunc;
  union {
    FLOAT FloatBorderColor[4];
    UINT UintBorderColor[4];
  };
  FLOAT MinLOD, MaxLOD;
  D3D12_SAMPLER_FLAGS Flags;
} D3D12_SAMPLER_DESC2;
MIDL_INTERFACE("5405c344-d457-444e-b4dd-2366e45aee39")
ID3D12Device11 : public ID3D12Device10 {
  virtual void STDMETHODCALLTYPE CreateSampler2(const D3D12_SAMPLER_DESC2 *, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
};
__CRT_UUID_DECL(ID3D12Device11, 0x5405c344, 0xd457, 0x444e, 0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39)
#endif

// each thread samples one point, in texels, with the sampler the dispatch names: SampleLevel, then Sample and
// SampleGrad (of one level, so any level of detail is it) and GatherRed, all through the same sampler
static const char sampling_hlsl[] = R"hlsl(
Texture2D<T> tex : register(t0);
SamplerState smp[SAMPLERS] : register(s0);
RWStructuredBuffer<uint4> result : register(u0);
cbuffer C : register(b0) { uint sampler_index; };
static const float2 points[POINTS] = {POINT_LIST};
[numthreads(POINTS, 1, 1)] void cs(uint i : SV_DispatchThreadID) {
  float2 uv = points[i] / SIZE;
  SamplerState s = smp[sampler_index];
  uint at = (sampler_index * POINTS + i) * 4;
  result[at] = asuint(tex.SampleLevel(s, uv, 0));
  result[at + 1] = asuint(tex.Sample(s, uv));
  result[at + 2] = asuint(tex.SampleGrad(s, uv, float2(0.25, 0), float2(0, 0.25)));
  result[at + 3] = asuint(tex.GatherRed(s, uv));
}
)hlsl";

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: integer sampling requires dxcompiler.dll and DXIL\n");
    return 77;
  }
  constexpr UINT size = 4;
  // texel centers inside, points past each edge, and points far outside
  const std::array<std::array<float, 2>, 12> points = {{{0.5f, 0.5f}, {3.5f, 0.5f}, {1.5f, 2.5f}, {2.5f, 3.5f},
                                                         {-0.5f, 1.5f}, {4.5f, 1.5f}, {1.5f, -0.5f}, {1.5f, 4.5f},
                                                         {-3.f, -3.f}, {7.f, 7.f}, {0.25f, 3.75f}, {3.75f, 0.25f}}};
  std::string point_list;
  for (auto &p : points)
    point_list += (point_list.empty() ? "" : ",") + std::string("float2(") + std::to_string(p[0]) + "," +
            std::to_string(p[1]) + ")";

  struct Format {
    DXGI_FORMAT format;
    UINT bytes, channels;
    const char *type;
    // the texel's value at (x, y), as 32-bit integers
    std::array<UINT, 4> (*texel)(UINT x, UINT y);
    // the bits of each channel: a border value past them is undefined
    UINT bits;
  };
  const Format formats[] = {
      {DXGI_FORMAT_R32G32B32A32_UINT, 16, 4, "uint4",
       [](UINT x, UINT y) { return std::array<UINT, 4>{x * 16 + y + 1, 0xfffffff0u + x, 0x80000000u | y, 1000 + x + y}; },
       32},
      {DXGI_FORMAT_R32G32B32A32_SINT, 16, 4, "int4",
       [](UINT x, UINT y) {
         return std::array<UINT, 4>{UINT(-int(x + 1)), UINT(int(y) - 3), UINT(INT_MIN + int(x)), UINT(INT_MAX - int(y))};
       },
       32},
      {DXGI_FORMAT_R8G8B8A8_UINT, 4, 4, "uint4",
       [](UINT x, UINT y) { return std::array<UINT, 4>{x, y, 200, 255 - x}; }, 8},
      {DXGI_FORMAT_R16_UINT, 2, 1, "uint4", [](UINT x, UINT y) { return std::array<UINT, 4>{60000 + x + 4 * y, 0, 0, 1}; },
       16},
  };

  struct Sampler {
    D3D12_FILTER filter;
    D3D12_TEXTURE_ADDRESS_MODE address;
    std::array<UINT, 4> border;
  };
  // Metal's own borders (transparent black, opaque black, opaque white) and borders it has not
  const Sampler samplers[] = {
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, {}},
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {0xdeadbeef, 7, 0x80000000, 2}},
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {0, 0, 0, 0}},
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {0, 0, 0, 1}},
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {1, 1, 1, 1}},
      {D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {5, 6, 7, 8}},
      {D3D12_FILTER_MINIMUM_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, {}},
      {D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_BORDER, {0xfffffffe, 0x7fffffff, 1, 0xffffffff}},
  };
  constexpr UINT n_samplers = std::size(samplers);
  // a border whose values a format's channels hold: what it reads is defined
  auto defined = [&](const Sampler &s, const Format &f) {
    return f.bits == 32 || std::all_of(s.border.begin(), s.border.begin() + f.channels,
                                       [&](UINT v) { return v < (1u << f.bits); });
  };

  std::vector<std::string> code;
  for (auto &f : formats) {
    code.push_back(compiler.compile(sampling_hlsl, "cs", "cs_6_7",
                                    {"T=" + std::string(f.type), "SAMPLERS=" + std::to_string(n_samplers),
                                     "POINTS=" + std::to_string(points.size()), "SIZE=" + std::to_string(size),
                                     "POINT_LIST=" + point_list}));
    if (!expect(!code.back().empty(), "the %s kernel did not compile", f.type))
      return verdict();
  }

  ComPtr<ID3D12Device> base;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device11> device;
  if (!expect(base.As(&device) == S_OK, "the device has no ID3D12Device11"))
    return verdict();

  D3D12_DESCRIPTOR_RANGE srv_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1};
  D3D12_DESCRIPTOR_RANGE sampler_range{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, n_samplers};
  D3D12_ROOT_PARAMETER params[4] = {{D3D12_ROOT_PARAMETER_TYPE_UAV}, {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  params[1].DescriptorTable = {1, &srv_range};
  params[2].DescriptorTable = {1, &sampler_range};
  params[3].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {UINT(std::size(params)), params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();

  ComPtr<ID3D12DescriptorHeap> views, sampler_heap;
  D3D12_DESCRIPTOR_HEAP_DESC view_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(std::size(formats)), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC sampler_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, n_samplers, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&view_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&sampler_heap)));
  const UINT view_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT sampler_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
  for (UINT i = 0; i < n_samplers; i++) {
    D3D12_SAMPLER_DESC2 desc{samplers[i].filter, samplers[i].address, samplers[i].address, samplers[i].address};
    desc.MaxLOD = D3D12_FLOAT32_MAX;
    desc.Flags = D3D12_SAMPLER_FLAG_UINT_BORDER_COLOR;
    std::copy_n(samplers[i].border.begin(), 4, desc.UintBorderColor);
    auto h = sampler_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += i * sampler_stride;
    device->CreateSampler2(&desc, h);
  }

  // every format's texture, filled through one upload
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  const UINT pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, image = pitch * size;
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, image * std::size(formats), D3D12_RESOURCE_STATE_GENERIC_READ);
  const UINT64 bytes = UINT64(n_samplers) * points.size() * 4 * sizeof(std::array<UINT, 4>);
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(upload && out && readback, "buffers were not created"))
    return verdict();
  char *mapped;
  CHECK(upload->Map(0, nullptr, reinterpret_cast<void **>(&mapped)));
  std::vector<ComPtr<ID3D12Resource>> textures(std::size(formats));
  for (UINT f = 0; f < std::size(formats); f++) {
    for (UINT y = 0; y < size; y++)
      for (UINT x = 0; x < size; x++) {
        auto v = formats[f].texel(x, y);
        for (UINT c = 0; c < formats[f].channels; c++)
          memcpy(mapped + f * image + y * pitch + x * formats[f].bytes + c * (formats[f].bytes / formats[f].channels),
                 &v[c], formats[f].bytes / formats[f].channels);
      }
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, formats[f].format, {1, 0}};
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                          IID_PPV_ARGS(&textures[f])));
    auto h = views->GetCPUDescriptorHandleForHeapStart();
    h.ptr += f * view_stride;
    device->CreateShaderResourceView(textures[f].Get(), nullptr, h);
  }
  upload->Unmap(0, nullptr);

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  for (UINT f = 0; f < std::size(formats); f++) {
    D3D12_TEXTURE_COPY_LOCATION dst{textures[f].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {f * image, {formats[f].format, size, size, 1, pitch}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), textures[f].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  for (UINT f = 0; f < std::size(formats); f++) {
    auto &format = formats[f];
    step("%s texture, %u points, %u samplers of uint border colors", format.type, UINT(points.size()), n_samplers);
    ComPtr<ID3D12PipelineState> pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code[f])};
    HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
    if (!expect(hr == S_OK && pso, "the pipeline returned %#lx", hr))
      continue;
    CHECK(forget(readback.Get()));
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pso.Get()));
    ID3D12DescriptorHeap *heaps[] = {views.Get(), sampler_heap.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootUnorderedAccessView(0, out->GetGPUVirtualAddress());
    auto srv = views->GetGPUDescriptorHandleForHeapStart();
    srv.ptr += f * view_stride;
    list->SetComputeRootDescriptorTable(1, srv);
    list->SetComputeRootDescriptorTable(2, sampler_heap->GetGPUDescriptorHandleForHeapStart());
    for (UINT s = 0; s < n_samplers; s++) {
      list->SetComputeRoot32BitConstant(3, s, 0);
      list->Dispatch(1, 1, 1);
      D3D12_RESOURCE_BARRIER uav{D3D12_RESOURCE_BARRIER_TYPE_UAV};
      uav.UAV.pResource = out.Get();
      list->ResourceBarrier(1, &uav);
    }
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, bytes);
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    UINT *o;
    CHECK(readback->Map(0, nullptr, reinterpret_cast<void **>(&o)));
    for (UINT s = 0; s < n_samplers; s++) {
      // a texel's value, or the border's or the nearest edge texel's for one outside; none where it is undefined
      auto read = [&](int x, int y) -> std::optional<std::array<UINT, 4>> {
        bool outside = x < 0 || y < 0 || x >= int(size) || y >= int(size);
        if (outside && samplers[s].address == D3D12_TEXTURE_ADDRESS_MODE_BORDER) {
          if (!defined(samplers[s], format))
            return {};
          return samplers[s].border;
        }
        return format.texel(std::clamp(x, 0, int(size) - 1), std::clamp(y, 0, int(size) - 1));
      };
      for (UINT p = 0; p < points.size(); p++) {
        auto [u, v] = points[p];
        auto point = read(int(std::floor(u)), int(std::floor(v)));
        // a format of one channel gives its others as 0, 0 and 1, which a border may not
        const UINT channels = format.channels == 1 ? 1 : 4;
        for (UINT op = 0; point && op < 3; op++) {
          const char *names[] = {"SampleLevel", "Sample", "SampleGrad"};
          auto r = o + ((s * points.size() + p) * 4 + op) * 4;
          for (UINT c = 0; c < channels; c++)
            expect(r[c] == (*point)[c], "%s sampler %u point (%g,%g) %s channel %u: %#x, want %#x", format.type, s,
                   u, v, names[op], c, r[c], (*point)[c]);
        }
        int bx = int(std::floor(u - 0.5f)), by = int(std::floor(v - 0.5f));
        const std::optional<std::array<UINT, 4>> gathered[] = {read(bx, by + 1), read(bx + 1, by + 1),
                                                                read(bx + 1, by), read(bx, by)};
        auto r = o + ((s * points.size() + p) * 4 + 3) * 4;
        for (UINT c = 0; c < 4; c++)
          if (gathered[c])
            expect(r[c] == (*gathered[c])[0], "%s sampler %u point (%g,%g) GatherRed texel %u: %#x, want %#x",
                   format.type, s, u, v, c, r[c], (*gathered[c])[0]);
      }
    }
    readback->Unmap(0, nullptr);
  }
  return verdict();
}
