// contract: D3D11.3 15.10: "Where r is the minimum representable value > 0 in the depth buffer format,
// converted to float32." for float depth, r is the mantissa width, excluding the hidden bit.
// "Depth Bias is not applied to any point or line primitives, except for lines drawn in wireframe mode"
// (quotation ends before the Fill Modes cross-reference). ../raster_bias.hpp computes the bias and encoded
// depth independently; all depth formats are checked through immediate and deferred draws, through a geometry
// shader that passes each primitive on, and with a pixel shader that writes the depth.
#include "d3d11_test.hpp"
#include "../raster_bias.hpp"
#include <cstddef>
#include <map>

int main() {
  if (!raster::reference_contract() || !raster_bias::reference_contract())
    return 1;
  step("compile vertex shader and the shaded cases' pixel shader before device creation");
  auto code = compile(raster::hlsl, "vs", "vs", {"DISTANCES=0"});
  auto shaded_code = compile(raster::hlsl, "ps", "ps", {"DISTANCES=0"});
  if (!code || !shaded_code)
    return 1;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> immediate, deferred;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device,
                          nullptr, &immediate));
  CHECK(device->CreateDeferredContext(0, &deferred));
  ComPtr<ID3D11VertexShader> vs;
  CHECK(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs));
  // the third path draws each case through a geometry shader that passes its primitive on: the bias follows what
  // the geometry shader puts out. the fourth has a pixel shader write the depth, which no bias moves
  auto ps_code = compile(raster::hlsl, "ps_written", "ps",
                         {"DISTANCES=0", "WRITTEN_DEPTH=" + std::to_string(raster_bias::written)});
  if (!ps_code)
    return 1;
  ComPtr<ID3D11PixelShader> ps;
  CHECK(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps));
  std::map<raster::Shape, ComPtr<ID3D11GeometryShader>> gs;
  for (auto [shape, entry] : {std::pair{raster::Point, "gs_point"}, {raster::Line, "gs_line"}, {raster::Triangle, "gs_triangle"}}) {
    auto gs_code = compile(raster::hlsl, entry, "gs", {"DISTANCES=0"});
    if (!gs_code)
      return 1;
    CHECK(device->CreateGeometryShader(gs_code->GetBufferPointer(), gs_code->GetBufferSize(), nullptr, &gs[shape]));
  }
  ComPtr<ID3D11PixelShader> shaded_ps;
  CHECK(device->CreatePixelShader(shaded_code->GetBufferPointer(), shaded_code->GetBufferSize(), nullptr, &shaded_ps));
  D3D11_INPUT_ELEMENT_DESC input{
      "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, offsetof(raster::Vertex, position), D3D11_INPUT_PER_VERTEX_DATA,
      0};
  ComPtr<ID3D11InputLayout> layout;
  CHECK(device->CreateInputLayout(&input, 1, code->GetBufferPointer(), code->GetBufferSize(), &layout));
  D3D11_BUFFER_DESC bd{sizeof(raster::Vertex) * raster::Triangle, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
  ComPtr<ID3D11Buffer> vb;
  CHECK(device->CreateBuffer(&bd, nullptr, &vb));
  D3D11_DEPTH_STENCIL_DESC dd{};
  dd.DepthEnable = TRUE;
  dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
  ComPtr<ID3D11DepthStencilState> ds;
  CHECK(device->CreateDepthStencilState(&dd, &ds));
  const auto all = raster_bias::cases();
  struct Target {
    raster_bias::Format format;
    ComPtr<ID3D11Texture2D> depth, staging;
    ComPtr<ID3D11DepthStencilView> dsv;
  };
  std::vector<Target> targets;
  for (auto &format : raster_bias::formats()) {
    UINT support = 0;
    CHECK(device->CheckFormatSupport(format.value, &support));
    if (!(support & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL)) {
      printf("unsupported: %s\n", format.name.c_str());
      continue;
    }
    auto &t = targets.emplace_back(Target{format});
    D3D11_TEXTURE2D_DESC td{raster::width,       raster::height,          1, 1, format.value, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL};
    CHECK(device->CreateTexture2D(&td, nullptr, &t.depth));
    CHECK(device->CreateDepthStencilView(t.depth.Get(), nullptr, &t.dsv));
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    CHECK(device->CreateTexture2D(&td, nullptr, &t.staging));
  }
  // each state is drawn into every format in turn, set once: the bias's unit follows the depth target bound
  for (unsigned path = 0; path < 4; path++)
    for (size_t n = 0; n < all.size(); n++) {
      auto context = path == 1 ? deferred.Get() : immediate.Get();
      const auto &c = all[n];
      auto geometry = raster_bias::geometry(c);
      D3D11_RASTERIZER_DESC rd{c.wire ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID, D3D11_CULL_NONE};
      rd.DepthClipEnable = c.depth_clip;
      rd.DepthBias = c.bias;
      rd.DepthBiasClamp = c.clamp;
      rd.SlopeScaledDepthBias = c.scale;
      ComPtr<ID3D11RasterizerState> state;
      CHECK(device->CreateRasterizerState(&rd, &state));
      D3D11_RASTERIZER_DESC got;
      state->GetDesc(&got);
      expect(got.DepthBias == rd.DepthBias &&
                 (got.SlopeScaledDepthBias == rd.SlopeScaledDepthBias ||
                  (std::isnan(got.SlopeScaledDepthBias) && std::isnan(rd.SlopeScaledDepthBias))) &&
                 (got.DepthBiasClamp == rd.DepthBiasClamp ||
                  (std::isnan(got.DepthBiasClamp) && std::isnan(rd.DepthBiasClamp))),
             "depth-bias state description changed");
      std::array<raster::Vertex, raster::Triangle> vertices{};
      std::copy(geometry.vertices.begin(), geometry.vertices.end(), vertices.begin());
      context->UpdateSubresource(vb.Get(), 0, nullptr, vertices.data(), 0, 0);
      for (auto &[format, depth, staging, dsv] : targets) {
        const char *paths[] = {"immediate", "deferred", "geometry", "written"};
        step("%s %s bias case %zu", paths[path], format.name.c_str(), n);
        context->RSSetState(c.default_state ? nullptr : state.Get());
        context->OMSetDepthStencilState(ds.Get(), 0);
        D3D11_VIEWPORT vp{0, 0, raster::width, raster::height, c.low, c.high};
        context->RSSetViewports(1, &vp);
        const UINT stride = sizeof(raster::Vertex), offset = 0;
        context->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
        context->IASetInputLayout(layout.Get());
        context->IASetPrimitiveTopology(c.shape == raster::Point  ? D3D11_PRIMITIVE_TOPOLOGY_POINTLIST
                                        : c.shape == raster::Line ? D3D11_PRIMITIVE_TOPOLOGY_LINELIST
                                                                  : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vs.Get(), nullptr, 0);
        context->GSSetShader(path == 2 ? gs[c.shape].Get() : nullptr, nullptr, 0);
        context->PSSetShader(path == 3 ? ps.Get() : c.shaded ? shaded_ps.Get() : nullptr, nullptr, 0);
        context->OMSetRenderTargets(0, nullptr, dsv.Get());
        context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
        context->Draw(geometry.vertices.size(), 0);
        context->CopyResource(staging.Get(), depth.Get());
        if (context == deferred.Get()) {
          ComPtr<ID3D11CommandList> commands;
          CHECK(deferred->FinishCommandList(FALSE, &commands));
          immediate->ExecuteCommandList(commands.Get(), FALSE);
        }
        D3D11_MAPPED_SUBRESOURCE mapped;
        CHECK(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
        (path == 3 ? raster_bias::compare_written : raster_bias::compare)(format, c,
                                                                          static_cast<const char *>(mapped.pData),
                                                                          mapped.RowPitch, 0);
        immediate->Unmap(staging.Get(), 0);
      }
    }
  return verdict();
}
