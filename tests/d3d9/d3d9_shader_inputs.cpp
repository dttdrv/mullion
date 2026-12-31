// contract: what a game's vertex shader reads and which shader versions are made, as Source games draw.
// - a vertex shader's `dcl_usage v#` reads the declaration's element of that usage and usage index wherever the
//   declaration puts it, not the element at position # (Wine visual.c test_vshader_input, decl_twotexcrd_rightorder).
// - an input the declaration has no element for is still drawn, and reads zero (Wine visual.c test_vshader_input,
//   decl_nocolor: current AMD and Nvidia return zero).
// - vs_2_x and ps_2_x programs (version 2.1, what ps_2_a and ps_2_b compile to) are made and draw.
// - D3DRS_DEBUGMONITORTOKEN is accepted, as the retail runtime does.
// - slt and sge write 1.0 or 0.0, into a temporary or straight into an output.
// - a relative constant read names its address register's component: c[a0.y + 3] is not c[a0.x + 3].
// - ps_3_0's vPos is the pixel's position with D3D9's whole-number centres (pixel 10 reads 10.0).
// These are what Portal 2's own shaders use: its vertex shaders compare with slt/sge and skin through a0.x to a0.w,
// and most of its ps_3_0 programs read vPos.
#include "d3d9_check.hpp"
#include <d3d9.h>
#include <wrl/client.h>
#include <cstdio>

using Microsoft::WRL::ComPtr;

namespace {

const UINT kClient = 64;
const D3DCOLOR kClear = D3DCOLOR_XRGB(0, 0, 255);

// position, then a texture coordinate, then the colour: the colour is the third element
struct Vertex {
  float x, y, z;
  float u, v, s, t;
  D3DCOLOR colour;
};

const D3DVERTEXELEMENT9 kPositionTexcoordColour[] = {
    {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
    {0, 12, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
    {0, 28, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
    D3DDECL_END(),
};
// the same vertices with no colour element
const D3DVERTEXELEMENT9 kPositionOnly[] = {
    {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
    D3DDECL_END(),
};

// vs_2_0: dcl_position v0, dcl_color v1, dcl_texcoord v2, mov oPos, v0, mov oD0, v1. v1 is the colour although the
// declaration's second element is the texture coordinate
const DWORD kColourAtV1[] = {
    0xFFFE0200,                         // vs_2_0
    0x0200001F, 0x80000000, 0x900F0000, // dcl_position v0
    0x0200001F, 0x8000000A, 0x900F0001, // dcl_color v1
    0x0200001F, 0x80000005, 0x900F0002, // dcl_texcoord v2
    0x02000001, 0xC00F0000, 0x90E40000, // mov oPos, v0
    0x02000001, 0xD00F0000, 0x90E40001, // mov oD0, v1
    0x0000FFFF,
};
// vs_2_x: dcl_position v0, dcl_color v1, mov oPos, v0, add oD0, v1, c0. with no colour in the declaration v1 is zero,
// so the colour is c0
const DWORD kColourPlusC0[] = {
    0xFFFE0201,                                     // vs_2_x
    0x0200001F, 0x80000000, 0x900F0000,             // dcl_position v0
    0x0200001F, 0x8000000A, 0x900F0001,             // dcl_color v1
    0x02000001, 0xC00F0000, 0x90E40000,             // mov oPos, v0
    0x03000002, 0xD00F0000, 0x90E40001, 0xA0E40000, // add oD0, v1, c0
    0x0000FFFF,
};
// ps_2_0 and ps_2_x: dcl v0, mov oC0, v0
const DWORD kPassColour20[] = {
    0xFFFF0200, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0x800F0800, 0x90E40000, 0x0000FFFF,
};
const DWORD kPassColour2x[] = {
    0xFFFF0201, 0x0200001F, 0x80000000, 0x900F0000, 0x02000001, 0x800F0800, 0x90E40000, 0x0000FFFF,
};
// vs_2_0: slt r0, c0, c1, mov oD0, r0. with c0 (0, 1, 0, 0) and c1 (1, 0, 0, 0) the colour is (1, 0, 0, 0)
const DWORD kSlt[] = {
    0xFFFE0200,
    0x0200001F, 0x80000000, 0x900F0000,             // dcl_position v0
    0x0300000C, 0x800F0000, 0xA0E40000, 0xA0E40001, // slt r0, c0, c1
    0x02000001, 0xC00F0000, 0x90E40000,             // mov oPos, v0
    0x02000001, 0xD00F0000, 0x80E40000,             // mov oD0, r0
    0x0000FFFF,
};
// vs_2_0: sge oD0, c0, c1, straight into the output: (0, 1, 1, 1)
const DWORD kSgeToOutput[] = {
    0xFFFE0200,
    0x0200001F, 0x80000000, 0x900F0000,             // dcl_position v0
    0x0300000D, 0xD00F0000, 0xA0E40000, 0xA0E40001, // sge oD0, c0, c1
    0x02000001, 0xC00F0000, 0x90E40000,             // mov oPos, v0
    0x0000FFFF,
};
// vs_2_0: mova a0.xy, c2, mov oD0, c[a0.y + 3]. with c2 (0, 1, 0, 0) that is c4, where a0.x would read c3
const DWORD kRelativeY[] = {
    0xFFFE0200,
    0x0200001F, 0x80000000, 0x900F0000,             // dcl_position v0
    0x0200002E, 0xB0030000, 0xA0E40002,             // mova a0.xy, c2
    0x03000001, 0xD00F0000, 0xA0E42003, 0xB0550000, // mov oD0, c3[a0.y]
    0x02000001, 0xC00F0000, 0x90E40000,             // mov oPos, v0
    0x0000FFFF,
};
// vs_3_0 that writes the position alone, and a ps_3_0 whose colour is vPos.xyxy times c0
const DWORD kPosition30[] = {
    0xFFFE0300, 0x0200001F, 0x80000000, 0x900F0000, 0x0200001F, 0x80000000, 0xE00F0000,
    0x02000001, 0xE00F0000, 0x90E40000, 0x0000FFFF,
};
const DWORD kVPos[] = {
    0xFFFF0300,
    0x0200001F, 0x80000000, 0x90031000,             // dcl vPos.xy
    0x03000005, 0x800F0800, 0x90441000, 0xA0E40000, // mul oC0, vPos.xyxy, c0
    0x0000FFFF,
};

} // namespace

int
main() {
  unsigned wrong = 0, checks = 0;
  auto expect = [&](bool ok, const char *what) {
    checks++;
    if (!ok && wrong++ < 20)
      printf("wrong: %s\n", what);
  };

  WNDCLASSA window_class{0, DefWindowProcA, 0, 0, GetModuleHandleA(nullptr), nullptr, nullptr, nullptr, nullptr,
                         "d3d9_shader_inputs"};
  RegisterClassA(&window_class);
  RECT window_rect{0, 0, (LONG)kClient, (LONG)kClient};
  AdjustWindowRect(&window_rect, WS_OVERLAPPEDWINDOW, FALSE);
  HWND window = CreateWindowA("d3d9_shader_inputs", "d3d9_shader_inputs", WS_OVERLAPPEDWINDOW, 0, 0,
                              window_rect.right - window_rect.left, window_rect.bottom - window_rect.top, nullptr,
                              nullptr, window_class.hInstance, nullptr);
  if (!window) {
    printf("failed: no window\n");
    return 1;
  }
  ComPtr<IDirect3D9> d3d9;
  d3d9.Attach(Direct3DCreate9(D3D_SDK_VERSION));
  if (!d3d9) {
    printf("failed: Direct3DCreate9 made no object\n");
    return 1;
  }
  D3DPRESENT_PARAMETERS present{};
  present.BackBufferWidth = kClient;
  present.BackBufferHeight = kClient;
  present.BackBufferFormat = D3DFMT_X8R8G8B8;
  present.BackBufferCount = 1;
  present.SwapEffect = D3DSWAPEFFECT_DISCARD;
  present.hDeviceWindow = window;
  present.Windowed = TRUE;
  present.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  ComPtr<IDirect3DDevice9> device;
  CHECK(d3d9->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &present, &device));

  expect(SUCCEEDED(device->SetRenderState(D3DRS_DEBUGMONITORTOKEN, D3DDMT_ENABLE)),
         "SetRenderState(D3DRS_DEBUGMONITORTOKEN) was refused");
  CHECK(device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
  CHECK(device->SetRenderState(D3DRS_LIGHTING, FALSE));

  ComPtr<IDirect3DSurface9> back_buffer, readback;
  CHECK(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer));
  CHECK(device->CreateOffscreenPlainSurface(kClient, kClient, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &readback, nullptr));
  auto pixel = [&](UINT x, UINT y) -> D3DCOLOR {
    D3DLOCKED_RECT locked{};
    if (FAILED(device->GetRenderTargetData(back_buffer.Get(), readback.Get())) ||
        FAILED(readback->LockRect(&locked, nullptr, D3DLOCK_READONLY)))
      return 0xDEADBEEF;
    const DWORD *row = (const DWORD *)((const char *)locked.pBits + (size_t)y * locked.Pitch);
    const D3DCOLOR value = row[x] & 0x00FFFFFF;
    readback->UnlockRect();
    return value;
  };
  auto centre = [&]() { return pixel(kClient / 2, kClient / 2); };

  const D3DCOLOR red = D3DCOLOR_XRGB(255, 0, 0);
  const Vertex quad[] = {
      {-1.0f, -1.0f, 0.5f, 0.25f, 0.5f, 0.75f, 1.0f, red},
      {-1.0f, 1.0f, 0.5f, 0.25f, 0.5f, 0.75f, 1.0f, red},
      {1.0f, -1.0f, 0.5f, 0.25f, 0.5f, 0.75f, 1.0f, red},
      {1.0f, 1.0f, 0.5f, 0.25f, 0.5f, 0.75f, 1.0f, red},
  };

  ComPtr<IDirect3DVertexDeclaration9> with_colour, without_colour;
  CHECK(device->CreateVertexDeclaration(kPositionTexcoordColour, &with_colour));
  CHECK(device->CreateVertexDeclaration(kPositionOnly, &without_colour));
  {
    DWORD format = 0;
    CHECK(device->SetVertexDeclaration(without_colour.Get()));
    CHECK(device->GetFVF(&format));
    expect(format == D3DFVF_XYZ, "a position alone did not report D3DFVF_XYZ");
    ComPtr<IDirect3DStateBlock9> snapshot;
    CHECK(device->CreateStateBlock(D3DSBT_VERTEXSTATE, &snapshot));
    CHECK(device->SetVertexDeclaration(with_colour.Get()));
    CHECK(device->GetFVF(&format));
    expect(format == 0, "a declaration with more than a position reported an FVF");
    CHECK(snapshot->Apply());
    ComPtr<IDirect3DVertexDeclaration9> restored;
    CHECK(device->GetVertexDeclaration(&restored));
    expect(restored.Get() == without_colour.Get(), "a vertex state block replaced an explicit declaration");
  }
  ComPtr<IDirect3DVertexShader9> colour_at_v1, colour_plus_c0;
  ComPtr<IDirect3DPixelShader9> pass20, pass2x;
  CHECK(device->CreateVertexShader(kColourAtV1, &colour_at_v1));
  expect(SUCCEEDED(device->CreateVertexShader(kColourPlusC0, &colour_plus_c0)), "a vs_2_x program was refused");
  CHECK(device->CreatePixelShader(kPassColour20, &pass20));
  expect(SUCCEEDED(device->CreatePixelShader(kPassColour2x, &pass2x)), "a ps_2_x program was refused");

  auto draw = [&](IDirect3DVertexDeclaration9 *declaration, IDirect3DVertexShader9 *vs, IDirect3DPixelShader9 *ps) {
    device->Clear(0, nullptr, D3DCLEAR_TARGET, kClear, 1.0f, 0);
    device->BeginScene();
    device->SetVertexDeclaration(declaration);
    device->SetVertexShader(vs);
    device->SetPixelShader(ps);
    const HRESULT hr = device->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
    device->EndScene();
    return hr;
  };

  // the colour is the declaration's third element and the program reads it at v1
  expect(SUCCEEDED(draw(with_colour.Get(), colour_at_v1.Get(), pass20.Get())),
         "a draw whose dcl_color v1 is the declaration's third element was refused");
  D3DCOLOR got = centre();
  if (got != (red & 0x00FFFFFF))
    printf("  colour at v1: 0x%06lx\n", (unsigned long)got);
  expect(got == (red & 0x00FFFFFF), "dcl_color v1 did not read the declaration's COLOR0 element");

  // the same through ps_2_x
  if (pass2x) {
    expect(SUCCEEDED(draw(with_colour.Get(), colour_at_v1.Get(), pass2x.Get())), "a draw with a ps_2_x program failed");
    got = centre();
    if (got != (red & 0x00FFFFFF))
      printf("  ps_2_x: 0x%06lx\n", (unsigned long)got);
    expect(got == (red & 0x00FFFFFF), "a ps_2_x program did not draw the colour");
  }

  // no colour in the declaration: v1 reads zero, so the colour is c0's green
  if (colour_plus_c0) {
    const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    CHECK(device->SetVertexShaderConstantF(0, green, 1));
    expect(SUCCEEDED(draw(without_colour.Get(), colour_plus_c0.Get(), pass20.Get())),
           "a draw whose program declares an input the declaration lacks was refused");
    got = centre();
    if (got != 0x00FF00)
      printf("  missing input: 0x%06lx\n", (unsigned long)got);
    expect(got == 0x00FF00, "an input the declaration lacks did not read zero");
  }

  // slt into a temporary, and sge straight into an output
  {
    const float c01[8] = {0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    CHECK(device->SetVertexShaderConstantF(0, c01, 2));
    ComPtr<IDirect3DVertexShader9> slt, sge;
    CHECK(device->CreateVertexShader(kSlt, &slt));
    CHECK(device->CreateVertexShader(kSgeToOutput, &sge));
    expect(SUCCEEDED(draw(with_colour.Get(), slt.Get(), pass20.Get())), "a draw with slt was refused");
    got = centre();
    if (got != 0xFF0000)
      printf("  slt: 0x%06lx\n", (unsigned long)got);
    expect(got == 0xFF0000, "slt did not write (1, 0, 0, 0)");
    expect(SUCCEEDED(draw(with_colour.Get(), sge.Get(), pass20.Get())), "a draw with sge into oD0 was refused");
    got = centre();
    if (got != 0x00FFFF)
      printf("  sge: 0x%06lx\n", (unsigned long)got);
    expect(got == 0x00FFFF, "sge into oD0 did not write (0, 1, 1, 1)");
  }

  // c[a0.y + 3] reads the register a0.y addresses
  {
    const float table[12] = {0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f};
    CHECK(device->SetVertexShaderConstantF(2, table, 3));
    ComPtr<IDirect3DVertexShader9> relative;
    CHECK(device->CreateVertexShader(kRelativeY, &relative));
    expect(SUCCEEDED(draw(with_colour.Get(), relative.Get(), pass20.Get())), "a draw reading c[a0.y + 3] was refused");
    got = centre();
    if (got != 0x00FF00)
      printf("  c[a0.y + 3]: 0x%06lx\n", (unsigned long)got);
    expect(got == 0x00FF00, "c[a0.y + 3] did not read c4");

    // a second pass owns its def c4. it cannot replace the row the next indexed lookup needs.
    const DWORD local_c4[] = {
        0xFFFE0200,
        0x0200001F, 0x80000000, 0x900F0000,                                     // dcl_position v0
        0x05000051, 0xA00F0004, 0x3F800000, 0x00000000, 0x00000000, 0x3F800000, // def c4, 1, 0, 0, 1
        0x02000001, 0xC00F0000, 0x90E40000,                                     // mov oPos, v0
        0x02000001, 0xD00F0000, 0xA0E40004,                                     // mov oD0, c4
        0x0000FFFF,
    };
    ComPtr<IDirect3DVertexShader9> local;
    CHECK(device->CreateVertexShader(local_c4, &local));
    CHECK(draw(with_colour.Get(), local.Get(), pass20.Get()));
    expect(centre() == 0xFF0000, "a def did not set the local c4");
    float global[4];
    CHECK(device->GetVertexShaderConstantF(4, global, 1));
    expect(!memcmp(global, table + 8, sizeof(global)), "a def replaced the application c4");
    CHECK(draw(with_colour.Get(), relative.Get(), pass20.Get()));
    expect(centre() == 0x00FF00, "the next shader read the previous shader's def through a0.y");

    const DWORD indexed_c4[] = {
        0xFFFE0200,
        0x0200001F, 0x80000000, 0x900F0000,                                     // dcl_position v0
        0x05000051, 0xA00F0004, 0x3F800000, 0x00000000, 0x00000000, 0x3F800000, // def c4, 1, 0, 0, 1
        0x0200002E, 0xB0030000, 0xA0E40002,                                     // mova a0.xy, c2
        0x03000001, 0xD00F0000, 0xA0E42003, 0xB0550000,                         // mov oD0, c3[a0.y]
        0x02000001, 0xC00F0000, 0x90E40000,                                     // mov oPos, v0
        0x0000FFFF,
    };
    ComPtr<IDirect3DVertexShader9> indexed;
    CHECK(device->CreateVertexShader(indexed_c4, &indexed));
    CHECK(draw(with_colour.Get(), indexed.Get(), pass20.Get()));
    expect(centre() == 0xFF0000, "an indexed read missed the local c4");
    const float blue[] = {0, 0, 1, 1};
    CHECK(device->SetVertexShaderConstantF(4, blue, 1));
    CHECK(draw(with_colour.Get(), indexed.Get(), pass20.Get()));
    expect(centre() == 0xFF0000, "an API write replaced an indexed def");
    CHECK(device->GetVertexShaderConstantF(4, global, 1));
    expect(!memcmp(global, blue, sizeof(global)), "the local c4 hid the API write from Get");
    CHECK(draw(with_colour.Get(), relative.Get(), pass20.Get()));
    expect(centre() == 0x0000FF, "the next shader missed the API write made while c4 was local");
  }

  // vPos: pixel (10, 20) reads (10, 20), which c0 scales to the colour 10/255, 20/255
  {
    const float scale[4] = {1.0f / 255.0f, 1.0f / 255.0f, 0.0f, 0.0f};
    CHECK(device->SetPixelShaderConstantF(0, scale, 1));
    ComPtr<IDirect3DVertexShader9> position30;
    ComPtr<IDirect3DPixelShader9> vpos;
    CHECK(device->CreateVertexShader(kPosition30, &position30));
    CHECK(device->CreatePixelShader(kVPos, &vpos));
    expect(SUCCEEDED(draw(with_colour.Get(), position30.Get(), vpos.Get())), "a draw with a vPos program was refused");
    got = pixel(10, 20);
    if (got != 0x0A1400)
      printf("  vPos at (10, 20): 0x%06lx\n", (unsigned long)got);
    expect(got == 0x0A1400, "vPos at pixel (10, 20) is not (10, 20)");
  }

  device->SetVertexShader(nullptr);
  device->SetPixelShader(nullptr);

  // the last software constant lies in the second D3D11 buffer. distinguish it from both c3 and c4095.
  CHECK(d3d9->CreateDevice(0, D3DDEVTYPE_HAL, window, D3DCREATE_SOFTWARE_VERTEXPROCESSING, &present, &device));
  CHECK(device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE));
  CHECK(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back_buffer));
  CHECK(device->CreateOffscreenPlainSurface(kClient, kClient, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &readback, nullptr));
  CHECK(device->CreateVertexDeclaration(kPositionOnly, &without_colour));
  ComPtr<IDirect3DVertexShader9> relative;
  CHECK(device->CreateVertexShader(kRelativeY, &relative));
  CHECK(device->CreatePixelShader(kPassColour20, &pass20));
  D3DCAPS9 caps{};
  CHECK(device->GetDeviceCaps(&caps));
  expect(caps.MaxVertexShaderConst == 8192, "a software device did not report 8192 float registers");
  const float address[] = {0, 8188, 0, 0};
  const float low[] = {1, 0, 0, 1};
  const float high[] = {0, 1, 0, 1};
  CHECK(device->SetVertexShaderConstantF(2, address, 1));
  CHECK(device->SetVertexShaderConstantF(3, low, 1));
  CHECK(device->SetVertexShaderConstantF(4095, low, 1));
  CHECK(device->SetVertexShaderConstantF(8191, high, 1));
  expect(device->SetVertexShaderConstantF(8192, low, 1) == D3DERR_INVALIDCALL, "the software device accepted c8192");
  CHECK(draw(without_colour.Get(), relative.Get(), pass20.Get()));
  expect(centre() == 0x00FF00, "a relative read of c8191 returned the wrong colour");
  printf("%s: %u wrong of %u checks\n", wrong ? "failed" : "passed", wrong, checks);
  return wrong ? 1 : 0;
}
