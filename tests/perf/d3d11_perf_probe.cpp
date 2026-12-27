// D3D11 performance probe: one small scene per CPU cost of a Direct3D 11 frame as games make them, offscreen at 1080p.
// argv: scene [frames] [warmup]; "list" prints the scenes. Drawing scenes check pixels after timing.
//
// Each frame records the scene on the immediate context, flushes and keeps three frames in flight (an event query of
// each). api measures CPU recording, frame includes waiting for the frame three back, gpu uses timestamps.
// completed is wall time for the measured block, after draining warmup and through its own final event.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

#define CHECK(x)                                                                                                       \
  do {                                                                                                                 \
    if (FAILED(x)) {                                                                                                   \
      printf("failed: %s (line %d)\n", #x, __LINE__);                                                                  \
      exit(1);                                                                                                         \
    }                                                                                                                  \
  } while (0)

static const char hlsl[] = R"hlsl(
cbuffer Draw : register(b0) { float4 offset; float4 color; };
cbuffer Frame : register(b1) { float4 tint; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct V { float4 position : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
  V v;
  float2 corner = float2(id >> 1, id & 1);
  v.uv = corner;
  v.position = float4(offset.xy + corner * offset.zw, 0.5, 1);
  return v;
}
struct In { float2 position : POSITION; float2 uv : TEXCOORD0; };
V vs_input(In i) {
  V v;
  v.uv = i.uv;
  v.position = float4(i.position * offset.zw + offset.xy, 0.5, 1);
  return v;
}
V vs_instanced(uint id : SV_VertexID, uint instance : SV_InstanceID) {
  V v;
  float2 corner = float2(id >> 1, id & 1);
  v.uv = corner;
  float2 at = float2(instance % 64, instance / 64) / 32.0 - 1;
  v.position = float4(at + offset.xy * 0.01 + corner * offset.zw, 0.5, 1);
  return v;
}
float4 ps(V v) : SV_Target { return color * tint + float4(v.uv, 0, 0) * VARIANT; }
float4 ps_tex(V v) : SV_Target { return tex.Sample(smp, v.uv) * color; }
)hlsl";

constexpr UINT atlas_side = 1024;

struct Probe {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11Texture2D> target, depth;
  ComPtr<ID3D11RenderTargetView> rtv;
  ComPtr<ID3D11DepthStencilView> dsv;
  ComPtr<ID3D11VertexShader> vs, vs_input, vs_instanced;
  ComPtr<ID3D11PixelShader> ps[8], ps_tex;
  ComPtr<ID3D11VertexShader> vs_variants[8];
  ComPtr<ID3D11InputLayout> layout;
  ComPtr<ID3D11Buffer> dynamic_cb, default_cb, frame_cb, cbs[64], vbs[8], ibs[8], ring_vb;
  ComPtr<ID3D11ShaderResourceView> srvs[16];
  ComPtr<ID3D11Texture2D> textures[16], atlas, staging;
  ComPtr<ID3D11SamplerState> sampler;
  ComPtr<ID3D11BlendState> blends[4];
  ComPtr<ID3D11DepthStencilState> depths[4];
  ComPtr<ID3D11RasterizerState> rasters[4];
  ComPtr<ID3D11Texture2D> targets[4];
  ComPtr<ID3D11RenderTargetView> rtvs[4];
  ComPtr<ID3D11Query> occlusion[500];
  ComPtr<ID3D11Query> timestamps[3][200], timestamp_disjoint[3];
  ComPtr<ID3D11DeviceContext> deferred[8];
  // the present scenes' window and swap chain
  HWND window = nullptr;
  ComPtr<IDXGISwapChain1> swapchain;
  ComPtr<ID3D11RenderTargetView> back_rtv;
  ComPtr<ID3D11Texture2D> small[256], staging_small[64];
  ComPtr<ID3D11ShaderResourceView> small_srvs[256];
  UINT ring_at = 0;
} p;

static ComPtr<ID3D11DepthStencilView> msaa_dsv;

// msaa_resolve's frame: the 4x target drawn and resolved, then discarded with its depth where `discard`
static void
msaa_frame(ID3D11DeviceContext *c, bool discard) {
  float clear[4] = {0, 0, 0, 0};
  c->OMSetRenderTargets(1, p.rtvs[0].GetAddressOf(), msaa_dsv.Get());
  c->ClearRenderTargetView(p.rtvs[0].Get(), clear);
  c->ClearDepthStencilView(msaa_dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
  for (UINT i = 0; i < 50; i++) {
    c->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
    c->Draw(4, 0);
  }
  c->ResolveSubresource(p.targets[1].Get(), 0, p.targets[0].Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
  if (discard) {
    ComPtr<ID3D11DeviceContext1> c1;
    CHECK(c->QueryInterface(IID_PPV_ARGS(&c1)));
    c1->DiscardResource(p.targets[0].Get());
    c1->DiscardResource(p.targets[2].Get());
  }
  c->OMSetRenderTargets(1, p.rtv.GetAddressOf(), p.dsv.Get());
}

static ComPtr<ID3DBlob>
compile(const char *entry, const char *profile, const char *variant = "0") {
  D3D_SHADER_MACRO macros[] = {{"VARIANT", variant}, {}};
  ComPtr<ID3DBlob> code, errors;
  if (FAILED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, macros, nullptr, entry, profile, 0, 0, &code, &errors))) {
    printf("failed: %s: %.*s\n", entry, errors ? (int)errors->GetBufferSize() : 0,
           errors ? (const char *)errors->GetBufferPointer() : "");
    exit(1);
  }
  return code;
}

static ComPtr<ID3D11Buffer>
make_buffer(UINT bytes, UINT bind, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0, const void *data = nullptr) {
  D3D11_BUFFER_DESC desc{bytes, usage, bind, cpu};
  D3D11_SUBRESOURCE_DATA init{data};
  ComPtr<ID3D11Buffer> out;
  CHECK(p.device->CreateBuffer(&desc, data ? &init : nullptr, &out));
  return out;
}

static ComPtr<ID3D11Texture2D>
make_texture(UINT width, UINT height, UINT bind, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0) {
  D3D11_TEXTURE2D_DESC desc{width, height, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, usage, bind, cpu};
  std::vector<uint32_t> pixels(width * height, usage == D3D11_USAGE_STAGING ? 0xff0000ff : 0xff808080);
  D3D11_SUBRESOURCE_DATA init{pixels.data(), width * 4};
  ComPtr<ID3D11Texture2D> out;
  CHECK(p.device->CreateTexture2D(&desc, &init, &out));
  return out;
}

static void
setup() {
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &p.device,
                          nullptr, &p.context));
  p.target = make_texture(1920, 1080, D3D11_BIND_RENDER_TARGET);
  CHECK(p.device->CreateRenderTargetView(p.target.Get(), nullptr, &p.rtv));
  D3D11_TEXTURE2D_DESC depth{1920, 1080, 1, 1, DXGI_FORMAT_D32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_DEPTH_STENCIL};
  CHECK(p.device->CreateTexture2D(&depth, nullptr, &p.depth));
  CHECK(p.device->CreateDepthStencilView(p.depth.Get(), nullptr, &p.dsv));
  auto vs = compile("vs", "vs_5_0"), vs_input = compile("vs_input", "vs_5_0"),
       vs_instanced = compile("vs_instanced", "vs_5_0");
  CHECK(p.device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &p.vs));
  CHECK(p.device->CreateVertexShader(vs_input->GetBufferPointer(), vs_input->GetBufferSize(), nullptr, &p.vs_input));
  CHECK(p.device->CreateVertexShader(vs_instanced->GetBufferPointer(), vs_instanced->GetBufferSize(), nullptr,
                                     &p.vs_instanced));
  for (int i = 0; i < 8; i++) {
    auto variant = std::to_string(i);
    auto ps = compile("ps", "ps_5_0", variant.c_str());
    CHECK(p.device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &p.ps[i]));
    p.vs_variants[i] = p.vs;
  }
  auto ps_tex = compile("ps_tex", "ps_5_0");
  CHECK(p.device->CreatePixelShader(ps_tex->GetBufferPointer(), ps_tex->GetBufferSize(), nullptr, &p.ps_tex));
  D3D11_INPUT_ELEMENT_DESC elements[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  CHECK(p.device->CreateInputLayout(elements, 2, vs_input->GetBufferPointer(), vs_input->GetBufferSize(), &p.layout));
  p.dynamic_cb = make_buffer(256, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
  float identity[64] = {0, 0, 1, 1};
  p.default_cb = make_buffer(sizeof(identity), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, 0, identity);
  float tint[64] = {1, 1, 1, 1};
  p.frame_cb = make_buffer(256, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DEFAULT, 0, tint);
  for (int i = 0; i < 64; i++) {
    float values[64] = {-1.0f + (i % 8) * 0.25f, -1.0f + (i / 8) * 0.25f, 0.02f, 0.02f, 1, float(i) / 64, 0, 1};
    p.cbs[i] = make_buffer(256, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_IMMUTABLE, 0, values);
  }
  float quad[16] = {0, 0, 0, 0, 0, 1, 0, 1, 1, 0, 1, 0, 1, 1, 1, 1};
  uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
  for (int i = 0; i < 8; i++) {
    p.vbs[i] = make_buffer(sizeof(quad), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, 0, quad);
    p.ibs[i] = make_buffer(sizeof(indices), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, 0, indices);
  }
  p.ring_vb = make_buffer(4 << 20, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
  for (int i = 0; i < 16; i++) {
    p.textures[i] = make_texture(256, 256, D3D11_BIND_SHADER_RESOURCE);
    CHECK(p.device->CreateShaderResourceView(p.textures[i].Get(), nullptr, &p.srvs[i]));
  }
  p.atlas = make_texture(atlas_side, atlas_side, D3D11_BIND_SHADER_RESOURCE);
  p.staging = make_texture(256, 256, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
  D3D11_SAMPLER_DESC sampler{D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_WRAP,
                             D3D11_TEXTURE_ADDRESS_WRAP};
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  CHECK(p.device->CreateSamplerState(&sampler, &p.sampler));
  for (int i = 0; i < 4; i++) {
    D3D11_BLEND_DESC blend{};
    blend.RenderTarget[0].BlendEnable = i & 1;
    blend.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    blend.RenderTarget[0].DestBlend = i & 2 ? D3D11_BLEND_ONE : D3D11_BLEND_INV_SRC_ALPHA;
    blend.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    blend.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    CHECK(p.device->CreateBlendState(&blend, &p.blends[i]));
    D3D11_DEPTH_STENCIL_DESC depth_state{TRUE, i & 1 ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO,
                                         i & 2 ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_ALWAYS};
    CHECK(p.device->CreateDepthStencilState(&depth_state, &p.depths[i]));
    D3D11_RASTERIZER_DESC raster{D3D11_FILL_SOLID, i & 1 ? D3D11_CULL_NONE : D3D11_CULL_BACK, FALSE, i * 10};
    raster.DepthClipEnable = TRUE;
    raster.ScissorEnable = i & 2;
    CHECK(p.device->CreateRasterizerState(&raster, &p.rasters[i]));
    p.targets[i] = make_texture(1280, 720, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    CHECK(p.device->CreateRenderTargetView(p.targets[i].Get(), nullptr, &p.rtvs[i]));
  }
  for (auto &query : p.occlusion) {
    D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION};
    CHECK(p.device->CreateQuery(&desc, &query));
  }
}

// the state every scene starts from
static void
base_state() {
  auto c = p.context.Get();
  c->ClearState();
  c->OMSetRenderTargets(1, p.rtv.GetAddressOf(), p.dsv.Get());
  D3D11_VIEWPORT viewport{0, 0, 1920, 1080, 0, 1};
  c->RSSetViewports(1, &viewport);
  D3D11_RECT scissor{0, 0, 1920, 1080};
  c->RSSetScissorRects(1, &scissor);
  c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  c->VSSetShader(p.vs.Get(), nullptr, 0);
  c->PSSetShader(p.ps[0].Get(), nullptr, 0);
  c->VSSetConstantBuffers(0, 1, p.cbs[0].GetAddressOf());
  c->PSSetConstantBuffers(0, 1, p.cbs[0].GetAddressOf());
  c->PSSetConstantBuffers(1, 1, p.frame_cb.GetAddressOf());
  c->PSSetSamplers(0, 1, p.sampler.GetAddressOf());
  c->PSSetShaderResources(0, 1, p.srvs[0].GetAddressOf());
  float clear[4] = {0, 0, 0, 1};
  c->ClearRenderTargetView(p.rtv.Get(), clear);
  c->ClearDepthStencilView(p.dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
}

static void
draw_constants(float *values, UINT i) {
  values[0] = -1.0f + (i % 64) / 32.0f;
  values[1] = -1.0f + (i / 64 % 64) / 32.0f;
  values[2] = values[3] = 0.02f;
  values[4] = 1;
  values[5] = (i % 256) / 256.0f;
  values[6] = 0;
  values[7] = 1;
}

static ComPtr<ID3D11Buffer> full_cb;
static ComPtr<ID3D11ShaderResourceView> target_srvs[4];

// 4 1080p RGBA8 targets, typeless (UNORM targets, SNORM views sampled: another layout) or typed: each drawn over 8 times, then sampled
static void
make_targets(bool typeless) {
  D3D11_TEXTURE2D_DESC desc{1920, 1080, 1, 1, typeless ? DXGI_FORMAT_R8G8B8A8_TYPELESS : DXGI_FORMAT_R8G8B8A8_UNORM,
                            {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
  for (int i = 0; i < 4; i++) {
    CHECK(p.device->CreateTexture2D(&desc, nullptr, &p.targets[i]));
    D3D11_RENDER_TARGET_VIEW_DESC rd{DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_RTV_DIMENSION_TEXTURE2D};
    CHECK(p.device->CreateRenderTargetView(p.targets[i].Get(), &rd, &p.rtvs[i]));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{typeless ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM,
                                       D3D11_SRV_DIMENSION_TEXTURE2D};
    sd.Texture2D.MipLevels = 1;
    CHECK(p.device->CreateShaderResourceView(p.targets[i].Get(), &sd, &target_srvs[i]));
  }
  // 0.25 stores as 64. sampling it as UNORM or SNORM, tinted by 0.25, writes 16 or 32.
  float values[8] = {-1, -1, 2, 2, 0, 0, 0.25f, 1};
  D3D11_BUFFER_DESC bd{sizeof(values), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
  D3D11_SUBRESOURCE_DATA init{values};
  CHECK(p.device->CreateBuffer(&bd, &init, &full_cb));
}

static void
targets_frame(ID3D11DeviceContext *c) {
  float clear[4] = {0.1f, 0.2f, 0.3f, 1};
  c->VSSetConstantBuffers(0, 1, full_cb.GetAddressOf());
  c->PSSetConstantBuffers(0, 1, full_cb.GetAddressOf());
  ID3D11ShaderResourceView *none = nullptr;
  for (int t = 0; t < 4; t++) {
    c->PSSetShaderResources(0, 1, &none);
    c->OMSetRenderTargets(1, p.rtvs[t].GetAddressOf(), nullptr);
    c->ClearRenderTargetView(p.rtvs[t].Get(), clear);
    c->PSSetShader(p.ps[t].Get(), nullptr, 0);
    for (int i = 0; i < 8; i++)
      c->Draw(4, 0);
  }
  c->OMSetRenderTargets(1, p.rtv.GetAddressOf(), nullptr);
  c->PSSetShader(p.ps_tex.Get(), nullptr, 0);
  for (int t = 0; t < 4; t++) {
    c->PSSetShaderResources(0, 1, target_srvs[t].GetAddressOf());
    c->Draw(4, 0);
  }
  c->PSSetShaderResources(0, 1, &none);
}

// D3D11.3 §§15.6, 15.11: a quad with the wrong winding leaves only the clear color.
// https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm
static void
check_pixel(ID3D11Texture2D *source, UINT x, UINT y, uint64_t expected) {
  D3D11_TEXTURE2D_DESC desc;
  source->GetDesc(&desc);
  // a dropped copy must fail even when the previous pixel had the expected color
  uint64_t poison = ~expected;
  D3D11_SUBRESOURCE_DATA init{&poison, sizeof(poison)};
  D3D11_TEXTURE2D_DESC sample{1, 1, 1, 1, desc.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
  ComPtr<ID3D11Texture2D> staging;
  CHECK(p.device->CreateTexture2D(&sample, &init, &staging));
  D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
  p.context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source, 0, &box);
  D3D11_MAPPED_SUBRESOURCE mapped;
  CHECK(p.context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
  uint64_t actual = 0;
  memcpy(&actual, mapped.pData, desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4);
  p.context->Unmap(staging.Get(), 0);
  if (actual != expected) {
    printf("failed: pixel (%u, %u) is %#010llx, expected %#010llx\n", x, y, actual, expected);
    exit(1);
  }
}

static void
check_quad(uint64_t color, ID3D11Texture2D *source = p.target.Get()) {
  // one pixel inside each triangle of the first quad at the bottom left
  check_pixel(source, 0, 1079, color);
  check_pixel(source, 16, 1071, color);
}

struct Scene {
  const char *name, *description;
  std::function<void()> init;
  std::function<void(UINT)> frame;
  std::function<void(UINT)> check = [](UINT) { check_quad(0xff0000ff); };
};

// both routes replace the same image, including a changing texel in every tile, and sample the entire result
enum class AtlasUpload { Whole, Tiled };

template <AtlasUpload mode>
static Scene
atlas_upload() {
  constexpr UINT side = atlas_side, tile = 16, pitch = side * sizeof(uint32_t);
  constexpr bool tiled = mode == AtlasUpload::Tiled;
  static std::vector<uint32_t> image;
  auto init = [] {
    image.resize(side * side);
    for (UINT y = 0; y < side; y++)
      for (UINT x = 0; x < side; x++)
        image[y * side + x] = 0xff000000u | (x * side + y);
    float values[8] = {-1, -1, 2, 2, 1, 1, 1, 1};
    full_cb = make_buffer(sizeof(values), D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_IMMUTABLE, 0, values);
    CHECK(p.device->CreateShaderResourceView(p.atlas.Get(), nullptr, &p.srvs[15]));
  };
  auto frame = [](UINT f) {
    auto c = p.context.Get();
    for (UINT y = 0; y < side; y += tile)
      for (UINT x = 0; x < side; x += tile) {
        auto origin = &image[y * side + x];
        *origin = 0xff000000u | (((y * side + x) ^ (f * 1237 + 1)) & 0x00ffffff);
        if constexpr (tiled) {
          D3D11_BOX box{x, y, 0, x + tile, y + tile, 1};
          c->UpdateSubresource(p.atlas.Get(), 0, &box, origin, pitch, 0);
        }
      }
    if constexpr (!tiled)
      c->UpdateSubresource(p.atlas.Get(), 0, nullptr, image.data(), pitch, 0);
    D3D11_VIEWPORT viewport{0, 0, side, side, 0, 1};
    c->RSSetViewports(1, &viewport);
    c->PSSetShader(p.ps_tex.Get(), nullptr, 0);
    c->PSSetShaderResources(0, 1, p.srvs[15].GetAddressOf());
    c->VSSetConstantBuffers(0, 1, full_cb.GetAddressOf());
    c->PSSetConstantBuffers(0, 1, full_cb.GetAddressOf());
    c->Draw(4, 0);
  };
  auto check = [](UINT f) {
    auto c = p.context.Get();
    auto output = make_texture(side, side, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    D3D11_BOX box{0, 0, 0, side, side, 1};
    c->CopySubresourceRegion(output.Get(), 0, 0, 0, 0, p.target.Get(), 0, &box);
    D3D11_MAPPED_SUBRESOURCE mapped;
    CHECK(c->Map(output.Get(), 0, D3D11_MAP_READ, 0, &mapped));
    for (UINT y = 0; y < side; y++) {
      auto row = static_cast<const char *>(mapped.pData) + mapped.RowPitch * (side - 1 - y);
      for (UINT x = 0; x < side; x++) {
        auto actual = reinterpret_cast<const uint32_t *>(row)[x], expected = image[y * side + x];
        if (actual != expected) {
          printf("failed: frame %u pixel %u,%u got %#010x expected %#010x\n", f, x, y, actual, expected);
          exit(1);
        }
      }
    }
    c->Unmap(output.Get(), 0);
    printf("pixels checked %u\n", side * side);
  };
  return {tiled ? "atlas_tiled" : "atlas_whole",
          tiled ? "4096 padded 16x16 uploads and a 1024x1024 textured draw" : "one 1024x1024 upload and a textured draw",
          init, frame, check};
}

static std::vector<Scene>
scenes() {
  auto c = [] { return p.context.Get(); };
  auto sampled = [](UINT) { check_quad(0xff000080); };
  auto resolved = [](UINT) { check_quad(0x3c00000000003c00ull, p.targets[1].Get()); };
  auto switch_targets = [c](bool clear_targets) {
    D3D11_VIEWPORT viewport{0, 0, 1280, 720, 0, 1};
    c()->RSSetViewports(1, &viewport);
    float clear[4] = {0.1f, 0.2f, 0.3f, 1};
    for (UINT k = 0; k < 40; k++) {
      ID3D11ShaderResourceView *none = nullptr;
      c()->PSSetShaderResources(0, 1, &none);
      c()->OMSetRenderTargets(1, p.rtvs[k % 4].GetAddressOf(), nullptr);
      if (clear_targets)
        c()->ClearRenderTargetView(p.rtvs[k % 4].Get(), clear);
      for (UINT i = 0; i < 50; i++)
        c()->Draw(4, 0);
    }
    c()->OMSetRenderTargets(1, p.rtv.GetAddressOf(), p.dsv.Get());
  };
  auto make_msaa = [] {
    D3D11_TEXTURE2D_DESC desc{1920, 1080, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {4, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_RENDER_TARGET};
    CHECK(p.device->CreateTexture2D(&desc, nullptr, &p.targets[0]));
    CHECK(p.device->CreateRenderTargetView(p.targets[0].Get(), nullptr, &p.rtvs[0]));
    desc.SampleDesc.Count = 1;
    CHECK(p.device->CreateTexture2D(&desc, nullptr, &p.targets[1]));
    desc.SampleDesc.Count = 4;
    desc.Format = DXGI_FORMAT_D32_FLOAT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    CHECK(p.device->CreateTexture2D(&desc, nullptr, &p.targets[2]));
    CHECK(p.device->CreateDepthStencilView(p.targets[2].Get(), nullptr, &msaa_dsv));
  };
  auto switched = [](UINT) {
    for (auto &target : p.targets) {
      check_pixel(target.Get(), 0, 719, 0xff0000ff);
      check_pixel(target.Get(), 10, 714, 0xff0000ff);
    }
  };
  return {
      {"draws", "10000 draws of a small quad, nothing changed between them", [] {}, [c](UINT) {
         for (UINT i = 0; i < 10000; i++)
           c()->Draw(4, 0);
       }},
      {"draws_map", "10000 draws, each mapping a dynamic constant buffer with WRITE_DISCARD (the common pattern)", [] {},
       [c](UINT) {
         c()->VSSetConstantBuffers(0, 1, p.dynamic_cb.GetAddressOf());
         c()->PSSetConstantBuffers(0, 1, p.dynamic_cb.GetAddressOf());
         for (UINT i = 0; i < 10000; i++) {
           D3D11_MAPPED_SUBRESOURCE mapped;
           CHECK(c()->Map(p.dynamic_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
           draw_constants(static_cast<float *>(mapped.pData), i);
           c()->Unmap(p.dynamic_cb.Get(), 0);
           c()->Draw(4, 0);
         }
       }},
      {"draws_map_ps", "10000 draws, each mapping a dynamic constant buffer with WRITE_DISCARD that only the pixel shader "
                       "binds, the vertex shader reading a constant buffer of its own",
       [] {}, [c](UINT) {
         c()->PSSetShader(p.ps[0].Get(), nullptr, 0);
         c()->VSSetConstantBuffers(0, 1, p.cbs[0].GetAddressOf());
         c()->PSSetConstantBuffers(0, 1, p.dynamic_cb.GetAddressOf());
         for (UINT i = 0; i < 10000; i++) {
           D3D11_MAPPED_SUBRESOURCE mapped;
           CHECK(c()->Map(p.dynamic_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
           draw_constants(static_cast<float *>(mapped.pData), i);
           c()->Unmap(p.dynamic_cb.Get(), 0);
           c()->Draw(4, 0);
         }
       }},
      {"draws_update", "10000 draws, each UpdateSubresource of a default constant buffer", [] {}, [c](UINT) {
         c()->VSSetConstantBuffers(0, 1, p.default_cb.GetAddressOf());
         c()->PSSetConstantBuffers(0, 1, p.default_cb.GetAddressOf());
         float values[64]{};
         for (UINT i = 0; i < 10000; i++) {
           draw_constants(values, i);
           c()->UpdateSubresource(p.default_cb.Get(), 0, nullptr, values, 0, 0);
           c()->Draw(4, 0);
         }
       }},
      {"draws_cbs", "10000 draws, each binding one of 64 immutable constant buffers to VS and PS", [] {}, [c](UINT) {
         for (UINT i = 0; i < 10000; i++) {
           c()->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
           c()->PSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
           c()->Draw(4, 0);
         }
       }},
      {"draws_srvs", "10000 textured draws, each binding one of 16 textures", [] {}, [c](UINT) {
         c()->PSSetShader(p.ps_tex.Get(), nullptr, 0);
         for (UINT i = 0; i < 10000; i++) {
           c()->PSSetShaderResources(0, 1, p.srvs[i % 16].GetAddressOf());
           c()->Draw(4, 0);
         }
       }, sampled},
      {"draws_states", "10000 draws, each changing blend, depth-stencil and rasterizer states", [] {}, [c](UINT) {
         float factor[4] = {1, 1, 1, 1};
         for (UINT i = 0; i < 10000; i++) {
           c()->OMSetBlendState(p.blends[i % 4].Get(), factor, ~0u);
           c()->OMSetDepthStencilState(p.depths[(i / 4) % 4].Get(), 0);
           c()->RSSetState(p.rasters[(i / 16) % 4].Get());
           c()->Draw(4, 0);
         }
       }},
      {"draws_same_states", "10000 draws, each setting the blend, depth-stencil and rasterizer states it already has "
                            "(an engine that sets every state for every draw)",
       [] {}, [c](UINT) {
         float factor[4] = {1, 1, 1, 1};
         for (UINT i = 0; i < 10000; i++) {
           c()->OMSetBlendState(p.blends[1].Get(), factor, ~0u);
           c()->OMSetDepthStencilState(p.depths[1].Get(), 0);
           c()->RSSetState(p.rasters[1].Get());
           c()->Draw(4, 0);
         }
       }},
      {"draws_cleared_stages", "10000 draws, each clearing the hull, domain and geometry stages that have no shader "
                               "(a state manager resetting the stages a draw does not use)",
       [] {}, [c](UINT) {
         for (UINT i = 0; i < 10000; i++) {
           c()->HSSetShader(nullptr, nullptr, 0);
           c()->DSSetShader(nullptr, nullptr, 0);
           c()->GSSetShader(nullptr, nullptr, 0);
           c()->Draw(4, 0);
         }
       }},
      {"draws_cleared_so", "10000 draws, each clearing the stream output targets, which none are bound to", [] {},
       [c](UINT) {
         for (UINT i = 0; i < 10000; i++) {
           c()->SOSetTargets(0, nullptr, nullptr);
           c()->Draw(4, 0);
         }
       }},
      {"draws_shaders", "10000 draws, each changing the pixel shader among 8", [] {}, [c](UINT) {
         for (UINT i = 0; i < 10000; i++) {
           c()->PSSetShader(p.ps[i % 8].Get(), nullptr, 0);
           c()->Draw(4, 0);
         }
       }},
      {"draws_same_buffers", "10000 indexed draws, each setting the input layout, vertex and index buffer it already has",
       [] {}, [c](UINT) {
         c()->VSSetShader(p.vs_input.Get(), nullptr, 0);
         c()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         UINT stride = 16, offset = 0;
         for (UINT i = 0; i < 10000; i++) {
           c()->IASetInputLayout(p.layout.Get());
           c()->IASetVertexBuffers(0, 1, p.vbs[0].GetAddressOf(), &stride, &offset);
           c()->IASetIndexBuffer(p.ibs[0].Get(), DXGI_FORMAT_R16_UINT, 0);
           c()->DrawIndexed(6, 0, 0);
         }
       }},
      {"draws_buffers", "10000 indexed draws, each binding one of 8 vertex and index buffers (input layout)", [] {},
       [c](UINT) {
         c()->VSSetShader(p.vs_input.Get(), nullptr, 0);
         c()->IASetInputLayout(p.layout.Get());
         c()->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         UINT stride = 16, offset = 0;
         for (UINT i = 0; i < 10000; i++) {
           c()->IASetVertexBuffers(0, 1, p.vbs[i % 8].GetAddressOf(), &stride, &offset);
           c()->IASetIndexBuffer(p.ibs[(i / 8) % 8].Get(), DXGI_FORMAT_R16_UINT, 0);
           c()->DrawIndexed(6, 0, 0);
         }
       }},
      {"sprites", "5000 sprites, each its 4 vertices written with Map NO_OVERWRITE into a ring (UI, particles)", [] {},
       [c](UINT) {
         c()->VSSetShader(p.vs_input.Get(), nullptr, 0);
         c()->VSSetConstantBuffers(0, 1, p.default_cb.GetAddressOf());
         c()->IASetInputLayout(p.layout.Get());
         UINT stride = 16, offset = 0;
         c()->IASetVertexBuffers(0, 1, p.ring_vb.GetAddressOf(), &stride, &offset);
         for (UINT i = 0; i < 5000; i++) {
           D3D11_MAPPED_SUBRESOURCE mapped;
           bool wrap = p.ring_at + 64 > (4u << 20);
           if (wrap)
             p.ring_at = 0;
           CHECK(c()->Map(p.ring_vb.Get(), 0, wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped));
           float *v = reinterpret_cast<float *>(static_cast<char *>(mapped.pData) + p.ring_at);
           float x = -1.0f + (i % 64) / 32.0f, y = -1.0f + (i / 64 % 64) / 32.0f;
           float quad[16] = {x, y, 0, 0, x, y + 0.02f, 0, 1, x + 0.02f, y, 1, 0, x + 0.02f, y + 0.02f, 1, 1};
           memcpy(v, quad, sizeof(quad));
           c()->Unmap(p.ring_vb.Get(), 0);
           c()->Draw(4, p.ring_at / 16);
           p.ring_at += 64;
         }
       }},
      {"instanced", "200 instanced draws of 4096 quads each", [] {}, [c](UINT) {
         c()->VSSetShader(p.vs_instanced.Get(), nullptr, 0);
         for (UINT i = 0; i < 200; i++) {
           c()->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
           c()->DrawInstanced(4, 4096, 0, 0);
         }
       }, [](UINT) {
         check_pixel(p.target.Get(), 0, 1079, 0xff0000ff);
         check_pixel(p.target.Get(), 30, 1063, 0xff0000ff);
       }},
      {"targets", "40 render target switches among 4 720p targets, each cleared and drawn 50 times",
       [] {}, [switch_targets](UINT) { switch_targets(true); }, switched},
      {"targets_noclear", "the targets scene without its clears (what the clears cost)", [] {},
       [switch_targets](UINT) { switch_targets(false); }, switched},
      {"typed_targets", "4 RGBA8_UNORM 1080p targets, each cleared and drawn over 8 times, then sampled (baseline for typeless_targets)",
       [] { make_targets(false); }, [c](UINT) { targets_frame(c()); }, [](UINT) { check_quad(0xff100000); }},
      {"typeless_targets", "the same of R8G8B8A8_TYPELESS targets, drawn through UNORM views and sampled through SNORM ones",
       [] { make_targets(true); }, [c](UINT) { targets_frame(c()); }, [](UINT) { check_quad(0x00200000); }},
      {"big_targets", "4 4096x4096 RGBA8 render targets made, cleared and released each frame (targets remade on a "
                      "resolution change or a level's load)",
       [] {}, [c](UINT) {
         D3D11_TEXTURE2D_DESC desc{4096, 4096, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
         float clear[4] = {0.5f, 0.5f, 0.5f, 1};
         for (int i = 0; i < 4; i++) {
           ComPtr<ID3D11Texture2D> texture;
           ComPtr<ID3D11RenderTargetView> view;
           CHECK(p.device->CreateTexture2D(&desc, nullptr, &texture));
           CHECK(p.device->CreateRenderTargetView(texture.Get(), nullptr, &view));
           c()->ClearRenderTargetView(view.Get(), clear);
         }
       }, nullptr},
      {"msaa_resolve", "a 4x RGBA16F 1080p target and 4x depth: cleared, 50 draws, resolved, each frame (Source 2's MSAA)",
       make_msaa, [c](UINT) { msaa_frame(c(), false); }, resolved},
      {"msaa_resolve_discard", "msaa_resolve with the 4x target and depth discarded after the resolve (DiscardResource)",
       make_msaa, [c](UINT) { msaa_frame(c(), true); }, resolved},
      {"create_depth_initial", "a 1920x1080 D24_UNORM_S8_UINT texture made with initial data and released, each frame", [] {},
       [](UINT f) {
         static std::vector<uint32_t> texels(1920 * 1080);
         for (size_t i = 0; i < texels.size(); i += 4096)
           texels[i] = f + uint32_t(i);
         D3D11_TEXTURE2D_DESC desc{1920, 1080, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                                   D3D11_BIND_DEPTH_STENCIL};
         D3D11_SUBRESOURCE_DATA data{texels.data(), 1920 * 4};
         ComPtr<ID3D11Texture2D> depth;
         CHECK(p.device->CreateTexture2D(&desc, &data, &depth));
       }, nullptr},
      atlas_upload<AtlasUpload::Whole>(),
      atlas_upload<AtlasUpload::Tiled>(),
      {"texture_updates", "200 64x64 UpdateSubresource uploads into a 1024x1024 atlas (fonts, UI)", [] {}, [c](UINT f) {
         static std::vector<uint32_t> pixels(64 * 64, 0xff00ff00);
         for (UINT i = 0; i < 200; i++) {
           D3D11_BOX box{(i % 16) * 64, (i / 16 % 16) * 64, 0, (i % 16) * 64 + 64, (i / 16 % 16) * 64 + 64, 1};
           pixels[0] = f + i;
           c()->UpdateSubresource(p.atlas.Get(), 0, &box, pixels.data(), 64 * 4, 0);
         }
       }, [](UINT f) {
         check_pixel(p.atlas.Get(), 0, 0, f);
         check_pixel(p.atlas.Get(), 448, 768, f + 199);
       }},
      {"draws_texture_updates", "500 textured draws, each after an UpdateSubresource of a 64x64 region of the atlas "
                                "it samples (text drawn as its glyphs are added)",
       [] {
         CHECK(p.device->CreateShaderResourceView(p.atlas.Get(), nullptr, &p.srvs[15]));
       },
       [c](UINT f) {
         static std::vector<uint32_t> first(64 * 64, 0xff0000ff), second(64 * 64, 0xff000040);
         c()->PSSetShader(p.ps_tex.Get(), nullptr, 0);
         c()->PSSetShaderResources(0, 1, p.srvs[15].GetAddressOf());
         for (UINT i = 0; i < 500; i++) {
           D3D11_BOX box{(i % 16) * 64, (i / 16 % 16) * 64, 0, (i % 16) * 64 + 64, (i / 16 % 16) * 64 + 64, 1};
           auto &pixels = i < 16 * 16 ? first : second;
           pixels[0] = f + i;
           c()->UpdateSubresource(p.atlas.Get(), 0, &box, pixels.data(), 64 * 4, 0);
           c()->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
           c()->Draw(4, 0);
         }
       }, [](UINT f) {
         // the first draw sees the first tile just written and the far tile still at its previous value
         check_pixel(p.target.Get(), 0, 1079, 0xff0000ff);
         check_pixel(p.target.Get(), 16, 1071, f ? 0xff000040 : 0xff000080);
         check_pixel(p.atlas.Get(), 1, 1, 0xff000040);
       }},
      {"draws_fresh_textures", "256 textured draws, each after an UpdateSubresource of its own 64x64 texture, which "
                               "no draw before it in the pass sampled (per-object dynamic textures, UI images)",
       [] {
         for (int i = 0; i < 256; i++) {
           p.small[i] = make_texture(64, 64, D3D11_BIND_SHADER_RESOURCE);
           CHECK(p.device->CreateShaderResourceView(p.small[i].Get(), nullptr, &p.small_srvs[i]));
         }
       },
       [c](UINT f) {
         static std::vector<uint32_t> pixels(64 * 64, 0xff0000ff);
         c()->PSSetShader(p.ps_tex.Get(), nullptr, 0);
         for (UINT i = 0; i < 256; i++) {
           pixels[0] = f + i;
           c()->UpdateSubresource(p.small[i].Get(), 0, nullptr, pixels.data(), 64 * 4, 0);
           c()->PSSetShaderResources(0, 1, p.small_srvs[i].GetAddressOf());
           c()->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
           c()->Draw(4, 0);
         }
       }},
      {"deferred", "8 deferred contexts each record 500 draws a frame (a constant buffer and a texture each), which "
                   "the immediate context executes",
       [] {
         for (auto &d : p.deferred)
           CHECK(p.device->CreateDeferredContext(0, &d));
       },
       [c](UINT) {
         for (auto &d : p.deferred) {
           d->OMSetRenderTargets(1, p.rtv.GetAddressOf(), p.dsv.Get());
           D3D11_VIEWPORT viewport{0, 0, 1920, 1080, 0, 1};
           d->RSSetViewports(1, &viewport);
           d->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
           d->VSSetShader(p.vs.Get(), nullptr, 0);
           d->PSSetShader(p.ps_tex.Get(), nullptr, 0);
           d->PSSetConstantBuffers(0, 1, p.cbs[0].GetAddressOf());
           d->PSSetSamplers(0, 1, p.sampler.GetAddressOf());
           for (UINT i = 0; i < 500; i++) {
             d->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
             d->PSSetShaderResources(0, 1, p.srvs[i % 16].GetAddressOf());
             d->Draw(4, 0);
           }
           ComPtr<ID3D11CommandList> list;
           CHECK(d->FinishCommandList(FALSE, &list));
           c()->ExecuteCommandList(list.Get(), TRUE);
         }
       }, sampled},
      {"immediate_4000", "the same 4000 draws recorded on the immediate context (baseline for deferred)", [] {},
       [c](UINT) {
         c()->PSSetShader(p.ps_tex.Get(), nullptr, 0);
         for (UINT k = 0; k < 8; k++)
           for (UINT i = 0; i < 500; i++) {
             c()->VSSetConstantBuffers(0, 1, p.cbs[i % 64].GetAddressOf());
             c()->PSSetShaderResources(0, 1, p.srvs[i % 16].GetAddressOf());
             c()->Draw(4, 0);
           }
       }, sampled},
      {"present", "a 1920x1080 window's flip-model swap chain: the back buffer cleared and Present(0), nothing else",
       [] {
         WNDCLASSA wc{};
         wc.lpfnWndProc = DefWindowProcA;
         wc.hInstance = GetModuleHandleA(nullptr);
         wc.lpszClassName = "d3d11_perf_probe";
         RegisterClassA(&wc);
         p.window = CreateWindowA("d3d11_perf_probe", "d3d11_perf_probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 1920,
                                  1080, nullptr, nullptr, wc.hInstance, nullptr);
         ComPtr<IDXGIDevice> dxgi_device;
         ComPtr<IDXGIAdapter> adapter;
         ComPtr<IDXGIFactory2> factory;
         CHECK(p.device.As(&dxgi_device));
         CHECK(dxgi_device->GetAdapter(&adapter));
         CHECK(adapter->GetParent(IID_PPV_ARGS(&factory)));
         DXGI_SWAP_CHAIN_DESC1 desc{1920, 1080, DXGI_FORMAT_R8G8B8A8_UNORM, FALSE, {1, 0},
                                    DXGI_USAGE_RENDER_TARGET_OUTPUT, 2};
         desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
         CHECK(factory->CreateSwapChainForHwnd(p.device.Get(), p.window, &desc, nullptr, nullptr, &p.swapchain));
         ComPtr<ID3D11Texture2D> back;
         CHECK(p.swapchain->GetBuffer(0, IID_PPV_ARGS(&back)));
         CHECK(p.device->CreateRenderTargetView(back.Get(), nullptr, &p.back_rtv));
       },
       [c](UINT f) {
         MSG msg;
         while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE))
           DispatchMessageA(&msg);
         float color[4] = {(f % 100) / 100.0f, 0.2f, 0.3f, 1};
         c()->OMSetRenderTargets(1, p.back_rtv.GetAddressOf(), nullptr);
         c()->ClearRenderTargetView(p.back_rtv.Get(), color);
         CHECK(p.swapchain->Present(0, 0));
       }, nullptr},
      {"streaming_copies", "64 textured draws, each after a CopySubresourceRegion from a staging texture into its own "
                           "64x64 texture (texture streaming between draws)",
       [] {
         for (int i = 0; i < 256; i++) {
           p.small[i] = make_texture(64, 64, D3D11_BIND_SHADER_RESOURCE);
           CHECK(p.device->CreateShaderResourceView(p.small[i].Get(), nullptr, &p.small_srvs[i]));
         }
         for (auto &staging : p.staging_small)
           staging = make_texture(64, 64, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE);
       },
       [c](UINT) {
         c()->PSSetShader(p.ps_tex.Get(), nullptr, 0);
         for (UINT i = 0; i < 64; i++) {
           c()->CopySubresourceRegion(p.small[i].Get(), 0, 0, 0, 0, p.staging_small[i].Get(), 0, nullptr);
           c()->PSSetShaderResources(0, 1, p.small_srvs[i].GetAddressOf());
           c()->Draw(4, 0);
         }
       }},
      {"draws_copies", "500 draws, each after a CopySubresourceRegion of 256 bytes into the constant buffer it reads",
       [] {}, [c](UINT) {
         c()->VSSetConstantBuffers(0, 1, p.default_cb.GetAddressOf());
         c()->PSSetConstantBuffers(0, 1, p.default_cb.GetAddressOf());
         for (UINT i = 0; i < 500; i++) {
           D3D11_BOX box{0, 0, 0, 256, 1, 1};
           c()->CopySubresourceRegion(p.default_cb.Get(), 0, 0, 0, 0, p.cbs[i % 64].Get(), 0, &box);
           c()->Draw(4, 0);
         }
       }},
      {"occlusion", "500 occlusion queries, one around each draw, polled one frame later", [] {}, [c](UINT f) {
         for (UINT i = 0; i < 500; i++) {
           if (f) {
             UINT64 samples;
             CHECK(c()->GetData(p.occlusion[i].Get(), &samples, sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH));
           }
           c()->Begin(p.occlusion[i].Get());
           c()->Draw(4, 0);
           c()->End(p.occlusion[i].Get());
         }
       }},
      {"timestamps", "2000 draws with a timestamp query after every 10th, polled three frames later (a GPU profiler's "
                     "or a resolution scaler's pattern)",
       [] {
         for (auto &frame : p.timestamps)
           for (auto &query : frame) {
             D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP};
             CHECK(p.device->CreateQuery(&desc, &query));
           }
         for (auto &query : p.timestamp_disjoint) {
           D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT};
           CHECK(p.device->CreateQuery(&desc, &query));
         }
       },
       [c](UINT f) {
         auto &frame = p.timestamps[f % 3];
         if (f >= 3)
           for (auto &query : frame) {
             UINT64 t;
             CHECK(c()->GetData(query.Get(), &t, sizeof(t), D3D11_ASYNC_GETDATA_DONOTFLUSH));
           }
         c()->Begin(p.timestamp_disjoint[f % 3].Get());
         for (UINT i = 0; i < 2000; i++) {
           c()->Draw(4, 0);
           if (i % 10 == 9)
             c()->End(frame[i / 10].Get());
         }
         c()->End(p.timestamp_disjoint[f % 3].Get());
       }},
      {"polled_queries", "2000 draws, every 10th polling one of the last frame's occlusion queries with GetData's "
                         "flags 0, as engines that test visibility a frame late do",
       [] {}, [c](UINT f) {
         for (UINT i = 0; i < 2000; i++) {
           if (i % 10 == 0 && f) {
             UINT64 samples;
             CHECK(c()->GetData(p.occlusion[i / 10].Get(), &samples, sizeof(samples), 0));
           }
           if (i % 10 == 0)
             c()->Begin(p.occlusion[i / 10].Get());
           c()->Draw(4, 0);
           if (i % 10 == 9)
             c()->End(p.occlusion[i / 10].Get());
         }
       }},
      {"readback", "a 256x256 copy into a staging texture, mapped for reading in the same frame", [] {}, [c](UINT) {
         D3D11_BOX box{0, 0, 0, 256, 256, 1};
         c()->CopySubresourceRegion(p.staging.Get(), 0, 0, 0, 0, p.target.Get(), 0, &box);
         D3D11_MAPPED_SUBRESOURCE mapped;
         CHECK(c()->Map(p.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
         c()->Unmap(p.staging.Get(), 0);
       }, [](UINT) { check_pixel(p.staging.Get(), 0, 0, 0xff000000); }},
      {"mixed", "a game-like frame: 3000 draws, each a dynamic constant buffer, a texture of 16, a shader of 8 and "
                "a state of 4",
       [] {}, [c](UINT) {
         float factor[4] = {1, 1, 1, 1};
         c()->VSSetConstantBuffers(0, 1, p.dynamic_cb.GetAddressOf());
         for (UINT i = 0; i < 3000; i++) {
           D3D11_MAPPED_SUBRESOURCE mapped;
           CHECK(c()->Map(p.dynamic_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
           draw_constants(static_cast<float *>(mapped.pData), i);
           c()->Unmap(p.dynamic_cb.Get(), 0);
           c()->PSSetConstantBuffers(0, 1, p.dynamic_cb.GetAddressOf());
           c()->PSSetShader(i % 3 ? p.ps_tex.Get() : p.ps[i % 8].Get(), nullptr, 0);
           c()->PSSetShaderResources(0, 1, p.srvs[i % 16].GetAddressOf());
           if (i % 10 == 0)
             c()->OMSetBlendState(p.blends[i / 10 % 4].Get(), factor, ~0u);
           c()->Draw(4, 0);
         }
       }},
  };
}

static double
now_ms() {
  static LARGE_INTEGER frequency{};
  if (!frequency.QuadPart)
    QueryPerformanceFrequency(&frequency);
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * 1000.0 / double(frequency.QuadPart);
}

static double
percentile(std::vector<double> v, double q) {
  if (v.empty())
    return 0;
  std::sort(v.begin(), v.end());
  return v[std::min(v.size() - 1, size_t(q * (v.size() - 1) + 0.5))];
}

int
main(int argc, char **argv) {
  auto all = scenes();
  if (argc < 2 || !strcmp(argv[1], "list")) {
    for (auto &s : all)
      printf("%s: %s\n", s.name, s.description);
    return 0;
  }
  auto scene = std::find_if(all.begin(), all.end(), [&](auto &s) { return !strcmp(s.name, argv[1]); });
  if (scene == all.end()) {
    printf("failed: no scene %s\n", argv[1]);
    return 1;
  }
  auto count = [](const char *arg, UINT &value) {
    auto end = arg + strlen(arg);
    auto result = std::from_chars(arg, end, value);
    return result.ec == std::errc{} && result.ptr == end;
  };
  UINT frames = 200, warmup = 30;
  if ((argc > 2 && !count(argv[2], frames)) || (argc > 3 && !count(argv[3], warmup)) || !frames ||
      warmup > std::numeric_limits<UINT>::max() - frames)
    return printf("failed: invalid frame count or warmup\n"), 1;
  setup();
  scene->init();
  constexpr UINT inflight = 3;
  ComPtr<ID3D11Query> done[inflight];
  D3D11_QUERY_DESC event{D3D11_QUERY_EVENT}, dj{D3D11_QUERY_TIMESTAMP_DISJOINT}, ts{D3D11_QUERY_TIMESTAMP};
  for (auto &query : done)
    CHECK(p.device->CreateQuery(&event, &query));
  // an event can signal before its timestamps are readable. keep them until after the timed loop.
  struct Timing {
    ComPtr<ID3D11Query> disjoint, begin, end;
    double api, frame;
  };
  std::vector<Timing> timings(frames + warmup);
  for (auto &t : timings) {
    CHECK(p.device->CreateQuery(&dj, &t.disjoint));
    CHECK(p.device->CreateQuery(&ts, &t.begin));
    CHECK(p.device->CreateQuery(&ts, &t.end));
  }
  auto read = [](ID3D11Query *query, auto &value) {
    HRESULT hr;
    while ((hr = p.context->GetData(query, &value, sizeof(value), D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE)
      ;
    CHECK(hr);
  };
  auto wait_for_frame = [&](UINT slot) {
    BOOL finished = FALSE;
    read(done[slot].Get(), finished);
    if (!finished) {
      printf("failed: frame event did not signal\n");
      exit(1);
    }
  };
  auto submit = [&](UINT start_frame, UINT frame_count) {
    for (UINT i = 0; i < frame_count; i++) {
      UINT slot = i % inflight;
      double start = now_ms();
      if (i >= inflight)
        wait_for_frame(slot);
      auto &t = timings[start_frame + i];
      p.context->Begin(t.disjoint.Get());
      p.context->End(t.begin.Get());
      base_state();
      double recording = now_ms();
      scene->frame(start_frame + i);
      t.api = now_ms() - recording;
      p.context->End(t.end.Get());
      p.context->End(t.disjoint.Get());
      p.context->End(done[slot].Get());
      p.context->Flush();
      t.frame = now_ms() - start;
    }
    wait_for_frame((frame_count - 1) % inflight);
  };
  if (warmup)
    submit(0, warmup);
  double start = now_ms();
  submit(warmup, frames);
  double completed = now_ms() - start;

  std::vector<double> api(frames), frame(frames), gpu(frames);
  for (UINT i = 0; i < frames; i++) {
    auto &t = timings[warmup + i];
    api[i] = t.api;
    frame[i] = t.frame;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT range{};
    UINT64 begin, end;
    read(t.disjoint.Get(), range);
    read(t.begin.Get(), begin);
    read(t.end.Get(), end);
    if (range.Disjoint || !range.Frequency || end <= begin)
      return printf("failed: invalid GPU timestamp range for frame %u\n", warmup + i), 1;
    gpu[i] = double(end - begin) * 1000.0 / double(range.Frequency);
  }
  if (scene->check)
    scene->check(warmup + frames - 1);
  printf("gpu samples %zu\n", gpu.size());
  printf("scene %s\n", scene->name);
  printf("api median %.3f p95 %.3f ms\n", percentile(api, 0.5), percentile(api, 0.95));
  printf("frame median %.3f p95 %.3f ms\n", percentile(frame, 0.5), percentile(frame, 0.95));
  printf("gpu median %.3f p95 %.3f ms\n", percentile(gpu, 0.5), percentile(gpu, 0.95));
  printf("first %.3f ms\n", timings.front().frame);
  printf("completed %.3f ms\n", completed);
  printf("D3D11_PERF_PROBE_OK %s\n", scene->name);
  return 0;
}
