// contract: an RWTexture2DMSArray's .sample[s][p] writes "the provided sample index" and its [p] "the location in
// sample index 0", which atomics take; it shares Texture2DMSArray's methods, Load of a sample, GetDimensions and
// GetSamplePosition (HLSL_SM_6_7_Advanced_Texture_Ops, Writable MSAA Textures). a resource holds one set of samples:
// what a render target view clears, its unordered access and shader resource views read, what they write a render
// target view keeps outside a cleared rectangle, and copies take and give the same samples, through legacy and enhanced
// barriers, of the whole array or slice by slice; a render pass resolves the samples it made. 2 and 4 samples lie at
// D3D's standard positions (D3D11.3 19.2.4.1). where the device reports none writable, such a texture is refused, and
// so is one with no render target or depth flag (D3D12_RESOURCE_DESC, SampleDesc).
// https://microsoft.github.io/DirectX-Specs/d3d/HLSL_SM_6_7_Advanced_Texture_Ops.html#writable-msaa-textures
#include "d3d12_test.hpp"
#include <array>
#include <bit>

constexpr UINT W = 4, H = 4, SLICES = 3;

static const char shader[] = R"(
RWTexture2DMSArray<uint, N> tex : register(u0);
Texture2DMSArray<uint, N> src : register(t0);
RWStructuredBuffer<uint> result : register(u1);
uint value(uint3 p, uint s) { return ((p.z * H + p.y) * W + p.x) * 64 + s + 1; }
uint index(uint3 p, uint s) { return ((p.z * H + p.y) * W + p.x) * N + s; }
[numthreads(W, H, 1)] void write(uint3 p : SV_DispatchThreadID) {
  for (uint s = 0; s < N; s++) tex.sample[s][p] = value(p, s);
  uint old;
  InterlockedAdd(tex[p], 1u << 20, old);
}
[numthreads(W, H, 1)] void load_uav(uint3 p : SV_DispatchThreadID) {
  for (uint s = 0; s < N; s++) result[index(p, s)] = tex.Load(p, s);
}
[numthreads(W, H, 1)] void load_srv(uint3 p : SV_DispatchThreadID) {
  for (uint s = 0; s < N; s++) result[index(p, s)] = src.Load(p, s);
}
[numthreads(1, 1, 1)] void query() {
  uint w, h, e, n;
  tex.GetDimensions(w, h, e, n);
  result[0] = w; result[1] = h; result[2] = e; result[3] = n;
  src.GetDimensions(w, h, e, n);
  result[4] = w; result[5] = h; result[6] = e; result[7] = n;
  for (uint s = 0; s < N; s++) {
    float2 a = tex.GetSamplePosition(s), b = src.GetSamplePosition(s);
    result[8 + 4 * s] = asuint(a.x); result[9 + 4 * s] = asuint(a.y);
    result[10 + 4 * s] = asuint(b.x); result[11 + 4 * s] = asuint(b.y);
  }
}
)";

// D3D11.3 19.2.4.1's standard sample positions, in 1/16 pixel
static const std::array<std::array<int, 2>, 8> standard2[] = {{{{4, 4}, {-4, -4}}}};
static const std::array<std::array<int, 2>, 8> standard4[] = {{{{-2, -6}, {6, -2}, {-6, 2}, {2, 6}}}};

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler) || !compiler.dxc) {
    printf("skipped: writable MSAA textures require dxcompiler.dll and DXIL\n");
    return 77;
  }
  ComPtr<ID3D12Device> device;
  CHECK(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
  D3D12_FEATURE_DATA_D3D12_OPTIONS14 options14{};
  device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &options14, sizeof(options14));
  if (!options14.WriteableMSAATexturesSupported) {
    // "Can't be used with MSAA textures" (D3D12_RESOURCE_FLAGS) where the device reports none writable
    step("a multisample texture with unordered access where none is writable");
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32_UINT, {4, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> tex;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                 nullptr, IID_PPV_ARGS(&tex));
    expect(hr == E_INVALIDARG && !tex, "it was made: %#lx", hr);
    return verdict();
  }
  if (!options14.AdvancedTextureOpsSupported) {
    printf("skipped: the device reports writable MSAA textures without advanced texture operations\n");
    return 77;
  }

  // "A SampleDesc.Count greater than 1 ... only supported for TEXTURE2D and when either
  // D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET or D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL are set" (D3D12_RESOURCE_DESC):
  // unordered access alone does not make one
  step("a multisample texture with unordered access and no render target");
  {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32_UINT, {4, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> tex;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&tex));
    auto info = device->GetResourceAllocationInfo(0, 1, &desc);
    expect(hr == E_INVALIDARG && !tex && info.SizeInBytes == ~UINT64(0), "it was made: %#lx, allocation %s", hr,
           info.SizeInBytes == ~UINT64(0) ? "refused" : "given");
  }

  D3D12_DESCRIPTOR_RANGE ranges[] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0}};
  D3D12_ROOT_PARAMETER params[3] = {{D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE},
                                    {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE}, {D3D12_ROOT_PARAMETER_TYPE_UAV}};
  params[0].DescriptorTable = {1, &ranges[0]};
  params[1].DescriptorTable = {1, &ranges[1]};
  params[2].Descriptor.ShaderRegister = 1;
  auto rs = root_signature(device.Get(), {3, params});
  if (!expect(bool(rs), "root signature creation failed"))
    return verdict();

  constexpr UINT max_words = W * H * SLICES * 8;
  auto out = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, max_words * 4, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto readback = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, max_words * 4, D3D12_RESOURCE_STATE_COPY_DEST);
  ComPtr<ID3D12DescriptorHeap> views, rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC views_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2};
  CHECK(device->CreateDescriptorHeap(&views_desc, IID_PPV_ARGS(&views)));
  CHECK(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs)));
  const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  auto cpu = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{views->GetCPUDescriptorHandleForHeapStart().ptr + i * stride}; };
  auto gpu = [&](UINT i) { return D3D12_GPU_DESCRIPTOR_HANDLE{views->GetGPUDescriptorHandleForHeapStart().ptr + i * stride}; };
  auto rtv = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{rtvs->GetCPUDescriptorHandleForHeapStart().ptr + i * rtv_stride}; };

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
    list->SetComputeRootDescriptorTable(0, gpu(0));
    list->SetComputeRootUnorderedAccessView(2, out->GetGPUVirtualAddress());
    return hr;
  };

  UINT exercised = 0;
  for (UINT n = 2; n <= 8; n *= 2) {
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{DXGI_FORMAT_R32_UINT, n};
    CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality)));
    if (!quality.NumQualityLevels) {
      printf("not exercised: R32_UINT with %u samples is unavailable\n", n);
      continue;
    }
    std::vector<std::string> defines{"N=" + std::to_string(n), "W=" + std::to_string(W), "H=" + std::to_string(H)};
    std::array<ComPtr<ID3D12PipelineState>, 4> psos;
    const char *entries[] = {"write", "load_uav", "load_srv", "query"};
    bool made = true;
    for (UINT i = 0; i < 4; i++) {
      auto code = compiler.compile(shader, entries[i], "cs_6_7", defines);
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc{rs.Get(), bytecode(code)};
      made &= !code.empty() && SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&psos[i])));
    }
    if (!expect(made, "%u samples: the kernels were not made", n))
      continue;
    auto &[write_pso, uav_pso, srv_pso, query_pso] = psos;

    for (bool enhanced : {false, true}) {
      step("%u samples, %s barriers", n, enhanced ? "enhanced" : "legacy");
      D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, SLICES, 1, DXGI_FORMAT_R32_UINT, {n, 0},
                               D3D12_TEXTURE_LAYOUT_UNKNOWN,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      ComPtr<ID3D12Resource> tex, other;
      CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&tex)));
      desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
      CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                            nullptr, IID_PPV_ARGS(&other)));
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav{DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION(7)}; // TEXTURE2DMSARRAY
      reinterpret_cast<UINT *>(&uav.Texture2D)[0] = 0;
      reinterpret_cast<UINT *>(&uav.Texture2D)[1] = SLICES;
      device->CreateUnorderedAccessView(tex.Get(), nullptr, &uav, cpu(0));
      D3D12_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY,
                                          D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
      srv.Texture2DMSArray = {0, SLICES};
      device->CreateShaderResourceView(tex.Get(), &srv, cpu(1));
      device->CreateShaderResourceView(other.Get(), &srv, cpu(2));
      D3D12_RENDER_TARGET_VIEW_DESC rt{DXGI_FORMAT_R32_UINT, D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY};
      rt.Texture2DMSArray = {0, SLICES};
      device->CreateRenderTargetView(tex.Get(), &rt, rtv(0));
      device->CreateRenderTargetView(other.Get(), &rt, rtv(1));

      // a state move, legacy or as the enhanced barrier of the same layout and access; `slices` moves slice by slice
      // (legacy subresource indices, an enhanced range)
      struct Use {
        D3D12_RESOURCE_STATES state;
        D3D12_BARRIER_LAYOUT layout;
        D3D12_BARRIER_ACCESS access;
        D3D12_BARRIER_SYNC sync;
      };
      const Use rt_use{D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_BARRIER_LAYOUT_RENDER_TARGET,
                       D3D12_BARRIER_ACCESS_RENDER_TARGET, D3D12_BARRIER_SYNC_RENDER_TARGET},
          uav_use{D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS,
                  D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
          srv_use{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE,
                  D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COMPUTE_SHADING},
          from_use{D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE,
                   D3D12_BARRIER_SYNC_COPY},
          to_use{D3D12_RESOURCE_STATE_COPY_DEST, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_ACCESS_COPY_DEST,
                 D3D12_BARRIER_SYNC_COPY};
      auto move = [&](ID3D12Resource *res, const Use &from, const Use &to, bool slices = false) {
        if (enhanced) {
          D3D12_TEXTURE_BARRIER barrier{from.sync, to.sync, from.access, to.access, from.layout, to.layout, res};
          barrier.Subresources = slices ? D3D12_BARRIER_SUBRESOURCE_RANGE{0, 1, 0, SLICES, 0, 1}
                                        : D3D12_BARRIER_SUBRESOURCE_RANGE{0xffffffff};
          D3D12_BARRIER_GROUP group{D3D12_BARRIER_TYPE_TEXTURE, 1};
          group.pTextureBarriers = &barrier;
          list->Barrier(1, &group);
          return;
        }
        for (UINT i = 0; i < (slices ? SLICES : 1); i++) {
          D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
          barrier.Transition = {res, slices ? i : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from.state, to.state};
          list->ResourceBarrier(1, &barrier);
        }
      };
      auto uav_barrier = [&] {
        D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
        barrier.UAV.pResource = tex.Get();
        list->ResourceBarrier(1, &barrier);
      };
      auto clear = [&](UINT target, float value, const D3D12_RECT *rect = nullptr) {
        const float color[4] = {value, value, value, value};
        list->ClearRenderTargetView(rtv(target), color, rect ? 1 : 0, rect);
      };
      // runs a kernel into `out`, then copies `out` to the readback buffer
      auto run = [&](ID3D12PipelineState *pso, UINT table, UINT groups) {
        list->SetComputeRootDescriptorTable(1, gpu(table));
        list->SetPipelineState(pso);
        list->Dispatch(1, 1, groups);
        D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        barrier.Transition = {out.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        list->CopyBufferRegion(readback.Get(), 0, out.Get(), 0, max_words * 4);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
      };
      auto load = [&](ID3D12PipelineState *pso, UINT table) { run(pso, table, SLICES); };
      UINT *o = nullptr;
      // submits, and checks every sample against `want`
      auto check = [&](const char *what, auto &&want) {
        if (FAILED(submit(device.Get(), queue.Get(), list.Get())) || FAILED(readback->Map(0, nullptr, (void **)&o))) {
          expect(false, "%s: the list did not run", what);
          return;
        }
        UINT wrong = 0;
        for (UINT z = 0; z < SLICES; z++)
          for (UINT y = 0; y < H; y++)
            for (UINT x = 0; x < W; x++)
              for (UINT s = 0; s < n; s++) {
                UINT got = o[((z * H + y) * W + x) * n + s], w = want(x, y, z, s);
                if (got != w && wrong++ < 4)
                  expect(false, "%s: slice %u (%u,%u) sample %u: %#x, want %#x", what, z, x, y, s, got, w);
              }
        expect(!wrong, "%s: %u wrong samples", what, wrong);
        readback->Unmap(0, nullptr);
      };
      auto value = [&](UINT x, UINT y, UINT z, UINT s) { return ((z * H + y) * W + x) * 64 + s + 1 + (s ? 0 : 1u << 20); };

      CHECK(forget(readback.Get()));
      CHECK(begin());
      clear(0, 5);
      move(tex.Get(), rt_use, uav_use);
      load(uav_pso.Get(), 1);
      check("a clear, read through the UAV", [](UINT, UINT, UINT, UINT) { return 5u; });

      CHECK(forget(readback.Get()));
      CHECK(begin());
      list->SetPipelineState(write_pso.Get());
      list->Dispatch(1, 1, SLICES);
      uav_barrier();
      load(uav_pso.Get(), 1);
      check("per-sample stores and a sample 0 atomic, read through the UAV", value);

      CHECK(forget(readback.Get()));
      CHECK(begin());
      move(tex.Get(), uav_use, srv_use);
      load(srv_pso.Get(), 1);
      check("the same, read through the SRV", value);

      CHECK(forget(readback.Get()));
      CHECK(begin());
      run(query_pso.Get(), 1, 1);
      if (expect(SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
                     SUCCEEDED(readback->Map(0, nullptr, (void **)&o)),
                 "the query did not run")) {
        for (UINT i = 0; i < 2; i++)
          expect(o[4 * i] == W && o[4 * i + 1] == H && o[4 * i + 2] == SLICES && o[4 * i + 3] == n,
                 "%s GetDimensions: %u x %u, %u slices, %u samples", i ? "SRV" : "UAV", o[4 * i], o[4 * i + 1],
                 o[4 * i + 2], o[4 * i + 3]);
        // a UAV's samples lie where the resource's do; 8 may be paired (two of D3D's per Metal sample) and are not
        // compared with the standard pattern
        auto standard = n == 2 ? standard2 : n == 4 ? standard4 : nullptr;
        for (UINT s = 0; s < n; s++) {
          float ax = std::bit_cast<float>(o[8 + 4 * s]), ay = std::bit_cast<float>(o[9 + 4 * s]);
          expect(o[8 + 4 * s] == o[10 + 4 * s] && o[9 + 4 * s] == o[11 + 4 * s],
                 "sample %u: the UAV's position (%g, %g) is not the SRV's (%g, %g)", s, ax, ay,
                 std::bit_cast<float>(o[10 + 4 * s]), std::bit_cast<float>(o[11 + 4 * s]));
          if (standard)
            expect(ax == (*standard)[s][0] / 16.0f && ay == (*standard)[s][1] / 16.0f,
                   "sample %u of %u at (%g, %g), want (%d, %d)/16", s, n, ax, ay, (*standard)[s][0], (*standard)[s][1]);
        }
        readback->Unmap(0, nullptr);
      }

      CHECK(forget(readback.Get()));
      CHECK(begin());
      // the left half cleared as a render target; the right keeps what the UAV wrote. slice by slice back
      move(tex.Get(), srv_use, rt_use);
      D3D12_RECT left{0, 0, W / 2, H};
      clear(0, 9, &left);
      move(tex.Get(), rt_use, uav_use, true);
      load(uav_pso.Get(), 1);
      auto halves = [&](UINT x, UINT y, UINT z, UINT s) { return x < W / 2 ? 9u : value(x, y, z, s); };
      check("a rectangle cleared as a render target, the rest kept", halves);

      CHECK(forget(readback.Get()));
      CHECK(begin());
      // written again through the UAV since the samples last were the render target's: a copy takes these
      list->SetPipelineState(write_pso.Get());
      list->Dispatch(1, 1, SLICES);
      move(tex.Get(), uav_use, from_use);
      move(other.Get(), rt_use, to_use);
      list->CopyResource(other.Get(), tex.Get());
      move(other.Get(), to_use, srv_use);
      load(srv_pso.Get(), 2);
      check("written through the UAV, copied out of it", value);

      CHECK(forget(readback.Get()));
      CHECK(begin());
      move(other.Get(), srv_use, rt_use);
      clear(1, 3);
      move(other.Get(), rt_use, from_use);
      move(tex.Get(), from_use, to_use);
      list->CopyResource(tex.Get(), other.Get());
      move(tex.Get(), to_use, uav_use);
      load(uav_pso.Get(), 1);
      check("copied into it", [](UINT, UINT, UINT, UINT) { return 3u; });
      exercised++;
    }

  }
  expect(exercised, "no sample count was exercised");

  // a render pass's resolve takes the samples the pass made, which the planes have not had since the texture became a
  // render target: cleared to 0.25, through its UAV state and back, then cleared to 0.75 by a pass that resolves it
  D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS quality{DXGI_FORMAT_R32_FLOAT, 4};
  CHECK(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &quality, sizeof(quality)));
  if (quality.NumQualityLevels) {
    step("a render pass resolving a writable multisample target");
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R32_FLOAT, {4, 0},
                             D3D12_TEXTURE_LAYOUT_UNKNOWN,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    ComPtr<ID3D12Resource> multi, single;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                          nullptr, IID_PPV_ARGS(&multi)));
    desc.SampleDesc = {1, 0};
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RESOLVE_DEST,
                                          nullptr, IID_PPV_ARGS(&single)));
    device->CreateRenderTargetView(multi.Get(), nullptr, rtv(0));
    auto transition = [&](ID3D12Resource *res, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
      D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
      barrier.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
      list->ResourceBarrier(1, &barrier);
    };
    CHECK(forget(readback.Get()));
    CHECK(begin());
    const float quarter[4] = {0.25f, 0.25f, 0.25f, 0.25f};
    list->ClearRenderTargetView(rtv(0), quarter, 0, nullptr);
    transition(multi.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(multi.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_RENDER_PASS_RENDER_TARGET_DESC target{rtv(0)};
    target.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
    target.BeginningAccess.Clear.ClearValue = {DXGI_FORMAT_R32_FLOAT, {0.75f, 0.75f, 0.75f, 0.75f}};
    D3D12_RENDER_PASS_ENDING_ACCESS_RESOLVE_SUBRESOURCE_PARAMETERS whole{0, 0, 0, 0, {0, 0, LONG(W), LONG(H)}};
    target.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_RESOLVE;
    target.EndingAccess.Resolve = {multi.Get(), single.Get(), 1, &whole, DXGI_FORMAT_R32_FLOAT,
                                   D3D12_RESOLVE_MODE_AVERAGE, TRUE};
    list->BeginRenderPass(1, &target, nullptr, D3D12_RENDER_PASS_FLAG_NONE);
    list->EndRenderPass();
    transition(single.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION to{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    to.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, W, H, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
    D3D12_TEXTURE_COPY_LOCATION from{single.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {.SubresourceIndex = 0}};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    float *texels = nullptr;
    if (expect(SUCCEEDED(submit(device.Get(), queue.Get(), list.Get())) &&
                   SUCCEEDED(readback->Map(0, nullptr, (void **)&texels)),
               "the render pass did not run")) {
      UINT wrong = 0;
      for (UINT y = 0; y < H; y++)
        for (UINT x = 0; x < W; x++) {
          float got = texels[y * D3D12_TEXTURE_DATA_PITCH_ALIGNMENT / 4 + x];
          if (got != 0.75f && wrong++ < 4)
            expect(false, "the pass's resolve at (%u,%u): %g, want 0.75", x, y, got);
        }
      expect(!wrong, "the pass's resolve: %u wrong texels", wrong);
      readback->Unmap(0, nullptr);
    }
  } else {
    printf("not exercised: R32_FLOAT with 4 samples is unavailable\n");
  }
  return verdict();
}
