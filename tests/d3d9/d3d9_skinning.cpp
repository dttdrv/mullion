// contract: DrawIndexedPrimitive uses the signed base vertex and the declared stream offset. UBYTE4 indices
// address float constant rows while UBYTE4N weights are divided by 255 (Microsoft Learn, D3DDECLTYPE,
// IDirect3DDevice9::DrawIndexedPrimitive, IDirect3DVertexBuffer9::Lock). A later draw must see an earlier
// depth write, and a pixel shader sampling the former render target must see the completed colour pass.
#include "d3d9_frame.hpp"
#include <d3dcompiler.h>

using Microsoft::WRL::ComPtr;
using namespace d3d9_test;

static const char program[] = R"hlsl(
float4 rows[6] : register(c0);
float4 shift : register(c6);
float4 colour : register(c0);
struct V { float4 p : POSITION; float2 uv : TEXCOORD0; };
float3 bone(float4 p, int i) {
  return float3(dot(p, rows[i]), dot(p, rows[i+1]), dot(p, rows[i+2]));
}
V skin(float4 p : POSITION, float4 ids : BLENDINDICES, float4 weights : BLENDWEIGHT) {
  V v;
  v.p = float4(bone(p, ids.x) * weights.x + bone(p, ids.y) * weights.y, 1) + shift;
  v.uv = 0;
  return v;
}
V fixedRows(float4 p : POSITION, float4 weights : BLENDWEIGHT) {
  V v;
  v.p = float4(bone(p, 0) * weights.x + bone(p, 3) * weights.y, 1) + shift;
  v.uv = 0;
  return v;
}
V quad(float4 p : POSITION) {
  V v;
  v.p = float4(p.xy * shift.w + shift.xy, shift.z, 1);
  v.uv = v.p.xy * float2(0.5, -0.5) + 0.5 + 0.5 / 64;
  return v;
}
float4 solid() : COLOR { return colour; }
sampler2D image : register(s0);
float4 composite(float2 uv : TEXCOORD0) : COLOR { return tex2D(image, uv); }
)hlsl";

int
main() {
  Frame frame;
  if (!frame.create("d3d9_skinning"))
    return printf("failed: no frame\n"), 1;
  auto d = frame.device();
  ComPtr<IDirect3DVertexShader9> skin, fixed, quad;
  ComPtr<IDirect3DPixelShader9> solid, composite;
  auto compile = [&](const char *entry, auto &out) -> HRESULT {
    constexpr bool vertex = std::is_same_v<decltype(out), ComPtr<IDirect3DVertexShader9> &>;
    ComPtr<ID3DBlob> code, errors;
    auto hr = D3DCompile(program, sizeof(program) - 1, nullptr, nullptr, nullptr, entry,
                         vertex ? "vs_3_0" : "ps_3_0", 0, 0, &code, &errors);
    if (FAILED(hr)) {
      if (errors)
        printf("%s\n", (const char *)errors->GetBufferPointer());
      return hr;
    }
    auto tokens = (const DWORD *)code->GetBufferPointer();
    if constexpr (vertex)
      return d->CreateVertexShader(tokens, &out);
    else
      return d->CreatePixelShader(tokens, &out);
  };
  CHECK(compile("skin", skin));
  CHECK(compile("fixedRows", fixed));
  CHECK(compile("quad", quad));
  CHECK(compile("solid", solid));
  CHECK(compile("composite", composite));
  ComPtr<IDirect3DSurface9> back, surface;
  ComPtr<IDirect3DTexture9> scene;
  CHECK(d->GetRenderTarget(0, &back));
  CHECK(d->CreateTexture(64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &scene, nullptr));
  CHECK(scene->GetSurfaceLevel(0, &surface));
  struct Vertex {
    float x, y, z;
    BYTE ids[4], weights[4];
  };
  const D3DVERTEXELEMENT9 elements[] = {
      {0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0},
      {0, 12, D3DDECLTYPE_UBYTE4, 0, D3DDECLUSAGE_BLENDINDICES, 0},
      {0, 16, D3DDECLTYPE_UBYTE4N, 0, D3DDECLUSAGE_BLENDWEIGHT, 0}, D3DDECL_END()};
  ComPtr<IDirect3DVertexDeclaration9> decl;
  CHECK(d->CreateVertexDeclaration(elements, &decl));
  CHECK(d->SetVertexDeclaration(decl.Get()));
  ComPtr<IDirect3DVertexBuffer9> vb;
  ComPtr<IDirect3DIndexBuffer9> ib;
  const WORD indices[] = {0, 1, 2, 2, 1, 3, 1, 2, 3, 3, 2, 4};
  CHECK(d->CreateIndexBuffer(sizeof(indices), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr));
  void *data;
  CHECK(ib->Lock(0, sizeof(indices), &data, 0));
  memcpy(data, indices, sizeof(indices));
  CHECK(ib->Unlock());
  CHECK(d->SetIndices(ib.Get()));
  CHECK(d->CreateVertexBuffer(8 * sizeof(Vertex), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr));
  CHECK(d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
  const float red[] = {1, 0, 0, 1}, green[] = {0, 1, 0, 1}, blue[] = {0, 0, 1, 1}, yellow[] = {1, 1, 0, 1};
  unsigned wrong = 0, checks = 0;
  // Two frames per change: fixed dp4s, indexed rows, negative base, displaced stream, disjoint append,
  // split palette update. The last pair moves just the animated geometry out of the viewport.
  for (unsigned n = 0; n < 14; n++) {
    const unsigned mode = n / 2;
    const bool right = n % 2, absent = mode == 6;
    const UINT offset = mode >= 3 && (mode == 3 || right) ? 4 * sizeof(Vertex) : 0;
    const bool append = mode >= 4 && right;
    Vertex vertices[4]{};
    for (unsigned i = 0; i < 4; i++)
      vertices[i] = {i & 1 ? 1.f : -1.f, i & 2 ? 1.f : -1.f, 0.25f, {0, 3}, {85, 170}};
    CHECK(vb->Lock(offset, sizeof(vertices), &data, append ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD));
    memcpy(data, vertices, sizeof(vertices));
    CHECK(vb->Unlock());
    CHECK(d->SetStreamSource(0, vb.Get(), offset, sizeof(Vertex)));
    // 1/3 of the first translation and 2/3 of the second put the centre at +/-0.5, radius 0.125.
    const float x = absent ? 2.f : right ? 0.5f : -0.5f;
    const float palette[6][4] = {{0.125f, 0, 0, x - 0.5f}, {0, 0.125f, 0, 0}, {0, 0, 1, 0},
                                 {0.125f, 0, 0, x + 0.25f}, {0, 0.125f, 0, 0}, {0, 0, 1, 0}};
    CHECK(d->SetVertexShaderConstantF(0, palette[0], mode >= 5 ? 3 : 6));
    if (mode >= 5) {
      CHECK(d->SetVertexShaderConstantF(3, palette[3], 3));
    }
    auto draw = [&](IDirect3DVertexShader9 *vs, const float *colour, float dx, float dy, float z, float w) -> HRESULT {
      const float shift[] = {dx, dy, z, w};
      CHECK(d->SetVertexShaderConstantF(6, shift, 1));
      CHECK(d->SetVertexShader(vs));
      CHECK(d->SetPixelShader(colour ? solid.Get() : composite.Get()));
      if (colour) {
        CHECK(d->SetPixelShaderConstantF(0, colour, 1));
      }
      return d->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, mode >= 2 ? -1 : 0, mode >= 2, 4, mode >= 2 ? 6 : 0, 2);
    };
    auto animated = mode ? skin.Get() : fixed.Get();
    CHECK(d->SetRenderTarget(0, surface.Get()));
    CHECK(d->SetRenderState(D3DRS_ZENABLE, TRUE));
    CHECK(d->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1, 0));
    CHECK(d->BeginScene());
    CHECK(draw(animated, blue, 0, -0.5f, 0, 0));
    CHECK(draw(animated, green, 0, 0, 0, 0));
    // A red quad behind the mesh should surround it, not replace it.
    CHECK(draw(quad.Get(), red, right ? 0.5f : -0.5f, 0, 0.75f, 0.25f));
    CHECK(draw(quad.Get(), yellow, 0, 0.5f, 0.5f, 0.125f));
    CHECK(d->SetRenderTarget(0, back.Get()));
    CHECK(d->SetRenderState(D3DRS_ZENABLE, FALSE));
    CHECK(d->SetTexture(0, scene.Get()));
    CHECK(draw(quad.Get(), nullptr, 0, 0, 0, 1));
    CHECK(d->SetTexture(0, nullptr));
    CHECK(draw(quad.Get(), blue, -0.75f, 0.75f, 0, 0.125f));
    CHECK(d->EndScene());
    if (!frame.read())
      return printf("failed: readback\n"), 1;
    auto check = [&](UINT px, UINT py, DWORD expected) {
      checks++;
      if (auto got = frame.pixel(px, py); got != expected && wrong++ < 12)
        printf("wrong: frame %u at %u,%u got %06lx want %06lx\n", n, px, py, got, expected);
    };
    UINT cx = right ? 48 : 16;
    for (int delta = -3; delta <= 3; delta++) {
      check(cx + delta, 32, absent ? 0xff0000 : 0x00ff00);
      check(cx, 48 + delta, absent ? 0 : 0x0000ff);
    }
    check(cx + 6, 32, 0xff0000);
    check(64 - cx, 32, 0);
    check(32, 16, 0xffff00);
    check(8, 8, 0x0000ff);
    CHECK(d->Present(nullptr, nullptr, nullptr, nullptr));
  }
  printf("%s: %u wrong of %u checks\n", wrong ? "failed" : "passed", wrong, checks);
  return wrong ? 1 : 0;
}
