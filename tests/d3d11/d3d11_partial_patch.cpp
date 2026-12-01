// contract: a patch-list draw draws whole patches only: the vertices past the last whole patch are no patch and draw
// nothing, as a list of any other primitive draws whole primitives only, and a draw with fewer vertices than one patch
// draws nothing at all (D3D11.3 8.11 defines the 1 to 32 control-point patch topologies; 11.8.1.2: "only complete
// patches get written out"). with hull and domain shaders bound and a 3-control-point patch list, Draw(2) and
// DrawInstanced(2, 3) must leave the target its clear colour, and Draw(5) draws its one whole patch, a white triangle
// that covers the target, and not the incomplete one after it, whose vertices are red and cover it too.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
#include "d3d11_test.hpp"

static const char hlsl[] = R"hlsl(
struct V { float4 position : SV_Position; float4 color : COLOR; };
V vs(uint id : SV_VertexID) {
  V o;
  uint corner = id % 3;
  o.position = float4(float2((corner << 1) & 2, corner & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
  o.color = id < 3 ? float4(1, 1, 1, 1) : float4(1, 0, 0, 1);
  return o;
}
float4 ps(V v) : SV_Target { return v.color; }
struct Patch { float edges[3] : SV_TessFactor; float inside : SV_InsideTessFactor; };
Patch constants() {
  Patch p;
  p.edges[0] = p.edges[1] = p.edges[2] = p.inside = 1;
  return p;
}
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("constants")]
V hs(InputPatch<V, 3> patch, uint id : SV_OutputControlPointID) { return patch[id]; }
[domain("tri")] V ds(Patch p, float3 at : SV_DomainLocation, const OutputPatch<V, 3> patch) {
  V o;
  o.position = patch[0].position * at.x + patch[1].position * at.y + patch[2].position * at.z;
  o.color = patch[0].color;
  return o;
}
)hlsl";

int
main() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context));
  auto vs_code = compile(hlsl, "vs", "vs"), ps_code = compile(hlsl, "ps", "ps");
  auto hs_code = compile(hlsl, "hs", "hs"), ds_code = compile(hlsl, "ds", "ds");
  if (!vs_code || !ps_code || !hs_code || !ds_code) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  ComPtr<ID3D11HullShader> hs;
  ComPtr<ID3D11DomainShader> ds;
  CHECK(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps));
  CHECK(device->CreateHullShader(hs_code->GetBufferPointer(), hs_code->GetBufferSize(), nullptr, &hs));
  CHECK(device->CreateDomainShader(ds_code->GetBufferPointer(), ds_code->GetBufferSize(), nullptr, &ds));

  const UINT size = 8;
  D3D11_TEXTURE2D_DESC target_desc{size, size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
  ComPtr<ID3D11Texture2D> target, staging;
  ComPtr<ID3D11RenderTargetView> view;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &target));
  CHECK(device->CreateRenderTargetView(target.Get(), nullptr, &view));
  target_desc.Usage = D3D11_USAGE_STAGING;
  target_desc.BindFlags = 0;
  target_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &staging));

  const float seed[4] = {0.25f, 0.5f, 0.75f, 1};
  const D3D11_VIEWPORT viewport{0, 0, float(size), float(size), 0, 1};
  // the domain shader's winding is not what this test is about
  D3D11_RASTERIZER_DESC raster{D3D11_FILL_SOLID, D3D11_CULL_NONE};
  raster.DepthClipEnable = TRUE;
  ComPtr<ID3D11RasterizerState> no_culling;
  CHECK(device->CreateRasterizerState(&raster, &no_culling));
  context->RSSetState(no_culling.Get());
  context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
  context->RSSetViewports(1, &viewport);
  context->VSSetShader(vs.Get(), nullptr, 0);
  context->PSSetShader(ps.Get(), nullptr, 0);
  context->HSSetShader(hs.Get(), nullptr, 0);
  context->DSSetShader(ds.Get(), nullptr, 0);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  context->ClearRenderTargetView(view.Get(), seed);

  // how many of the target's pixels are `want`
  auto pixels = [&](uint32_t want) {
    context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    UINT count = 0;
    if (!expect(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map) == S_OK, "the target's copy does not map"))
      return count;
    for (UINT y = 0; y < size; y++)
      for (UINT x = 0; x < size; x++)
        count += static_cast<const uint32_t *>(static_cast<const void *>(static_cast<const uint8_t *>(map.pData) + y * map.RowPitch))[x] == want;
    context->Unmap(staging.Get(), 0);
    return count;
  };
  const uint32_t seeded = 0xffbf8040, white = 0xffffffff;

  step("Draw(2) and DrawInstanced(2, 3) of 3-control-point patches: no whole patch");
  context->Draw(2, 0);
  context->DrawInstanced(2, 3, 0, 0);
  expect(pixels(seeded) == size * size, "a draw of fewer vertices than a patch wrote to the target");

  step("Draw(5): one whole patch, white, and the two red vertices after it none");
  context->Draw(5, 0);
  expect(pixels(white) == size * size, "the draw's whole patch did not cover the target, or its incomplete one did");
  return verdict();
}
