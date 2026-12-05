// contract: a texture created with a castable format list (CreateCommittedResource3, CreatePlacedResource2) takes views
// of each format of the list: "Formats 'casted' in this way are reinterpreted as the target format for consumption in
// shaders", and the list "MAY contain uncompressed formats whose unit size matches the resource's format's unit size",
// "MAY NOT contain planar formats", and for an uncompressed texture "may ONLY contain non-compressed formats"
// (VulkanOn12, Format List Casting). a texture writes its bits through an R32_UINT unordered access view, each view of
// the list reads them as its format lays them out (DXGI's channel order, from the lowest byte), a clear through an
// R32_UINT render target view writes its value as those bits, and a placed texture fits the size
// GetResourceAllocationInfo3 gives the list. where the device reports RelaxedFormatCastingSupported, a block-compressed
// texture also takes a view of the uncompressed format of its block's size. a render target or depth texture needs a
// format of its type group or list that is one (D3D12_RESOURCE_FLAGS), and a buffer starts in the undefined layout and
// takes no list but UNKNOWN (Enhanced Barriers).
// https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting
#include "d3d12_test.hpp"
#include <array>
#include <cmath>

#ifndef __ID3D12Device12_INTERFACE_DEFINED__
#define __ID3D12Device12_INTERFACE_DEFINED__
MIDL_INTERFACE("5405c344-d457-444e-b4dd-2366e45aee39")
ID3D12Device11 : public ID3D12Device10 {
  virtual void STDMETHODCALLTYPE CreateSampler2(const void *, D3D12_CPU_DESCRIPTOR_HANDLE) = 0;
};
MIDL_INTERFACE("5af5c532-4c91-4cd0-b541-15a405395fc5")
ID3D12Device12 : public ID3D12Device11 {
#ifdef WIDL_EXPLICIT_AGGREGATE_RETURNS
  virtual D3D12_RESOURCE_ALLOCATION_INFO *STDMETHODCALLTYPE GetResourceAllocationInfo3(
      D3D12_RESOURCE_ALLOCATION_INFO *__ret, UINT VisibleMask, UINT NumResourceDescs,
      const D3D12_RESOURCE_DESC1 *pResourceDescs, const UINT32 *pNumCastableFormats,
      const DXGI_FORMAT *const *ppCastableFormats, D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) = 0;
  D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo3(
      UINT VisibleMask, UINT NumResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
      const UINT32 *pNumCastableFormats, const DXGI_FORMAT *const *ppCastableFormats,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) {
    D3D12_RESOURCE_ALLOCATION_INFO __ret;
    return *GetResourceAllocationInfo3(
        &__ret, VisibleMask, NumResourceDescs, pResourceDescs, pNumCastableFormats, ppCastableFormats,
        pResourceAllocationInfo1
    );
  }
#else
  virtual D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo3(
      UINT VisibleMask, UINT NumResourceDescs, const D3D12_RESOURCE_DESC1 *pResourceDescs,
      const UINT32 *pNumCastableFormats, const DXGI_FORMAT *const *ppCastableFormats,
      D3D12_RESOURCE_ALLOCATION_INFO1 *pResourceAllocationInfo1
  ) = 0;
#endif
};
__CRT_UUID_DECL(ID3D12Device11, 0x5405c344, 0xd457, 0x444e, 0xb4, 0xdd, 0x23, 0x66, 0xe4, 0x5a, 0xee, 0x39)
__CRT_UUID_DECL(ID3D12Device12, 0x5af5c532, 0x4c91, 0x4cd0, 0xb5, 0x41, 0x15, 0xa4, 0x05, 0x39, 0x5f, 0xc5)
#endif

// a kernel writes each texel's bits through an R32_UINT view; another reads a view of TYPE into a buffer
static const char shader[] = R"(
RWTexture2D<uint> target : register(u0);
Texture2D<TYPE> source : register(t0);
RWStructuredBuffer<uint4> result : register(u1);
uint bits(uint2 at) {
  // the low half a normal half-float, the high half a negative one: each byte differs from the texel's others
  return (0xb800u + at.y * 16 + at.x) << 16 | (0x3800u + at.x * 16 + at.y + 0x40);
}
[numthreads(SIZE, SIZE, 1)] void write(uint2 at : SV_DispatchThreadID) { target[at] = bits(at); }
[numthreads(SIZE, SIZE, 1)] void read(uint2 at : SV_DispatchThreadID) {
  result[at.y * SIZE + at.x] = asuint(source.Load(int3(at, 0)));
}
)";

constexpr UINT size = 4;

static UINT
bits(UINT x, UINT y) {
  return (0xb800u + y * 16 + x) << 16 | (0x3800u + x * 16 + y + 0x40);
}

// IEEE half to float: these halves are all normal
static float
half(UINT h) {
  float magnitude = std::ldexp(1.0f + float(h & 0x3ff) / 1024, int((h >> 10) & 0x1f) - 15);
  return h & 0x8000 ? -magnitude : magnitude;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  struct View {
    DXGI_FORMAT format;
    const char *type;
    // what Load gives for a texel's bits, as uint4 words; float channels as their bits
    std::array<UINT, 4> (*expect)(UINT bits);
  };
  const View views[] = {
      {DXGI_FORMAT_R32_UINT, "uint4", [](UINT b) { return std::array<UINT, 4>{b, 0, 0, 1}; }},
      {DXGI_FORMAT_R8G8B8A8_SINT, "int4",
       [](UINT b) {
         std::array<UINT, 4> r;
         for (UINT i = 0; i < 4; i++)
           r[i] = UINT(int(int8_t((b >> (8 * i)) & 0xff)));
         return r;
       }},
      {DXGI_FORMAT_R16G16_FLOAT, "float4",
       [](UINT b) {
         return std::array<UINT, 4>{std::bit_cast<UINT>(half(b & 0xffff)), std::bit_cast<UINT>(half(b >> 16)), 0,
                                    std::bit_cast<UINT>(1.0f)};
       }},
      // B8G8R8A8's blue is the lowest byte
      {DXGI_FORMAT_B8G8R8A8_UNORM, "float4",
       [](UINT b) {
         auto unorm = [&](UINT i) { return std::bit_cast<UINT>(float((b >> (8 * i)) & 0xff) / 255); };
         return std::array<UINT, 4>{unorm(2), unorm(1), unorm(0), unorm(3)};
       }},
  };
  constexpr UINT n_views = std::size(views);
  DXGI_FORMAT castable[n_views];
  for (UINT i = 0; i < n_views; i++)
    castable[i] = views[i].format;

  std::string write_cs = compiler.compile(shader, "write", "cs", {"TYPE=uint4", "SIZE=" + std::to_string(size)});
  std::vector<std::string> read_cs;
  for (auto &v : views)
    read_cs.push_back(compiler.compile(shader, "read", "cs", {"TYPE=" + std::string(v.type), "SIZE=" + std::to_string(size)}));
  bool compiled = !write_cs.empty();
  for (auto &code : read_cs)
    compiled &= !code.empty();
  if (!expect(compiled, "the kernels did not compile"))
    return verdict();

  ComPtr<ID3D12Device> base;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device10> device;
  if (!expect(base.As(&device) == S_OK, "the device has no ID3D12Device10"))
    return verdict();
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12)));

  D3D12_HEAP_PROPERTIES heap_props{D3D12_HEAP_TYPE_DEFAULT};
  const D3D12_RESOURCE_DESC1 desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};

  step("format lists the specification forbids");
  struct Refused {
    DXGI_FORMAT format;
    const char *why;
  } refused[] = {{DXGI_FORMAT_R16_UINT, "of another unit size"},
                 {DXGI_FORMAT_R32G32_UINT, "of another unit size"},
                 {DXGI_FORMAT_BC1_UNORM, "compressed, for an uncompressed texture"},
                 {DXGI_FORMAT_NV12, "planar"}};
  for (auto &r : refused) {
    ComPtr<ID3D12Resource> texture;
    HRESULT hr = device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON,
                                                  nullptr, nullptr, 1, &r.format, IID_PPV_ARGS(&texture));
    expect(hr == E_INVALIDARG && !texture, "a list of format %u, %s, returned %#lx", r.format, r.why, hr);
  }

  // a render target or depth texture needs a format that is one: its own, one of its type group's, or one of its list's
  // (D3D12_RESOURCE_FLAGS), the same in GetResourceAllocationInfo3 as in creation
  step("usage flags no format of the texture's group or list has");
  ComPtr<ID3D12Device12> device12;
  if (expect(device.As(&device12) == S_OK, "the device has no ID3D12Device12")) {
    struct Usage {
      DXGI_FORMAT format;
      D3D12_RESOURCE_FLAGS flags;
      DXGI_FORMAT cast; // UNKNOWN: no list
      bool valid;
    } usages[] = {{DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_UNKNOWN, false},
                  {DXGI_FORMAT_R8G8B8A8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_UNKNOWN, false},
                  {DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_UNKNOWN, false},
                  {DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, DXGI_FORMAT_UNKNOWN, false},
                  {DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, DXGI_FORMAT_BC1_UNORM, false},
                  {DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_UNKNOWN, true},
                  {DXGI_FORMAT_R16_UNORM, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_UNKNOWN, true},
                  {DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, DXGI_FORMAT_R32_TYPELESS, true},
                  {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, DXGI_FORMAT_UNKNOWN, true}};
    for (auto &u : usages) {
      D3D12_RESOURCE_DESC1 d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 16, 1, 1, u.format, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, u.flags};
      const UINT32 count = u.cast != DXGI_FORMAT_UNKNOWN;
      const DXGI_FORMAT *lists[] = {&u.cast};
      auto info = device12->GetResourceAllocationInfo3(0, 1, &d, &count, lists, nullptr);
      ComPtr<ID3D12Resource> texture;
      HRESULT hr = device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &d, D3D12_BARRIER_LAYOUT_UNDEFINED,
                                                    nullptr, nullptr, count, &u.cast, IID_PPV_ARGS(&texture));
      expect((info.SizeInBytes != ~UINT64(0)) == u.valid && (hr == S_OK) == u.valid && (u.valid || hr == E_INVALIDARG),
             "format %u, flags %#x, list of %u: allocation %s, creation %#lx; %s", u.format, u.flags, count ? u.cast : 0,
             info.SizeInBytes == ~UINT64(0) ? "refused" : "given", hr, u.valid ? "valid" : "invalid");
    }
  }

  // "Buffers may only use D3D12_BARRIER_LAYOUT_UNDEFINED as an initial layout" (Enhanced Barriers, New Resource
  // Creation API's), and a list's formats have the resource's unit size, which UNKNOWN alone has
  step("a buffer's initial layout and list");
  {
    const D3D12_RESOURCE_DESC1 buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 65536, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                      D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    DXGI_FORMAT r32 = DXGI_FORMAT_R32_UINT, unknown = DXGI_FORMAT_UNKNOWN;
    struct {
      D3D12_BARRIER_LAYOUT layout;
      DXGI_FORMAT *list;
      HRESULT want;
    } cases[] = {{D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, nullptr, E_INVALIDARG},
                 {D3D12_BARRIER_LAYOUT_COMMON, nullptr, E_INVALIDARG},
                 {D3D12_BARRIER_LAYOUT_UNDEFINED, &r32, E_INVALIDARG},
                 {D3D12_BARRIER_LAYOUT_UNDEFINED, &unknown, S_OK},
                 {D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, S_OK}};
    for (auto &c : cases) {
      ComPtr<ID3D12Resource> made;
      HRESULT hr = device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &buffer, c.layout, nullptr, nullptr,
                                                    c.list ? 1 : 0, c.list, IID_PPV_ARGS(&made));
      expect(hr == c.want, "a buffer in layout %u with a list of %d returned %#lx, want %#lx", c.layout,
             c.list ? int(*c.list) : -1, hr, c.want);
    }
  }

  step("an RGBA8_UNORM texture castable to %u formats of other layouts", n_views);
  ComPtr<ID3D12Resource> texture;
  HRESULT hr = device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON,
                                                nullptr, nullptr, n_views, castable, IID_PPV_ARGS(&texture));
  if (!expect(hr == S_OK && texture, "the castable texture returned %#lx", hr))
    return verdict();

  ComPtr<ID3D12DescriptorHeap> views_heap, rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1 + n_views, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views_heap)));
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap)));
  const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu = [&](UINT i) {
    auto h = views_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += i * stride;
    return h;
  };
  auto gpu = [&](UINT i) {
    auto h = views_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += i * stride;
    return h;
  };
  D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
  device->CreateUnorderedAccessView(texture.Get(), nullptr, &uav, cpu(0));
  for (UINT i = 0; i < n_views; i++) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{views[i].format, D3D12_SRV_DIMENSION_TEXTURE2D,
                                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    srv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(texture.Get(), &srv, cpu(1 + i));
  }
  D3D12_RENDER_TARGET_VIEW_DESC rtv{DXGI_FORMAT_R32_UINT, D3D12_RTV_DIMENSION_TEXTURE2D};
  device->CreateRenderTargetView(texture.Get(), &rtv, rtv_heap->GetCPUDescriptorHandleForHeapStart());

  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0}};
  D3D12_ROOT_PARAMETER params[3] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  params[2].Descriptor.ShaderRegister = 1;
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();
  auto pipeline = [&](const std::string &code) {
    ComPtr<ID3D12PipelineState> pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(code)};
    device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    return pso;
  };
  auto write_pso = pipeline(write_cs);
  if (!expect(bool(write_pso), "the write pipeline was not created"))
    return verdict();

  const UINT64 bytes = UINT64(size) * size * sizeof(std::array<UINT, 4>);
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(out && readback, "buffers were not created"))
    return verdict();
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  auto begin = [&](ID3D12PipelineState *pso) {
    HRESULT status = allocator->Reset();
    if (SUCCEEDED(status))
      status = list->Reset(allocator.Get(), pso);
    ID3D12DescriptorHeap *heaps[] = {views_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootDescriptorTable(0, gpu(0));
    list->SetComputeRootUnorderedAccessView(2, out->GetGPUVirtualAddress());
    return status;
  };

  step("bits written through an R32_UINT unordered access view");
  CHECK(begin(write_pso.Get()));
  // a texture made in the common layout is in the common state
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  list->Dispatch(1, 1, 1);
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));

  for (UINT i = 0; i < n_views; i++) {
    step("read through a view of format %u", views[i].format);
    auto pso = pipeline(read_cs[i]);
    if (!expect(bool(pso), "the read pipeline was not created"))
      continue;
    CHECK(forget(readback.Get()));
    CHECK(begin(pso.Get()));
    list->SetComputeRootDescriptorTable(1, gpu(1 + i));
    list->Dispatch(1, 1, 1);
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, bytes);
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    UINT *o;
    CHECK(readback->Map(0, nullptr, reinterpret_cast<void **>(&o)));
    for (UINT y = 0; y < size; y++)
      for (UINT x = 0; x < size; x++) {
        auto want = views[i].expect(bits(x, y));
        for (UINT c = 0; c < 4; c++) {
          UINT got = o[(y * size + x) * 4 + c];
          // unorm conversion is exact to within D3D's 0.6 ULP (D3D11.3 3.2.3.6)
          bool same = got == want[c] ||
                      (views[i].format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                       std::fabs(std::bit_cast<float>(got) - std::bit_cast<float>(want[c])) <=
                           std::bit_cast<float>(want[c]) * 1e-7f);
          expect(same, "format %u texel (%u,%u) channel %u: %#x, want %#x", views[i].format, x, y, c, got, want[c]);
        }
      }
    readback->Unmap(0, nullptr);
  }

  step("a clear through an R32_UINT render target view");
  auto texel_readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT * size,
                               D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(bool(texel_readback), "the texel readback was not created"))
    return verdict();
  CHECK(forget(texel_readback.Get()));
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_RENDER_TARGET);
  const float clear[4] = {123456.f, 0, 0, 0};
  list->ClearRenderTargetView(rtv_heap->GetCPUDescriptorHandleForHeapStart(), clear, 0, nullptr);
  transition(list.Get(), texture.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION dst{texel_readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  dst.PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, size, size, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
  D3D12_TEXTURE_COPY_LOCATION src{texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  char *texels;
  CHECK(texel_readback->Map(0, nullptr, reinterpret_cast<void **>(&texels)));
  for (UINT y = 0; y < size; y++)
    for (UINT x = 0; x < size; x++) {
      UINT got;
      memcpy(&got, texels + y * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT + x * 4, 4);
      expect(got == 123456, "cleared texel (%u,%u): %#x, want %#x", x, y, got, 123456);
    }
  texel_readback->Unmap(0, nullptr);

  step("a placed texture of the list's allocation");
  if (device12) {
    const UINT32 count = n_views;
    const DXGI_FORMAT *lists[] = {castable};
    auto info = device12->GetResourceAllocationInfo3(0, 1, &desc, &count, lists, nullptr);
    if (expect(info.SizeInBytes != ~UINT64(0), "the list's allocation is refused")) {
      D3D12_HEAP_DESC heap_desc{info.SizeInBytes, heap_props, info.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
      ComPtr<ID3D12Heap> heap;
      CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
      ComPtr<ID3D12Resource> placed;
      hr = device->CreatePlacedResource2(heap.Get(), 0, &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr, n_views, castable,
                                         IID_PPV_ARGS(&placed));
      expect(hr == S_OK && placed, "the placed castable texture returned %#lx", hr);
    }
  }

  // as vkd3d-proton's test_enhanced_barrier_castable_formats: a texture written through an unordered access view of its
  // own format and, past a UAV barrier in the same list, read through one of its list's, big enough to be compressed
  static const char own_then_cast[] = R"(
RWTexture2D<float4> own : register(u0);
RWTexture2D<uint> cast : register(u1);
RWStructuredBuffer<uint> result : register(u2);
[numthreads(8, 8, 1)] void write(uint2 at : SV_DispatchThreadID) {
  own[at] = float4(at.x, at.y, at.x ^ at.y, 255 - at.x) / 255.0;
}
[numthreads(8, 8, 1)] void read(uint2 at : SV_DispatchThreadID) { result[at.y * 64 + at.x] = cast[at]; }
)";
  constexpr UINT side = 64;
  D3D12_DESCRIPTOR_RANGE pair_range{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0};
  D3D12_ROOT_PARAMETER pair_params[2] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  pair_params[0].DescriptorTable = {1, &pair_range};
  pair_params[1].Descriptor.ShaderRegister = 2;
  auto pair_rs = root_signature(device.Get(), {2, pair_params});
  auto pair_pipeline = [&](const std::string &code) {
    ComPtr<ID3D12PipelineState> pso;
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{pair_rs.Get(), bytecode(code)};
    if (pair_rs && !code.empty())
      device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    return pso;
  };
  auto own_write = pair_pipeline(compiler.compile(own_then_cast, "write", "cs", {}));
  auto cast_read = pair_pipeline(compiler.compile(own_then_cast, "read", "cs", {}));
  struct Variant {
    const char *name;
    D3D12_RESOURCE_FLAGS flags;
    bool placed;
  } variants[] = {
      {"committed, simultaneous", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                      D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS, false},
      {"committed", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, false},
      {"committed, unordered access only", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, false},
      {"placed, simultaneous", D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                   D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS, true},
  };
  const UINT64 words = UINT64(side) * side * sizeof(UINT);
  auto cast_out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, words, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto cast_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words, D3D12_RESOURCE_STATE_COPY_DEST);
  if (expect(own_write && cast_read && pair_rs && cast_out && cast_back && device12, "the cast setup failed"))
    for (auto &v : variants) {
      step("an RGBA8_UNORM texture, %s, written as itself and read as R32_UINT in one list", v.name);
      D3D12_RESOURCE_DESC1 d{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, v.flags};
      DXGI_FORMAT word = DXGI_FORMAT_R32_UINT;
      ComPtr<ID3D12Resource> tex;
      ComPtr<ID3D12Heap> heap;
      if (v.placed) {
        const UINT32 count = 1;
        const DXGI_FORMAT *lists[] = {&word};
        auto info = device12->GetResourceAllocationInfo3(0, 1, &d, &count, lists, nullptr);
        D3D12_HEAP_DESC heap_desc{info.SizeInBytes, heap_props, info.Alignment, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
        if (info.SizeInBytes != ~UINT64(0) && SUCCEEDED(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap))))
          device->CreatePlacedResource2(heap.Get(), 0, &d, D3D12_BARRIER_LAYOUT_COMMON, nullptr, 1, &word,
                                        IID_PPV_ARGS(&tex));
      } else
        device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &d, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                         nullptr, 1, &word, IID_PPV_ARGS(&tex));
      if (!expect(bool(tex), "the texture was not made"))
        continue;
      D3D12_UNORDERED_ACCESS_VIEW_DESC own_uav{DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2D};
      D3D12_UNORDERED_ACCESS_VIEW_DESC cast_uav{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
      device->CreateUnorderedAccessView(tex.Get(), nullptr, &own_uav, cpu(0));
      device->CreateUnorderedAccessView(tex.Get(), nullptr, &cast_uav, cpu(1));
      CHECK(forget(cast_back.Get()));
      CHECK(allocator->Reset());
      CHECK(list->Reset(allocator.Get(), own_write.Get()));
      ID3D12DescriptorHeap *heaps[] = {views_heap.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->SetComputeRootSignature(pair_rs.Get());
      list->SetComputeRootDescriptorTable(0, gpu(0));
      list->SetComputeRootUnorderedAccessView(1, cast_out->GetGPUVirtualAddress());
      transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      list->DiscardResource(tex.Get(), nullptr);
      list->Dispatch(side / 8, side / 8, 1);
      D3D12_RESOURCE_BARRIER uav_barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
      uav_barrier.UAV.pResource = tex.Get();
      list->ResourceBarrier(1, &uav_barrier);
      list->SetPipelineState(cast_read.Get());
      list->Dispatch(side / 8, side / 8, 1);
      transition(list.Get(), cast_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyBufferRegion(cast_back.Get(), 0, cast_out.Get(), 0, words);
      transition(list.Get(), cast_out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      UINT *o, wrong = 0, first = ~0u;
      CHECK(cast_back->Map(0, nullptr, reinterpret_cast<void **>(&o)));
      for (UINT y = 0; y < side; y++)
        for (UINT x = 0; x < side; x++) {
          UINT want = x | y << 8 | (x ^ y) << 16 | (255 - x) << 24;
          if (o[y * side + x] != want && !wrong++)
            first = y * side + x;
        }
      expect(!wrong, "%u of %u texels wrong, the first (%u,%u): %#x", wrong, side * side, first % side, first / side,
             wrong ? o[first] : 0);
      cast_back->Unmap(0, nullptr);
    }

  step("a block-compressed texture castable to its block's format, RelaxedFormatCastingSupported=%u",
       options12.RelaxedFormatCastingSupported);
  if (!options12.RelaxedFormatCastingSupported) {
    printf("not exercised: the device reports no RelaxedFormatCastingSupported\n");
    return verdict();
  }
  auto bc = desc;
  bc.Format = DXGI_FORMAT_BC1_UNORM;
  bc.Width = bc.Height = size * 4;
  bc.Flags = D3D12_RESOURCE_FLAG_NONE;
  DXGI_FORMAT block = DXGI_FORMAT_R32G32_UINT;
  ComPtr<ID3D12Resource> compressed;
  hr = device->CreateCommittedResource3(&heap_props, D3D12_HEAP_FLAG_NONE, &bc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                        nullptr, 1, &block, IID_PPV_ARGS(&compressed));
  expect(hr == S_OK && compressed, "a BC1 texture castable to R32G32_UINT returned %#lx", hr);
  return verdict();
}
