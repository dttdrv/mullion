#pragma once
#include "d3d12_test.hpp"
#include "../patch_draw.hpp"
#include <cstddef>
#include <type_traits>

// keeps the command and its inputs alive until the list finishes
struct IndirectPatches {
  ComPtr<ID3D12Resource> upload, arguments;
  ComPtr<ID3D12CommandSignature> signature;

  template <typename Draw>
  HRESULT
  record(ID3D12Device *device, ID3D12GraphicsCommandList *list, Draw draw, UINT control_points) {
    constexpr bool indexed = std::is_same_v<Draw, D3D12_DRAW_INDEXED_ARGUMENTS>;
    static_assert(indexed || std::is_same_v<Draw, D3D12_DRAW_ARGUMENTS>);
    D3D12_INDIRECT_ARGUMENT_DESC action{
        indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW
    };
    D3D12_COMMAND_SIGNATURE_DESC desc{sizeof(Draw), 1, &action};
    HRESULT hr = device->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&signature));
    if (FAILED(hr))
      return hr;

    // both offsets are nonzero. ignoring the count adds one patch to every pixel.
    struct Commands {
      UINT pad, count;
      Draw draws[2];
    } commands{0, 1, {draw, {control_points, 1}}};
    upload = buffer(device, D3D12_HEAP_TYPE_UPLOAD, sizeof(commands), D3D12_RESOURCE_STATE_GENERIC_READ);
    arguments = buffer(device, D3D12_HEAP_TYPE_DEFAULT, sizeof(commands), D3D12_RESOURCE_STATE_COPY_DEST);
    if (!upload || !arguments)
      return E_FAIL;
    void *mapped;
    hr = upload->Map(0, nullptr, &mapped);
    if (FAILED(hr))
      return hr;
    memcpy(mapped, &commands, sizeof(commands));
    upload->Unmap(0, nullptr);
    list->CopyBufferRegion(arguments.Get(), 0, upload.Get(), 0, sizeof(commands));
    transition(list, arguments.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    step("ExecuteIndirect %s with a GPU count of one", indexed ? "indexed" : "nonindexed");
    list->ExecuteIndirect(
        signature.Get(), 2, arguments.Get(), offsetof(Commands, draws), arguments.Get(), offsetof(Commands, count)
    );
    return S_OK;
  }
};

// each patch adds an exact integer to all 64 pixels
struct PatchTarget {
  static constexpr UINT size = patches::side;
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12RootSignature> rs;
  ComPtr<ID3D12PipelineState> pso;
  ComPtr<ID3D12DescriptorHeap> rtvs;
  ComPtr<ID3D12Resource> target, readback;
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv;

  template <size_t N>
  int
  create(int argc, char **argv, const char (&hlsl)[N]) {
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
    CHECK(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

    rs = root_signature(device.Get(), {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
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
    CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pso)));

    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC target_desc{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        0,
        size,
        size,
        1,
        1,
        DXGI_FORMAT_R32_FLOAT,
        {1, 0},
        D3D12_TEXTURE_LAYOUT_UNKNOWN,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
    };
    CHECK(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
    ));
    rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);
    UINT64 readback_size;
    device->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr, &readback_size);
    readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, readback_size, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!readback) {
      printf("failed: buffers not created\n");
      return 1;
    }
    D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    CHECK(forget(readback.Get()));
    return 0;
  }

  void
  bind(ID3D12GraphicsCommandList *list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    const float zero[4] = {};
    list->ClearRenderTargetView(rtv, zero, 0, nullptr);
    list->SetGraphicsRootSignature(rs.Get());
    list->IASetPrimitiveTopology(topology);
    D3D12_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(size), LONG(size)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  }

  void
  copy(ID3D12GraphicsCommandList *list) {
    transition(list, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = footprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }

  int
  check(ID3D12GraphicsCommandList *list, UINT want) {
    HRESULT hr = submit(device.Get(), queue.Get(), list);
    if (!expect(SUCCEEDED(hr), "the list ran: 0x%08x", unsigned(hr)))
      return verdict();
    BYTE *got;
    CHECK(readback->Map(0, nullptr, (void **)&got));
    patches::check(got, footprint.Footprint.RowPitch, want);
    readback->Unmap(0, nullptr);
    return verdict();
  }
};
