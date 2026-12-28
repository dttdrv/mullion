// contract: an indexed draw's indices past its view read 0 ("the return is 0", D3D11.3 8.19.2), whatever else the
// same ExecuteIndirect draws: each of its commands draws as a direct draw of the same arguments, and those past the
// count buffer's value draw nothing (Microsoft Learn, Indirect Drawing). every additive command reads the view's four
// indices and two past it, so vertex 0 draws twice a command; with the count below MaxCommandCount, the commands past
// the count are not run while those before them are. each vertex is a point at its own pixel, and additive blending
// counts its draws. the two-command case checks the order of writes to the same point and replays with zero commands.
// a triangle crossing the view end (1, 2, 0) or byte-address wrap (0, 1, 2) covers the target. splitting the draw
// between those indices loses the primitive (D3D11.3 8.19.1, 8.19.2). with a strip cut, the two vertices before
// the cut draw nothing. the two instances each contribute one, with distinct vertex and instance origins.
#include "d3d12_test.hpp"
#include <iterator>

static const char hlsl[] = R"hlsl(
float4 vs(uint column : COLUMN, out float value : VALUE) : SV_Position {
  value = column == WIDTH ? 2 : 1;
  return float4(((column % WIDTH) + 0.5) * 2 / WIDTH - 1, 0, 0, 1);
}
float4 vs_triangle(uint column : COLUMN, uint vertex : SV_VertexID, uint instance : SV_InstanceID,
                   out float value : VALUE) : SV_Position {
  value = (vertex < 3 && column == vertex + 1 && instance < 2) ? 1 : -2;
  return float4(vertex == 1 ? 3 : -1, vertex == 2 ? 3 : -1, 0, 1);
}
float4 ps(float4 position : SV_Position, float value : VALUE) : SV_Target { return float4(value, 0, 0, value - 1); }
)hlsl";

int
main(int argc, char **argv) {
  const UINT indices[] = {1, 2, 3, 4}, width = std::size(indices) + 1, past = 2, most = 65536, repeats = 8;
  step("compiling shaders");
  Compiler compiler;
  if (!front_end(argc, argv, compiler)) {
    printf("skipped: dxcompiler.dll not found\n");
    return 77;
  }
  const std::vector<std::string> defines = {"WIDTH=" + std::to_string(width)};
  auto vs = compiler.compile(hlsl, "vs", "vs", defines), ps = compiler.compile(hlsl, "ps", "ps", defines);
  if (!expect(!vs.empty() && !ps.empty(), "HLSL did not compile"))
    return verdict();
  step("creating device and graphics pipeline");
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  auto rs = root_signature(
      device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT}
  );
  const D3D12_INPUT_ELEMENT_DESC element{"COLUMN", 0, DXGI_FORMAT_R32_UINT};
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
  desc.pRootSignature = rs.Get();
  desc.VS = bytecode(vs), desc.PS = bytecode(ps);
  desc.InputLayout = {&element, 1};
  auto &blend = desc.BlendState.RenderTarget[0];
  blend.BlendEnable = TRUE;
  blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
  blend.SrcBlend = blend.SrcBlendAlpha = blend.DestBlendAlpha = D3D12_BLEND_ONE;
  blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
  blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = ~0u;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
  desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_FLOAT;
  desc.SampleDesc = {1, 0};
  ComPtr<ID3D12PipelineState> pso;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));
  auto triangle_vs = compiler.compile(hlsl, "vs_triangle", "vs", defines);
  if (!expect(!triangle_vs.empty(), "triangle shader did not compile"))
    return verdict();
  desc.VS = bytecode(triangle_vs);
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  ComPtr<ID3D12PipelineState> triangles;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&triangles)));
  ComPtr<ID3D12PipelineState> cut16, cut32;
  desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&cut16)));
  desc.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&cut32)));
  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, width, 1, 1, 1, desc.RTVFormats[0], {1, 0},
                                  D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtv_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap)));
  auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  UINT64 bytes;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST);
  auto vertices = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, (width + 1) * sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto ib = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, 6 * sizeof(UINT), D3D12_RESOURCE_STATE_GENERIC_READ);
  auto commands = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, most * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) + sizeof(UINT),
                         D3D12_RESOURCE_STATE_GENERIC_READ);
  UINT *columns;
  CHECK(vertices->Map(0, nullptr, (void **)&columns));
  for (UINT i = 0; i <= width; i++)
    columns[i] = i;
  vertices->Unmap(0, nullptr);
  void *mapped;
  const D3D12_VERTEX_BUFFER_VIEW vertex_view{vertices->GetGPUVirtualAddress(), UINT((width + 1) * sizeof(UINT)), sizeof(UINT)};
  const D3D12_INDEX_BUFFER_VIEW index_view{ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R32_UINT};
  const UINT count_offset = most * sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
  D3D12_INDIRECT_ARGUMENT_DESC argument{D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
  D3D12_COMMAND_SIGNATURE_DESC signature_desc{sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument};
  ComPtr<ID3D12CommandSignature> signature;
  CHECK(device->CreateCommandSignature(&signature_desc, nullptr, IID_PPV_ARGS(&signature)));
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), pso.Get(), IID_PPV_ARGS(&list)));
  CHECK(list->Close());
  auto draw = [&](ID3D12PipelineState *pipeline, D3D12_PRIMITIVE_TOPOLOGY topology, D3D12_INDEX_BUFFER_VIEW view,
                  UINT limit, UINT times, const D3D12_DRAW_INDEXED_ARGUMENTS *direct = nullptr) {
    CHECK(allocator->Reset());
    CHECK(list->Reset(allocator.Get(), pipeline));
    CHECK(forget(readback.Get()));
    const float clear[4] = {};
    list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    D3D12_VIEWPORT viewport{0, 0, float(width), 1, 0, 1};
    D3D12_RECT scissor{0, 0, LONG(width), 1};
    list->SetGraphicsRootSignature(rs.Get());
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(topology);
    list->IASetVertexBuffers(0, 1, &vertex_view);
    list->IASetIndexBuffer(&view);
    if (direct)
      list->DrawIndexedInstanced(direct->IndexCountPerInstance, direct->InstanceCount, direct->StartIndexLocation,
                                 direct->BaseVertexLocation, direct->StartInstanceLocation);
    else
      for (UINT r = 0; r < times; r++)
        list->ExecuteIndirect(signature.Get(), limit, commands.Get(), 0, commands.Get(), count_offset);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {.PlacedFootprint = footprint}};
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    CHECK(submit(device.Get(), queue.Get(), list.Get()));
    return 0;
  };
  for (auto format : {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R16_UINT}) {
    const UINT size = format == DXGI_FORMAT_R32_UINT ? sizeof(UINT) : sizeof(UINT16);
    for (bool cuts : {false, true}) {
      auto cut = size == sizeof(UINT) ? cut32.Get() : cut16.Get();
      for (auto topology : {D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP}) {
        if (cuts && topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
          continue;
        enum class Range { Inside, Past, Wrap };
        for (auto range : {Range::Inside, Range::Past, Range::Wrap}) {
          if (cuts && range == Range::Wrap)
            continue;
          const UINT count = cuts ? 6 : 3;
          // the backing allocation has a 2 outside the view. reading it would collapse the triangle.
          const UINT corners[] = {1, 2, cuts ? UINT_MAX : 2, 1, 2, 2};
          CHECK(ib->Map(0, nullptr, &mapped));
          for (UINT i = 0; i < count; i++)
            memcpy(static_cast<char *>(mapped) + i * size, &corners[i], size);
          if (range == Range::Inside)
            memset(static_cast<char *>(mapped) + (count - 1) * size, 0, size);
          ib->Unmap(0, nullptr);
          D3D12_INDEX_BUFFER_VIEW view{index_view.BufferLocation, (count - UINT(range != Range::Inside)) * size, format};
          D3D12_DRAW_INDEXED_ARGUMENTS args{count, 2, range == Range::Wrap ? UINT_MAX : 0, 1, 7};
          CHECK(commands->Map(0, nullptr, &mapped));
          *static_cast<D3D12_DRAW_INDEXED_ARGUMENTS *>(mapped) = args;
          *reinterpret_cast<UINT *>(static_cast<char *>(mapped) + count_offset) = 1;
          commands->Unmap(0, nullptr);
          for (bool direct : {true, false}) {
            step("%u bit %s%s, view %u bytes, start %u, %s", 8 * size,
                 topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST ? "list" : "strip", cuts ? " with cut" : "",
                 view.SizeInBytes, args.StartIndexLocation, direct ? "direct" : "indirect");
            if (draw(cuts ? cut : triangles.Get(), topology, view, 1, 1, direct ? &args : nullptr))
              return 1;
            const float *pixels;
            CHECK(readback->Map(0, nullptr, (void **)&pixels));
            for (UINT x = 0; x < width; x++)
              expect(pixels[x] == 2, "triangle pixel %u got %.0f, want 2", x, pixels[x]);
            readback->Unmap(0, nullptr);
          }
        }
      }
    }
  }
  CHECK(ib->Map(0, nullptr, &mapped));
  memcpy(mapped, indices, sizeof(indices));
  ib->Unmap(0, nullptr);
  // counts below, at and past a SIMD group's lanes and a threadgroup's, and up to MaxCommandCount: the resolver's
  // threads past the count are in threadgroups that may run after those before it
  for (UINT count : {2u, 1u, 31u, 32u, 33u, 1024u, 1025u, most / 2, most - 1, most}) {
    step("%u of %u commands, %u times", count, most, repeats);
    CHECK(commands->Map(0, nullptr, &mapped));
    for (UINT i = 0; i < most; i++)
      static_cast<D3D12_DRAW_INDEXED_ARGUMENTS *>(mapped)[i] = {UINT(std::size(indices)) + past, 1, 0, 0, 0};
    if (count == 2) {
      auto draws = static_cast<D3D12_DRAW_INDEXED_ARGUMENTS *>(mapped);
      draws[0] = {1, 1, UINT(std::size(indices)), 0, 0};
      draws[1] = {1, 1, 0, INT(width - indices[0]), 0};
    }
    *reinterpret_cast<UINT *>(static_cast<char *>(mapped) + count_offset) = count;
    commands->Unmap(0, nullptr);
    if (draw(pso.Get(), D3D_PRIMITIVE_TOPOLOGY_POINTLIST, index_view, most, repeats))
      return 1;
    float want[width] = {};
    if (count == 2) {
      want[0] = 2;
    } else {
      want[0] = float(past * count * repeats);
      for (auto index : indices)
        want[index] += float(count * repeats);
    }
    const float *pixels;
    CHECK(readback->Map(0, nullptr, (void **)&pixels));
    for (UINT x = 0; x < width; x++)
      expect(pixels[x] == want[x], "pixel %u got %.0f, want %.0f", x, pixels[x], want[x]);
    readback->Unmap(0, nullptr);
    if (count == 2) {
      // a closed list reads the count and arguments again. neither command can survive the empty replay,
      // and the first command changes from an out-of-view read to Metal's own indexed fetch.
      for (UINT active : {0u, 1u}) {
        CHECK(commands->Map(0, nullptr, &mapped));
        *static_cast<D3D12_DRAW_INDEXED_ARGUMENTS *>(mapped) = {1, 1, 0, 0, 0};
        *reinterpret_cast<UINT *>(static_cast<char *>(mapped) + count_offset) = active;
        commands->Unmap(0, nullptr);
        CHECK(forget(readback.Get()));
        CHECK(execute(device.Get(), queue.Get(), list.Get()));
        CHECK(readback->Map(0, nullptr, (void **)&pixels));
        for (UINT x = 0; x < width; x++) {
          float expected = active && x == indices[0] ? float(repeats) : 0;
          expect(pixels[x] == expected, "%u-command replay pixel %u got %.0f, want %.0f", active, x, pixels[x], expected);
        }
        readback->Unmap(0, nullptr);
      }
    }
  }
  return verdict();
}
