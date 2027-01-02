// contract: a reserved block-compressed texture takes a format list as a committed one does (VulkanOn12, Format List
// Casting; ID3D12Device10::CreateReservedResource2): an uncompressed format of its block's size views a mip as one
// texel per block, and another compressed one as that format's blocks. its tiles stay its tiles through every view: a
// mapped tile holds what a copy put in and what an uncompressed view wrote, and with tiled resources tier 2 a tile
// that is not mapped reads 0 and drops writes ("Tiled Resources", D3D11.3 5.9.5, tier 2), through every view, also
// once a mapped tile is unmapped. a tile mapped to heap memory with contents (CopyTileMappings from a texture of the
// same description) reads them through every view, and keeps them through writes elsewhere and a UAV barrier; a
// mapping that names a tile again where it is keeps its contents, writes not yet synced by a barrier included, and
// one to the same tile of another heap reads that heap's contents, also where that heap has the address of one that was
// released while mapped (a reserved resource holds no reference to its heaps, ID3D12Device::CreateHeap). memory
// is taken only for mapped tiles: a texture with a format list holds no more than one without (CurrentUsage,
// DXGI_QUERY_VIDEO_MEMORY_INFO). a BC1 block whose indices are 0 is its color_0 in every texel, and a BC4 block's its
// red_0 (D3D11.3 19.5.2, 19.5.5). a compressed texture that shaders write starts in no layout that lets them write it
// without barriers (DIRECT_QUEUE_COMMON), as CreateCommittedResource3 and CreatePlacedResource2 refuse
// https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting
#include "d3d12_test.hpp"
#include <dxgi1_4.h>
#include <algorithm>
#include <array>
#include <cmath>

constexpr UINT MIPS = 2;

static const char shader[] = R"(
Texture2D<uint2> blocks : register(t0);
Texture2D<float4> bc1 : register(t1);
Texture2D<float> bc4 : register(t2);
RWTexture2D<uint2> target : register(u0);
RWStructuredBuffer<uint> result : register(u1);
cbuffer at : register(b0) { uint mip, grid_width, grid_height, phase, offset; };
uint color(uint2 b) { return (mip * 0x5bd1u + b.y * 0x9e37u + b.x * 0x3b1u + phase * 0x2c9u) % 0xfff0u + 1; }
[numthreads(8, 8, 1)] void read(uint2 p : SV_DispatchThreadID) {
  if (p.x >= grid_width || p.y >= grid_height)
    return;
  uint i = offset + (p.y * grid_width + p.x) * 7;
  uint2 v = blocks.Load(int3(p, 0));
  float4 c = bc1.Load(int3(p * 4, mip));
  result[i] = v.x; result[i + 1] = v.y;
  result[i + 2] = asuint(c.r); result[i + 3] = asuint(c.g); result[i + 4] = asuint(c.b); result[i + 5] = asuint(c.a);
  result[i + 6] = asuint(bc4.Load(int3(p * 4, mip)));
}
[numthreads(8, 8, 1)] void write(uint2 p : SV_DispatchThreadID) {
  if (p.x < grid_width && p.y < grid_height)
    target[p] = uint2(color(p), 0);
}
)";

// color_0 of block (x, y) of `mip`, nonzero, as the shader's color()
static UINT
color(UINT mip, UINT x, UINT y, UINT phase) {
  return (mip * 0x5bd1u + y * 0x9e37u + x * 0x3b1u + phase * 0x2c9u) % 0xfff0u + 1;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return 77;
  ComPtr<ID3D12Device> base;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&base)));
  ComPtr<ID3D12Device10> device;
  CHECK(base.As(&device));
  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
  if (!options12.RelaxedFormatCastingSupported || options.TiledResourcesTier < D3D12_TILED_RESOURCES_TIER_2) {
    printf("skipped: the device reports no RelaxedFormatCastingSupported or tiled resources tier below 2\n");
    return 77;
  }
  auto read_cs = compiler.compile(shader, "read", "cs"), write_cs = compiler.compile(shader, "write", "cs");
  if (!expect(!read_cs.empty() && !write_cs.empty(), "the kernels did not compile"))
    return verdict();
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter3> adapter;
  CHECK(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
  CHECK(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)));

  D3D12_DESCRIPTOR_RANGE ranges[] = {
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0},
      {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 1},
      {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0}
  };
  D3D12_ROOT_PARAMETER params[5] = {
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
      {D3D12_ROOT_PARAMETER_TYPE_UAV},
      {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}
  };
  for (UINT i = 0; i < 3; i++)
    params[i].DescriptorTable = {1, &ranges[i]};
  params[3].Descriptor.ShaderRegister = 1;
  params[4].Constants = {0, 0, 5};
  auto rs = root_signature(device.Get(), {5, params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();
  ComPtr<ID3D12PipelineState> read_pso, write_pso;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(read_cs)};
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&read_pso)));
  pso_desc.CS = bytecode(write_cs);
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&write_pso)));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());

  // a BC1 texture of two tiles across and one down, of MIPS mips: mip 0's first tile and every tile of the later
  // mips (a tail of packed mips or tiles of their own) are mapped, mip 0's second tile is not
  D3D12_RESOURCE_DESC desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      4,
      4,
      1,
      1,
      DXGI_FORMAT_BC1_UNORM,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE,
      D3D12_RESOURCE_FLAG_NONE
  };
  DXGI_FORMAT castable[] = {DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_BC4_UNORM};
  ComPtr<ID3D12Resource> tex;
  step("the tile shape");
  CHECK(device->CreateReservedResource2(
      &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&tex)
  ));
  D3D12_TILE_SHAPE shape{};
  device->GetResourceTiling(tex.Get(), nullptr, nullptr, &shape, nullptr, 0, nullptr);
  desc.Width = 2 * shape.WidthInTexels, desc.Height = shape.HeightInTexels, desc.MipLevels = MIPS;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  const UINT tile_blocks = shape.WidthInTexels / 4;
  auto grid = [&](UINT mip) {
    return std::array<UINT, 2>{
        (std::max(UINT(desc.Width) >> mip, 1u) + 3) / 4, (std::max(desc.Height >> mip, 1u) + 3) / 4
    };
  };
  auto mapped = [&](UINT mip, UINT x, bool first_unmapped) { return mip ? true : x < tile_blocks && !first_unmapped; };

  step("an initial layout that lets writes through the list skip barriers");
  tex = nullptr;
  HRESULT hr = device->CreateReservedResource2(
      &desc, D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON, nullptr, nullptr, 2, castable, IID_PPV_ARGS(&tex)
  );
  expect(hr == E_INVALIDARG, "a writable reserved BC1 texture in DIRECT_QUEUE_COMMON returned %#lx", hr);
  tex = nullptr;

  step("creation with castable R32G32_UINT and BC4_UNORM");
  hr = device->CreateReservedResource2(
      &desc, D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr, nullptr, 2, castable, IID_PPV_ARGS(&tex)
  );
  if (!expect(hr == S_OK && tex, "a reserved BC1 texture castable to R32G32_UINT and BC4_UNORM returned %#lx", hr))
    return verdict();
  UINT total = 0;
  D3D12_PACKED_MIP_INFO packed{};
  D3D12_SUBRESOURCE_TILING tilings[MIPS];
  UINT count = MIPS;
  device->GetResourceTiling(tex.Get(), &total, &packed, nullptr, &count, 0, tilings);
  ComPtr<ID3D12Heap> heap;
  D3D12_HEAP_DESC heap_desc{
      UINT64(total + 1) * D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES,
      {D3D12_HEAP_TYPE_DEFAULT},
      0,
      D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES
  };
  CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
  // mip 0's first tile at heap tile 0, and every tile after mip 0's at the heap tiles after. the last heap tile is
  // another texture's
  const UINT later = total - tilings[0].WidthInTiles * tilings[0].HeightInTiles;
  D3D12_TILED_RESOURCE_COORDINATE starts[2] = {{0, 0, 0, 0}, {0, 0, 0, 1}};
  D3D12_TILE_REGION_SIZE sizes[2] = {{1}, {later}};
  UINT heap_starts[2] = {0, 1}, range_tiles[2] = {1, later};
  queue->UpdateTileMappings(
      tex.Get(), 2, starts, sizes, heap.Get(), 2, nullptr, heap_starts, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
  );

  UINT words = 0, offsets[MIPS];
  for (UINT mip = 0; mip < MIPS; mip++) {
    offsets[mip] = words;
    words += grid(mip)[0] * grid(mip)[1] * 7;
  }
  auto out = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, words * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[MIPS];
  UINT64 bytes_total = 0;
  device->GetCopyableFootprints(&desc, 0, MIPS, 0, layouts, nullptr, nullptr, &bytes_total);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes_total, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto blocks_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes_total, D3D12_RESOURCE_STATE_COPY_DEST);

  ComPtr<ID3D12DescriptorHeap> views;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2 * MIPS + 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu = [&](UINT i) {
    return D3D12_CPU_DESCRIPTOR_HANDLE{views->GetCPUDescriptorHandleForHeapStart().ptr + i * stride};
  };
  auto gpu = [&](UINT i) {
    return D3D12_GPU_DESCRIPTOR_HANDLE{views->GetGPUDescriptorHandleForHeapStart().ptr + i * stride};
  };
  for (UINT mip = 0; mip < MIPS; mip++) {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{
        DXGI_FORMAT_R32G32_UINT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
    };
    srv.Texture2D = {mip, 1};
    device->CreateShaderResourceView(tex.Get(), &srv, cpu(mip));
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32G32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
    uav.Texture2D = {mip};
    device->CreateUnorderedAccessView(tex.Get(), nullptr, &uav, cpu(MIPS + mip));
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC srv{
      DXGI_FORMAT_BC1_UNORM, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
  };
  srv.Texture2D = {0, MIPS};
  device->CreateShaderResourceView(tex.Get(), &srv, cpu(2 * MIPS));
  srv.Format = DXGI_FORMAT_BC4_UNORM;
  device->CreateShaderResourceView(tex.Get(), &srv, cpu(2 * MIPS + 1));

  auto begin = [&] {
    HRESULT hr = allocator->Reset();
    if (SUCCEEDED(hr))
      hr = list->Reset(allocator.Get(), nullptr);
    ID3D12DescriptorHeap *heaps[] = {views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootDescriptorTable(1, gpu(2 * MIPS));
    list->SetComputeRootUnorderedAccessView(3, out->GetGPUVirtualAddress());
    return hr;
  };
  auto constants = [&](UINT mip, UINT phase) {
    auto [gw, gh] = grid(mip);
    UINT c[5] = {mip, gw, gh, phase, offsets[mip]};
    list->SetComputeRoot32BitConstants(4, 5, c, 0);
    list->Dispatch((gw + 7) / 8, (gh + 7) / 8, 1);
  };
  auto read = [&] {
    list->SetPipelineState(read_pso.Get());
    for (UINT mip = 0; mip < MIPS; mip++) {
      list->SetComputeRootDescriptorTable(0, gpu(mip));
      constants(mip, 0);
    }
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, words * 4);
    transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  };
  // every view's reading of every block: the colors of mip 0's `phase0` and of mip 1's `phase1` where mapped, 0
  // elsewhere through the views of the format list. the BC1 view, which is of the texture itself, is checked where
  // mapped
  auto check = [&](const char *what, UINT phase0, UINT phase1, bool first_unmapped) {
    UINT *o;
    if (!expect(
            SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
                SUCCEEDED(readback->Map(0, nullptr, (void **)&o)),
            "%s: the list did not run", what
        ))
      return;
    UINT wrong = 0;
    for (UINT mip = 0; mip < MIPS; mip++) {
      auto [gw, gh] = grid(mip);
      for (UINT y = 0; y < gh; y++)
        for (UINT x = 0; x < gw; x++) {
          const bool in = mapped(mip, x, first_unmapped);
          const UINT c = in ? color(mip, x, y, mip ? phase1 : phase0) : 0, *v = o + offsets[mip] + (y * gw + x) * 7;
          if ((v[0] != c || v[1]) && wrong++ < 4)
            expect(
                false, "%s: mip %u block (%u,%u) as R32G32_UINT: (%#x, %#x), want (%#x, 0)", what, mip, x, y, v[0],
                v[1], c
            );
          // color_0 as 5:6:5 UNORM, and its low byte as BC4's red_0
          const float want[5] = {
              float(c >> 11) / 31, float((c >> 5) & 63) / 63, float(c & 31) / 31, 1, float(c & 0xff) / 255
          };
          const float *got = reinterpret_cast<const float *>(v + 2);
          for (UINT k = in ? 0 : 4; k < 5; k++)
            if (!(std::fabs(got[k] - want[k]) <= 1.0f / 255) && wrong++ < 4)
              expect(
                  false, "%s: mip %u block (%u,%u) %s: %g, want %g", what, mip, x, y, k < 4 ? "of BC1" : "of BC4",
                  got[k], want[k]
              );
        }
    }
    expect(!wrong, "%s: %u wrong", what, wrong);
    readback->Unmap(0, nullptr);
  };

  step("blocks copied in");
  CHECK(forget(readback.Get()));
  CHECK(begin());
  char *bytes;
  CHECK(upload->Map(0, nullptr, (void **)&bytes));
  memset(bytes, 0, bytes_total);
  for (UINT mip = 0; mip < MIPS; mip++) {
    auto [gw, gh] = grid(mip);
    for (UINT y = 0; y < gh; y++)
      for (UINT x = 0; x < gw; x++) {
        UINT16 c = UINT16(color(mip, x, y, 1));
        memcpy(bytes + layouts[mip].Offset + y * layouts[mip].Footprint.RowPitch + x * 8, &c, 2);
      }
  }
  upload->Unmap(0, nullptr);
  for (UINT mip = 0; mip < MIPS; mip++) {
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.SubresourceIndex = mip;
    src.PlacedFootprint = layouts[mip];
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  read();
  check("blocks copied in", 1, 1, false);

  // every block written through R32G32_UINT: the unmapped tile drops them
  step("blocks written through R32G32_UINT");
  CHECK(forget(readback.Get()));
  CHECK(begin());
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS
  );
  list->SetPipelineState(write_pso.Get());
  for (UINT mip = 0; mip < MIPS; mip++) {
    list->SetComputeRootDescriptorTable(2, gpu(MIPS + mip));
    constants(mip, 2);
  }
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
  );
  read();
  check("blocks written through R32G32_UINT", 2, 2, false);

  step("the written blocks copied out");
  CHECK(forget(blocks_back.Get()));
  CHECK(begin());
  transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (UINT mip = 0; mip < MIPS; mip++) {
    D3D12_TEXTURE_COPY_LOCATION dst{blocks_back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT},
        src{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = layouts[mip];
    src.SubresourceIndex = mip;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }
  transition(list.Get(), tex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  if (expect(
          SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
              SUCCEEDED(blocks_back->Map(0, nullptr, (void **)&bytes)),
          "the copy out did not run"
      )) {
    UINT wrong = 0;
    for (UINT mip = 0; mip < MIPS; mip++) {
      auto [gw, gh] = grid(mip);
      for (UINT y = 0; y < gh; y++)
        for (UINT x = 0; x < gw; x++) {
          UINT64 got, want = mapped(mip, x, false) ? color(mip, x, y, 2) : 0;
          memcpy(&got, bytes + layouts[mip].Offset + y * layouts[mip].Footprint.RowPitch + x * 8, 8);
          if (got != want && wrong++ < 4)
            expect(
                false, "copied out: mip %u block (%u,%u): %#llx, want %#llx", mip, x, y, (unsigned long long)got,
                (unsigned long long)want
            );
        }
    }
    expect(!wrong, "copied out: %u wrong blocks", wrong);
    blocks_back->Unmap(0, nullptr);
  }

  // mip 0's first tile unmapped: it reads 0 through every view of the list, with nothing copied since
  step("mip 0's mapped tile unmapped");
  D3D12_TILE_RANGE_FLAGS null = D3D12_TILE_RANGE_FLAG_NULL;
  queue->UpdateTileMappings(
      tex.Get(), 1, starts, sizes, nullptr, 1, &null, nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE
  );
  CHECK(forget(readback.Get()));
  CHECK(begin());
  read();
  check("mip 0's mapped tile unmapped", 2, 2, true);

  // a texture of the same description fills the heap's last tile, which CopyTileMappings then maps to mip 0's first
  // tile of this one: every view reads what the other texture put there, with nothing copied into this one
  step("a tile with contents mapped by CopyTileMappings");
  ComPtr<ID3D12Resource> other;
  CHECK(device->CreateReservedResource2(
      &desc, D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr, nullptr, 2, castable, IID_PPV_ARGS(&other)
  ));
  UINT last_tile = total;
  queue->UpdateTileMappings(
      other.Get(), 1, starts, sizes, heap.Get(), 1, nullptr, &last_tile, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
  );
  CHECK(begin());
  CHECK(upload->Map(0, nullptr, (void **)&bytes));
  memset(bytes, 0, bytes_total);
  for (UINT y = 0; y < grid(0)[1]; y++)
    for (UINT x = 0; x < grid(0)[0]; x++) {
      UINT16 c = UINT16(color(0, x, y, 4));
      memcpy(bytes + layouts[0].Offset + y * layouts[0].Footprint.RowPitch + x * 8, &c, 2);
    }
  upload->Unmap(0, nullptr);
  D3D12_TEXTURE_COPY_LOCATION into{other.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
      from{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  from.PlacedFootprint = layouts[0];
  list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  queue->CopyTileMappings(tex.Get(), starts, other.Get(), starts, sizes, D3D12_TILE_MAPPING_FLAG_NONE);
  CHECK(forget(readback.Get()));
  CHECK(begin());
  read();
  check("a tile with contents mapped by CopyTileMappings", 4, 2, false);

  // the writes of mip 1 and a UAV barrier, after which the twins give the texture what they hold: mip 0 keeps what the
  // mapped tile held
  step("a UAV barrier after writes to mip 1 alone");
  CHECK(forget(readback.Get()));
  CHECK(begin());
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS
  );
  list->SetPipelineState(write_pso.Get());
  list->SetComputeRootDescriptorTable(2, gpu(MIPS + 1));
  constants(1, 5);
  D3D12_RESOURCE_BARRIER written{D3D12_RESOURCE_BARRIER_TYPE_UAV};
  written.UAV.pResource = tex.Get();
  list->ResourceBarrier(1, &written);
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
  );
  read();
  check("a UAV barrier after writes to mip 1 alone", 4, 5, false);

  // writes through R32G32_UINT that no barrier has made the texture's yet when the mappings name every tile again
  // where it is, which keeps the tiles' contents: the barrier after gives the texture the writes
  step("writes, the same mappings again, then a barrier");
  CHECK(forget(readback.Get()));
  CHECK(begin());
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS
  );
  list->SetPipelineState(write_pso.Get());
  for (UINT mip = 0; mip < MIPS; mip++) {
    list->SetComputeRootDescriptorTable(2, gpu(MIPS + mip));
    constants(mip, 6);
  }
  CHECK(submit(device.Get(), queue.Get(), list.Get()));
  UINT same_starts[2] = {total, 1};
  queue->UpdateTileMappings(
      tex.Get(), 2, starts, sizes, heap.Get(), 2, nullptr, same_starts, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
  );
  CHECK(begin());
  list->ResourceBarrier(1, &written);
  transition(
      list.Get(), tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
  );
  read();
  check("writes, the same mappings again, then a barrier", 6, 6, false);

  // the same heap tiles of `to`, where the other texture puts the blocks of `phase` first: every view reads them
  auto move = [&](ID3D12Heap *to, UINT phase, const char *what) {
    queue->UpdateTileMappings(
        other.Get(), 2, starts, sizes, to, 2, nullptr, same_starts, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
    );
    char *blocks;
    if (!expect(SUCCEEDED(begin()) && SUCCEEDED(upload->Map(0, nullptr, (void **)&blocks)), "%s: no list", what))
      return;
    memset(blocks, 0, bytes_total);
    for (UINT mip = 0; mip < MIPS; mip++)
      for (UINT y = 0; y < grid(mip)[1]; y++)
        for (UINT x = 0; x < grid(mip)[0]; x++) {
          UINT16 c = UINT16(color(mip, x, y, phase));
          memcpy(blocks + layouts[mip].Offset + y * layouts[mip].Footprint.RowPitch + x * 8, &c, 2);
        }
    upload->Unmap(0, nullptr);
    for (UINT mip = 0; mip < MIPS; mip++) {
      into.SubresourceIndex = mip;
      from.PlacedFootprint = layouts[mip];
      list->CopyTextureRegion(&into, 0, 0, 0, &from, nullptr);
    }
    if (!expect(SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())), "%s: the copy did not run", what))
      return;
    queue->UpdateTileMappings(
        tex.Get(), 2, starts, sizes, to, 2, nullptr, same_starts, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
    );
    if (!expect(SUCCEEDED(forget(readback.Get())) && SUCCEEDED(begin()), "%s: no list to read with", what))
      return;
    read();
    check(what, phase, phase, false);
  };
  step("the same heap tiles of another heap");
  ComPtr<ID3D12Heap> second;
  CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&second)));
  move(second.Get(), 7, "the same heap tiles of another heap");

  // a heap released while both textures still map it, whose address a new heap then has: the new one's tiles are other
  // memory all the same. heaps that get another address stay until one has it
  step("the same heap tiles of a heap at a released one's address");
  const auto address = reinterpret_cast<uintptr_t>(second.Get());
  expect(!second.Detach()->Release(), "the mapped heap has references left");
  std::vector<ComPtr<ID3D12Heap>> heaps;
  do {
    ComPtr<ID3D12Heap> made;
    CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&made)));
    heaps.push_back(made);
  } while (reinterpret_cast<uintptr_t>(heaps.back().Get()) != address && heaps.size() < 256);
  if (expect(reinterpret_cast<uintptr_t>(heaps.back().Get()) == address, "no heap has the released one's address"))
    move(heaps.back().Get(), 8, "the same heap tiles of a heap at a released one's address");
  heaps.clear();

  // the memory a texture of 128 MiB takes with one tile mapped, with and without casts: blocks and a BC4 twin that
  // held all their memory would take 256 MiB more
  step("memory of a large reserved texture");
  auto usage = [&]() -> UINT64 {
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(begin()) || FAILED(submit(device.Get(), queue.Get(), list.Get())) ||
        FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
      return ~0ull;
    return info.CurrentUsage;
  };
  D3D12_RESOURCE_DESC large{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D,
      0,
      16384,
      16384,
      1,
      1,
      DXGI_FORMAT_BC1_UNORM,
      {1, 0},
      D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  };
  ComPtr<ID3D12Resource> plain, cast;
  // what the usage grew by: other memory the device lets go of meanwhile can make it shrink
  INT64 taken[2] = {};
  D3D12_SHADER_RESOURCE_VIEW_DESC cast_view{
      DXGI_FORMAT_R32G32_UINT, D3D12_SRV_DIMENSION_TEXTURE2D, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
  };
  cast_view.Texture2D = {0, 1};
  for (UINT i = 0; i < 2; i++) {
    auto &made = i ? cast : plain;
    UINT64 before = usage();
    // a compressed texture is written only through a format of its list
    large.Flags = i ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    hr = device->CreateReservedResource2(
        &large, D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, i ? 2 : 0, i ? castable : nullptr, IID_PPV_ARGS(&made)
    );
    if (!expect(
            hr == S_OK, "a 16384x16384 reserved BC1 texture %s returned %#lx", i ? "with casts" : "without casts", hr
        ))
      return verdict();
    if (i)
      device->CreateShaderResourceView(made.Get(), &cast_view, cpu(0));
    queue->UpdateTileMappings(
        made.Get(), 1, starts, sizes, heap.Get(), 1, nullptr, heap_starts, range_tiles, D3D12_TILE_MAPPING_FLAG_NONE
    );
    UINT64 after = usage();
    if (!expect(before != ~0ull && after != ~0ull, "the usage was not read"))
      return verdict();
    taken[i] = INT64(after - before);
  }
  expect(
      taken[1] - taken[0] <= INT64(16) << 20, "the texture with casts takes %lld bytes, the one without %lld",
      (long long)taken[1], (long long)taken[0]
  );
  printf("taken without casts %lld bytes, with casts %lld\n", (long long)taken[0], (long long)taken[1]);
  return verdict();
}
