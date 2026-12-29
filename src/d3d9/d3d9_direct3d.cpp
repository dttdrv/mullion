// the Direct3D 9 object: DXGI's adapters, which are this build's Metal devices,
// as D3D9's adapters. the caps of an adapter are the ones its D3D11 device has,
// so a device this build makes and a device a game asks about agree; the
// texture size is Metal's own limit as the D3D11 feature level over it carries
// it.
#include <algorithm>
#include <cfloat>
#include "d3d9_direct3d.hpp"
#include "d3d9_lights.hpp"
#include "d3d9_device.hpp"
#include "wsi_monitor.hpp"
#include "../d3d11/d3d11_format.hpp"
#include "dxgi_interfaces.h"
#include <cwchar>
#include <tuple>

namespace mullion::d3d9 {

namespace {

// a Direct3D 9 identifier's strings are the narrow ones this header has (Wine's
// d3d9.h, as Windows' ANSI build)
void set_ansi(char *destination, size_t count, const WCHAR *value) {
  if (!WideCharToMultiByte(CP_ACP, 0, value ? value : L"", -1, destination, (int)count, nullptr, nullptr))
    destination[0] = 0;
}

// the largest texture a device of `level` makes: D3D11's required maximum for
// the feature level over the Metal device
UINT max_texture_size(D3D_FEATURE_LEVEL level) {
  if (level >= D3D_FEATURE_LEVEL_11_0)
    return D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
  if (level >= D3D_FEATURE_LEVEL_10_0)
    return D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION;
  return level >= D3D_FEATURE_LEVEL_9_3 ? D3D_FL9_3_REQ_TEXTURE2D_U_OR_V_DIMENSION
                                       : D3D_FL9_1_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}

} // namespace

// what a device of this build can do, which is the caps below and src/d3d9/README:
// a HAL over this build's D3D11 device, fixed function (two blend stages, eight
// lights, six clip planes, linear table fog) and a game's own shaders through
// vs_3_0 and ps_3_0, 2D, cube and volume textures.
D3DCAPS9
caps_of(UINT adapter, D3D_FEATURE_LEVEL level) {
  // DXVK's D3D9Adapter::GetDeviceCaps, field for field, for shader model 3 on a device that is not an extended one's
  // (the ones it adds for D3D9Ex are added below by the caller's extended flag). The texture sizes are this device's
  D3DCAPS9 caps{};
  caps.DeviceType = D3DDEVTYPE_HAL;
  caps.AdapterOrdinal = adapter;
  caps.Caps = D3DCAPS_READ_SCANLINE;
  caps.Caps2 = D3DCAPS2_FULLSCREENGAMMA | D3DCAPS2_DYNAMICTEXTURES | D3DCAPS2_CANAUTOGENMIPMAP;
  caps.Caps3 = D3DCAPS3_ALPHA_FULLSCREEN_FLIP_OR_DISCARD | D3DCAPS3_LINEAR_TO_SRGB_PRESENTATION |
               D3DCAPS3_COPY_TO_VIDMEM | D3DCAPS3_COPY_TO_SYSTEMMEM;
  // the intervals this device presents with (d3d9_direct3d.hpp), where DXVK also offers TWO to FOUR
  caps.PresentationIntervals = presentation_intervals;
  caps.CursorCaps = D3DCURSORCAPS_COLOR;
  caps.DevCaps = D3DDEVCAPS_EXECUTESYSTEMMEMORY | D3DDEVCAPS_EXECUTEVIDEOMEMORY | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
                 D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_TEXTUREVIDEOMEMORY | D3DDEVCAPS_DRAWPRIMTLVERTEX |
                 D3DDEVCAPS_CANRENDERAFTERFLIP | D3DDEVCAPS_TEXTURENONLOCALVIDMEM | D3DDEVCAPS_DRAWPRIMITIVES2 |
                 D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_CANBLTSYSTONONLOCAL |
                 D3DDEVCAPS_HWRASTERIZATION | D3DDEVCAPS_PUREDEVICE;
  caps.PrimitiveMiscCaps = D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                           D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_CLIPPLANESCALEDPOINTS |
                           D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_BLENDOP |
                           D3DPMISCCAPS_INDEPENDENTWRITEMASKS | D3DPMISCCAPS_PERSTAGECONSTANT |
                           D3DPMISCCAPS_FOGANDSPECULARALPHA | D3DPMISCCAPS_SEPARATEALPHABLEND |
                           D3DPMISCCAPS_MRTINDEPENDENTBITDEPTHS | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING;
  caps.RasterCaps = D3DPRASTERCAPS_DITHER | D3DPRASTERCAPS_ZTEST | D3DPRASTERCAPS_FOGTABLE |
                    D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_ANISOTROPY | D3DPRASTERCAPS_ZFOG |
                    D3DPRASTERCAPS_WFOG | D3DPRASTERCAPS_COLORPERSPECTIVE | D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS | D3DPRASTERCAPS_DEPTHBIAS |
                    D3DPRASTERCAPS_MULTISAMPLE_TOGGLE;
  caps.ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL |
                  D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
  caps.SrcBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE | D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR |
                      D3DPBLENDCAPS_SRCALPHA | D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA |
                      D3DPBLENDCAPS_INVDESTALPHA | D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR |
                      D3DPBLENDCAPS_SRCALPHASAT | D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA |
                      D3DPBLENDCAPS_BLENDFACTOR;
  caps.DestBlendCaps = caps.SrcBlendCaps;
  caps.AlphaCmpCaps = caps.ZCmpCaps;
  caps.ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
                   D3DPSHADECAPS_FOGGOURAUD;
  caps.TextureCaps = D3DPTEXTURECAPS_PERSPECTIVE | D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE |
                     D3DPTEXTURECAPS_ALPHAPALETTE | D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_CUBEMAP |
                     D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP |
                     D3DPTEXTURECAPS_MIPCUBEMAP;
  caps.TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MINFANISOTROPIC |
                           D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MIPFLINEAR | D3DPTFILTERCAPS_MAGFPOINT |
                           D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MAGFANISOTROPIC;
  caps.CubeTextureFilterCaps = caps.TextureFilterCaps;
  caps.VolumeTextureFilterCaps = caps.TextureFilterCaps;
  caps.TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
                            D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_INDEPENDENTUV | D3DPTADDRESSCAPS_MIRRORONCE;
  caps.VolumeTextureAddressCaps = caps.TextureAddressCaps;
  caps.LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP |
                  D3DLINECAPS_FOG | D3DLINECAPS_ANTIALIAS;
  caps.MaxTextureWidth = max_texture_size(level);
  caps.MaxTextureHeight = caps.MaxTextureWidth;
  caps.MaxVolumeExtent = 8192;
  caps.MaxTextureRepeat = 8192;
  caps.MaxTextureAspectRatio = caps.MaxTextureWidth;
  caps.MaxAnisotropy = 16;
  caps.MaxVertexW = 1e10f;
  caps.GuardBandLeft = -32768.0f;
  caps.GuardBandTop = -32768.0f;
  caps.GuardBandRight = 32768.0f;
  caps.GuardBandBottom = 32768.0f;
  caps.ExtentsAdjust = 0.0f;
  caps.StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE | D3DSTENCILCAPS_INCRSAT |
                     D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR | D3DSTENCILCAPS_DECR |
                     D3DSTENCILCAPS_TWOSIDED;
  caps.FVFCaps = (8 & D3DFVFCAPS_TEXCOORDCOUNTMASK) | D3DFVFCAPS_PSIZE;
  caps.TextureOpCaps = D3DTEXOPCAPS_DISABLE | D3DTEXOPCAPS_SELECTARG1 | D3DTEXOPCAPS_SELECTARG2 |
                       D3DTEXOPCAPS_MODULATE | D3DTEXOPCAPS_MODULATE2X | D3DTEXOPCAPS_MODULATE4X | D3DTEXOPCAPS_ADD |
                       D3DTEXOPCAPS_ADDSIGNED | D3DTEXOPCAPS_ADDSIGNED2X | D3DTEXOPCAPS_SUBTRACT |
                       D3DTEXOPCAPS_ADDSMOOTH | D3DTEXOPCAPS_BLENDDIFFUSEALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHA |
                       D3DTEXOPCAPS_BLENDFACTORALPHA | D3DTEXOPCAPS_BLENDTEXTUREALPHAPM |
                       D3DTEXOPCAPS_BLENDCURRENTALPHA | D3DTEXOPCAPS_PREMODULATE |
                       D3DTEXOPCAPS_MODULATEALPHA_ADDCOLOR | D3DTEXOPCAPS_MODULATECOLOR_ADDALPHA |
                       D3DTEXOPCAPS_MODULATEINVALPHA_ADDCOLOR | D3DTEXOPCAPS_MODULATEINVCOLOR_ADDALPHA |
                       D3DTEXOPCAPS_BUMPENVMAP | D3DTEXOPCAPS_BUMPENVMAPLUMINANCE | D3DTEXOPCAPS_DOTPRODUCT3 |
                       D3DTEXOPCAPS_MULTIPLYADD | D3DTEXOPCAPS_LERP;
  caps.MaxTextureBlendStages = MTLD3D9Device::kMaxBlendStages;
  caps.MaxSimultaneousTextures = kFixedStages;
  // a reflection is the vertex's own, whatever D3DRS_LOCALVIEWER is (d3d9_ff_program.cpp)
  caps.VertexProcessingCaps = D3DVTXPCAPS_MATERIALSOURCE7 | D3DVTXPCAPS_DIRECTIONALLIGHTS |
                              D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER | D3DVTXPCAPS_TEXGEN |
                              D3DVTXPCAPS_TEXGEN_SPHEREMAP | D3DVTXPCAPS_NO_TEXGEN_NONLOCALVIEWER;
  caps.MaxActiveLights = Lights::kMax;
  caps.MaxUserClipPlanes = DeviceState::kClipPlanes;
  caps.MaxVertexBlendMatrices = D3DVBF_3WEIGHTS + 1;
  caps.MaxVertexBlendMatrixIndex = FixedVertexRegister::kPaletteMatrices - 1;
  // DXVK reports the Vulkan device's point size range; this device draws a point as one pixel (d3d9_state.cpp), and a
  // larger maximum would be a size it does not draw
  caps.MaxPointSize = 1.0f;
  caps.MaxPrimitiveCount = 0x555555;
  caps.MaxVertexIndex = 0xFFFFFF;
  caps.MaxStreams = MTLD3D9Device::kMaxStreams;
  caps.MaxStreamStride = 508;
  caps.VertexShaderVersion = D3DVS_VERSION(3, 0);
  caps.MaxVertexShaderConst = kFloatConstants;
  caps.PixelShaderVersion = D3DPS_VERSION(3, 0);
  caps.PixelShader1xMaxValue = FLT_MAX;
  caps.DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_CAN_STRETCHRECT_FROM_TEXTURES |
                  D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
  caps.MaxNpatchTessellationLevel = 0.0f;
  caps.MasterAdapterOrdinal = 0;
  caps.AdapterOrdinalInGroup = 0;
  caps.NumberOfAdaptersInGroup = 1;
  caps.DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N | D3DDTCAPS_USHORT2N |
                   D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N | D3DDTCAPS_FLOAT16_2 |
                   D3DDTCAPS_FLOAT16_4;
  caps.NumSimultaneousRTs = 4;
  caps.StretchRectFilterCaps =
      D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
  caps.VS20Caps.Caps = D3DVS20CAPS_PREDICATION;
  caps.VS20Caps.DynamicFlowControlDepth = D3DVS20_MAX_DYNAMICFLOWCONTROLDEPTH;
  caps.VS20Caps.NumTemps = D3DVS20_MAX_NUMTEMPS;
  caps.VS20Caps.StaticFlowControlDepth = D3DVS20_MAX_STATICFLOWCONTROLDEPTH;
  caps.PS20Caps.Caps = D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS | D3DPS20CAPS_PREDICATION |
                       D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT;
  caps.PS20Caps.DynamicFlowControlDepth = D3DPS20_MAX_DYNAMICFLOWCONTROLDEPTH;
  caps.PS20Caps.NumTemps = D3DPS20_MAX_NUMTEMPS;
  caps.PS20Caps.StaticFlowControlDepth = D3DPS20_MAX_STATICFLOWCONTROLDEPTH;
  caps.PS20Caps.NumInstructionSlots = D3DPS20_MAX_NUMINSTRUCTIONSLOTS;
  caps.VertexTextureFilterCaps =
      D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MINFLINEAR | D3DPTFILTERCAPS_MAGFPOINT | D3DPTFILTERCAPS_MAGFLINEAR;
  caps.MaxVShaderInstructionsExecuted = 4294967295u;
  caps.MaxPShaderInstructionsExecuted = 4294967295u;
  caps.MaxVertexShader30InstructionSlots = 32768;
  caps.MaxPixelShader30InstructionSlots = 32768;
  return caps;
}

class MTLD3D9Direct3D9 final : private Object9, public IDirect3D9Ex {
  struct Adapter {
    Adapter9 source;
    D3D_FEATURE_LEVEL level{};
    WMT::Device metal;
    FormatCapabilities formats;
    std::vector<D3DDISPLAYMODEEX> modes;

    bool query_level() { return level || SUCCEEDED(source.native(nullptr, &level)); }
  };

public:
  MTLD3D9Direct3D9(ComPtr<IDXGIFactory2> factory, bool extended) : factory_(std::move(factory)), extended_(extended) {}

  HRESULT enumerate(const D3D9ON12_ARGS *args, UINT count) {
    for (UINT index = 0;; index++) {
      ComPtr<IDXGIAdapter1> adapter;
      HRESULT hr = factory_->EnumAdapters1(index, &adapter);
      if (hr == DXGI_ERROR_NOT_FOUND)
        break;
      if (FAILED(hr))
        return hr;
      adapters_.push_back({{std::move(adapter), {}}});
    }
    if (!count)
      return S_OK;
    // one override per active adapter plus a wildcard. Windows also accepts a lone
    // wildcard with an oversized count (Wine test_d3d9on12).
    if (count > adapters_.size() + 1) {
      if (args->pD3D12Device || !args->Enable9On12)
        return D3DERR_INVALIDCALL;
      count = 1;
    }
    for (auto &adapter : adapters_)
      if (HRESULT hr = adapter.source.configure({args, count}); FAILED(hr))
        return hr;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override {
    if (!object)
      return E_POINTER;
    *object = nullptr;
    // every object is an extended one underneath: Direct3DCreate9 hands back the IDirect3D9 of it, and
    // Direct3DCreate9Ex asks for the IDirect3D9Ex of the same
    if (riid == IID_IUnknown || riid == __uuidof(IDirect3D9)) {
      *object = static_cast<IDirect3D9 *>(this);
      AddRef();
      return S_OK;
    }
    if (riid == __uuidof(IDirect3D9Ex)) {
      // Direct3DCreate9's object is only IDirect3D9; Direct3DCreate9Ex's is the same implementation with this gate open.
      if (!extended_)
        return E_NOINTERFACE;
      *object = static_cast<IDirect3D9Ex *>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return Object9::AddRef(); }

  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }

  HRESULT STDMETHODCALLTYPE RegisterSoftwareDevice(void *) override { return E_NOTIMPL; }

  UINT STDMETHODCALLTYPE GetAdapterCount() override { return (UINT)adapters_.size(); }

  // the identity DXGI has of the adapter, which is the Metal device's: its
  // name, and the vendor and device ids the Metal bridge reports for it
  HRESULT STDMETHODCALLTYPE GetAdapterIdentifier(UINT adapter, DWORD, D3DADAPTER_IDENTIFIER9 *identifier) override {
    if (!identifier || adapter >= adapters_.size())
      return D3DERR_INVALIDCALL;
    DXGI_ADAPTER_DESC1 description{};
    if (FAILED(adapters_[adapter].source.dxgi->GetDesc1(&description)))
      return D3DERR_INVALIDCALL;

    LARGE_INTEGER version{};
    if (FAILED(adapters_[adapter].source.dxgi->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version)))
      return D3DERR_NOTAVAILABLE;
    DXGI_OUTPUT_DESC output{};
    const HRESULT hr = adapter_output(adapter, output);
    if (FAILED(hr) && hr != DXGI_ERROR_NOT_FOUND)
      return D3DERR_NOTAVAILABLE;

    *identifier = {};
    set_ansi(identifier->Description, ARRAYSIZE(identifier->Description), description.Description);
    set_ansi(identifier->DeviceName, ARRAYSIZE(identifier->DeviceName), output.DeviceName);
    set_ansi(identifier->Driver, ARRAYSIZE(identifier->Driver), L"Mullion");
    identifier->DriverVersion = version;
    identifier->VendorId = description.VendorId;
    identifier->DeviceId = description.DeviceId;
    identifier->SubSysId = description.SubSysId;
    identifier->Revision = description.Revision;
    // a device's identity, from the one the Metal bridge reports: not Windows'
    // GUID for a real card, since there is no card, but the same every run of
    // this build on the same Metal device
    identifier->DeviceIdentifier.Data1 = description.VendorId;
    identifier->DeviceIdentifier.Data2 = (WORD)description.DeviceId;
    identifier->DeviceIdentifier.Data3 = (WORD)(description.DeviceId >> 16);
    identifier->DeviceIdentifier.Data4[0] = (BYTE)description.AdapterLuid.LowPart;
    identifier->WHQLLevel = 0;
    return S_OK;
  }

  UINT STDMETHODCALLTYPE GetAdapterModeCount(UINT adapter, D3DFORMAT format) override {
    return (UINT)modes_of(adapter, format).size();
  }

  HRESULT STDMETHODCALLTYPE EnumAdapterModes(UINT adapter, D3DFORMAT format, UINT mode,
                                             D3DDISPLAYMODE *result) override {
    const auto modes = modes_of(adapter, format);
    if (mode >= modes.size() || !result)
      return D3DERR_INVALIDCALL;
    *result = {modes[mode].Width, modes[mode].Height, modes[mode].RefreshRate, modes[mode].Format};
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetAdapterDisplayMode(UINT adapter, D3DDISPLAYMODE *mode) override {
    D3DDISPLAYMODEEX current{};
    if (!mode)
      return D3DERR_INVALIDCALL;
    if (HRESULT hr = GetAdapterDisplayModeEx(adapter, &current, nullptr); FAILED(hr))
      return hr;
    *mode = {current.Width, current.Height, current.RefreshRate, current.Format};
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CheckDeviceType(UINT adapter, D3DDEVTYPE type, D3DFORMAT display_format,
                                            D3DFORMAT back_buffer_format, WINBOOL windowed) override {
    if (adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    // the display formats a window of this build is shown on, and A2R10G10B10, which is full screen only
    const bool display_known = display_format == D3DFMT_X8R8G8B8 || display_format == D3DFMT_R5G6B5 ||
                               display_format == D3DFMT_X1R5G5B5 || display_format == D3DFMT_A2R10G10B10;
    if (!display_known)
      return D3DERR_NOTAVAILABLE;
    // a windowed chain's D3DFMT_UNKNOWN means the display's format; a full-screen one names its back buffer
    if (!windowed && back_buffer_format == D3DFMT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    const D3DFORMAT back_buffer = back_buffer_format == D3DFMT_UNKNOWN ? display_format : back_buffer_format;
    if (to_dxgi_format(back_buffer) == DXGI_FORMAT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    if (windowed) {
      if (display_format == D3DFMT_A2R10G10B10)
        return D3DERR_NOTAVAILABLE;
      // a window presents the display's format; its back buffer may be one the display converts from
      if (FAILED(CheckDeviceFormat(
              adapter, type, display_format, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, back_buffer
          )))
        return D3DERR_NOTAVAILABLE;
      return to_dxgi_format(back_buffer) == to_dxgi_format(display_format) ? S_OK : D3DERR_NOTAVAILABLE;
    }
    // a full-screen device needs a mode of its display format, which are X8R8G8B8 alone
    if (!GetAdapterModeCount(adapter, display_format))
      return D3DERR_NOTAVAILABLE;
    if (FAILED(CheckDeviceFormat(adapter, type, display_format, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, back_buffer)))
      return D3DERR_NOTAVAILABLE;
    // a full-screen back buffer is the display's own format, or differs from it only in the alpha the display ignores
    if (back_buffer == display_format)
      return S_OK;
    if ((display_format == D3DFMT_X8R8G8B8 && back_buffer == D3DFMT_A8R8G8B8) ||
        (display_format == D3DFMT_X1R5G5B5 && back_buffer == D3DFMT_A1R5G5B5))
      return S_OK;
    return D3DERR_NOTAVAILABLE;
  }

  std::optional<D3D11FormatQueries> formats_of(UINT adapter) {
    auto &info = adapters_[adapter];
    std::lock_guard lock(probe_mutex_);
    if (!info.metal) {
      ComPtr<IMTLDXGIAdapter> dxgi;
      if (!info.query_level() || FAILED(info.source.dxgi.As(&dxgi)))
        return {};
      // the factory owns the DXGI adapter and its Metal device for the lifetime of the table.
      auto metal = dxgi->GetMTLDevice();
      if (!info.formats.Inspect(metal))
        return {};
      info.metal = metal;
    }
    return D3D11FormatQueries{info.metal, info.level, info.formats};
  }

  // the depth formats DXVK over MoltenVK offers: D32 and D24X4S4 have no Vulkan format there, and D24FS8 none on Metal
  static bool offered_depth_format(D3DFORMAT format) {
    return format != D3DFMT_D32 && format != D3DFMT_D24X4S4 && format != D3DFMT_D24FS8;
  }

  HRESULT STDMETHODCALLTYPE CheckDeviceFormat(UINT adapter, D3DDEVTYPE type, D3DFORMAT adapter_format, DWORD usage,
                                              D3DRESOURCETYPE resource_type, D3DFORMAT format) override {
    if (adapter >= adapters_.size())
      return D3DERR_INVALIDCALL;
    // REF/SW/NULLREF are accepted for validation; only HAL is available for real work. Unknown adapter format is
    // always INVALIDCALL (Wine device.c test_check_device_format D3DFMT_UNKNOWN).
    if (type != D3DDEVTYPE_HAL && type != D3DDEVTYPE_REF && type != D3DDEVTYPE_SW && type != D3DDEVTYPE_NULLREF)
      return D3DERR_INVALIDCALL;
    if (adapter_format == D3DFMT_UNKNOWN)
      return D3DERR_INVALIDCALL;
    if (type != D3DDEVTYPE_HAL)
      return D3DERR_NOTAVAILABLE;
    // Adapter format must be a display-mode format; A8R8G8B8 is not (Wine device.c CheckDeviceFormat A8R8G8B8→X8).
    const bool adapter_display = adapter_format == D3DFMT_X8R8G8B8 || adapter_format == D3DFMT_R5G6B5 ||
                                 adapter_format == D3DFMT_X1R5G5B5 || adapter_format == D3DFMT_A2R10G10B10;
    if (!adapter_display)
      return D3DERR_NOTAVAILABLE;
    if (resource_type != D3DRTYPE_SURFACE && resource_type != D3DRTYPE_TEXTURE &&
        resource_type != D3DRTYPE_CUBETEXTURE && resource_type != D3DRTYPE_VOLUMETEXTURE &&
        resource_type != D3DRTYPE_VOLUME)
      return D3DERR_INVALIDCALL;
    // DXVK D3D9Adapter::CheckDeviceFormat
    const bool rt = (usage & D3DUSAGE_RENDERTARGET) != 0;
    const bool ds = (usage & D3DUSAGE_DEPTHSTENCIL) != 0;
    const bool surface = resource_type == D3DRTYPE_SURFACE;
    const bool volume = resource_type == D3DRTYPE_VOLUMETEXTURE || resource_type == D3DRTYPE_VOLUME;
    const bool depth = is_depth_stencil_format(format);
    if (ds && !depth)
      return D3DERR_NOTAVAILABLE;
    // an offscreen plain surface of a depth format is a lockable one's
    if (surface && !(rt || ds) && depth && !is_lockable_depth_stencil_format(format))
      return D3DERR_NOTAVAILABLE;
    if (surface && blocks_unknown(format))
      return D3DERR_NOTAVAILABLE;
    // a surface that is not drawn into has no sRGB write to ask for
    if (surface && !rt && (usage & D3DUSAGE_QUERY_SRGBWRITE))
      return D3DERR_NOTAVAILABLE;
    if (rt && volume)
      return D3DERR_NOTAVAILABLE;
    // the vendors' driver hacks: a NULL render target is every vendor's; RESZ is AMD's and Intel's, INST and R2VB AMD's;
    // ATOC (alpha to coverage) is NVIDIA's, where AMD's is a D3DRS_POINTSIZE no format stands for; NVDB needs depth
    // bounds Metal has none of; SSAA and CENT are not offered by DXVK either
    if (format == static_cast<D3DFORMAT>(MAKEFOURCC('N', 'U', 'L', 'L')))
      return rt && (surface || resource_type == D3DRTYPE_TEXTURE) ? S_OK : D3DERR_NOTAVAILABLE;
    if (format == static_cast<D3DFORMAT>(MAKEFOURCC('R', 'E', 'S', 'Z')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('A', 'T', 'O', 'C')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('S', 'S', 'A', 'A')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('N', 'V', 'D', 'B')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('R', '2', 'V', 'B')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'S', 'T')) ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('C', 'E', 'N', 'T')))
      return D3DERR_NOTAVAILABLE;
    if (usage & D3DUSAGE_DMAP)
      return D3DERR_NOTAVAILABLE;
    if (!offered_depth_format(format))
      return D3DERR_NOTAVAILABLE;
    // a frame the CPU writes and StretchRect converts, which no draw samples
    if (packed_yuv(format))
      return surface && !usage ? S_OK : D3DERR_NOTAVAILABLE;
    const DXGI_FORMAT dxgi = depth ? to_dxgi_depth_format(format) : to_dxgi_format(format);
    if (dxgi == DXGI_FORMAT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    if ((usage & (D3DUSAGE_QUERY_SRGBREAD | D3DUSAGE_QUERY_SRGBWRITE)) && !has_srgb_view(format))
      return D3DERR_NOTAVAILABLE;
    // a cube of depth, and (Metal has none) a volume of depth
    if (depth && (resource_type == D3DRTYPE_CUBETEXTURE || volume))
      return D3DERR_NOTAVAILABLE;
    // what the device does with the format (DXVK CheckDeviceVkFormat): a texture samples it, a target renders and with
    // QUERY_POSTPIXELSHADER_BLENDING blends into it, a depth-stencil one is tested against; a texture whose levels
    // the device cannot draw is D3DOK_NOAUTOGEN for AUTOGENMIPMAP
    const auto formats = formats_of(adapter);
    UINT support = 0;
    if (!formats || FAILED(formats->CheckFormatSupport(dxgi, &support)))
      return D3DERR_NOTAVAILABLE;
    UINT read_support = support;
    if (depth && FAILED(formats->CheckFormatSupport(to_depth_read_format(dxgi), &read_support)))
      read_support = 0;
    const bool sampled = (read_support & D3D11_FORMAT_SUPPORT_SHADER_SAMPLE) != 0 ||
                         (depth && (read_support & D3D11_FORMAT_SUPPORT_SHADER_LOAD) != 0);
    if ((!surface || !ds) && !sampled)
      return D3DERR_NOTAVAILABLE;
    if (rt && !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
      return D3DERR_NOTAVAILABLE;
    if (rt && (usage & D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING) && !(support & D3D11_FORMAT_SUPPORT_BLENDABLE))
      return D3DERR_NOTAVAILABLE;
    if (ds && !(support & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL))
      return D3DERR_NOTAVAILABLE;
    if ((usage & D3DUSAGE_AUTOGENMIPMAP) && (!sampled || !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET)))
      return D3DOK_NOAUTOGEN;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CheckDeviceMultiSampleType(UINT adapter, D3DDEVTYPE type, D3DFORMAT format, WINBOOL,
                                                       D3DMULTISAMPLE_TYPE samples, DWORD *quality_levels) override {
    if (adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    // DXVK D3D9Adapter::CheckDeviceMultiSampleType: one quality level, whatever the answer
    if (quality_levels)
      *quality_levels = 1;
    // D3DFMT_UNKNOWN is refused; other unknown ordinals succeed for NONE (Wine device.c test_check_device_multisample_type).
    if (format == D3DFMT_UNKNOWN)
      return D3DERR_INVALIDCALL;
    // Sample counts above D3DMULTISAMPLE_16_SAMPLES are INVALIDCALL, not NOTAVAILABLE.
    if ((UINT)samples > 16)
      return D3DERR_INVALIDCALL;
    if (samples == D3DMULTISAMPLE_NONE)
      return S_OK;
    // the lockable depth formats, INTZ and the DXT formats are never multisampled
    if (format == D3DFMT_D16_LOCKABLE || format == D3DFMT_D32F_LOCKABLE || format == D3DFMT_D32_LOCKABLE ||
        format == static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z')) || format == D3DFMT_DXT1 ||
        format == D3DFMT_DXT2 || format == D3DFMT_DXT3 || format == D3DFMT_DXT4 || format == D3DFMT_DXT5)
      return D3DERR_NOTAVAILABLE;
    if (!offered_depth_format(format))
      return D3DERR_NOTAVAILABLE;
    // a sample count that is not a power of two
    if ((UINT)samples & ((UINT)samples - 1))
      return D3DERR_NOTAVAILABLE;
    const DXGI_FORMAT dxgi = to_dxgi_format(format) != DXGI_FORMAT_UNKNOWN ? to_dxgi_format(format)
                                                                          : to_dxgi_depth_format(format);
    if (dxgi == DXGI_FORMAT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    const auto formats = formats_of(adapter);
    UINT quality = 0;
    if (!formats || FAILED(formats->CheckMultisampleQualityLevels(dxgi, samples, 0, &quality)) || !quality)
      return D3DERR_NOTAVAILABLE;
    // NONMASKABLE is 1, already checked above. each larger supported sample count adds one quality.
    if (quality_levels && samples == D3DMULTISAMPLE_NONMASKABLE) {
      for (UINT count = 2; count <= 16; count <<= 1)
        if (SUCCEEDED(formats->CheckMultisampleQualityLevels(dxgi, count, 0, &quality)) && quality)
          ++*quality_levels;
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CheckDepthStencilMatch(UINT adapter, D3DDEVTYPE type, D3DFORMAT, D3DFORMAT render_target,
                                                   D3DFORMAT depth_stencil) override {
    if (adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    // DXVK D3D9Adapter::CheckDepthStencilMatch: any depth format the device has, with any colour one or NULL
    if (!is_depth_stencil_format(depth_stencil) || !offered_depth_format(depth_stencil) ||
        to_dxgi_depth_format(depth_stencil) == DXGI_FORMAT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    if (render_target == static_cast<D3DFORMAT>(MAKEFOURCC('N', 'U', 'L', 'L')))
      return S_OK;
    if (to_dxgi_format(render_target) == DXGI_FORMAT_UNKNOWN)
      return D3DERR_NOTAVAILABLE;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE CheckDeviceFormatConversion(UINT adapter, D3DDEVTYPE type, D3DFORMAT source,
                                                        D3DFORMAT target) override {
    if (adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    // a format converts to itself whether or not the device has it, and a back buffer's or a packed YUV one to any back
    // buffer's (Wine visual.c test_format_conversion; DXVK D3D9Adapter::CheckDeviceFormatConversion)
    auto back_buffer = [](D3DFORMAT format) {
      switch (format) {
      case D3DFMT_X8R8G8B8:
      case D3DFMT_A8R8G8B8:
      case D3DFMT_R5G6B5:
      case D3DFMT_X1R5G5B5:
      case D3DFMT_A1R5G5B5:
      case D3DFMT_A2R10G10B10:
        return true;
      default:
        return false;
      }
    };
    const bool converts = (packed_yuv(source) || back_buffer(source)) && back_buffer(target);
    return source == target || converts ? S_OK : D3DERR_NOTAVAILABLE;
  }

  HRESULT STDMETHODCALLTYPE GetDeviceCaps(UINT adapter, D3DDEVTYPE type, D3DCAPS9 *caps) override {
    if (!caps || adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    auto &info = adapters_[adapter];
    std::lock_guard lock(probe_mutex_);
    if (!info.query_level())
      return D3DERR_NOTAVAILABLE;
    *caps = caps_of(adapter, info.level);
    return S_OK;
  }

  HMONITOR STDMETHODCALLTYPE GetAdapterMonitor(UINT adapter) override {
    if (adapter >= adapters_.size())
      return nullptr;
    DXGI_OUTPUT_DESC output{};
    return SUCCEEDED(adapter_output(adapter, output)) ? output.Monitor : nullptr;
  }

  HRESULT STDMETHODCALLTYPE CreateDevice(UINT adapter, D3DDEVTYPE type, HWND window, DWORD behavior_flags,
                                         D3DPRESENT_PARAMETERS *present, IDirect3DDevice9 **device) override {
    if (!device)
      return D3DERR_INVALIDCALL;
    *device = nullptr;
    if (!present || adapter >= adapters_.size() || type != D3DDEVTYPE_HAL)
      return D3DERR_INVALIDCALL;
    // a NULL focus window still makes a device (Wine d3d9ex.c test_desktop_window asks for one): create_device
    // presents through a private window of its own in that case
    if (window && !IsWindow(window))
      return D3DERR_INVALIDCALL;

    return create_device(this, factory_.Get(), adapters_[adapter].source, adapter, window, behavior_flags, *present,
                         device, extended_);
  }

  UINT STDMETHODCALLTYPE GetAdapterModeCountEx(UINT adapter, const D3DDISPLAYMODEFILTER *filter) override {
    return (UINT)modes_of(adapter, filter).size();
  }

  HRESULT STDMETHODCALLTYPE EnumAdapterModesEx(UINT adapter, const D3DDISPLAYMODEFILTER *filter, UINT mode,
                                               D3DDISPLAYMODEEX *result) override {
    const auto modes = modes_of(adapter, filter);
    if (mode >= modes.size() || !result)
      return D3DERR_INVALIDCALL;
    *result = modes[mode];
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetAdapterDisplayModeEx(UINT adapter, D3DDISPLAYMODEEX *mode,
                                                    D3DDISPLAYROTATION *rotation) override {
    if (adapter >= adapters_.size() || !mode)
      return D3DERR_INVALIDCALL;
    wsi::WsiMode current{};
    if (!wsi::getCurrentDisplayMode(GetAdapterMonitor(adapter), &current))
      return D3DERR_NOTAVAILABLE;
    *mode = display_mode(current);
    if (rotation)
      *rotation = D3DDISPLAYROTATION_IDENTITY;
    return S_OK;
  }

  // the device is the one CreateDevice makes, asked for again as IDirect3DDevice9Ex; the display mode is the
  // desktop's, which a window's chain presents into
  HRESULT STDMETHODCALLTYPE CreateDeviceEx(UINT adapter, D3DDEVTYPE type, HWND window, DWORD behavior_flags,
                                           D3DPRESENT_PARAMETERS *present, D3DDISPLAYMODEEX *,
                                           IDirect3DDevice9Ex **device) override {
    if (!device)
      return D3DERR_INVALIDCALL;
    *device = nullptr;

    ComPtr<IDirect3DDevice9> created;
    if (HRESULT hr = CreateDevice(adapter, type, window, behavior_flags, present, &created); FAILED(hr))
      return hr;
    return created->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void **>(device));
  }

  HRESULT STDMETHODCALLTYPE GetAdapterLUID(UINT adapter, LUID *luid) override {
    if (!luid || adapter >= adapters_.size())
      return D3DERR_INVALIDCALL;
    DXGI_ADAPTER_DESC1 description{};
    if (FAILED(adapters_[adapter].source.dxgi->GetDesc1(&description)))
      return D3DERR_INVALIDCALL;
    *luid = description.AdapterLuid;
    return S_OK;
  }

private:
  HRESULT adapter_output(UINT adapter, DXGI_OUTPUT_DESC &desc) const {
    ComPtr<IDXGIOutput> output;
    if (HRESULT hr = adapters_[adapter].source.dxgi->EnumOutputs(0, &output); FAILED(hr))
      return hr;
    return output->GetDesc(&desc);
  }

  static D3DDISPLAYMODEEX display_mode(const wsi::WsiMode &mode) {
    return {sizeof(D3DDISPLAYMODEEX), mode.width, mode.height, mode.refreshRate.numerator / mode.refreshRate.denominator,
            D3DFMT_X8R8G8B8, D3DSCANLINEORDERING_PROGRESSIVE};
  }

  std::span<const D3DDISPLAYMODEEX> modes_of(UINT adapter, const D3DDISPLAYMODEFILTER *filter) {
    if (filter && filter->ScanLineOrdering == D3DSCANLINEORDERING_INTERLACED)
      return {};
    return modes_of(adapter, filter ? filter->Format : D3DFMT_X8R8G8B8);
  }

  std::span<const D3DDISPLAYMODEEX> modes_of(UINT adapter, D3DFORMAT format) {
    if (adapter >= adapters_.size() || format != D3DFMT_X8R8G8B8)
      return {};
    auto &modes = adapters_[adapter].modes;
    std::lock_guard lock(probe_mutex_);
    if (modes.empty()) {
      const HMONITOR monitor = GetAdapterMonitor(adapter);
      wsi::WsiMode mode{};
      for (uint32_t i = 0; wsi::getDisplayMode(monitor, i, &mode); i++)
        if (mode.bitsPerPixel == 32 && !mode.interlaced)
          modes.push_back(display_mode(mode));
      const auto key = [](const D3DDISPLAYMODEEX &m) { return std::tuple(m.Width, m.Height, m.RefreshRate); };
      std::ranges::sort(modes, {}, key);
      modes.erase(std::ranges::unique(modes, {}, key).begin(), modes.end());
    }
    return modes;
  }

  ComPtr<IDXGIFactory2> factory_;
  bool extended_ = false;
  std::mutex probe_mutex_;
  std::vector<Adapter> adapters_;
};

HRESULT
create_direct3d(bool extended, const D3D9ON12_ARGS *args, UINT count, IDirect3D9Ex **out) {
  ComPtr<IDXGIFactory2> factory;
  if (HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory)); FAILED(hr))
    return hr == E_OUTOFMEMORY ? hr : D3DERR_NOTAVAILABLE;
  ComPtr<MTLD3D9Direct3D9> result;
  result.Attach(new MTLD3D9Direct3D9(std::move(factory), extended));
  if (HRESULT hr = result->enumerate(args, count); FAILED(hr))
    return hr;
  *out = result.Detach();
  return S_OK;
}

} // namespace mullion::d3d9
