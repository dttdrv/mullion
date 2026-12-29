// contract: with relaxed format casting a block-compressed texture's format list holds formats of its block's size,
// an uncompressed one of which views a mip of it as one texel per block, and another compressed one of the same block
// size views it as that format's blocks; one with the unordered access flag must list a format that takes unordered
// access (VulkanOn12, Format List Casting; D3D12_FEATURE_DATA_D3D12_OPTIONS12). a resource holds one set of bytes:
// what a copy puts in, every view reads, and what an uncompressed view writes, every view reads and a copy takes out
// after a barrier, legacy or enhanced, in each mip, including one smaller than a block's grid halves to, and slice.
// views may follow a recorded copy. a partial write preserves untouched blocks, even when the barrier starts the
// next submission with no earlier access in that submission (D3D12_BARRIER_SYNC_NONE).
// a BC1 block whose indices are 0 is its color_0 in every texel, and a BC4 block's its red_0 (D3D11.3 19.5.2, 19.5.5)
// https://microsoft.github.io/DirectX-Specs/d3d/VulkanOn12.html#format-list-casting
// https://microsoft.github.io/DirectX-Specs/d3d/D3D12EnhancedBarriers.html
#include "d3d12_test.hpp"
#include <array>
#include <bit>
#include <cmath>

constexpr UINT W = 12, H = 12, MIPS = 2, SLICES = 2, REGION = 1024;

static const char shader[] = R"(
Texture2DArray<uint2> blocks : register(t0);
Texture2DArray<float4> bc1 : register(t1);
Texture2DArray<float> bc4 : register(t2);
RWTexture2DArray<uint2> target : register(u0);
RWStructuredBuffer<uint> result : register(u1);
cbuffer at : register(b0) { uint mip, slice, width, height, grid_width, grid_height, phase, offset; };
uint color(uint2 b) { return ((mip * 2 + slice) * 16 + b.y * 4 + b.x) * 0x9e37u + phase * 0x3b1u & 0xffffu; }
[numthreads(W, H, 1)] void read(uint2 p : SV_DispatchThreadID) {
  if (p.x < grid_width && p.y < grid_height) {
    uint2 v = blocks.Load(int4(p, 0, 0));
    result[offset + (p.y * grid_width + p.x) * 2] = v.x;
    result[offset + (p.y * grid_width + p.x) * 2 + 1] = v.y;
  }
  if (p.x < width && p.y < height) {
    float4 c = bc1.Load(int4(p, slice, mip));
    uint i = offset + 32 + (p.y * width + p.x) * 5;
    result[i] = asuint(c.r); result[i + 1] = asuint(c.g); result[i + 2] = asuint(c.b); result[i + 3] = asuint(c.a);
    result[i + 4] = asuint(bc4.Load(int4(p, slice, mip)));
  }
}
[numthreads(W, H, 1)] void write(uint2 p : SV_DispatchThreadID) {
  if (p.x < grid_width && p.y < grid_height) target[uint3(p, 0)] = uint2(color(p), 0);
}
)";

// the 16 bits of color_0 of block (x, y) of mip `mip`, slice `slice`, as the shader's color()
static UINT
color(UINT mip, UINT slice, UINT x, UINT y, UINT phase) {
  return (((mip * 2 + slice) * 16 + y * 4 + x) * 0x9e37u + phase * 0x3b1u) & 0xffffu;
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
  D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12));
  if (!options12.RelaxedFormatCastingSupported) {
    printf("skipped: the device reports no RelaxedFormatCastingSupported\n");
    return 77;
  }
  std::vector<std::string> defines{"W=" + std::to_string(W), "H=" + std::to_string(H)};
  auto read_cs = compiler.compile(shader, "read", "cs", defines), write_cs = compiler.compile(shader, "write", "cs", defines);
  if (!expect(!read_cs.empty() && !write_cs.empty(), "the kernels did not compile"))
    return verdict();

  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 1},
                                     {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0}};
  D3D12_ROOT_PARAMETER params[5] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV},
                                    {D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS}};
  for (UINT i = 0; i < 3; i++)
    params[i].DescriptorTable = {1, &ranges[i]};
  params[3].Descriptor.ShaderRegister = 1;
  params[4].Constants = {0, 0, 8};
  auto rs = root_signature(device.Get(), {5, params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();
  ComPtr<ID3D12PipelineState> read_pso, write_pso;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pso_desc{rs.Get(), bytecode(read_cs)};
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&read_pso)));
  pso_desc.CS = bytecode(write_cs);
  CHECK(device->CreateComputePipelineState(&pso_desc, IID_PPV_ARGS(&write_pso)));

  step("refusals");
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC1 desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, SLICES, MIPS, DXGI_FORMAT_BC1_UNORM, {1, 0},
                            D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
  DXGI_FORMAT castable[] = {DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_BC4_UNORM};
  ComPtr<ID3D12Resource> tex;
  // unordered access a format of the list takes, and no other
  HRESULT hr = device->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                                nullptr, 0, nullptr, IID_PPV_ARGS(&tex));
  expect(hr == E_INVALIDARG, "a BC1 texture with unordered access and no list returned %#lx", hr);
  tex = nullptr;
  hr = device->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COMMON, nullptr,
                                        nullptr, 1, &castable[1], IID_PPV_ARGS(&tex));
  expect(hr == E_INVALIDARG, "a BC1 texture with unordered access and only BC4 in its list returned %#lx", hr);
  tex = nullptr;

  constexpr UINT words = REGION * MIPS * SLICES;
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, words * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  // every subresource's blocks, at the footprints a copy takes
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[MIPS * SLICES];
  UINT rows[MIPS * SLICES];
  UINT64 row_bytes[MIPS * SLICES], total = 0;
  device->GetCopyableFootprints1(&desc, 0, MIPS * SLICES, 0, layouts, rows, row_bytes, &total);
  auto upload = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto blocks_back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
  auto grid = [](UINT mip) { return std::array<UINT, 2>{(std::max(W >> mip, 1u) + 3) / 4, (std::max(H >> mip, 1u) + 3) / 4}; };

  ComPtr<ID3D12DescriptorHeap> views;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3 * MIPS * SLICES + 2,
                                        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{views->GetCPUDescriptorHandleForHeapStart().ptr + i * stride}; };
  auto gpu = [&](UINT i) { return D3D12_GPU_DESCRIPTOR_HANDLE{views->GetGPUDescriptorHandleForHeapStart().ptr + i * stride}; };

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList7> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  auto begin = [&] {
    HRESULT hr = allocator->Reset();
    if (SUCCEEDED(hr))
      hr = list->Reset(allocator.Get(), nullptr);
    ID3D12DescriptorHeap *heaps[] = {views.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(rs.Get());
    list->SetComputeRootUnorderedAccessView(3, out->GetGPUVirtualAddress());
    return hr;
  };
  enum class Columns { All, First };
  auto constants = [&](UINT mip, UINT slice, UINT phase, Columns columns = Columns::All) {
    auto [gw, gh] = grid(mip);
    if (columns == Columns::First)
      gw = 1;
    UINT c[8] = {mip, slice, std::max(W >> mip, 1u), std::max(H >> mip, 1u), gw, gh, phase, (mip * SLICES + slice) * REGION};
    list->SetComputeRoot32BitConstants(4, 8, c, 0);
  };
  // the BC1 block at (x, y) of a subresource: color_0, color_1 0, indices 0
  auto put = [&](UINT phase) {
    char *bytes;
    if (FAILED(upload->Map(0, nullptr, (void **)&bytes)))
      return false;
    memset(bytes, 0, total);
    for (UINT mip = 0; mip < MIPS; mip++)
      for (UINT slice = 0; slice < SLICES; slice++) {
        auto &layout = layouts[slice * MIPS + mip];
        auto [gw, gh] = grid(mip);
        for (UINT y = 0; y < gh; y++)
          for (UINT x = 0; x < gw; x++) {
            UINT16 c = color(mip, slice, x, y, phase);
            memcpy(bytes + layout.Offset + y * layout.Footprint.RowPitch + x * 8, &c, 2);
          }
      }
    upload->Unmap(0, nullptr);
    return true;
  };

  auto make_views = [&] {
    for (UINT mip = 0; mip < MIPS; mip++)
      for (UINT slice = 0; slice < SLICES; slice++) {
        UINT i = mip * SLICES + slice;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32G32_UINT, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
                                            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        srv.Texture2DArray = {mip, 1, slice, 1};
        device->CreateShaderResourceView(tex.Get(), &srv, cpu(i));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32G32_UINT, D3D12_UAV_DIMENSION_TEXTURE2DARRAY};
        uav.Texture2DArray = {mip, slice, 1};
        device->CreateUnorderedAccessView(tex.Get(), nullptr, &uav, cpu(MIPS * SLICES + i));
      }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_BC1_UNORM, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
                                        D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    srv.Texture2DArray = {0, MIPS, 0, SLICES};
    device->CreateShaderResourceView(tex.Get(), &srv, cpu(3 * MIPS * SLICES));
    srv.Format = DXGI_FORMAT_BC4_UNORM;
    device->CreateShaderResourceView(tex.Get(), &srv, cpu(3 * MIPS * SLICES + 1));
  };

  enum class Barrier { Legacy, Enhanced, NextSubmission };
  struct Case {
    Barrier barrier;
    bool late;
  };
  UINT next_phase = 1;
  constexpr Case cases[] = {
      {Barrier::Legacy, false}, {Barrier::Enhanced, false}, {Barrier::NextSubmission, false},
      {Barrier::Legacy, true},  {Barrier::Enhanced, true},  {Barrier::NextSubmission, true},
  };
  for (auto [mode, late] : cases) {
    step("%s barriers, views %s the upload",
         mode == Barrier::Legacy ? "legacy" : mode == Barrier::Enhanced ? "enhanced" : "next submission",
         late ? "after" : "before");
    const UINT copied = next_phase++;
    const UINT written = next_phase++;
    tex = nullptr;
    hr = device->CreateCommittedResource3(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_COPY_DEST, nullptr,
                                          nullptr, 2, castable, IID_PPV_ARGS(&tex));
    if (!expect(hr == S_OK && tex, "a BC1 texture castable to R32G32_UINT and BC4_UNORM returned %#lx", hr))
      return verdict();
    if (!late)
      make_views();

    struct Use {
      D3D12_RESOURCE_STATES state;
      D3D12_BARRIER_LAYOUT layout;
      D3D12_BARRIER_ACCESS access;
      D3D12_BARRIER_SYNC sync;
    };
    const Use uav_use{D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                      D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
        srv_use{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE,
                D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
        from_use{D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE,
                 D3D12_BARRIER_SYNC_COPY},
        to_use{D3D12_RESOURCE_STATE_COPY_DEST, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_ACCESS_COPY_DEST,
               D3D12_BARRIER_SYNC_COPY};
    auto move = [&](const Use &from, const Use &to) {
      if (mode != Barrier::Legacy) {
        D3D12_TEXTURE_BARRIER barrier{from.sync, to.sync, from.access, to.access, from.layout, to.layout, tex.Get()};
        barrier.Subresources = D3D12_BARRIER_SUBRESOURCE_RANGE{0xffffffff};
        D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_TEXTURE, 1};
        group.pTextureBarriers = &barrier;
        list->Barrier(1, &group);
      } else
        transition(list.Get(), tex.Get(), from.state, to.state);
    };
    auto read = [&] {
      list->SetPipelineState(read_pso.Get());
      list->SetComputeRootDescriptorTable(1, gpu(3 * MIPS * SLICES));
      for (UINT mip = 0; mip < MIPS; mip++)
        for (UINT slice = 0; slice < SLICES; slice++) {
          list->SetComputeRootDescriptorTable(0, gpu(mip * SLICES + slice));
          constants(mip, slice, 0);
          list->Dispatch(1, 1, 1);
        }
      transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, words * 4);
      transition(list.Get(), out.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    };
    // a late UAV writes the first column of blocks in each subresource
    auto expected = [&](UINT mip, UINT slice, UINT x, UINT y, UINT phase) {
      return color(mip, slice, x, y, late && x != 0 ? copied : phase);
    };
    auto check = [&](const char *what, UINT phase) {
      UINT *o;
      if (!expect(SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
                      SUCCEEDED(readback->Map(0, nullptr, (void **)&o)),
                  "%s: the list did not run", what))
        return;
      UINT wrong = 0;
      for (UINT mip = 0; mip < MIPS; mip++)
        for (UINT slice = 0; slice < SLICES; slice++) {
          UINT *r = o + (mip * SLICES + slice) * REGION;
          auto [gw, gh] = grid(mip);
          for (UINT y = 0; y < gh; y++)
            for (UINT x = 0; x < gw; x++) {
              UINT c = expected(mip, slice, x, y, phase), *v = r + (y * gw + x) * 2;
              if ((v[0] != c || v[1]) && wrong++ < 4)
                expect(false, "%s: mip %u slice %u block (%u,%u) as R32G32_UINT: (%#x, %#x), want (%#x, 0)", what, mip,
                       slice, x, y, v[0], v[1], c);
            }
          const UINT w = std::max(W >> mip, 1u), h = std::max(H >> mip, 1u);
          for (UINT y = 0; y < h; y++)
            for (UINT x = 0; x < w; x++) {
              UINT c = expected(mip, slice, x / 4, y / 4, phase);
              // color_0 as 5:6:5 UNORM, and its low byte as BC4's red_0
              const float want[5] = {float(c >> 11) / 31, float((c >> 5) & 63) / 63, float(c & 31) / 31, 1,
                                     float(c & 0xff) / 255};
              float *got = reinterpret_cast<float *>(r + 32 + (y * w + x) * 5);
              for (UINT k = 0; k < 5; k++)
                if (!(std::fabs(got[k] - want[k]) <= 1.0f / 255) && wrong++ < 4)
                  expect(false, "%s: mip %u slice %u texel (%u,%u) %s: %g, want %g", what, mip, slice, x, y,
                         k < 4 ? "of BC1" : "of BC4", got[k], want[k]);
            }
        }
      expect(!wrong, "%s: %u wrong", what, wrong);
      readback->Unmap(0, nullptr);
    };

    CHECK(forget(readback.Get()));
    CHECK(begin());
    if (!expect(put(copied), "the upload buffer did not map"))
      return verdict();
    for (UINT i = 0; i < MIPS * SLICES; i++) {
      D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      dst.SubresourceIndex = i;
      src.PlacedFootprint = layouts[i];
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    move(to_use, srv_use);
    if (late)
      make_views();
    read();
    check("blocks copied in", copied);

    CHECK(forget(readback.Get()));
    CHECK(begin());
    move(srv_use, uav_use);
    list->SetPipelineState(write_pso.Get());
    for (UINT mip = 0; mip < MIPS; mip++)
      for (UINT slice = 0; slice < SLICES; slice++) {
        list->SetComputeRootDescriptorTable(2, gpu(MIPS * SLICES + mip * SLICES + slice));
        constants(mip, slice, written, late ? Columns::First : Columns::All);
        list->Dispatch(1, 1, 1);
      }
    if (mode == Barrier::NextSubmission) {
      CHECK(submit(device.Get(), queue.Get(), list.Get()));
      CHECK(begin());
      move({uav_use.state, uav_use.layout, D3D12_BARRIER_ACCESS_NO_ACCESS, D3D12_BARRIER_SYNC_NONE}, srv_use);
    } else
      move(uav_use, srv_use);
    read();
    check("blocks written through R32G32_UINT", written);

    // the written blocks, copied out of the BC1 texture
    CHECK(forget(blocks_back.Get()));
    CHECK(begin());
    move(srv_use, from_use);
    for (UINT i = 0; i < MIPS * SLICES; i++) {
      D3D12_TEXTURE_COPY_LOCATION dst{blocks_back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      dst.PlacedFootprint = layouts[i];
      src.SubresourceIndex = i;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    char *bytes;
    if (expect(SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
                   SUCCEEDED(blocks_back->Map(0, nullptr, (void **)&bytes)),
               "the copy out did not run")) {
      UINT wrong = 0;
      for (UINT mip = 0; mip < MIPS; mip++)
        for (UINT slice = 0; slice < SLICES; slice++) {
          auto &layout = layouts[slice * MIPS + mip];
          auto [gw, gh] = grid(mip);
          for (UINT y = 0; y < gh; y++)
            for (UINT x = 0; x < gw; x++) {
              UINT64 got;
              memcpy(&got, bytes + layout.Offset + y * layout.Footprint.RowPitch + x * 8, 8);
              UINT64 want = expected(mip, slice, x, y, written);
              if (got != want && wrong++ < 4)
                expect(false, "copied out: mip %u slice %u block (%u,%u): %#llx, want %#llx", mip, slice, x, y,
                       (unsigned long long)got, (unsigned long long)want);
            }
        }
      expect(!wrong, "copied out: %u wrong blocks", wrong);
      blocks_back->Unmap(0, nullptr);
    }
  }
  return verdict();
}
