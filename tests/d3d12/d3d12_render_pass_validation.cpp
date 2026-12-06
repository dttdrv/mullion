// contract: Direct3D 12 render pass runtime validation (DirectX-Specs, Render Passes; vkd3d-proton's
// test_renderpass_validation).
// - Close fails when a render pass is left open; nested BeginRenderPass, invalid BeginRenderPass target counts / null
//   pointer, and EndRenderPass without an active render pass fail Close.
// - Disallowed calls inside a render pass remove the command list so Close fails: ClearState, OMSetRenderTargets,
//   ClearRenderTargetView, ClearDepthStencilView, ClearUnorderedAccessViewUint, ClearUnorderedAccessViewFloat,
//   DiscardResource, CopyBufferRegion, CopyTextureRegion, CopyResource, CopyTiles, ResolveSubresource,
//   ResolveSubresourceRegion, ResolveQueryData, Dispatch, and DispatchRays.
// - ResourceBarrier is NOT rejected by the runtime inside a render pass (validation is left to the debug layer):
//   a command list recording a barrier inside a render pass closes cleanly.
// https://microsoft.github.io/DirectX-Specs/d3d/RenderPasses.html
#include "d3d12_test.hpp"

int
main() {
  ComPtr<ID3D12Device5> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));

  D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)));
  const bool tiled = options.TiledResourcesTier != D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED;

  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5)));
  const bool raytracing = options5.RaytracingTier != D3D12_RAYTRACING_TIER_NOT_SUPPORTED;

  ComPtr<ID3D12CommandAllocator> allocator;
  CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));

  D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC rt_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
  };
  ComPtr<ID3D12Resource> rt, tex_src, tex_dst, msaa_src, msaa_dst, ds;
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt)
  ));
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&tex_src)
  ));
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex_dst)
  ));
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RESOLVE_DEST, nullptr, IID_PPV_ARGS(&msaa_dst)
  ));
  D3D12_RESOURCE_DESC msaa_desc = rt_desc;
  msaa_desc.SampleDesc = {4, 0};
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &msaa_desc, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, nullptr,
      IID_PPV_ARGS(&msaa_src)
  ));
  D3D12_RESOURCE_DESC ds_desc{
      D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0},
      D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
  };
  CHECK(device->CreateCommittedResource(
      &default_heap, D3D12_HEAP_FLAG_NONE, &ds_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&ds)
  ));

  auto buf_src = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_SOURCE);
  auto buf_dst = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_COPY_DEST);
  auto uav_buf = buffer(
      device.Get(), D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
  );
  auto query_dst = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 64, D3D12_RESOURCE_STATE_COPY_DEST);
  if (!expect(buf_src && buf_dst && uav_buf && query_dst, "buffers were not made"))
    return verdict();

  ComPtr<ID3D12Resource> tiled_res, tile_buf;
  if (tiled) {
    D3D12_RESOURCE_DESC tiled_desc{
        D3D12_RESOURCE_DIMENSION_BUFFER, 0, D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
        {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE
    };
    CHECK(device->CreateReservedResource(&tiled_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tiled_res)));
    tile_buf = buffer(
        device.Get(), D3D12_HEAP_TYPE_DEFAULT, D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES, D3D12_RESOURCE_STATE_COPY_SOURCE
    );
    if (!expect(tile_buf != nullptr, "tile buffer was not made"))
      return verdict();
  }

  ComPtr<ID3D12DescriptorHeap> rtv_heap, dsv_heap, uav_cpu_heap, uav_gpu_heap;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
  D3D12_DESCRIPTOR_HEAP_DESC uav_cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
  D3D12_DESCRIPTOR_HEAP_DESC uav_gpu_desc{
      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
  };
  CHECK(device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&rtv_heap)));
  CHECK(device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap)));
  CHECK(device->CreateDescriptorHeap(&uav_cpu_desc, IID_PPV_ARGS(&uav_cpu_heap)));
  CHECK(device->CreateDescriptorHeap(&uav_gpu_desc, IID_PPV_ARGS(&uav_gpu_heap)));

  D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(rt.Get(), nullptr, rtv);
  device->CreateDepthStencilView(ds.Get(), nullptr, dsv);

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav_view{};
  uav_view.Format = DXGI_FORMAT_R32_UINT;
  uav_view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
  uav_view.Buffer.NumElements = 64;
  D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu = uav_cpu_heap->GetCPUDescriptorHandleForHeapStart();
  D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = uav_gpu_heap->GetGPUDescriptorHandleForHeapStart();
  device->CreateUnorderedAccessView(uav_buf.Get(), nullptr, &uav_view, uav_cpu);
  device->CreateUnorderedAccessView(uav_buf.Get(), nullptr, &uav_view, uav_gpu_heap->GetCPUDescriptorHandleForHeapStart());

  ComPtr<ID3D12QueryHeap> query_heap;
  D3D12_QUERY_HEAP_DESC query_heap_desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, 1};
  CHECK(device->CreateQueryHeap(&query_heap_desc, IID_PPV_ARGS(&query_heap)));

  D3D12_RENDER_PASS_RENDER_TARGET_DESC rt_pass{};
  rt_pass.cpuDescriptor = rtv;
  rt_pass.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
  rt_pass.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

  D3D12_RENDER_PASS_DEPTH_STENCIL_DESC ds_pass{};
  ds_pass.cpuDescriptor = dsv;
  ds_pass.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
  ds_pass.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
  ds_pass.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
  ds_pass.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;

  auto run = [&](const char *name, bool want_ok, auto &&record) -> HRESULT {
    step("%s", name);
    HRESULT hr = allocator->Reset();
    if (FAILED(hr))
      return hr;
    ComPtr<ID3D12GraphicsCommandList4> list;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr))
      return hr;
    record(list.Get());
    hr = list->Close();
    expect(want_ok ? SUCCEEDED(hr) : FAILED(hr), "Close returned %08lx, expected %s", hr,
           want_ok ? "success" : "failure");
    return S_OK;
  };

  auto run_in_pass = [&](const char *name, bool want_ok, auto &&inside) -> HRESULT {
    return run(name, want_ok, [&](ID3D12GraphicsCommandList4 *list) {
      ID3D12DescriptorHeap *heaps[] = {uav_gpu_heap.Get()};
      list->SetDescriptorHeaps(1, heaps);
      list->BeginRenderPass(1, &rt_pass, &ds_pass, D3D12_RENDER_PASS_FLAG_NONE);
      inside(list);
      list->EndRenderPass();
    });
  };

  // Valid lifecycle and barrier inside a render pass
  CHECK(run("empty render pass", true, [](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(0, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    list->EndRenderPass();
  }));
  CHECK(run_in_pass("basic render pass", true, [](ID3D12GraphicsCommandList4 *) {}));
  CHECK(run_in_pass("ResourceBarrier inside render pass", true, [&](ID3D12GraphicsCommandList4 *list) {
    transition(list, buf_src.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
  }));

  // Render pass nesting and lifecycle errors
  CHECK(run("Close with open render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(1, &rt_pass, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
  }));
  CHECK(run("EndRenderPass without active pass", false, [](ID3D12GraphicsCommandList4 *list) {
    list->EndRenderPass();
  }));
  CHECK(run("nested BeginRenderPass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(1, &rt_pass, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    list->BeginRenderPass(1, &rt_pass, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    list->EndRenderPass();
  }));
  CHECK(run("extra EndRenderPass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(1, &rt_pass, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    list->EndRenderPass();
    list->EndRenderPass();
  }));
  CHECK(run("BeginRenderPass with null pRenderTargets", false, [](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(1, nullptr, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
  }));
  CHECK(run("BeginRenderPass with >8 render targets", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->BeginRenderPass(D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT + 1, &rt_pass, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
  }));

  // Disallowed commands inside a render pass
  CHECK(run_in_pass("ClearState inside render pass", false, [](ID3D12GraphicsCommandList4 *list) {
    list->ClearState(nullptr);
  }));
  CHECK(run_in_pass("OMSetRenderTargets inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
  }));
  CHECK(run_in_pass("ClearRenderTargetView inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    const float black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
  }));
  CHECK(run_in_pass("ClearDepthStencilView inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
  }));
  CHECK(run_in_pass("ClearUnorderedAccessViewUint inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    const UINT zero[4] = {0, 0, 0, 0};
    list->ClearUnorderedAccessViewUint(uav_gpu, uav_cpu, uav_buf.Get(), zero, 0, nullptr);
  }));
  CHECK(run_in_pass("ClearUnorderedAccessViewFloat inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    list->ClearUnorderedAccessViewFloat(uav_gpu, uav_cpu, uav_buf.Get(), zero, 0, nullptr);
  }));
  CHECK(run_in_pass("DiscardResource inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->DiscardResource(tex_dst.Get(), nullptr);
  }));
  CHECK(run_in_pass("CopyBufferRegion inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->CopyBufferRegion(buf_dst.Get(), 0, buf_src.Get(), 0, 64);
  }));
  CHECK(run_in_pass("CopyTextureRegion inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = tex_dst.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    src.pResource = tex_src.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }));
  CHECK(run_in_pass("CopyResource inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->CopyResource(tex_dst.Get(), tex_src.Get());
  }));
  if (tiled) {
    CHECK(run_in_pass("CopyTiles inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
      D3D12_TILED_RESOURCE_COORDINATE start{0, 0, 0, 0};
      D3D12_TILE_REGION_SIZE region{1, FALSE, 0, 0, 0};
      list->CopyTiles(
          tiled_res.Get(), &start, &region, tile_buf.Get(), 0,
          D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE
      );
    }));
  }
  CHECK(run_in_pass("ResolveSubresource inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->ResolveSubresource(msaa_dst.Get(), 0, msaa_src.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  }));
  CHECK(run_in_pass("ResolveSubresourceRegion inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->ResolveSubresourceRegion(
        msaa_dst.Get(), 0, 0, 0, msaa_src.Get(), 0, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOLVE_MODE_AVERAGE
    );
  }));
  CHECK(run_in_pass("ResolveQueryData inside render pass", false, [&](ID3D12GraphicsCommandList4 *list) {
    list->ResolveQueryData(query_heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, 1, query_dst.Get(), 0);
  }));
  CHECK(run_in_pass("Dispatch inside render pass", false, [](ID3D12GraphicsCommandList4 *list) {
    list->Dispatch(1, 1, 1);
  }));
  if (raytracing) {
    CHECK(run_in_pass("DispatchRays inside render pass", false, [](ID3D12GraphicsCommandList4 *list) {
      D3D12_DISPATCH_RAYS_DESC rays{};
      rays.Width = 1;
      rays.Height = 1;
      rays.Depth = 1;
      list->DispatchRays(&rays);
    }));
  }

  return verdict();
}
