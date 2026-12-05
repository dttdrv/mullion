// contract: a texture placed at the same offset of a heap as its sRGB twin, the same description but for the format's
// sRGB, reads what the other wrote. D3D12 promises data inheritance only between placed textures whose descriptions
// are identical (Memory Aliasing and Data Inheritance), but Assassin's Creed Shadows places an R8G8B8A8_UNORM texture
// over an R8G8B8A8_UNORM_SRGB one and reads one's draw through the other, which vkd3d-proton keeps working
// (test_srgb_unorm_mismatch_usage_aliasing). for both twins of R8G8B8A8 and B8G8R8A8, each allowing unordered access or
// not, a draw writes one through a render target view and a copy reads the other: through the linear twin, every
// texel is what was drawn; through the sRGB twin, its encoding (D3D11.3 3.2.3.7), within one step.
// https://learn.microsoft.com/en-us/windows/win32/direct3d12/memory-aliasing-and-data-inheritance
#include "d3d12_test.hpp"
#include <cmath>

static constexpr UINT width = 264, height = 264;

// the pixel's value: x and y in red and green, their mix in blue, as unorm values
static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 ps(float4 position : SV_Position) : SV_Target {
  uint x = uint(position.x) % 256, y = uint(position.y) % 256;
  return float4(x, y, (x * 7 + y * 3) % 256, 255 - x) / 255.0;
}
)hlsl";

static std::array<UINT, 4>
drawn(UINT x, UINT y) {
  x %= 256, y %= 256;
  return {x, y, (x * 7 + y * 3) % 256, 255 - x};
}

// the 8-bit sRGB encoding of a unorm value, alpha as it is (D3D11.3 3.2.3.7, "Linear -> sRGB")
static UINT
encoded(UINT value) {
  double c = value / 255.0;
  c = c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1 / 2.4) - 0.055;
  return UINT(std::lround(c * 255));
}

struct Pair {
  DXGI_FORMAT linear, srgb;
  bool bgra;
};
static const Pair pairs[] = {
    {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, false},
    {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, true},
};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  auto vs = compiler.compile(hlsl, "vs", "vs"), ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  ComPtr<ID3D12CommandQueue> queue;
  const D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  CHECK(device->CreateCommandAllocator(queue_desc.Type, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, queue_desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  auto signature = root_signature(device.Get(), {});
  CHECK(signature ? S_OK : E_FAIL);
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  const auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();

  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN};
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(readback, "the readback buffer is refused"))
    return verdict();

  for (auto &pair : pairs)
    for (UINT flags = 0; flags < 4; flags++)
      for (bool srgb_writes : {false, true}) {
        // bit 0: the linear twin allows unordered access, bit 1: the sRGB twin
        const bool linear_uav = flags & 1, srgb_uav = flags & 2;
        step("%s, %s writes, unordered access on %s", pair.bgra ? "B8G8R8A8" : "R8G8B8A8", srgb_writes ? "sRGB" : "linear",
             flags == 3 ? "both" : linear_uav ? "the linear twin" : srgb_uav ? "the sRGB twin" : "neither");
        auto linear_desc = desc, srgb_desc = desc;
        linear_desc.Format = pair.linear, srgb_desc.Format = pair.srgb;
        linear_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                            (linear_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
        srgb_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                          (srgb_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
        const D3D12_RESOURCE_DESC both[] = {linear_desc, srgb_desc};
        auto info = device->GetResourceAllocationInfo(0, 2, both);
        D3D12_HEAP_DESC heap_desc{info.SizeInBytes, {D3D12_HEAP_TYPE_DEFAULT}, info.Alignment,
                                  D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES};
        ComPtr<ID3D12Heap> heap;
        ComPtr<ID3D12Resource> linear, srgb;
        CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&heap)));
        CHECK(device->CreatePlacedResource(heap.Get(), 0, &linear_desc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                           IID_PPV_ARGS(&linear)));
        CHECK(device->CreatePlacedResource(heap.Get(), 0, &srgb_desc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                           IID_PPV_ARGS(&srgb)));
        auto writer = srgb_writes ? srgb.Get() : linear.Get(), reader = srgb_writes ? linear.Get() : srgb.Get();

        D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline_desc{};
        pipeline_desc.pRootSignature = signature.Get();
        pipeline_desc.VS = bytecode(vs);
        pipeline_desc.PS = bytecode(ps);
        pipeline_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pipeline_desc.SampleMask = ~0u;
        pipeline_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pipeline_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pipeline_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pipeline_desc.NumRenderTargets = 1;
        pipeline_desc.RTVFormats[0] = srgb_writes ? pair.srgb : pair.linear;
        pipeline_desc.SampleDesc.Count = 1;
        ComPtr<ID3D12PipelineState> pipeline;
        CHECK(device->CreateGraphicsPipelineState(&pipeline_desc, IID_PPV_ARGS(&pipeline)));
        device->CreateRenderTargetView(writer, nullptr, rtv);

        CHECK(forget(readback.Get()));
        CHECK(allocator->Reset());
        CHECK(list->Reset(allocator.Get(), pipeline.Get()));
        const D3D12_RESOURCE_BARRIER to_writer[] = {
            {D3D12_RESOURCE_BARRIER_TYPE_ALIASING, D3D12_RESOURCE_BARRIER_FLAG_NONE, {.Aliasing = {nullptr, writer}}}};
        list->ResourceBarrier(1, to_writer);
        transition(list.Get(), writer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const float black[4] = {};
        list->ClearRenderTargetView(rtv, black, 0, nullptr);
        list->OMSetRenderTargets(1, &rtv, TRUE, nullptr);
        list->SetGraphicsRootSignature(signature.Get());
        const D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
        const D3D12_RECT scissor{0, 0, LONG(width), LONG(height)};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->DrawInstanced(3, 1, 0, 0);
        transition(list.Get(), writer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const D3D12_RESOURCE_BARRIER to_reader[] = {
            {D3D12_RESOURCE_BARRIER_TYPE_ALIASING, D3D12_RESOURCE_BARRIER_FLAG_NONE, {.Aliasing = {writer, reader}}}};
        list->ResourceBarrier(1, to_reader);
        D3D12_TEXTURE_COPY_LOCATION from{reader, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
        D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        CHECK(submit(device.Get(), queue.Get(), list.Get()));

        BYTE *got;
        CHECK(readback->Map(0, nullptr, (void **)&got));
        UINT wrong = 0;
        for (UINT y = 0; y < height; y++)
          for (UINT x = 0; x < width; x++) {
            auto value = drawn(x, y);
            auto texel = got + y * footprint.Footprint.RowPitch + x * 4;
            for (UINT c = 0; c < 4; c++) {
              // B8G8R8A8 stores blue first
              UINT stored = texel[pair.bgra && c != 3 ? 2 - c : c];
              // the sRGB twin wrote the encoding of the drawn value, and holds it for the linear one to read
              UINT want = srgb_writes && c != 3 ? encoded(value[c]) : value[c];
              // what the linear twin wrote, read through the sRGB one, is its bits as they are
              if (stored + 1 < want || stored > want + 1 || (!srgb_writes && stored != want)) {
                if (!wrong++)
                  printf("texel %u, %u channel %u is %u, want %u\n", x, y, c, stored, want);
                break;
              }
            }
          }
        readback->Unmap(0, nullptr);
        expect(!wrong, "%u of %u texels are not what the other twin wrote", wrong, width * height);
      }
  return verdict();
}
