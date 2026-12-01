// contract: ClearState "sets all input/output resource slots ... to NULL" (ID3D11DeviceContext::ClearState, Microsoft
// Learn), the stream output targets among them: after it, a draw through a geometry shader that streams out, with no
// target bound again, writes nowhere. a vertex shader's positions stream out into a marked buffer through one draw;
// after ClearState the same shaders draw again with no stream output target, into a render target (a draw with no
// target of any kind is not encoded), and the buffer must hold what the first draw wrote and its marks after it.
// https://learn.microsoft.com/en-us/windows/win32/api/d3d11/nf-d3d11-id3d11devicecontext-clearstate
#include "d3d11_test.hpp"
#include <vector>

static const char hlsl[] = R"hlsl(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id + 1, id + 2, id + 3, id + 4); }
)hlsl";

int
main() {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &device, nullptr, &context));
  auto vs_code = compile(hlsl, "vs", "vs");
  if (!vs_code) {
    printf("failed: HLSL did not compile\n");
    return 1;
  }
  ComPtr<ID3D11VertexShader> vs;
  ComPtr<ID3D11GeometryShader> stream;
  const D3D11_SO_DECLARATION_ENTRY entry{0, "SV_Position", 0, 0, 4, 0};
  const UINT stride = 4 * sizeof(float);
  CHECK(device->CreateVertexShader(vs_code->GetBufferPointer(), vs_code->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreateGeometryShaderWithStreamOutput(
      vs_code->GetBufferPointer(), vs_code->GetBufferSize(), &entry, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &stream
  ));
  const UINT so_bytes = 16 * stride;
  std::vector<uint8_t> marked(so_bytes, 0xa5);
  D3D11_BUFFER_DESC so_desc{so_bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT};
  D3D11_SUBRESOURCE_DATA so_data{marked.data()};
  ComPtr<ID3D11Buffer> so, so_staging;
  CHECK(device->CreateBuffer(&so_desc, &so_data, &so));
  so_desc.Usage = D3D11_USAGE_STAGING;
  so_desc.BindFlags = 0;
  so_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  CHECK(device->CreateBuffer(&so_desc, nullptr, &so_staging));
  auto contents = [&] {
    std::vector<uint8_t> bytes(so_bytes);
    context->CopyResource(so_staging.Get(), so.Get());
    D3D11_MAPPED_SUBRESOURCE map;
    if (expect(context->Map(so_staging.Get(), 0, D3D11_MAP_READ, 0, &map) == S_OK, "the buffer's copy does not map")) {
      memcpy(bytes.data(), map.pData, so_bytes);
      context->Unmap(so_staging.Get(), 0);
    }
    return bytes;
  };
  // the render target the draw after ClearState has
  D3D11_TEXTURE2D_DESC target_desc{4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
  ComPtr<ID3D11Texture2D> target;
  ComPtr<ID3D11RenderTargetView> view;
  CHECK(device->CreateTexture2D(&target_desc, nullptr, &target));
  CHECK(device->CreateRenderTargetView(target.Get(), nullptr, &view));
  const D3D11_VIEWPORT viewport{0, 0, 4, 4, 0, 1};
  auto bind_shaders = [&] {
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->GSSetShader(stream.Get(), nullptr, 0);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  };

  step("one triangle streams out into the buffer");
  bind_shaders();
  UINT offset = 0;
  context->SOSetTargets(1, so.GetAddressOf(), &offset);
  context->Draw(3, 0);
  auto first = contents();
  std::vector<uint8_t> want = marked;
  for (UINT v = 0; v < 3; v++) {
    const float position[4] = {float(v + 1), float(v + 2), float(v + 3), float(v + 4)};
    memcpy(want.data() + v * stride, position, stride);
  }
  expect(first == want, "the first draw did not stream out its three vertices");

  step("after ClearState the same shaders, with no target bound again, stream out nowhere");
  context->ClearState();
  bind_shaders();
  context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
  context->RSSetViewports(1, &viewport);
  context->Draw(3, 0);
  expect(contents() == want, "a draw after ClearState wrote into the stream output target ClearState unbound");
  return verdict();
}
