// contract: a root signature counts toward its device's references while the application holds it, and no longer.
// "IUnknown::Release ... Returns the new reference count." (Microsoft Learn, IUnknown::Release)
// https://learn.microsoft.com/en-us/windows/win32/api/unknwn/nf-unknwn-iunknown-release
// vkd3d-proton counts the same way: the device's count goes up by one with a root signature
// (test_create_root_signature, tests/d3d12_root_signature.c), and a pipeline or a list that still uses one does not
// hold the device for it.
// - a pipeline whose shader carries its root signature is one object of the application's, not two;
// - a root signature released after a pipeline was made with it and a list set it is off the device's count, and the
//   list still sets that root signature's constants and draws with it;
// - so are one a bundle set and the pipeline the bundle set, released after it, and a list still draws with the bundle;
// - with the last of its objects released, the device's last release returns 0 and destroys it.
#include "d3d12_test.hpp"
#include <atomic>

static const char hlsl[] = R"hlsl(
cbuffer C : register(b0) { uint value; };
#ifdef EMBEDDED
[RootSignature("RootConstants(num32BitConstants=1, b0)")]
#endif
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1); }
uint ps() : SV_Target { return value; }
)hlsl";

// the device's count, as the application's AddRef and Release of a reference of its own return it
static ULONG
count(ID3D12Device *device) {
  device->AddRef();
  return device->Release();
}

static void STDMETHODCALLTYPE
destroyed(void *data) {
  ++*static_cast<std::atomic<UINT> *>(data);
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("skipped: dxcompiler.dll not found\n"), 77;
  auto vs = compiler.compile(hlsl, "vs", "vs"), embedded_vs = compiler.compile(hlsl, "vs", "vs", {"EMBEDDED=1"}),
       ps = compiler.compile(hlsl, "ps", "ps");
  if (!expect(!vs.empty() && !embedded_vs.empty() && !ps.empty(), "the shaders compiled"))
    return verdict();
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  std::atomic<UINT> calls = 0;
  {
    ComPtr<ID3DDestructionNotifier> notifier;
    CHECK(device.As(&notifier));
    CHECK(notifier->RegisterDestructionCallback(destroyed, &calls, nullptr));
  }

  step("objects made");
  ULONG got = count(device.Get());
  expect(got == 1, "the device has %lu references, want the application's one", got);
  D3D12_ROOT_PARAMETER constant{D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS};
  constant.Constants.Num32BitValues = 1;
  auto rs = root_signature(device.Get(), {1, &constant});
  got = count(device.Get());
  expect(got == 2, "with a root signature the device has %lu references, want 2", got);
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{.pRootSignature = rs.Get(), .VS = bytecode(vs), .PS = bytecode(ps)};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.SampleMask = UINT_MAX;
  desc.RasterizerState = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_NONE};
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1, desc.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
  desc.SampleDesc.Count = 1;
  ComPtr<ID3D12PipelineState> pipeline, embedded;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
  got = count(device.Get());
  expect(got == 3, "with a pipeline too the device has %lu references, want 3", got);
  desc.pRootSignature = nullptr, desc.VS = bytecode(embedded_vs);
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&embedded)));
  got = count(device.Get());
  expect(got == 4, "with a pipeline whose shader has the root signature the device has %lu references, want 4", got);

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC target_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}};
  target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  ComPtr<ID3D12Resource> target;
  CHECK(device->CreateCommittedResource(
      &heap, D3D12_HEAP_FLAG_NONE, &target_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)
  ));
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT rows;
  UINT64 size;
  device->GetCopyableFootprints(&target_desc, 0, 1, 0, &rows, nullptr, nullptr, &size);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  D3D12_COMMAND_QUEUE_DESC queue_desc{D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));

  step("a root signature released while a pipeline and a list use it");
  D3D12_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
  D3D12_RECT scissor{0, 0, 4, 4};
  const float zero[4] = {};
  list->ClearRenderTargetView(rtv, zero, 0, nullptr);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->SetGraphicsRootSignature(rs.Get());
  list->SetPipelineState(pipeline.Get());
  const ULONG before = count(device.Get());
  got = rs.Detach()->Release();
  expect(got == 0, "the application's last release of the root signature left %lu references", got);
  got = count(device.Get());
  expect(got == before - 1, "the device has %lu references after the release, want %lu", got, before - 1);
  list->SetGraphicsRoot32BitConstant(0, 486, 0);
  list->DrawInstanced(3, 1, 0, 0);
  // submits the list and reads a texel the draw wrote
  auto drew = [&](UINT want) -> HRESULT {
    transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.PlacedFootprint = rows;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    HRESULT hr;
    UINT *texel;
    if (FAILED(hr = submit(device.Get(), queue.Get(), list.Get())) ||
        FAILED(hr = readback->Map(0, nullptr, (void **)&texel)))
      return hr;
    expect(*texel == want, "the draw wrote %u, want the constant, %u", *texel, want);
    readback->Unmap(0, nullptr);
    return S_OK;
  };
  CHECK(drew(486));

  step("a root signature and a pipeline released while a bundle uses them");
  rs = root_signature(device.Get(), {1, &constant});
  desc.pRootSignature = rs.Get(), desc.VS = bytecode(vs);
  ComPtr<ID3D12PipelineState> bundled;
  CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&bundled)));
  ComPtr<ID3D12CommandAllocator> bundles;
  ComPtr<ID3D12GraphicsCommandList> bundle;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundles)));
  CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundles.Get(), nullptr, IID_PPV_ARGS(&bundle)));
  bundle->SetGraphicsRootSignature(rs.Get());
  bundle->SetPipelineState(bundled.Get());
  bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  bundle->SetGraphicsRoot32BitConstant(0, 487, 0);
  bundle->DrawInstanced(3, 1, 0, 0);
  CHECK(bundle->Close());
  const ULONG held = count(device.Get());
  got = rs.Detach()->Release();
  expect(got == 0, "the application's last release of the bundle's root signature left %lu references", got);
  got = bundled.Detach()->Release();
  expect(got == 0, "the application's last release of the bundle's pipeline left %lu references", got);
  got = count(device.Get());
  expect(got == held - 2, "the device has %lu references after both releases, want %lu", got, held - 2);
  CHECK(allocator->Reset());
  CHECK(list->Reset(allocator.Get(), nullptr));
  transition(list.Get(), target.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
  list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->ExecuteBundle(bundle.Get());
  CHECK(drew(487));

  step("the last objects released");
  pipeline.Reset(), embedded.Reset(), list.Reset(), allocator.Reset(), queue.Reset();
  bundle.Reset(), bundles.Reset();
  readback.Reset(), rtvs.Reset(), target.Reset();
  got = device.Detach()->Release();
  expect(got == 0, "the application's last release left %lu references", got);
  expect(calls.load() == 1, "the last release returned with the device destroyed %u times, want once", calls.load());
  return verdict();
}
