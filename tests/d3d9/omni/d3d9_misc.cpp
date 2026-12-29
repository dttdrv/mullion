#include <windows.h>
#include <d3d9.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>

static int failures = 0;
static IDirect3DDevice9 *device;

static void
check(const char *name, bool ok) {
  printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
  failures += !ok;
}

static DWORD
read(IDirect3DSurface9 *s, int x, int y) {
  D3DLOCKED_RECT lr;
  DWORD value = 0xDEADBEEF;
  if (SUCCEEDED(s->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
    value = ((DWORD *)((char *)lr.pBits + y * lr.Pitch))[x];
    s->UnlockRect();
  }
  return value;
}

static HWND
window(HINSTANCE instance, const wchar_t *title) {
  return CreateWindowW(L"d3d9_misc", title, WS_OVERLAPPEDWINDOW, 0, 0, 128, 128, nullptr, nullptr, instance, nullptr);
}

int WINAPI
WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
  WNDCLASSW wc = {};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = instance;
  wc.lpszClassName = L"d3d9_misc";
  RegisterClassW(&wc);
  HWND hwnd = window(instance, L"d3d9_misc");

  IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
  D3DPRESENT_PARAMETERS pp = {};
  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_COPY;
  pp.BackBufferWidth = 64;
  pp.BackBufferHeight = 64;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.hDeviceWindow = hwnd;
  if (!d3d || FAILED(d3d->CreateDevice(0, D3DDEVTYPE_HAL, hwnd, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device))) {
    printf("FAIL: device creation\n");
    return 1;
  }

  DWORD passes = 0;
  check("ValidateDevice", device->ValidateDevice(&passes) == D3D_OK && passes == 1);
  D3DCLIPSTATUS9 status = {D3DCS_LEFT, D3DCS_ALL}, got_status = {};
  // clip status belongs to software vertex processing (IDirect3DDevice9::SetClipStatus).
  check("hardware rejects SetClipStatus", device->SetClipStatus(&status) == D3DERR_INVALIDCALL);
  check("hardware rejects GetClipStatus", device->GetClipStatus(&got_status) == D3DERR_INVALIDCALL);
  PALETTEENTRY palette[256] = {}, got_palette[256] = {};
  for (auto &e : palette)
    e.peFlags = 0xff;
  palette[7] = {1, 2, 3, 0xff};
  UINT current = 0;
  check("select unwritten palette", device->SetCurrentTexturePalette(3) == D3D_OK &&
                                        device->GetPaletteEntries(3, got_palette) == D3D_OK);
  bool white = true;
  for (const auto &entry : got_palette)
    white &= entry.peRed == 255 && entry.peGreen == 255 && entry.peBlue == 255 && entry.peFlags == 255;
  check("unwritten entries default to white", white);
  check("palette past the last index fails", device->SetCurrentTexturePalette(65536) == D3DERR_INVALIDCALL &&
                                                device->GetCurrentTexturePalette(&current) == D3D_OK && current == 3);
  palette[8].peFlags = 4;
  // a palette entry with alpha below 0xff is refused only by a device without D3DPTEXTURECAPS_ALPHAPALETTE
  // (IDirect3DDevice9::SetPaletteEntries); one that reports it, as DXVK's does, takes it
  D3DCAPS9 caps = {};
  device->GetDeviceCaps(&caps);
  const bool alpha_palette = (caps.TextureCaps & D3DPTEXTURECAPS_ALPHAPALETTE) != 0;
  check("translucent palette as the caps say",
        (device->SetPaletteEntries(4, palette) == D3D_OK) == alpha_palette);
  palette[8].peFlags = 0xff;
  device->SetPaletteEntries(3, palette);
  device->SetCurrentTexturePalette(3);
  device->GetPaletteEntries(3, got_palette);
  device->GetCurrentTexturePalette(&current);
  check("palette round trip", current == 3 && got_palette[7].peGreen == 2);
  IDirect3DSurface9 *dxt = nullptr;
  device->CreateOffscreenPlainSurface(8, 8, D3DFMT_DXT1, D3DPOOL_DEFAULT, &dxt, nullptr);
  RECT block = {4, 0, 8, 4}, partial = {2, 0, 4, 4};
  check("DXT1 fill of a partial block fails", dxt && device->ColorFill(dxt, &partial, 0xFFFF0000) == D3DERR_INVALIDCALL);
  D3DLOCKED_RECT dxt_lr = {};
  if (dxt && device->ColorFill(dxt, &block, 0xFFFF0000) == D3D_OK && SUCCEEDED(dxt->LockRect(&dxt_lr, nullptr, D3DLOCK_READONLY))) {
    const WORD *words = reinterpret_cast<const WORD *>((const char *)dxt_lr.pBits + 8);
    check("DXT1 fill writes solid red blocks", words[0] == 0xF800 && words[1] == 0xF800 && words[2] == 0 && words[3] == 0);
    dxt->UnlockRect();
  } else {
    check("DXT1 fill writes solid red blocks", false);
  }
  if (dxt)
    dxt->Release();
  device->SetNPatchMode(2.5f);
  check("N-patch mode round trip", device->GetNPatchMode() == 2.5f);

  // GDI drawing through GetDC lands in the surface
  IDirect3DSurface9 *sys = nullptr;
  device->CreateOffscreenPlainSurface(16, 16, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
  HDC dc = nullptr;
  check("GetDC", SUCCEEDED(sys->GetDC(&dc)) && dc);
  D3DLOCKED_RECT lr;
  check("locking during GetDC fails", sys->LockRect(&lr, nullptr, 0) == D3DERR_INVALIDCALL);
  RECT rect = {4, 4, 8, 8};
  HBRUSH brush = CreateSolidBrush(RGB(0x10, 0x20, 0x30));
  FillRect(dc, &rect, brush);
  check("ReleaseDC", sys->ReleaseDC(dc) == D3D_OK);
  check("GDI fill is visible", (read(sys, 5, 5) & 0xFFFFFF) == 0x102030 && (read(sys, 1, 1) & 0xFFFFFF) == 0);

  IDirect3DSurface9 *rt = nullptr, *rt_sys = nullptr;
  device->CreateRenderTarget(16, 16, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr);
  device->CreateOffscreenPlainSurface(16, 16, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &rt_sys, nullptr);
  dc = nullptr;
  check("GetDC rejects a non-lockable target", rt && rt->GetDC(&dc) == D3DERR_INVALIDCALL && !dc);
  IDirect3DSurface9 *lockable = nullptr;
  check("create a lockable render target",
        device->CreateRenderTarget(16, 16, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, TRUE, &lockable, nullptr) == D3D_OK);
  if (lockable) {
    check("GetDC on a lockable target", device->ColorFill(lockable, nullptr, 0xFF012345) == D3D_OK &&
                                            lockable->GetDC(&dc) == D3D_OK && dc);
    if (dc) {
      check("fill the lockable target", FillRect(dc, &rect, brush) != 0);
      check("release the target DC", lockable->ReleaseDC(dc) == D3D_OK);
    }
    check("GDI fill reaches only its rectangle", device->GetRenderTargetData(lockable, rt_sys) == D3D_OK &&
                                                    (read(rt_sys, 5, 5) & 0xFFFFFF) == 0x102030 &&
                                                    (read(rt_sys, 1, 1) & 0xFFFFFF) == 0x012345);
    lockable->Release();
  }
  DeleteObject(brush);

  // YUY2 video frames reach RGB targets through StretchRect
  check("YUY2 converts to X8R8G8B8",
        d3d->CheckDeviceFormatConversion(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_YUY2, D3DFMT_X8R8G8B8) == D3D_OK);
  IDirect3DSurface9 *yuy2 = nullptr;
  device->CreateOffscreenPlainSurface(16, 16, D3DFMT_YUY2, D3DPOOL_DEFAULT, &yuy2, nullptr);
  D3DLOCKED_RECT yuv_lr = {};
  if (yuy2 && SUCCEEDED(yuy2->LockRect(&yuv_lr, nullptr, 0))) {
    // BT.601 red: Y 81, U 90, V 240
    for (int y = 0; y < 16; y++)
      for (int x = 0; x < 8; x++)
        ((DWORD *)((BYTE *)yuv_lr.pBits + y * yuv_lr.Pitch))[x] = 81 | 90 << 8 | 81 << 16 | 240u << 24;
    yuy2->UnlockRect();
  }
  device->ColorFill(rt, nullptr, 0xFF000000);
  check("StretchRect from YUY2", yuy2 && device->StretchRect(yuy2, nullptr, rt, nullptr, D3DTEXF_LINEAR) == D3D_OK);
  device->GetRenderTargetData(rt, rt_sys);
  DWORD red = read(rt_sys, 8, 8);
  check("YUY2 red arrives as red", ((red >> 16) & 0xFF) >= 0xF0 && ((red >> 8) & 0xFF) <= 0x08 && (red & 0xFF) <= 0x08);
  if (yuy2)
    yuy2->Release();

  // the front buffer holds the last presented frame
  IDirect3DSurface9 *front = nullptr;
  device->CreateOffscreenPlainSurface(64, 64, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &front, nullptr);
  device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF00FF00, 1.0f, 0);
  device->Present(nullptr, nullptr, nullptr, nullptr);
  check("GetFrontBufferData", device->GetFrontBufferData(0, front) == D3D_OK);
  check("front buffer after the first present", (read(front, 10, 10) & 0xFFFFFF) == 0x00FF00);
  device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFFFF0000, 1.0f, 0);
  device->Present(nullptr, nullptr, nullptr, nullptr);
  device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF0000FF, 1.0f, 0);
  device->GetFrontBufferData(0, front);
  check("front buffer ignores the frame being drawn", (read(front, 10, 10) & 0xFFFFFF) == 0xFF0000);

  // Present rects: the back buffer's right half fills the window, then the whole back buffer the left half
  RECT client;
  GetClientRect(hwnd, &client);
  RECT left_half = {0, 0, 32, 64}, right_half = {32, 0, 64, 64}, window_left = {0, 0, client.right / 2, client.bottom};
  IDirect3DSurface9 *bb = nullptr;
  device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
  device->ColorFill(bb, &left_half, 0xFFFF0000);
  device->ColorFill(bb, &right_half, 0xFF00FF00);
  check("Present source rect", device->Present(&right_half, nullptr, nullptr, nullptr) == D3D_OK &&
                                   device->GetFrontBufferData(0, front) == D3D_OK &&
                                   (read(front, 10, 10) & 0xFFFFFF) == 0x00FF00);
  check("change the right half", device->ColorFill(bb, &right_half, 0xFF0000FF) == D3D_OK);
  check("Present destination rect", device->Present(nullptr, &window_left, nullptr, nullptr) == D3D_OK &&
                                        device->GetFrontBufferData(0, front) == D3D_OK &&
                                        (read(front, 5, 10) & 0xFFFFFF) == 0xFF0000 &&
                                        (read(front, 25, 10) & 0xFFFFFF) == 0x0000FF &&
                                        (read(front, 60, 10) & 0xFFFFFF) == 0x00FF00);
  bb->Release();

  // an additional swap chain presents into its own window
  HWND second = window(instance, L"d3d9_misc second");
  D3DPRESENT_PARAMETERS pp2 = pp;
  pp2.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp2.hDeviceWindow = second;
  pp2.BackBufferWidth = 32;
  pp2.BackBufferHeight = 32;
  IDirect3DSwapChain9 *chain = nullptr;
  check("CreateAdditionalSwapChain", SUCCEEDED(device->CreateAdditionalSwapChain(&pp2, &chain)) && chain);
  check("additional chains aren't counted", device->GetNumberOfSwapChains() == 1);
  if (chain) {
    IDirect3DSurface9 *bb = nullptr, *bb_sys = nullptr;
    chain->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb);
    D3DSURFACE_DESC desc = {};
    bb->GetDesc(&desc);
    check("additional back buffer size", desc.Width == 32 && desc.Height == 32);
    device->ColorFill(bb, nullptr, 0xFF123456);
    device->CreateOffscreenPlainSurface(32, 32, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &bb_sys, nullptr);
    device->GetRenderTargetData(bb, bb_sys);
    check("additional back buffer renders", (read(bb_sys, 3, 3) & 0xFFFFFF) == 0x123456);
    check("DISCARD rejects a source rectangle", chain->Present(&rect, nullptr, nullptr, nullptr, 0) == D3DERR_INVALIDCALL);
    check("DISCARD rejects a destination rectangle",
          chain->Present(nullptr, &rect, nullptr, nullptr, 0) == D3DERR_INVALIDCALL);
    check("additional chain presents", chain->Present(nullptr, nullptr, nullptr, nullptr, 0) == D3D_OK);
    check("Present into another window", device->Present(nullptr, nullptr, second, nullptr) == D3D_OK);
    check("Present into a destroyed window fails",
          device->Present(nullptr, nullptr, (HWND)(ULONG_PTR)0xDEAD0, nullptr) == D3DERR_INVALIDCALL);
    bb_sys->Release();
    bb->Release();
    chain->Release();
  }

  // a 10-bit back buffer's front buffer still reads back as A8R8G8B8
  D3DPRESENT_PARAMETERS pp10 = pp2;
  pp10.BackBufferFormat = D3DFMT_A2R10G10B10;
  IDirect3DSwapChain9 *chain10 = nullptr;
  if (SUCCEEDED(device->CreateAdditionalSwapChain(&pp10, &chain10))) {
    IDirect3DSurface9 *bb10 = nullptr, *front10 = nullptr;
    chain10->GetBackBuffer(0, D3DBACKBUFFER_TYPE_MONO, &bb10);
    device->ColorFill(bb10, nullptr, 0xFF00FF00);
    chain10->Present(nullptr, nullptr, nullptr, nullptr, 0);
    device->CreateOffscreenPlainSurface(32, 32, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &front10, nullptr);
    check("10-bit front buffer", chain10->GetFrontBufferData(front10) == D3D_OK &&
                                     (read(front10, 3, 3) & 0xFFFFFF) == 0x00FF00);
    front10->Release();
    bb10->Release();
    chain10->Release();
  } else {
    check("10-bit swap chain", false);
  }

  // ProcessVertices transforms to screen space and lights on the CPU
  struct In {
    float x, y, z, nx, ny, nz;
    DWORD color;
  } in[2] = {{0, 0, 0.5f, 0, 0, -1, 0xFF336699}, {1, 1, 0.5f, 0, 0, -1, 0xFFC04060}};
  struct Out {
    float x, y, z, rhw;
    DWORD color;
  } out[2] = {};
  IDirect3DVertexBuffer9 *src_vb = nullptr, *dst_vb = nullptr;
  device->CreateVertexBuffer(sizeof(in), 0, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE, D3DPOOL_MANAGED, &src_vb, nullptr);
  device->CreateVertexBuffer(sizeof(out), 0, D3DFVF_XYZRHW | D3DFVF_DIFFUSE, D3DPOOL_SYSTEMMEM, &dst_vb, nullptr);
  void *data = nullptr;
  src_vb->Lock(0, 0, &data, 0);
  memcpy(data, in, sizeof(in));
  src_vb->Unlock();
  device->SetStreamSource(0, src_vb, 0, sizeof(In));
  device->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE);
  device->SetRenderState(D3DRS_LIGHTING, FALSE);
  check("ProcessVertices", device->ProcessVertices(0, 0, 2, dst_vb, nullptr, 0) == D3D_OK);
  dst_vb->Lock(0, 0, &data, D3DLOCK_READONLY);
  memcpy(out, data, sizeof(out));
  dst_vb->Unlock();
  check("ProcessVertices screen position", out[0].x == 32 && out[0].y == 32 && out[0].z == 0.5f && out[0].rhw == 1 &&
                                               out[1].x == 64 && out[1].y == 0);
  check("ProcessVertices unlit color", out[0].color == 0xFF336699);
  D3DMATRIX projection{};
  check("read projection", device->GetTransform(D3DTS_PROJECTION, &projection) == D3D_OK);
  D3DMATRIX shifted = projection;
  shifted._41 = 4;
  shifted._44 = 2;
  check("a clipped vertex stays in projection space",
        device->SetRenderState(D3DRS_CLIPPING, TRUE) == D3D_OK &&
        device->SetTransform(D3DTS_PROJECTION, &shifted) == D3D_OK &&
        device->ProcessVertices(0, 0, 1, dst_vb, nullptr, 0) == D3D_OK);
  if (SUCCEEDED(dst_vb->Lock(0, sizeof(out), &data, D3DLOCK_READONLY))) {
    memcpy(out, data, sizeof(out));
    check("clipped position retains w", SUCCEEDED(dst_vb->Unlock()) && out[0].x == 4 && out[0].y == 0 &&
                                             out[0].z == 0.5f && out[0].rhw == 2);
  } else {
    check("read clipped position", false);
  }
  check("restore projection", device->SetTransform(D3DTS_PROJECTION, &projection) == D3D_OK);
  D3DLIGHT9 light = {};
  light.Type = D3DLIGHT_DIRECTIONAL;
  light.Diffuse = {1, 0, 0, 1};
  light.Direction = {0, 0, 1};
  device->SetLight(0, &light);
  device->LightEnable(0, TRUE);
  device->SetRenderState(D3DRS_LIGHTING, TRUE);
  device->SetRenderState(D3DRS_DIFFUSEMATERIALSOURCE, D3DMCS_MATERIAL);
  D3DMATERIAL9 material = {};
  material.Diffuse = {0.5f, 1, 1, 1};
  device->SetMaterial(&material);
  device->ProcessVertices(0, 0, 1, dst_vb, nullptr, 0);
  dst_vb->Lock(0, 0, &data, D3DLOCK_READONLY);
  memcpy(out, data, sizeof(out));
  dst_vb->Unlock();
  check("ProcessVertices lighting", out[0].color == 0xFF800000);

  // with a vertex shader, which runs on the GPU: mad oPos, v0, c0, c1; mov oD0, c2; mov oT0, v0
  static const DWORD vs_code[] = {
      0xFFFE0101, 0x0000001F, 0x80000000, 0x900F0000, 0x0000001F, 0x8000000A, 0x900F0001,
      0x00000004, 0xC00F0000, 0x90E40000, 0xA0E40000, 0xA0E40001, 0x00000001, 0xD00F0000, 0xA0E40002,
      0x00000001, 0xE00F0000, 0x90E40000, 0x0000FFFF,
  };
  IDirect3DVertexShader9 *vs = nullptr;
  check("ProcessVertices shader", device->CreateVertexShader(vs_code, &vs) == D3D_OK &&
                                     device->SetVertexShader(vs) == D3D_OK);
  const float vs_consts[] = {1, 1, 1, 1, 0.5f, 0, 0, 0, 0.5f, 0.25f, 1, 1};
  check("ProcessVertices constants", device->SetVertexShaderConstantF(0, vs_consts, 3) == D3D_OK);
  struct OutTex {
    float x, y, z, rhw;
    DWORD color;
    float u, v;
  } out_tex[2] = {};
  IDirect3DVertexBuffer9 *tex_vb = nullptr;
  check("ProcessVertices destination",
        device->CreateVertexBuffer(sizeof(out_tex), 0, D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1,
                                   D3DPOOL_SYSTEMMEM, &tex_vb, nullptr) == D3D_OK);
  auto read_output = [&](IDirect3DVertexBuffer9 *buffer) {
    if (!buffer || FAILED(buffer->Lock(0, sizeof(out_tex), &data, D3DLOCK_READONLY)))
      return false;
    memcpy(out_tex, data, sizeof(out_tex));
    return SUCCEEDED(buffer->Unlock());
  };
  check("ProcessVertices rejects a destination without the written texture coordinate",
        vs && device->ProcessVertices(1, 0, 1, dst_vb, nullptr, 0) == D3DERR_INVALIDCALL);
  if (SUCCEEDED(dst_vb->Lock(0, sizeof(out), &data, D3DLOCK_READONLY))) {
    const bool intact = !memcmp(data, out, sizeof(out));
    check("a missing shader output leaves the destination intact", SUCCEEDED(dst_vb->Unlock()) && intact);
  } else {
    check("read the rejected destination", false);
  }
  check("apply the viewport only to shader outputs inside the frustum",
        vs && device->ProcessVertices(0, 0, 2, tex_vb, nullptr, 0) == D3D_OK && read_output(tex_vb) &&
        out_tex[0].x == 48 && out_tex[0].y == 32 && out_tex[1].x == 1.5f && out_tex[1].y == 1 &&
        out_tex[1].z == 0.5f && out_tex[1].rhw == 1);
  check("disable clipping before reading an offscreen position", device->SetRenderState(D3DRS_CLIPPING, FALSE) == D3D_OK);
  check("ProcessVertices with a vertex shader", vs && device->ProcessVertices(1, 0, 1, tex_vb, nullptr, 0) == D3D_OK);
  check("ProcessVertices shader readback", read_output(tex_vb));
  char vs_name[160];
  snprintf(vs_name, sizeof(vs_name), "vertex shader ProcessVertices output (%g %g %g %g %08lx %g %g)", out_tex[0].x,
           out_tex[0].y, out_tex[0].z, out_tex[0].rhw, (unsigned long)out_tex[0].color, out_tex[0].u, out_tex[0].v);
  // source vertex 1 is (1, 1, 0.5): clip (1.5, 1, 0.5, 1) on the 64x64 viewport
  check(vs_name, out_tex[0].x == 80 && out_tex[0].y == 0 && out_tex[0].z == 0.5f && out_tex[0].rhw == 1 &&
                     out_tex[0].color == 0xFF8040FF && out_tex[0].u == 1 && out_tex[0].v == 1);
  check("ProcessVertices source bounds", device->ProcessVertices(1, 0, 2, tex_vb, nullptr, 0) == D3DERR_INVALIDCALL);
  check("ProcessVertices destination bounds", device->ProcessVertices(0, 1, 2, tex_vb, nullptr, 0) == D3DERR_INVALIDCALL);

  const D3DVERTEXELEMENT9 elements[] = {
      {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0},
      {0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
      {0, 20, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
      D3DDECL_END(),
  };
  IDirect3DVertexDeclaration9 *output = nullptr;
  check("ProcessVertices output declaration", device->CreateVertexDeclaration(elements, &output) == D3D_OK);
  const float changed[] = {-0.5f, 0, 0, 1, 0, 1, 0.5f, 1};
  check("ProcessVertices changed constants and destination offset",
        device->SetVertexShaderConstantF(1, changed, 2) == D3D_OK && output &&
        device->ProcessVertices(0, 1, 1, tex_vb, output, 0) == D3D_OK && read_output(tex_vb) &&
        out_tex[0].x == 80 && out_tex[0].color == 0xFF8040FF && out_tex[1].x == 24 && out_tex[1].y == 32 &&
        out_tex[1].z == 0.25f && out_tex[1].rhw == 0.5f && out_tex[1].color == 0xFF00FF80 &&
        out_tex[1].u == 0 && out_tex[1].v == 0);

  const DWORD position30[] = {
      0xFFFE0300, 0x0200001F, 0x80000000, 0x900F0000, 0x0200001F, 0x80000000, 0xE00F0000,
      0x02000001, 0xE00F0000, 0x90E40000, 0x0000FFFF,
  };
  IDirect3DVertexShader9 *vs30 = nullptr;
  check("ProcessVertices vs_3_0 requires a declaration",
        device->CreateVertexShader(position30, &vs30) == D3D_OK && device->SetVertexShader(vs30) == D3D_OK &&
        device->ProcessVertices(0, 0, 1, tex_vb, nullptr, 0) == D3DERR_INVALIDCALL);
  check("ProcessVertices vs_3_0 preserves unwritten fields",
        vs30 && output && device->ProcessVertices(0, 0, 2, tex_vb, output, D3DPV_DONOTCOPYDATA) == D3D_OK &&
        read_output(tex_vb) && out_tex[0].x == 32 && out_tex[0].y == 32 && out_tex[0].color == 0xFF8040FF &&
        out_tex[0].u == 1 && out_tex[1].x == 64 && out_tex[1].y == 0 && out_tex[1].color == 0xFF00FF80);
  check("ProcessVertices preserves unwritten fields without the copy flag",
        vs30 && output && device->ProcessVertices(1, 0, 1, tex_vb, output, 0) == D3D_OK && read_output(tex_vb) &&
        out_tex[0].x == 64 && out_tex[0].y == 0 && out_tex[0].color == 0xFF8040FF && out_tex[0].u == 1 &&
        out_tex[0].v == 1 && out_tex[1].x == 64 && out_tex[1].color == 0xFF00FF80);
  if (vs30)
    vs30->Release();

  static_assert(sizeof(In) == sizeof(OutTex));
  check("ProcessVertices in place",
        output && device->SetVertexShader(vs) == D3D_OK && device->ProcessVertices(0, 0, 2, src_vb, output, 0) == D3D_OK &&
        read_output(src_vb) && out_tex[0].x == 24 && out_tex[0].y == 32 && out_tex[0].color == 0xFF00FF80 &&
        out_tex[1].x == 40 && out_tex[1].y == 16 && out_tex[1].color == 0xFF00FF80 && out_tex[1].u == 1 &&
        out_tex[1].v == 1);
  if (output)
    output->Release();
  device->SetVertexShader(nullptr);
  if (vs)
    vs->Release();
  if (tex_vb)
    tex_vb->Release();
  device->SetStreamSource(0, nullptr, 0, 0);
  src_vb->Release();
  dst_vb->Release();

  IDirect3DSurface9 *previous = nullptr;
  const Out triangle[] = {{0, 0, 0.5f, 1, 0xFF123456}, {32, 0, 0.5f, 1, 0xFF123456}, {0, 32, 0.5f, 1, 0xFF123456}};
  check("draw after ProcessVertices",
        device->GetRenderTarget(0, &previous) == D3D_OK && device->SetRenderTarget(0, rt) == D3D_OK &&
        device->SetRenderState(D3DRS_CLIPPING, TRUE) == D3D_OK && device->SetRenderState(D3DRS_LIGHTING, FALSE) == D3D_OK &&
        device->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE) == D3D_OK &&
        device->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1, 0) == D3D_OK && device->BeginScene() == D3D_OK &&
        device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(Out)) == D3D_OK && device->EndScene() == D3D_OK &&
        device->GetRenderTargetData(rt, rt_sys) == D3D_OK && (read(rt_sys, 8, 8) & 0xFFFFFF) == 0x123456);
  if (previous) {
    check("restore target after ProcessVertices", device->SetRenderTarget(0, previous) == D3D_OK);
    previous->Release();
  }

  IDirect3DSurface9 *cursor = nullptr;
  device->CreateOffscreenPlainSurface(32, 32, D3DFMT_A8R8G8B8, D3DPOOL_SCRATCH, &cursor, nullptr);
  check("SetCursorProperties", device->SetCursorProperties(1, 1, cursor) == D3D_OK);
  check("ShowCursor reports the previous state", device->ShowCursor(TRUE) == FALSE && device->ShowCursor(TRUE) == TRUE);
  check("the cursor is set", GetCursor() != nullptr);
  device->ShowCursor(FALSE);

  for (IDirect3DSurface9 *s : {sys, rt, rt_sys, front, cursor})
    if (s)
      s->Release();

  D3DPRESENT_PARAMETERS moved = pp;
  moved.hDeviceWindow = second;
  check("Reset onto another window", SUCCEEDED(device->Reset(&moved)));
  IDirect3DSwapChain9 *implicit = nullptr;
  D3DPRESENT_PARAMETERS got_pp = {};
  device->GetSwapChain(0, &implicit);
  implicit->GetPresentParameters(&got_pp);
  implicit->Release();
  check("the swap chain follows the window", got_pp.hDeviceWindow == second);
  device->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF404040, 1.0f, 0);
  check("Present after moving windows", device->Present(nullptr, nullptr, nullptr, nullptr) == D3D_OK);
  device->Release();
  d3d->Release();
  printf("%s: %d failure(s)\n", failures ? "failed" : "passed", failures);
  return failures;
}
