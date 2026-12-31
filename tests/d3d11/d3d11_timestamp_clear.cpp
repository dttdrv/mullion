// contract: a timestamp after a clear is sampled when the clear is done: no earlier than a timestamp before the clear,
// no later than one after the work that follows, and the span of the three fits in the CPU time around them.
// "The value should be sampled at the instant that the GPU is finished with all the preceding workload."
// (D3D11.3 specification 20.4.3)
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
// Metal can sample a render pass that only clears before its clear, and an M1 Pro stores no sample for one of 16x16 or
// more: the query then has what an earlier query left in the sample buffer.
#include "d3d11_test.hpp"

static const char kHlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0.5, 1);
}
float4 ps() : SV_Target { return float4(1, 0, 0, 1); }
)hlsl";

int
main() {
  auto vs_code = compile(kHlsl, "vs", "vs"), ps_code = compile(kHlsl, "ps", "ps");
  if (!vs_code || !ps_code)
    return 1;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr,
                          &context));
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps));
  context->VSSetShader(vs.Get(), nullptr, 0);
  context->PSSetShader(ps.Get(), nullptr, 0);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  LARGE_INTEGER ticks;
  QueryPerformanceFrequency(&ticks);

  static const struct {
    const char *name;
    UINT size;
    bool depth;
  } cases[] = {
      {"color 8x8", 8, false},         {"color 16x16", 16, false}, {"color 256x256", 256, false},
      {"color 2048x2048", 2048, false}, {"depth 16x16", 16, true},  {"depth 1024x1024", 1024, true},
  };
  for (const auto &test : cases) {
    step("%s", test.name);
    D3D11_TEXTURE2D_DESC desc{test.size, test.size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> color, depth;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11DepthStencilView> dsv;
    CHECK(device->CreateTexture2D(&desc, nullptr, &color));
    CHECK(device->CreateRenderTargetView(color.Get(), nullptr, &rtv));
    desc.Format = DXGI_FORMAT_D32_FLOAT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    CHECK(device->CreateTexture2D(&desc, nullptr, &depth));
    CHECK(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv));
    context->OMSetRenderTargets(1, rtv.GetAddressOf(), test.depth ? dsv.Get() : nullptr);
    D3D11_VIEWPORT viewport{0, 0, float(test.size), float(test.size), 0, 1};
    context->RSSetViewports(1, &viewport);

    for (int run = 0; run < 16; run++) {
      D3D11_QUERY_DESC stamp{D3D11_QUERY_TIMESTAMP}, disjoint_desc{D3D11_QUERY_TIMESTAMP_DISJOINT};
      ComPtr<ID3D11Query> disjoint, queries[3];
      CHECK(device->CreateQuery(&disjoint_desc, &disjoint));
      for (auto &query : queries)
        CHECK(device->CreateQuery(&stamp, &query));
      LARGE_INTEGER began, finished;
      QueryPerformanceCounter(&began);
      context->Begin(disjoint.Get());
      context->Draw(3, 0);
      context->End(queries[0].Get());
      const float clear[4] = {0, 1, 0, 1};
      if (test.depth)
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
      else
        context->ClearRenderTargetView(rtv.Get(), clear);
      context->End(queries[1].Get());
      context->Draw(3, 0);
      context->End(queries[2].Get());
      context->End(disjoint.Get());
      context->Flush();
      auto ready = [&](ID3D11Query *query, void *data, UINT size) {
        HRESULT hr;
        for (ULONGLONG until = GetTickCount64() + 30000;
             (hr = context->GetData(query, data, size, 0)) == S_FALSE && GetTickCount64() < until;)
          Sleep(0);
        return expect(hr == S_OK, "run %d: query status %#lx", run, hr);
      };
      UINT64 at[3]{};
      D3D11_QUERY_DATA_TIMESTAMP_DISJOINT range{};
      if (!ready(queries[0].Get(), &at[0], sizeof(at[0])) || !ready(queries[1].Get(), &at[1], sizeof(at[1])) ||
          !ready(queries[2].Get(), &at[2], sizeof(at[2])) || !ready(disjoint.Get(), &range, sizeof(range)))
        break;
      QueryPerformanceCounter(&finished);
      if (!expect(!range.Disjoint && range.Frequency, "run %d: disjoint %d, frequency %llu", run, range.Disjoint,
                  range.Frequency))
        break;
      expect(at[0] <= at[1] && at[1] <= at[2], "run %d: before the clear %llu, after it %llu, after the draw %llu", run,
             at[0], at[1], at[2]);
      double cpu = double(finished.QuadPart - began.QuadPart) / ticks.QuadPart;
      double gpu = double(at[2] - at[0]) / range.Frequency;
      expect(gpu <= cpu, "run %d: %.9g s of GPU time in %.9g s", run, gpu, cpu);
    }
  }
  return verdict();
}
