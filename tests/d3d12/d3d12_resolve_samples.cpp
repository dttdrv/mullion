// contract: ResolveSubresource gives the average of a pixel's samples (D3D11.3 19.2.4) and only reads its source, so the
// same draws and resolves give the same texels each time, also when the source is resolved again. each round clears
// three targets of 8 samples and their depth in one submission and draws and resolves in the next, whose pass so loads
// what it draws to. Metal stores a wrong block of 4x4 pixels in one of some hundred such passes that also resolve as
// they end (docs/workarounds.md, resolve_samples), so there are 2000 rounds.
// and Mullion's own: a resolve right after the draws adds no render pass where Metal has no such fault, at 2 and 4
// samples and at 8 where the pass clears its targets. the list's trace (MULLION_TRACE_ENCODERS) counts the passes of two
// child processes, one that resolves and one that does not.
#include "d3d12_encoder_trace.hpp"
#include <cmath>

// each sample shades by its number, so a pixel's samples differ, and every draw moves the depth of all
static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.7, 1); }
struct Out {
  float4 a : SV_Target0;
  float4 b : SV_Target1;
  uint4 c : SV_Target2;
  float depth : SV_Depth;
};
Out ps(float4 position : SV_Position, uint s : SV_SampleIndex) {
  float2 at = floor(position.xy) + 0.5;
  bool odd = s % 2 != 0;
  float2 u = (odd ? float2(at.y, 0) : float2(0, at.x)) / 80;
  Out o;
  o.a = float4(u.x, u.y, u.x * 0.5, u.y * 0.5) * 0.2;
  o.b = float4(u.y, u.x, u.y, u.x) * 0.2;
  o.c = uint4(u.x * 9000, u.y * 7000, u.x * 5000, u.y * 8000);
  o.depth = odd ? 0.6 : 0.2;
  return o;
}
)hlsl";

// the targets end within a tile and within a block of 4x4 pixels
static const UINT width = 74, height = 63, rounds = 2000;
static const DXGI_FORMAT formats[3] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       DXGI_FORMAT_R32G32B32A32_UINT};
static const float cleared[3][4] = {{0.05f, 0.08f, 0.1f, 0.06f}, {0.05f, 0.08f, 0.1f, 0.06f}, {6000, 7000, 8000, 9000}};

struct Shaders {
  std::string vs, ps;
};

// the targets, what they are resolved to, and the draws, of one sample count
struct Scene {
  ComPtr<ID3D12RootSignature> rs;
  ComPtr<ID3D12PipelineState> pipeline;
  ComPtr<ID3D12Resource> targets[3], depth, resolved[3], readback;
  ComPtr<ID3D12DescriptorHeap> rtvs, dsvs;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv[3], dsv;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[3]{};
  UINT64 bytes = 0;

  int
  create(ID3D12Device *device, const Shaders &shaders, UINT samples) {
    rs = root_signature(device, {});
    if (!expect(!!rs, "no root signature"))
      return 1;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{rs.Get(), bytecode(shaders.vs), bytecode(shaders.ps)};
    // the integer target cannot blend, so its last draw counts
    p.BlendState.IndependentBlendEnable = TRUE;
    for (UINT i = 0; i < 3; i++) {
      p.BlendState.RenderTarget[i] = {i < 2, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE,
                                      D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
                                      D3D12_COLOR_WRITE_ENABLE_ALL};
      p.RTVFormats[i] = formats[i];
    }
    p.NumRenderTargets = 3;
    p.SampleMask = ~0u;
    p.SampleDesc = {samples, 0};
    p.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
    p.RasterizerState.DepthClipEnable = p.RasterizerState.MultisampleEnable = TRUE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p.DSVFormat = DXGI_FORMAT_D16_UNORM;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    CHECK(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pipeline)));

    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3}, dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
    CHECK(device->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtvs)));
    CHECK(device->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsvs)));
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, height, 1, 1, DXGI_FORMAT_D16_UNORM,
                             {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr,
                                          IID_PPV_ARGS(&depth)));
    dsv = dsvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateDepthStencilView(depth.Get(), nullptr, dsv);
    for (UINT i = 0; i < 3; i++) {
      desc.Format = formats[i];
      desc.SampleDesc = {samples, 0};
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&targets[i])));
      rtv[i] = rtvs->GetCPUDescriptorHandleForHeapStart();
      rtv[i].ptr += i * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      device->CreateRenderTargetView(targets[i].Get(), nullptr, rtv[i]);
      // the last one takes the first target again
      desc.Format = formats[i % 2];
      desc.SampleDesc = {1, 0};
      desc.Flags = D3D12_RESOURCE_FLAG_NONE;
      CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                            nullptr, IID_PPV_ARGS(&resolved[i])));
      UINT64 size;
      device->GetCopyableFootprints(&desc, 0, 1, bytes, &footprints[i], nullptr, nullptr, &size);
      bytes = (footprints[i].Offset + size + 511) & ~511ull;
    }
    readback = buffer(device, D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(readback ? S_OK : E_FAIL);
    return 0;
  }

  void
  clear(ID3D12GraphicsCommandList *list) {
    for (UINT i = 0; i < 3; i++)
      list->ClearRenderTargetView(rtv[i], cleared[i], 0, nullptr);
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.3f, 0, 0, nullptr);
  }

  // two draws in each of four rectangles that cover the targets, then the first `resolves` resolves
  void
  draw(ID3D12GraphicsCommandList *list, UINT resolves) {
    static const D3D12_RECT rectangles[4] = {{0, 0, 24, 21}, {24, 0, 74, 21}, {0, 21, 24, 63}, {24, 21, 74, 63}};
    const D3D12_VIEWPORT viewport{0, 0, width, height, 0, 1};
    list->SetGraphicsRootSignature(rs.Get());
    list->SetPipelineState(pipeline.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->OMSetRenderTargets(3, rtv, FALSE, &dsv);
    list->RSSetViewports(1, &viewport);
    for (UINT i = 0; i < 8; i++) {
      list->RSSetScissorRects(1, &rectangles[i / 2]);
      list->DrawInstanced(3, 1, 0, 0);
    }
    for (UINT i = 0; i < 2; i++)
      transition(list, targets[i].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    for (UINT i = 0; i < resolves; i++)
      list->ResolveSubresource(resolved[i].Get(), 0, targets[i % 2].Get(), 0, formats[i % 2]);
    for (UINT i = 0; i < 2; i++)
      transition(list, targets[i].Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  }

  void
  copy(ID3D12GraphicsCommandList *list) {
    for (UINT i = 0; i < 3; i++) {
      transition(list, resolved[i].Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
      D3D12_TEXTURE_COPY_LOCATION from{resolved[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
          to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = footprints[i];
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      transition(list, resolved[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    }
  }
};

struct Lists {
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator[2];
  ComPtr<ID3D12GraphicsCommandList> list[2];

  int
  create(ID3D12Device *device) {
    D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
    for (UINT i = 0; i < 2; i++) {
      CHECK(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator[i])));
      CHECK(device->CreateCommandList(0, desc.Type, allocator[i].Get(), nullptr, IID_PPV_ARGS(&list[i])));
    }
    return 0;
  }
};

// a pixel of a resolved texture: half floats of the values here, all from 2^-14 up, or bytes
static void
texel(const char *row, UINT x, bool half, float (&value)[4]) {
  for (UINT c = 0; c < 4; c++)
    if (half) {
      unsigned short bits;
      memcpy(&bits, row + x * 8 + c * 2, 2);
      value[c] = std::ldexp(float((bits & 1023) | 1024), (bits >> 10) - 25);
    } else {
      value[c] = (unsigned char)row[x * 4 + c] / 255.0f;
    }
}

static int
same(ID3D12Device *device, const Shaders &shaders) {
  step("targets of 8 samples");
  Scene scene;
  Lists lists;
  if (scene.create(device, shaders, 8) || lists.create(device))
    return 1;
  scene.clear(lists.list[0].Get());
  scene.draw(lists.list[1].Get(), 3);
  scene.copy(lists.list[1].Get());
  for (auto &list : lists.list)
    CHECK(list->Close());
  ComPtr<ID3D12Fence> fence;
  CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
  auto event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
  CHECK(forget(scene.readback.Get()));
  const char *mapped;
  CHECK(scene.readback->Map(0, nullptr, (void **)&mapped));
  std::vector<char> first;
  UINT64 value = 0;
  UINT wrong = 0;
  step("rounds of a clear, and of draws and resolves in the next submission");
  for (UINT round = 0; round < rounds && wrong < 4; round++) {
    for (auto &list : lists.list) {
      ID3D12CommandList *submitted = list.Get();
      lists.queue->ExecuteCommandLists(1, &submitted);
      CHECK(lists.queue->Signal(fence.Get(), ++value));
    }
    CHECK(fence->SetEventOnCompletion(value, event));
    WaitForSingleObject(event, INFINITE);
    CHECK(device->GetDeviceRemovedReason());
    if (!round) {
      // the average of the samples, half of which add y and half x, of both draws, on what the clear left
      first.assign(mapped, mapped + scene.bytes);
      for (UINT i = 0; i < 3; i++)
        for (UINT y = 0; y < height; y++)
          for (UINT x = 0; x < width; x++) {
            const float u = (y + 0.5f) / 400, v = (x + 0.5f) / 400;
            const float added[2][4] = {{u, v, u / 2, v / 2}, {v, u, v, u}};
            float got[4];
            auto &footprint = scene.footprints[i];
            texel(mapped + footprint.Offset + y * footprint.Footprint.RowPitch, x, i != 1, got);
            for (UINT c = 0; c < 4; c++) {
              const float want = cleared[i % 2][c] + added[i % 2][c];
              if (std::fabs(got[c] - want) > (i == 1 ? 2.5f / 255 : 0.001f) && ++wrong <= 4)
                expect(false, "round 0, resolve %u, pixel %u, %u, channel %u: %f, want %f", i, x, y, c, got[c], want);
            }
          }
      continue;
    }
    if (!memcmp(mapped, first.data(), first.size()))
      continue;
    UINT64 at = 0;
    while (mapped[at] == first[at])
      at++;
    const UINT i = at >= scene.footprints[2].Offset ? 2 : at >= scene.footprints[1].Offset;
    const UINT pitch = scene.footprints[i].Footprint.RowPitch;
    at -= scene.footprints[i].Offset;
    expect(false, "round %u differs from the first in resolve %u from pixel %llu, %llu on", round, i,
           at % pitch / (i == 1 ? 4 : 8), at / pitch);
    wrong++;
  }
  scene.readback->Unmap(0, nullptr);
  CloseHandle(event);
  return 0;
}

// what a child draws: with `resolves` resolves behind the draws of each pass
static int
draws(ID3D12Device *device, const Shaders &shaders, UINT resolves) {
  struct {
    UINT samples;
    bool loads;
  } const kinds[] = {{2, true}, {4, true}, {8, false}};
  for (auto kind : kinds) {
    step("%u samples, a pass that %s", kind.samples, kind.loads ? "loads" : "clears");
    Scene scene;
    Lists lists;
    if (scene.create(device, shaders, kind.samples) || lists.create(device))
      return 1;
    scene.clear(lists.list[0].Get());
    if (kind.loads)
      CHECK(submit(device, lists.queue.Get(), lists.list[0].Get()));
    auto list = lists.list[kind.loads].Get();
    scene.draw(list, resolves);
    CHECK(submit(device, lists.queue.Get(), list));
  }
  return 0;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const Shaders shaders{compiler.compile(hlsl, "vs", "vs"), compiler.compile(hlsl, "ps", "ps")};
  if (!expect(!shaders.vs.empty() && !shaders.ps.empty(), "HLSL did not compile"))
    return verdict();
  if (argc <= 2) {
    const std::string front_end = argc > 1 ? argv[1] : "dxil";
    step("the passes of draws without and with resolves");
    auto without = count_encoders(front_end + " 0").render;
    auto with = count_encoders(front_end + " 2").render;
    printf("render passes: %u without resolves, %u with\n", without, with);
    expect(without && with == without, "render passes with resolves: %u, want %u", with, without);
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  if (argc > 2 ? draws(device.Get(), shaders, UINT(atoi(argv[2]))) : same(device.Get(), shaders))
    return 1;
  return verdict();
}
