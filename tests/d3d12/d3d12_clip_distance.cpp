// contract: a pixel shader that writes memory runs once for each pixel a primitive covers (D3D11.3 16.2), and not where
// a clip distance, "interpolated" to the pixel, is below 0 (15.4.1,
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#15.4.1%20Clip%20Distances).
// each cell of a grid holds a triangle of its own, with corners off the pixel grid, at several w, and four distances
// that cut none, some or all of it. its pixel shader counts its runs, with a color target and with none, at one sample.
// the reference finds each pixel's count from the corners in doubles, but for the pixels whose center is within 1/64
// pixel of an edge or a cut, where the rasterizer's 8-bit snapping (3.4.1) decides.
// and the pixels past the cut cost nothing: Unreal Engine 5's virtual shadow maps draw each mesh across a 16384 pixel
// map and clip it to the few pages it needs, so a draw clipped to 1/64 of the map takes a fraction of the whole's time
#include "d3d12_test.hpp"
#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

static constexpr UINT side = 1024, cell = 32, cells = side / cell, map_side = 16384, layers = 4;

static const char hlsl[] = R"hlsl(
struct In { float4 pos : POSITION; float4 d : D; };
struct V { float4 pos : SV_Position; float4 d : SV_ClipDistance; };
V vs(In i) { V v; v.pos = i.pos; v.d = i.d; return v; }
RWByteAddressBuffer runs : register(u0);
void count(float4 pos) {
  uint old;
  runs.InterlockedAdd(((uint)pos.y * SIDE + (uint)pos.x) * 4, 1, old);
}
void ps(float4 pos : SV_Position) { count(pos); }
float4 ps_color(float4 pos : SV_Position) : SV_Target { count(pos); return 1; }
cbuffer Args : register(b0) { float kept; }
// a square the size of the viewport, kept up to `kept` of its width and height
V vs_map(uint id : SV_VertexID) {
  float2 uv = float2(id == 1 || id == 2 || id == 4, id == 2 || id == 4 || id == 5);
  V v;
  v.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
  v.d = float4(uv, kept - uv);
  return v;
}
void ps_map(float4 pos : SV_Position) {
  uint old;
  runs.InterlockedMax(((uint)pos.y % 1024 * 1024 + (uint)pos.x % 1024) * 4, asuint(pos.z), old);
}
)hlsl";

struct Vertex {
  float pos[4], d[4];
};

// how many runs the pixel at (x, y) has, or -1 where the snapping decides
static int
expected(const Vertex *v, UINT x, UINT y) {
  double px[3], py[3], w[3];
  for (int i = 0; i < 3; i++) {
    w[i] = v[i].pos[3];
    px[i] = std::round((v[i].pos[0] / w[i] * 0.5 + 0.5) * side * 256) / 256;
    py[i] = std::round((0.5 - v[i].pos[1] / w[i] * 0.5) * side * 256) / 256;
  }
  double cx = x + 0.5, cy = y + 0.5, e[3], gx[3], gy[3];
  double area = (px[1] - px[0]) * (py[2] - py[0]) - (px[2] - px[0]) * (py[1] - py[0]);
  if (std::abs(area) < 1)
    return -1;
  bool in = true, near_edge = false;
  auto test = [&](double value, double dx, double dy) {
    auto slope = std::hypot(dx, dy);
    near_edge |= std::abs(value) <= slope / 64;
    in &= value >= 0;
  };
  for (int i = 0; i < 3; i++) { // barycentric coordinates and their slopes
    int a = (i + 1) % 3, b = (i + 2) % 3;
    gx[i] = (py[a] - py[b]) / area, gy[i] = (px[b] - px[a]) / area;
    e[i] = (cx - px[a]) * gx[i] + (cy - py[a]) * gy[i];
    test(e[i], gx[i], gy[i]);
  }
  for (int k = 0; k < 4; k++) { // the distance over w, linear in the window, has the distance's sign
    double value = 0, dx = 0, dy = 0;
    for (int i = 0; i < 3; i++) {
      auto d = v[i].d[k] / w[i];
      value += e[i] * d, dx += gx[i] * d, dy += gy[i] * d;
    }
    test(value, dx, dy);
  }
  return near_edge ? -1 : in;
}

int
main(int argc, char **argv) {
  Compiler compiler;
  if (!front_end(argc, argv, compiler))
    return printf("no compiler\n"), 77;
  ComPtr<ID3D12Device> device;
  if (FAILED(make_device(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    return printf("no device\n"), 1;
  D3D12_ROOT_PARAMETER params[2] = {};
  params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  params[1].Constants = {0, 0, 1};
  auto rs = root_signature(device.Get(), {2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});

  std::mt19937 random(1);
  auto pick = [&](double low, double high) { return float(low + (high - low) * (random() / 4294967296.0)); };
  std::vector<Vertex> vertices;
  for (UINT c = 0; c < cells * cells; c++)
    for (int i = 0; i < 3; i++) {
      Vertex v;
      float w = c % 3 ? pick(0.5, 4) : 1;
      float x = (c % cells) * cell + pick(1, cell - 1), y = (c / cells) * cell + pick(1, cell - 1);
      float pos[] = {(x / side * 2 - 1) * w, (1 - y / side * 2) * w, 0.5f * w, w};
      std::copy(pos, pos + 4, v.pos);
      for (UINT k = 0; k < 4; k++) // a cell's number says which of its distances can cut it
        v.d[k] = (c >> k & 1) ? pick(-1, 1) : pick(0.1, 1);
      vertices.push_back(v);
    }
  UINT64 bytes = vertices.size() * sizeof(Vertex), size = side * side * 4;
  auto vb = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, bytes, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto zero = buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto runs = buffer(device.Get(), D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_STATE_COPY_DEST,
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto back = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST);
  auto times = buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
  void *data;
  if (FAILED(vb->Map(0, nullptr, &data)))
    return 1;
  memcpy(data, vertices.data(), bytes);
  if (FAILED(zero->Map(0, nullptr, &data)))
    return 1;
  memset(data, 0, size);

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, side, side, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                           D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
  ComPtr<ID3D12Resource> target;
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  ComPtr<ID3D12CommandQueue> queue;
  D3D12_COMMAND_QUEUE_DESC queue_desc{};
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12QueryHeap> queries;
  D3D12_QUERY_HEAP_DESC query_desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2};
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                             nullptr, IID_PPV_ARGS(&target))) ||
      FAILED(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtvs))) ||
      FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) ||
      FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
      FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
      FAILED(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&queries))) || FAILED(list->Close()))
    return printf("no objects\n"), 1;
  auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(target.Get(), nullptr, rtv);

  std::vector<std::string> defines = {"SIDE=" + std::to_string(side)};
  auto vs = compiler.compile(hlsl, "vs", "vs", defines), ps = compiler.compile(hlsl, "ps", "ps", defines),
       ps_color = compiler.compile(hlsl, "ps_color", "ps", defines), vs_map = compiler.compile(hlsl, "vs_map", "vs", defines),
       ps_map = compiler.compile(hlsl, "ps_map", "ps", defines);
  D3D12_INPUT_ELEMENT_DESC elements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
      {"D", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
  };
  auto pipeline = [&](const std::string &v, const std::string &p, bool colored, bool input) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = rs.Get();
    d.VS = bytecode(v);
    d.PS = bytecode(p);
    d.SampleMask = ~0u;
    d.SampleDesc = {1, 0};
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (input)
      d.InputLayout = {elements, 2};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (colored)
      d.NumRenderTargets = 1, d.RTVFormats[0] = desc.Format;
    ComPtr<ID3D12PipelineState> pso;
    device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    return pso;
  };
  auto begin = [&](ID3D12PipelineState *pso, UINT extent) {
    allocator->Reset();
    list->Reset(allocator.Get(), pso);
    list->CopyBufferRegion(runs.Get(), 0, zero.Get(), 0, size);
    transition(list.Get(), runs.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->SetGraphicsRootSignature(rs.Get());
    list->SetGraphicsRootUnorderedAccessView(0, runs->GetGPUVirtualAddress());
    D3D12_VIEWPORT viewport{0, 0, float(extent), float(extent), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(extent), LONG(extent)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  };
  auto finish = [&] {
    transition(list.Get(), runs.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(back.Get(), 0, runs.Get(), 0, size);
    transition(list.Get(), runs.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    return SUCCEEDED(list->Close()) && SUCCEEDED(forget(back.Get())) &&
           SUCCEEDED(execute(device.Get(), queue.Get(), list.Get()));
  };

  unsigned wrong = 0;
  for (bool colored : {false, true}) {
    auto pso = pipeline(vs, colored ? ps_color : ps, colored, true);
    if (!pso)
      return printf("no pipeline\n"), 1;
    begin(pso.Get(), side);
    if (colored)
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VERTEX_BUFFER_VIEW view{vb->GetGPUVirtualAddress(), UINT(bytes), sizeof(Vertex)};
    list->IASetVertexBuffers(0, 1, &view);
    list->DrawInstanced(vertices.size(), 1, 0, 0);
    const UINT *got;
    if (!finish() || FAILED(back->Map(0, nullptr, (void **)&got)))
      return printf("the list failed\n"), 1;
    unsigned ran = 0, cut = 0, left = 0, missed = 0, twice = 0, past = 0;
    for (UINT y = 0; y < side; y++)
      for (UINT x = 0; x < side; x++) {
        auto corner = &vertices[(y / cell * cells + x / cell) * 3];
        int want = expected(corner, x, y);
        auto n = got[y * side + x];
        if (want < 0) {
          left++;
          continue;
        }
        ran += want, cut += !want;
        missed += want && !n, twice += want && n > 1, past += !want && n;
      }
    back->Unmap(0, nullptr);
    printf("%s: %u pixels to run, %u not to, %u left to the snapping; %u missed, %u run more than once, %u run past a cut\n",
           colored ? "with a target" : "no target", ran, cut, left, missed, twice, past);
    wrong += missed + twice + past + (ran < side * 8);
  }

  auto map = pipeline(vs_map, ps_map, false, false);
  UINT64 hz;
  if (!map || FAILED(queue->GetTimestampFrequency(&hz)))
    return printf("no pipeline\n"), 1;
  double ms[2];
  for (int part = 0; part < 2; part++) {
    ms[part] = 1e9;
    for (int run = 0; run < 5; run++) {
      begin(map.Get(), map_side);
      float kept = part ? 0.125f : 1;
      list->SetGraphicsRoot32BitConstants(1, 1, &kept, 0);
      list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0);
      list->DrawInstanced(6, layers, 0, 0);
      list->EndQuery(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1);
      list->ResolveQueryData(queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, times.Get(), 0);
      const UINT64 *t;
      if (!finish() || FAILED(times->Map(0, nullptr, (void **)&t)))
        return printf("the list failed\n"), 1;
      ms[part] = std::min(ms[part], double(t[1] - t[0]) * 1e3 / hz);
      times->Unmap(0, nullptr);
    }
  }
  printf("the whole map %.2f ms, 1/64 of it %.2f ms\n", ms[0], ms[1]);
  if (ms[1] > ms[0] / 4)
    wrong++, printf("the pixels past the clip distances cost as those before them\n");
  if (wrong)
    printf("failed: %u wrong\n", wrong);
  else
    printf("passed\n");
  return wrong != 0;
}
