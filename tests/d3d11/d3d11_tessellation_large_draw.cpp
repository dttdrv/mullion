// contract: the same large draws as D12, with the count and starting instance supplied by a GPU copy.
// each invocation has its own process because the two live mesh allocations together can exhaust an M1.
#include "d3d11_test.hpp"
#include "../patch_draw.hpp"
#include <array>
#include <cstddef>

enum class Route { Direct, Indirect, DeferredIndirect, DeferredIndexedIndirect };

template <size_t N>
static int
run(const char (&shader)[N], patches::Draw input, Route route) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate, deferred;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &immediate
  ));
  if (route == Route::DeferredIndirect || route == Route::DeferredIndexedIndirect)
    CHECK(device->CreateDeferredContext(0, &deferred));
  auto context = deferred ? deferred.Get() : immediate.Get();

  auto v = compile(shader, "vs", "vs"), h = compile(shader, "hs", "hs"), d = compile(shader, "ds", "ds"),
       p = compile(shader, "ps", "ps");
  if (!v || !h || !d || !p) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11HullShader> hs;
  ComPtr<ID3D11DomainShader> ds;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreateHullShader(h->GetBufferPointer(), h->GetBufferSize(), nullptr, &hs));
  CHECK(device->CreateDomainShader(d->GetBufferPointer(), d->GetBufferSize(), nullptr, &ds));
  CHECK(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps));
  context->VSSetShader(vs.Get(), nullptr, 0);
  context->HSSetShader(hs.Get(), nullptr, 0);
  context->DSSetShader(ds.Get(), nullptr, 0);
  context->PSSetShader(ps.Get(), nullptr, 0);
  context->IASetPrimitiveTopology(
      D3D11_PRIMITIVE_TOPOLOGY(D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + input.points - 1)
  );

  constexpr UINT side = patches::side;
  D3D11_TEXTURE2D_DESC desc{
      side, side, 1, 1, DXGI_FORMAT_R32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET
  };
  ComPtr<ID3D11Texture2D> target, readback;
  CHECK(device->CreateTexture2D(&desc, nullptr, &target));
  desc.Usage = D3D11_USAGE_STAGING;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.BindFlags = 0;
  std::array<float, side * side> sentinel;
  sentinel.fill(-1.f);
  D3D11_SUBRESOURCE_DATA initial{sentinel.data(), side * sizeof(float)};
  CHECK(device->CreateTexture2D(&desc, &initial, &readback));
  ComPtr<ID3D11RenderTargetView> view;
  CHECK(device->CreateRenderTargetView(target.Get(), nullptr, &view));
  const float clear[4]{};
  context->ClearRenderTargetView(view.Get(), clear);
  context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
  D3D11_VIEWPORT viewport{0, 0, float(side), float(side), 0, 1};
  context->RSSetViewports(1, &viewport);
  D3D11_RASTERIZER_DESC raster{D3D11_FILL_SOLID, D3D11_CULL_NONE};
  raster.DepthClipEnable = TRUE;
  ComPtr<ID3D11RasterizerState> state;
  CHECK(device->CreateRasterizerState(&raster, &state));
  context->RSSetState(state.Get());
  D3D11_BLEND_DESC blend{};
  auto &add = blend.RenderTarget[0];
  add.BlendEnable = TRUE;
  add.SrcBlend = add.DestBlend = add.SrcBlendAlpha = add.DestBlendAlpha = D3D11_BLEND_ONE;
  add.BlendOp = add.BlendOpAlpha = D3D11_BLEND_OP_ADD;
  add.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  ComPtr<ID3D11BlendState> blending;
  CHECK(device->CreateBlendState(&blend, &blending));
  context->OMSetBlendState(blending.Get(), nullptr, UINT_MAX);

  ComPtr<ID3D11Buffer> source, arguments, indices;
  if (route == Route::Direct) {
    context->DrawInstanced(input.vertices(), input.instances, 0, input.first);
  } else {
    struct Commands {
      UINT pad;
      D3D11_DRAW_INSTANCED_INDIRECT_ARGS plain;
      D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS indexed;
    } words{
        0, {input.vertices(), input.instances, 0, input.first}, {input.vertices(), input.instances, 0, 0, input.first}
    };
    D3D11_BUFFER_DESC buffer_desc{sizeof(words), D3D11_USAGE_DEFAULT};
    D3D11_SUBRESOURCE_DATA data{&words};
    CHECK(device->CreateBuffer(&buffer_desc, &data, &source));
    buffer_desc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
    CHECK(device->CreateBuffer(&buffer_desc, nullptr, &arguments));
    context->CopyResource(arguments.Get(), source.Get());
    if (route == Route::DeferredIndexedIndirect) {
      std::vector<UINT> elements(input.vertices());
      for (UINT i = 0; i < elements.size(); i++)
        elements[i] = i;
      D3D11_BUFFER_DESC index_desc{
          input.vertices() * UINT(sizeof(UINT)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER
      };
      D3D11_SUBRESOURCE_DATA data_indices{elements.data()};
      CHECK(device->CreateBuffer(&index_desc, &data_indices, &indices));
      context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R32_UINT, 0);
      context->DrawIndexedInstancedIndirect(arguments.Get(), offsetof(Commands, indexed));
    } else {
      context->DrawInstancedIndirect(arguments.Get(), offsetof(Commands, plain));
    }
  }
  context->OMSetRenderTargets(0, nullptr, nullptr);
  context->CopyResource(readback.Get(), target.Get());
  if (deferred) {
    ComPtr<ID3D11CommandList> list;
    CHECK(deferred->FinishCommandList(FALSE, &list));
    immediate->ExecuteCommandList(list.Get(), FALSE);
  }
  D3D11_MAPPED_SUBRESOURCE mapped;
  CHECK(immediate->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped));
  patches::check(mapped.pData, mapped.RowPitch, input.expected);
  immediate->Unmap(readback.Get(), 0);
  return verdict();
}

int
main(int argc, char **argv) {
  const std::string mode = argc == 2 ? argv[1] : "";
  step("large tessellated draw %s", mode.c_str());
  if (mode == "direct")
    return run(patches::payload_shader, patches::payload, Route::Direct);
  if (mode == "indirect")
    return run(patches::payload_shader, patches::payload, Route::Indirect);
  if (mode == "indexed-indirect")
    return run(patches::payload_shader, patches::payload, Route::DeferredIndexedIndirect);
  if (mode == "mesh-indirect")
    return run(patches::output_shader, patches::output, Route::Indirect);
  if (mode == "wide")
    return run(patches::output_shader, patches::wide, Route::Direct);
  if (mode == "wide-indirect")
    return run(patches::output_shader, patches::wide, Route::DeferredIndirect);
  printf("failed: invalid draw mode %s\n", mode.c_str());
  return 1;
}
