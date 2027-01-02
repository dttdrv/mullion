// contract: redundant consecutive color/depth-stencil clears fold into one clear pass; cross-view
// UNORM/sRGB clears on the same subresource fold into a following render pass only when the RGB clear
// values are [0, 1] endpoints (bit-identical in linear and sRGB), and never corrupt non-endpoint linear
// clears. this holds for XRGB too: the attachment stores BGR, regardless of the alpha read from the view.
// render followed by a color clear preserves the cleared result.
#include "d3d11_encoder_trace.hpp"
#include <array>
#include <cmath>
#include <cstdlib>

static constexpr UINT kWidth = 8, kHeight = 4;
static const char kHlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}
float4 ps() : SV_Target { return float4(1, 0, 0, 1); }
)hlsl";

static bool
require(HRESULT hr, const char *what) {
  return expect(SUCCEEDED(hr), "%s failed: %#lx", what, hr);
}

static int
child(const ComPtr<ID3DBlob> &vs_code, const ComPtr<ID3DBlob> &ps_code, D3D_DRIVER_TYPE driver) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  if (!require(D3D11CreateDevice(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context),
               "D3D11CreateDevice"))
    return verdict();
  if (driver == D3D_DRIVER_TYPE_WARP) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIAdapter1> adapter1;
    DXGI_ADAPTER_DESC1 desc{};
    if (!require(device.As(&dxgi), "IDXGIDevice") || !require(dxgi->GetAdapter(&adapter), "GetAdapter") ||
        !require(adapter.As(&adapter1), "IDXGIAdapter1") || !require(adapter1->GetDesc1(&desc), "GetDesc1") ||
        !expect((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0, "requested WARP, got hardware"))
      return verdict();
    printf("adapter %ls\n", desc.Description);
  }
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11PixelShader> ps;
  if (!require(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs),
               "CreateVertexShader") ||
      !require(device->CreatePixelShader(ps_code->GetBufferPointer(), ps_code->GetBufferSize(), nullptr, &ps),
               "CreatePixelShader"))
    return verdict();
  D3D11_RASTERIZER_DESC raster_desc{.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE};
  D3D11_RASTERIZER_DESC scissored_desc = raster_desc;
  scissored_desc.ScissorEnable = TRUE;
  ComPtr<ID3D11RasterizerState> raster, scissored;
  if (!require(device->CreateRasterizerState(&raster_desc, &raster), "CreateRasterizerState") ||
      !require(device->CreateRasterizerState(&scissored_desc, &scissored), "CreateRasterizerState(scissored)"))
    return verdict();
  context->RSSetState(raster.Get());
  context->VSSetShader(vs.Get(), nullptr, 0);
  context->PSSetShader(ps.Get(), nullptr, 0);
  context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  D3D11_VIEWPORT viewport{.TopLeftX = 0, .TopLeftY = 0, .Width = kWidth, .Height = kHeight, .MinDepth = 0, .MaxDepth = 1};
  context->RSSetViewports(1, &viewport);

  D3D11_TEXTURE2D_DESC staging_desc{
      .Width = kWidth,
      .Height = kHeight,
      .MipLevels = 1,
      .ArraySize = 1,
      .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
      .SampleDesc = {.Count = 1, .Quality = 0},
      .Usage = D3D11_USAGE_STAGING,
      .BindFlags = 0,
      .CPUAccessFlags = D3D11_CPU_ACCESS_READ,
      .MiscFlags = 0,
  };
  ComPtr<ID3D11Texture2D> staging;
  if (!require(device->CreateTexture2D(&staging_desc, nullptr, &staging), "CreateTexture2D(staging)"))
    return verdict();

  D3D11_TEXTURE2D_DESC typeless_desc = staging_desc;
  typeless_desc.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
  typeless_desc.Usage = D3D11_USAGE_DEFAULT;
  typeless_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  typeless_desc.CPUAccessFlags = 0;
  ComPtr<ID3D11Texture2D> target;
  if (!require(device->CreateTexture2D(&typeless_desc, nullptr, &target), "CreateTexture2D(target)"))
    return verdict();

  D3D11_RENDER_TARGET_VIEW_DESC unorm_desc{.Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D};
  D3D11_RENDER_TARGET_VIEW_DESC srgb_desc{.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D};
  ComPtr<ID3D11RenderTargetView> unorm_rtv, srgb_rtv;
  if (!require(device->CreateRenderTargetView(target.Get(), &unorm_desc, &unorm_rtv), "CreateRTV(UNORM)") ||
      !require(device->CreateRenderTargetView(target.Get(), &srgb_desc, &srgb_rtv), "CreateRTV(sRGB)"))
    return verdict();

  D3D11_TEXTURE2D_DESC depth_desc = typeless_desc;
  depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  ComPtr<ID3D11Texture2D> depth;
  ComPtr<ID3D11DepthStencilView> dsv;
  if (!require(device->CreateTexture2D(&depth_desc, nullptr, &depth), "CreateTexture2D(depth)") ||
      !require(device->CreateDepthStencilView(depth.Get(), nullptr, &dsv), "CreateDSV"))
    return verdict();

  const auto check_all = [&](const std::array<BYTE, 4> &color) {
    context->CopyResource(staging.Get(), target.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!expect(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "readback failed"))
      return;
    for (UINT y = 0; y < kHeight; y++)
      for (UINT x = 0; x < kWidth; x++)
        expect(!memcmp(static_cast<const BYTE *>(mapped.pData) + y * mapped.RowPitch + x * color.size(), color.data(),
                       color.size()),
               "wrong pixel %u/%u", x, y);
    context->Unmap(staging.Get(), 0);
  };

  constexpr std::array<BYTE, 4> kRed{255, 0, 0, 255};
  constexpr std::array<BYTE, 4> kGreen{0, 255, 0, 255};
  constexpr std::array<float, 4> kRedClear{1.0f, 0.0f, 0.0f, 1.0f};
  constexpr std::array<float, 4> kGreenClear{0.0f, 1.0f, 0.0f, 1.0f};
  constexpr std::array<float, 4> kMidClear{0.5f, 0.25f, 0.75f, 1.0f};

  auto *unorm_ptr = unorm_rtv.Get();
  auto *srgb_ptr = srgb_rtv.Get();

  const auto draw_then_clear = [&](bool flush) {
    step("render followed by color clear, flush=%d", flush);
    context->OMSetRenderTargets(1, &unorm_ptr, nullptr);
    context->Draw(3, 0);
    if (flush)
      context->Flush();
    context->ClearRenderTargetView(unorm_ptr, kGreenClear.data());
    check_all(kGreen);
  };

  // after a readback waits for the GPU, the next render pass can be submitted as soon as it ends
  draw_then_clear(false);
  context->OMSetRenderTargets(0, nullptr, nullptr);

  step("redundant consecutive color clears fold into one clear");
  context->ClearRenderTargetView(unorm_ptr, kRedClear.data());
  context->ClearRenderTargetView(unorm_ptr, kGreenClear.data());
  check_all(kGreen);

  step("redundant consecutive depth/stencil clears fold into one clear");
  context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 0.5f, 0);
  context->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
  context->Flush();

  step("endpoint UNORM clear folds into sRGB render pass");
  context->ClearRenderTargetView(unorm_ptr, kGreenClear.data());
  context->OMSetRenderTargets(1, &srgb_ptr, nullptr);
  context->Draw(3, 0);
  check_all(kRed);

  step("non-endpoint UNORM clear does not fold into sRGB render pass");
  context->ClearRenderTargetView(unorm_ptr, kMidClear.data());
  context->RSSetState(scissored.Get());
  D3D11_RECT clip{.left = 0, .top = 0, .right = 1, .bottom = 1};
  context->RSSetScissorRects(1, &clip);
  context->OMSetRenderTargets(1, &srgb_ptr, nullptr);
  context->Draw(3, 0);
  context->CopyResource(staging.Get(), target.Get());
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (expect(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "mid readback failed")) {
    const auto *px = static_cast<const BYTE *>(mapped.pData) + 4;
    expect(std::abs(int(px[0]) - 128) <= 1 && std::abs(int(px[1]) - 64) <= 1 && std::abs(int(px[2]) - 191) <= 1 &&
               px[3] == 255,
           "sRGB fold corrupted linear clear: got (%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);
    context->Unmap(staging.Get(), 0);
  }

  context->RSSetState(raster.Get());
  draw_then_clear(true);

  step("XRGB clear and scissored draw through linear and sRGB views");
  typeless_desc.Format = DXGI_FORMAT_B8G8R8X8_TYPELESS;
  staging_desc.Format = unorm_desc.Format = DXGI_FORMAT_B8G8R8X8_UNORM;
  srgb_desc.Format = DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
  ComPtr<ID3D11Texture2D> xrgb, copy;
  ComPtr<ID3D11RenderTargetView> linear, srgb;
  if (!require(device->CreateTexture2D(&typeless_desc, nullptr, &xrgb), "create XRGB texture") ||
      !require(device->CreateTexture2D(&staging_desc, nullptr, &copy), "create XRGB readback") ||
      !require(device->CreateRenderTargetView(xrgb.Get(), &unorm_desc, &linear), "create XRGB view") ||
      !require(device->CreateRenderTargetView(xrgb.Get(), &srgb_desc, &srgb), "create sRGB view"))
    return verdict();
  context->RSSetState(scissored.Get());
  const auto draw = [&](const std::array<float, 4> &clear, ID3D11RenderTargetView *view) {
    context->ClearRenderTargetView(linear.Get(), clear.data());
    context->OMSetRenderTargets(1, &view, nullptr);
    context->Draw(3, 0);
    context->CopyResource(copy.Get(), xrgb.Get());
    if (!require(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped), "map XRGB readback"))
      return;
    for (UINT y = 0; y < kHeight; y++)
      for (UINT x = 0; x < kWidth; x++) {
        const auto *px = static_cast<const BYTE *>(mapped.pData) + y * mapped.RowPitch + x * 4;
        const auto &rgb = x || y ? clear : kRedClear;
        // D3D11.3 3.2.3.6 allows 0.6 ULP on UNORM conversion. X is unused.
        for (UINT c = 0; c < 3; c++)
          expect(std::abs(px[2 - c] - 255 * rgb[c]) <= 0.6f, "XRGB pixel %u,%u channel %u: got %u, want %g",
                 x, y, c, px[2 - c], 255 * rgb[c]);
      }
    context->Unmap(copy.Get(), 0);
  };
  draw(kMidClear, linear.Get());
  draw(kGreenClear, srgb.Get());
  draw(kMidClear, srgb.Get());
  return verdict();
}

int
main(int argc, char **argv) {
  auto vs = compile(kHlsl, "vs", "vs");
  auto ps = compile(kHlsl, "ps", "ps");
  if (!expect(vs && ps, "HLSL did not compile"))
    return verdict();
  if (argc == 2 && std::string_view(argv[1]) == "--warp")
    return child(vs, ps, D3D_DRIVER_TYPE_WARP);
  if (argc == 2 && std::string_view(argv[1]) == "child")
    return child(vs, ps, D3D_DRIVER_TYPE_HARDWARE);
  if (argc != 1)
    return 1;

  constexpr ExpectedEncoder expected[] = {
      {"render", 0, 1}, {"clear", 1, 0}, {"clear", 0, 0}, {"clear", 0, 0}, {"render", 0, 1},
      {"clear", 0, 0}, {"render", 1, 1}, {"render", 0, 1}, {"clear", 0, 0},
      {"render", 0, 1}, {"render", 0, 1}, {"clear", 0, 0}, {"render", 1, 1},
  };
  check_encoder_trace(kWidth, kHeight, expected);
  return verdict();
}
