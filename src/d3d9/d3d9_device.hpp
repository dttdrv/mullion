// the Direct3D 9 device this build makes: its interfaces and everything a frame reads. the device's source is split by
// what a frame needs -- d3d9_device.cpp has the object, its chain, its back buffer and the surfaces a frame is read
// back into, d3d9_device_targets.cpp the render targets, depth-stencil surfaces, viewport and scissor rectangle and the
// render-state and transform entry points, d3d9_device_draw.cpp the draws and what they are made of, and
// d3d9_device_texture.cpp the textures a draw samples with the stage that samples them. The state those draws read is
// not a member of this class any more but one object of its own (d3d9_device_state.hpp). nothing else of this build sees the class, only
// the interfaces it has.
#pragma once
#include "d3d9_buffer.hpp"
#include "d3d9_common.hpp"
#include "d3d9_direct3d.hpp"
#include "d3d9_device_state.hpp"
#include "d3d9_constants.hpp"
#include "d3d9_ff_program.hpp"
#include "d3d9_query.hpp"
#include "d3d9_shader.hpp"
#include "d3d9_lights.hpp"
#include "d3d9_state.hpp"
#include "d3d9_state_block.hpp"
#include "d3d9_vertex_declaration.hpp"
#include "rc/util_rc_ptr.hpp"
#include <algorithm>
#include <array>
#include <map>
#include <vector>
#include "d3d9_surface.hpp"
#include "d3d9_swapchain.hpp"
#include "d3d9_texture.hpp"

namespace mullion::d3d9 {

class MTLD3D9Device final : private Object9,
                          public IDirect3DDevice9Ex,
                          public IMTLD3D9DeviceLifetime,
                          public IMTLD3D9DeviceResources {
public:
  // ps_3_0 has s0 through s15 independently of the fixed-function texture caps.
  static constexpr UINT kTextureStages = 16;
  // the vertex texture samplers: the API's D3DVERTEXTEXTURESAMPLER0..3 are 257..260 (d3d9types.h), and sample
  // through the vertex shader's s0..s3. They are a namespace of their own: a vertex shader's s0 is not the pixel
  // shader's s0. Internally they occupy compact slots 16..19, and every API entry point translates the public id
  static constexpr UINT kVertexTextureStages = 4;
  static constexpr UINT kTotalTextureStages = kTextureStages + kVertexTextureStages;
  // the fixed-function blender's stages (the caps' MaxTextureBlendStages): D3D9 advertises eight and Wine's device
  // test writes texture-stage state on stages 0..7; the Metal combiner path still honours the operations it supports
  static constexpr UINT kMaxBlendStages = 8;
  // the vertex streams a shader declaration may read (the caps' MaxStreams): vs_3_0 reads sixteen
  static constexpr UINT kMaxStreams = std::tuple_size_v<StreamFrequencies>;
  // the render targets a draw writes (the caps' NumSimultaneousRTs): ps_3_0 writes oC0 through oC3
  static constexpr UINT kMaxRenderTargets = 4;

  MTLD3D9Device(IDirect3D9 *direct3d, const Adapter9 &adapter, UINT adapter_ordinal,
                HWND window, DWORD behavior_flags, const D3DPRESENT_PARAMETERS &present, bool extended = false)
      : direct3d_(direct3d), extended_(extended), adapter_(adapter), adapter_ordinal_(adapter_ordinal),
        window_(window), behavior_flags_(behavior_flags), present_(present) {}

  ~MTLD3D9Device() override {
    if (owns_focus_)
      DestroyWindow(window_);
  }

  HRESULT init(IDXGIFactory2 *factory, ComPtr<ID3D11Device> prepared);
  void adopt_focus_window() { owns_focus_ = true; }

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override {
    if (!object)
      return E_POINTER;
    *object = nullptr;
    if (riid == IID_IUnknown || riid == __uuidof(IDirect3DDevice9)) {
      *object = static_cast<IDirect3DDevice9 *>(this);
    } else if (riid == __uuidof(IDirect3DDevice9Ex) && extended_) {
      *object = static_cast<IDirect3DDevice9Ex *>(this);
    } else if (riid == IID_IDirect3DDevice9On12 && adapter_.on12) {
      return query_on12(object);
    } else if (riid == IID_IMTLD3D9DeviceLifetime) {
      // a child's reference, not the application's: it keeps the object alive but does not make the device usable again
      child_refs_++;
      *object = static_cast<IMTLD3D9DeviceLifetime *>(this);
      return S_OK;
    } else if (riid == IID_IMTLD3D9DeviceResources) {
      // a registered resource's reference, which is a child's as well (DeviceResourceRef releases it through
      // release_device_ref)
      child_refs_++;
      *object = static_cast<IMTLD3D9DeviceResources *>(this);
      return S_OK;
    } else {
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++app_refs_; }

  ULONG STDMETHODCALLTYPE Release() override {
    ULONG remaining = app_refs_.load();
    while (remaining) {
      if (app_refs_.compare_exchange_weak(remaining, remaining - 1))
        break;
    }
    if (!remaining)
      return 0;
    remaining--;
    if (!remaining) {
      if (!torn_down_.exchange(true)) {
        // a temporary child reference keeps the object alive while its children let go of theirs
        child_refs_++;
        release_device_children();
        if (--child_refs_ == 0)
          delete this;
      } else if (!child_refs_.load()) {
        delete this;
      }
    }
    return remaining;
  }

  // IMTLD3D9DeviceLifetime (and IMTLD3D9DeviceResources): the private reference QueryInterface added
  void release_device_ref() override {
    if (--child_refs_ == 0 && !app_refs_.load())
      delete this;
  }

  void track_reset_target(DeviceResourceRef &target) override {
    target.previous_ = &reset_targets_;
    target.next_ = reset_targets_;
    if (reset_targets_)
      reset_targets_->previous_ = &target.next_;
    reset_targets_ = &target;
  }
  void touch_texture(IMTLD3D9Texture *texture) override;
  void unbind_buffer(IMTLD3D9Buffer *buffer) override {
    if (!buffer)
      return;
    for (UINT stream = 0; stream < kMaxStreams; stream++) {
      if (streams_[stream].buffer == buffer)
        release_stream(stream);
    }
    if (index_buffer_ == buffer)
      release_indices();
  }
  void unbind_surface(IMTLD3D9Surface *surface);

  HRESULT display_mode(D3DDISPLAYMODE *mode);
  // what the implicit chain was made with
  const D3DPRESENT_PARAMETERS &present_parameters() const { return present_; }
  MTLD3D9SwapChain *swap_chain_at(UINT index);
  HRESULT display_mode_at(UINT swap_chain, D3DDISPLAYMODE *mode);

  // the device's own
  //
  // D3D9's answer for a device whose frames the GPU failed: lost, and it stays lost until the application resets it.
  // A lost device is one this build can reset (Reset makes a new Direct3D 11 device), so the level is the resettable
  // one (D3DERR_DEVICENOTRESET); the calls that draw answer D3DERR_DEVICELOST until it is reset (Microsoft Learn,
  // IDirect3DDevice9::TestCooperativeLevel)
  HRESULT STDMETHODCALLTYPE TestCooperativeLevel() override;

  UINT STDMETHODCALLTYPE GetAvailableTextureMem() override;

  HRESULT STDMETHODCALLTYPE GetDirect3D(IDirect3D9 **direct3d) override {
    if (!direct3d)
      return D3DERR_INVALIDCALL;
    *direct3d = direct3d_.Get();
    if (*direct3d)
      (*direct3d)->AddRef();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDeviceCaps(D3DCAPS9 *caps) override {
    if (!caps)
      return D3DERR_INVALIDCALL;
    *caps = caps_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetDisplayMode(UINT swap_chain, D3DDISPLAYMODE *mode) override {
    return display_mode_at(swap_chain, mode);
  }

  HRESULT STDMETHODCALLTYPE GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS *parameters) override {
    if (!parameters)
      return D3DERR_INVALIDCALL;
    parameters->AdapterOrdinal = adapter_ordinal_;
    parameters->DeviceType = D3DDEVTYPE_HAL;
    parameters->hFocusWindow = window_;
    parameters->BehaviorFlags = behavior_flags_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetSwapChain(UINT swap_chain, IDirect3DSwapChain9 **result) override {
    if (!result)
      return D3DERR_INVALIDCALL;
    *result = nullptr;
    // only the device's own chain: D3D9's GetSwapChain does not return a chain made with CreateAdditionalSwapChain,
    // even though that chain belongs to the device (Wine's device test asks for index 1 after making chains and takes
    // D3DERR_INVALIDCALL with a NULL result)
    if (swap_chain != 0 || !swap_chain_)
      return D3DERR_INVALIDCALL;
    *result = swap_chain_.get();
    (*result)->AddRef();
    return S_OK;
  }

  // the implicit chains are the device's: a chain made with CreateAdditionalSwapChain is not one of them, so it is not
  // counted here (Microsoft Learn, IDirect3DDevice9::GetNumberOfSwapChains)
  UINT STDMETHODCALLTYPE GetNumberOfSwapChains() override { return swap_chain_ ? 1 : 0; }

  // the device's windowed chain, sized and formatted again: the state is lost and the back buffer is the new size, so
  // a game that changes resolution or alt-tabs draws its next frame at the new size. A device whose frames failed is
  // made again here, which is the road back from D3DERR_DEVICENOTRESET: the new chain is over a new Direct3D 11 device,
  // the default pool is gone with the old one, and the managed pool's contents are put onto the new one. Windowed FALSE
  // takes the DXGI chain fullscreen and TRUE brings it back (src/d3d9/README).
  HRESULT STDMETHODCALLTYPE Reset(D3DPRESENT_PARAMETERS *present_parameters) override;

  HRESULT STDMETHODCALLTYPE Present(const RECT *source, const RECT *destination, HWND window,
                                    const RGNDATA *dirty) override {
    return PresentEx(source, destination, window, dirty, 0);
  }

  HRESULT STDMETHODCALLTYPE GetBackBuffer(UINT swap_chain, UINT back_buffer, D3DBACKBUFFER_TYPE,
                                          IDirect3DSurface9 **result) override {
    // the type is ignored (Wine's device test asks for LEFT and RIGHT and takes the same surface), and a failed call
    // leaves the caller's pointer NULL, as D3D9's does
    if (!result)
      return D3DERR_INVALIDCALL;
    *result = nullptr;
    // only the implicit chain's buffers: an additional chain's are the chain's to hand out, not the device's
    if (swap_chain != 0 || !swap_chain_)
      return D3DERR_INVALIDCALL;
    return swap_chain_->GetBackBuffer(back_buffer, D3DBACKBUFFER_TYPE_MONO, result);
  }

  // the display's scan line and blank: counted from when the last refresh was due, since no Mac API reports the
  // raster's position (d3d9_device.cpp)
  HRESULT STDMETHODCALLTYPE GetRasterStatus(UINT swap_chain, D3DRASTER_STATUS *status) override;

  // a scene is the device's frames until EndScene: nothing is drawn between
  // them yet, so the device only notes them
  HRESULT STDMETHODCALLTYPE BeginScene() override {
    if (HRESULT lost = lost_reason(); FAILED(lost))
      return lost;
    if (in_scene_)
      return D3DERR_INVALIDCALL;
    in_scene_ = true;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE EndScene() override {
    if (!in_scene_)
      return D3DERR_INVALIDCALL;
    in_scene_ = false;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Clear(DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR colour, float depth,
                                  DWORD stencil) override;

  HRESULT STDMETHODCALLTYPE GetRenderTarget(DWORD index, IDirect3DSurface9 **surface) override;

  HRESULT STDMETHODCALLTYPE GetRenderTargetData(IDirect3DSurface9 *render_target,
                                                IDirect3DSurface9 *destination) override;

  // a surface whose bytes are the CPU's, which a frame is read back into:
  // D3DPOOL_SYSTEMMEM and nothing else yet
  HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurface(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool,
                                                        IDirect3DSurface9 **surface, HANDLE *shared_handle) override;

  // the frame the chain showed last, copied into a system-memory surface (d3d9_device.cpp)
  HRESULT STDMETHODCALLTYPE GetFrontBufferData(UINT swap_chain, IDirect3DSurface9 *destination) override {
    IDirect3DSwapChain9 *chain = swap_chain_at(swap_chain);
    if (!chain)
      return D3DERR_INVALIDCALL;
    return chain->GetFrontBufferData(destination);
  }

  HRESULT read_front_buffer(IDXGISwapChain1 *chain, D3DFORMAT format, IDirect3DSurface9 *destination);

  // managed resources stay in Metal memory for the life of the device, so there is nothing to give back
  HRESULT STDMETHODCALLTYPE EvictManagedResources() override;
  HRESULT STDMETHODCALLTYPE SetCursorProperties(UINT XHotSpot, UINT YHotSpot,
                                                IDirect3DSurface9 *cursor_bitmap) override;
  void STDMETHODCALLTYPE SetCursorPosition(int X, int Y, DWORD Flags) override;
  WINBOOL STDMETHODCALLTYPE ShowCursor(WINBOOL bShow) override;
  HRESULT STDMETHODCALLTYPE CreateAdditionalSwapChain(D3DPRESENT_PARAMETERS *pPresentationParameters,
                                                      IDirect3DSwapChain9 **pSwapChain) override;
  HRESULT STDMETHODCALLTYPE SetDialogBoxMode(WINBOOL bEnableDialogs) override { return D3DERR_INVALIDCALL; }
  void STDMETHODCALLTYPE SetGammaRamp(UINT swap_chain, DWORD flags, const D3DGAMMARAMP *ramp) override;
  void STDMETHODCALLTYPE GetGammaRamp(UINT swap_chain, D3DGAMMARAMP *ramp) override;
  HRESULT STDMETHODCALLTYPE CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format,
                                          D3DPOOL Pool, IDirect3DTexture9 **ppTexture, HANDLE *pSharedHandle) override;
  HRESULT STDMETHODCALLTYPE CreateVolumeTexture(UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage,
                                                D3DFORMAT Format, D3DPOOL Pool,
                                                IDirect3DVolumeTexture9 **ppVolumeTexture,
                                                HANDLE *pSharedHandle) override;
  HRESULT STDMETHODCALLTYPE CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool,
                                              IDirect3DCubeTexture9 **ppCubeTexture, HANDLE *pSharedHandle) override;
  HRESULT STDMETHODCALLTYPE CreateVertexBuffer(UINT length, DWORD usage, DWORD fvf, D3DPOOL pool,
                                               IDirect3DVertexBuffer9 **vertex_buffer,
                                               HANDLE *shared_handle) override;
  HRESULT STDMETHODCALLTYPE CreateIndexBuffer(UINT length, DWORD usage, D3DFORMAT format, D3DPOOL pool,
                                              IDirect3DIndexBuffer9 **index_buffer, HANDLE *shared_handle) override;
  HRESULT STDMETHODCALLTYPE UpdateSurface(IDirect3DSurface9 *src_surface, const RECT *src_rect,
                                          IDirect3DSurface9 *dst_surface, const POINT *dst_point) override;
  HRESULT STDMETHODCALLTYPE UpdateTexture(IDirect3DBaseTexture9 *pSourceTexture,
                                          IDirect3DBaseTexture9 *pDestinationTexture) override;
  HRESULT STDMETHODCALLTYPE StretchRect(IDirect3DSurface9 *src_surface, const RECT *src_rect,
                                        IDirect3DSurface9 *dst_surface, const RECT *dst_rect,
                                        D3DTEXTUREFILTERTYPE filter) override;
  HRESULT STDMETHODCALLTYPE ColorFill(IDirect3DSurface9 *surface, const RECT *rect, D3DCOLOR colour) override;
  HRESULT STDMETHODCALLTYPE CreateRenderTarget(UINT Width, UINT Height, D3DFORMAT Format,
                                               D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality,
                                               WINBOOL Lockable, IDirect3DSurface9 **ppSurface,
                                               HANDLE *pSharedHandle) override;
  HRESULT STDMETHODCALLTYPE CreateDepthStencilSurface(UINT Width, UINT Height, D3DFORMAT Format,
                                                      D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality,
                                                      WINBOOL Discard, IDirect3DSurface9 **ppSurface,
                                                      HANDLE *pSharedHandle) override;
  HRESULT create_depth_stencil_surface(UINT width, UINT height, D3DFORMAT format, D3DMULTISAMPLE_TYPE multisample,
                                       DWORD quality, WINBOOL discard, DWORD extra_usage,
                                       IDirect3DSurface9 **surface, HANDLE *shared_handle, bool implicit = false);
  HRESULT STDMETHODCALLTYPE SetRenderTarget(DWORD render_target, IDirect3DSurface9 *surface) override;
  HRESULT STDMETHODCALLTYPE SetDepthStencilSurface(IDirect3DSurface9 *surface) override;
  HRESULT STDMETHODCALLTYPE GetDepthStencilSurface(IDirect3DSurface9 **surface) override;
  HRESULT STDMETHODCALLTYPE SetTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX *matrix) override;
  HRESULT STDMETHODCALLTYPE GetTransform(D3DTRANSFORMSTATETYPE state, D3DMATRIX *matrix) override;
  HRESULT STDMETHODCALLTYPE MultiplyTransform(D3DTRANSFORMSTATETYPE state, const D3DMATRIX *matrix) override;
  HRESULT STDMETHODCALLTYPE SetViewport(const D3DVIEWPORT9 *viewport) override;
  HRESULT STDMETHODCALLTYPE GetViewport(D3DVIEWPORT9 *viewport) override;
  // the lights and the material are the device state's (d3d9_device_state.hpp): these calls are the interface over it
  HRESULT STDMETHODCALLTYPE SetMaterial(const D3DMATERIAL9 *material) override {
    const HRESULT hr = state_.lights().set_material(material);
    touch_fixed(Stale::Constants, Stale::No);
    if (SUCCEEDED(hr) && recording_)
      record(StateKey{StateKey::Material, 0, 0});
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetMaterial(D3DMATERIAL9 *pMaterial) override {
    return state_.lights().get_material(pMaterial);
  }
  HRESULT STDMETHODCALLTYPE SetLight(DWORD index, const D3DLIGHT9 *light) override {
    D3DLIGHT9 before{};
    state_.lights().get_light(index, &before);
    const HRESULT hr = state_.lights().set_light(index, light);
    if (SUCCEEDED(hr))
      touch_fixed(before.Type == light->Type ? Stale::Constants : Stale::Program, Stale::No);
    if (SUCCEEDED(hr) && recording_)
      record(StateKey{StateKey::Light, index, 0});
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetLight(DWORD Index, D3DLIGHT9 *light) override {
    return state_.lights().get_light(Index, light);
  }
  HRESULT STDMETHODCALLTYPE LightEnable(DWORD Index, WINBOOL Enable) override {
    WINBOOL before = FALSE;
    state_.lights().get_light_enable(Index, &before);
    const HRESULT hr = state_.lights().enable_light(Index, Enable);
    if (!before != !Enable)
      touch_fixed(Stale::Program, Stale::No);
    if (SUCCEEDED(hr) && recording_)
      record(StateKey{StateKey::LightEnable, Index, 0});
    return hr;
  }
  HRESULT STDMETHODCALLTYPE GetLightEnable(DWORD Index, WINBOOL *pEnable) override {
    return state_.lights().get_light_enable(Index, pEnable);
  }
  std::vector<DWORD> light_indices() { return state_.lights().indices(); }
  // the six user clip planes the caps report (MaxUserClipPlanes): a draw is cut by the ones D3DRS_CLIPPLANEENABLE
  // names, in world space for the fixed-function path and in clip space for a vertex shader's (d3d9_device_state.hpp)
  HRESULT STDMETHODCALLTYPE SetClipPlane(DWORD index, const float *plane) override {
    if (!plane)
      return D3DERR_INVALIDCALL;
    // Wine d3d9 device.c clamps an index past the device's MaxUserClipPlanes to the last plane instead of
    // refusing it: every SetClipPlane lands on the last slot the caps offer (winetest test_user_clip_planes
    // reads the last-set plane back through higher indices)
    state_.set_clip_plane(index < DeviceState::kClipPlanes ? index : DeviceState::kClipPlanes - 1, plane);
    if (recording_)
      record(StateKey{StateKey::ClipPlane, index < DeviceState::kClipPlanes ? index : DeviceState::kClipPlanes - 1, 0});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetClipPlane(DWORD index, float *plane) override {
    if (!plane)
      return D3DERR_INVALIDCALL;
    // GetClipPlane never refuses: Wine clamps to the stateblock's clip-plane count and copies the stored vec4
    // (zero-filled until a SetClipPlane names it) — winetest test_user_clip_planes reads D3D_OK and zero planes
    // for every index under 2 * D3DMAXUSERCLIPPLANES
    state_.clip_plane(index < DeviceState::kClipPlanes ? index : DeviceState::kClipPlanes - 1, plane);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetRenderState(D3DRENDERSTATETYPE state, DWORD value) override;
  HRESULT STDMETHODCALLTYPE GetRenderState(D3DRENDERSTATETYPE state, DWORD *value) override;
  HRESULT STDMETHODCALLTYPE CreateStateBlock(D3DSTATEBLOCKTYPE Type, IDirect3DStateBlock9 **ppSB) override;
  HRESULT STDMETHODCALLTYPE BeginStateBlock() override;
  HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DStateBlock9 **ppSB) override;
  HRESULT STDMETHODCALLTYPE SetClipStatus(const D3DCLIPSTATUS9 *clip_status) override { return D3DERR_INVALIDCALL; }
  HRESULT STDMETHODCALLTYPE GetClipStatus(D3DCLIPSTATUS9 *pClipStatus) override { return D3DERR_INVALIDCALL; }
  HRESULT STDMETHODCALLTYPE GetTexture(DWORD Stage, IDirect3DBaseTexture9 **ppTexture) override;
  HRESULT STDMETHODCALLTYPE SetTexture(DWORD Stage, IDirect3DBaseTexture9 *pTexture) override;
  HRESULT STDMETHODCALLTYPE GetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD *pValue) override;
  HRESULT STDMETHODCALLTYPE SetTextureStageState(DWORD Stage, D3DTEXTURESTAGESTATETYPE Type, DWORD Value) override;
  HRESULT STDMETHODCALLTYPE GetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD *pValue) override;
  HRESULT STDMETHODCALLTYPE SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) override;
  HRESULT STDMETHODCALLTYPE ValidateDevice(DWORD *pNumPasses) override;
  HRESULT STDMETHODCALLTYPE SetPaletteEntries(UINT palette_idx, const PALETTEENTRY *entries) override;
  HRESULT STDMETHODCALLTYPE GetPaletteEntries(UINT PaletteNumber, PALETTEENTRY *pEntries) override;
  HRESULT STDMETHODCALLTYPE SetCurrentTexturePalette(UINT PaletteNumber) override;
  HRESULT STDMETHODCALLTYPE GetCurrentTexturePalette(UINT *PaletteNumber) override;
  HRESULT STDMETHODCALLTYPE SetScissorRect(const RECT *rect) override;
  HRESULT STDMETHODCALLTYPE GetScissorRect(RECT *pRect) override;
  HRESULT STDMETHODCALLTYPE SetSoftwareVertexProcessing(WINBOOL software) override;
  WINBOOL STDMETHODCALLTYPE GetSoftwareVertexProcessing() override { return software_vertex_processing_; }
  // the value is kept and nothing is tessellated: the caps have no D3DDEVCAPS_NPATCHES
  HRESULT STDMETHODCALLTYPE SetNPatchMode(float segments) override {
    npatch_segments_ = segments;
    return D3D_OK;
  }
  float STDMETHODCALLTYPE GetNPatchMode() override { return npatch_segments_; }
  HRESULT STDMETHODCALLTYPE DrawPrimitive(D3DPRIMITIVETYPE type, UINT start_vertex, UINT primitive_count) override;
  HRESULT STDMETHODCALLTYPE DrawIndexedPrimitive(
      D3DPRIMITIVETYPE type, INT base_vertex, UINT min_vertex, UINT vertex_count, UINT start_index,
      UINT primitive_count
  ) override;
  HRESULT STDMETHODCALLTYPE DrawPrimitiveUP(
      D3DPRIMITIVETYPE type, UINT primitive_count, const void *vertices, UINT stride
  ) override;
  HRESULT STDMETHODCALLTYPE DrawIndexedPrimitiveUP(D3DPRIMITIVETYPE primitive_type, UINT min_vertex_idx,
                                                   UINT vertex_count, UINT primitive_count, const void *index_data,
                                                   D3DFORMAT index_format, const void *data, UINT stride) override;
  // the fixed-function transform and lighting done on the CPU into a buffer of screen-space vertices: stream 0's
  // vertices in the FVF the device has, transformed, divided and mapped through the viewport as a draw would, and lit
  // as a draw would light them (d3d9_device_draw.cpp)
  HRESULT STDMETHODCALLTYPE ProcessVertices(UINT source_start, UINT destination_index, UINT vertex_count,
                                            IDirect3DVertexBuffer9 *destination,
                                            IDirect3DVertexDeclaration9 *destination_declaration,
                                            DWORD flags) override;
  HRESULT STDMETHODCALLTYPE CreateVertexDeclaration(const D3DVERTEXELEMENT9 *elements,
                                                    IDirect3DVertexDeclaration9 **declaration) override;
  HRESULT STDMETHODCALLTYPE SetVertexDeclaration(IDirect3DVertexDeclaration9 *pDecl) override;
  HRESULT STDMETHODCALLTYPE GetVertexDeclaration(IDirect3DVertexDeclaration9 **ppDecl) override;
  HRESULT STDMETHODCALLTYPE SetFVF(DWORD fvf) override;
  HRESULT STDMETHODCALLTYPE GetFVF(DWORD *fvf) override;
  HRESULT STDMETHODCALLTYPE CreateVertexShader(const DWORD *byte_code, IDirect3DVertexShader9 **shader) override;
  // `counted_device` is false for a shader the device itself keeps, so the object cannot hold a reference cycle on it
  HRESULT create_vertex_shader(const DWORD *byte_code, IDirect3DVertexShader9 **shader, bool counted_device);
  HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DVertexShader9 *shader) override;
  HRESULT STDMETHODCALLTYPE GetVertexShader(IDirect3DVertexShader9 **shader) override;
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(UINT start, const float *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantF(UINT start, float *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantI(UINT start, const int *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantI(UINT start, int *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE SetVertexShaderConstantB(UINT start, const WINBOOL *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetVertexShaderConstantB(UINT start, WINBOOL *data, UINT count) override;  HRESULT STDMETHODCALLTYPE SetStreamSource(UINT stream, IDirect3DVertexBuffer9 *buffer, UINT offset, UINT stride) override;
  // a state block restores a cleared stream with the stride it recorded (zero included), while the API call keeps the
  // stride when the call names none, so a block cannot restore through SetStreamSource alone
  HRESULT restore_stream_source(UINT stream, IDirect3DVertexBuffer9 *buffer, UINT offset, UINT stride);
  HRESULT STDMETHODCALLTYPE GetStreamSource(
      UINT stream, IDirect3DVertexBuffer9 **buffer, UINT *offset, UINT *stride
  ) override;
  HRESULT STDMETHODCALLTYPE SetStreamSourceFreq(UINT stream, UINT setting) override;
  HRESULT STDMETHODCALLTYPE GetStreamSourceFreq(UINT stream, UINT *setting) override;
  HRESULT STDMETHODCALLTYPE SetIndices(IDirect3DIndexBuffer9 *indices) override;
  HRESULT STDMETHODCALLTYPE GetIndices(IDirect3DIndexBuffer9 **indices) override;
  HRESULT STDMETHODCALLTYPE CreatePixelShader(const DWORD *byte_code, IDirect3DPixelShader9 **shader) override;
  // `counted_device` is false for a shader the device itself keeps, so the object cannot hold a reference cycle on it
  HRESULT create_pixel_shader(const DWORD *byte_code, IDirect3DPixelShader9 **shader, bool counted_device);
  HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DPixelShader9 *shader) override;
  HRESULT STDMETHODCALLTYPE GetPixelShader(IDirect3DPixelShader9 **shader) override;
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(UINT start, const float *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantF(UINT start, float *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantI(UINT start, const int *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantI(UINT start, int *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE SetPixelShaderConstantB(UINT start, const WINBOOL *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE GetPixelShaderConstantB(UINT start, WINBOOL *data, UINT count) override;
  HRESULT STDMETHODCALLTYPE DrawRectPatch(UINT handle, const float *segment_count,
                                          const D3DRECTPATCH_INFO *patch_info) override {
    return D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE DrawTriPatch(UINT handle, const float *segment_count,
                                         const D3DTRIPATCH_INFO *patch_info) override {
    return D3DERR_INVALIDCALL;
  }
  HRESULT STDMETHODCALLTYPE DeletePatch(UINT Handle) override { return D3DERR_INVALIDCALL; }
  HRESULT STDMETHODCALLTYPE CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9 **ppQuery) override;

  // IDirect3DDevice9Ex: the same device through the extended interface. the calls that have a non-Ex form are that
  // form with the extra argument dropped; the display mode is the one the chain reports, in the Ex structure
  HRESULT STDMETHODCALLTYPE PresentEx(const RECT *source, const RECT *destination, HWND window, const RGNDATA *dirty,
                                      DWORD flags) override;
  HRESULT STDMETHODCALLTYPE CheckDeviceState(HWND destination_window) override;

  HRESULT STDMETHODCALLTYPE ResetEx(D3DPRESENT_PARAMETERS *present_parameters, D3DDISPLAYMODEEX *mode) override {
    // a full-screen chain names its mode, which is the back buffer's size, and a windowed one has none (Wine d3d9ex.c
    // test_reset_ex)
    if (!present_parameters || !present_parameters->Windowed != !!mode ||
        (mode && (mode->Width != present_parameters->BackBufferWidth ||
                  mode->Height != present_parameters->BackBufferHeight)))
      return D3DERR_INVALIDCALL;
    return Reset(present_parameters);
  }

  HRESULT STDMETHODCALLTYPE CreateRenderTargetEx(UINT width, UINT height, D3DFORMAT format,
                                                 D3DMULTISAMPLE_TYPE multisample, DWORD multisample_quality,
                                                 WINBOOL lockable, IDirect3DSurface9 **surface, HANDLE *shared_handle,
                                                 DWORD usage) override {
    // Ex usage must be 0 for a colour RT; any usage (or a depth format via CreateRenderTarget) is INVALIDCALL
    // (Wine d3d9ex.c test_resource_access SURFACE_RT_EX).
    if (usage)
      return D3DERR_INVALIDCALL;
    return CreateRenderTarget(width, height, format, multisample, multisample_quality, lockable, surface,
                              shared_handle);
  }

  HRESULT STDMETHODCALLTYPE CreateOffscreenPlainSurfaceEx(UINT width, UINT height, D3DFORMAT format, D3DPOOL pool,
                                                          IDirect3DSurface9 **surface, HANDLE *shared_handle,
                                                          DWORD usage) override {
    // it takes no usage of its own, and a refusal clears the pointer (Wine d3d9ex.c test_resource_access,
    // test_format_unknown)
    if (usage) {
      if (surface)
        *surface = nullptr;
      return D3DERR_INVALIDCALL;
    }
    return CreateOffscreenPlainSurface(width, height, format, pool, surface, shared_handle);
  }

  HRESULT STDMETHODCALLTYPE CreateDepthStencilSurfaceEx(UINT width, UINT height, D3DFORMAT format,
                                                        D3DMULTISAMPLE_TYPE multisample, DWORD multisample_quality,
                                                        WINBOOL discard, IDirect3DSurface9 **surface,
                                                        HANDLE *shared_handle, DWORD usage) override {
    // The Ex call's usage is not the depth-stencil bit: that bit is implied. Requesting it explicitly is the one
    // documented invalid usage (Wine's d3d9ex conformance test covers exactly that distinction).
    if (usage & D3DUSAGE_DEPTHSTENCIL)
      return D3DERR_INVALIDCALL;
    if (usage & ~(DWORD)D3DUSAGE_RESTRICTED_CONTENT)
      return D3DERR_INVALIDCALL;
    return create_depth_stencil_surface(width, height, format, multisample, multisample_quality, discard, usage, surface,
                                        shared_handle);
  }

  HRESULT STDMETHODCALLTYPE GetDisplayModeEx(UINT swap_chain, D3DDISPLAYMODEEX *mode,
                                             D3DDISPLAYROTATION *rotation) override {
    if (swap_chain != 0 || !mode || mode->Size != sizeof(D3DDISPLAYMODEEX))
      return D3DERR_INVALIDCALL;
    D3DDISPLAYMODE current{};
    if (HRESULT hr = display_mode(&current); FAILED(hr))
      return hr;
    mode->Size = sizeof(D3DDISPLAYMODEEX);
    mode->Width = current.Width;
    mode->Height = current.Height;
    mode->RefreshRate = current.RefreshRate;
    mode->Format = current.Format;
    mode->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
    if (rotation)
      *rotation = D3DDISPLAYROTATION_IDENTITY;
    return S_OK;
  }

  // the frames a game may queue ahead: D3D9Ex accepts 0 to 30, and 0 is the default of 3 (Wine d3d9ex.c
  // test_frame_latency: 30 succeeds and 31 is D3DERR_INVALIDCALL)
  HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT max_latency) override {
    if (max_latency > 30)
      return D3DERR_INVALIDCALL;
    max_frame_latency_ = max_latency ? max_latency : 3;
    // a lost device takes it with its next backend
    if (d3d11_device_)
      apply_frame_latency();
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *max_latency) override {
    if (!max_latency)
      return D3DERR_INVALIDCALL;
    *max_latency = max_frame_latency_;
    return S_OK;
  }

  // the GPU thread's priority is kept as D3D9Ex's range of -7 to 7 and read back; Metal schedules the work itself
  HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT *priority) override {
    if (!priority)
      return D3DERR_INVALIDCALL;
    *priority = gpu_thread_priority_;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT priority) override {
    if (priority < -7 || priority > 7)
      return D3DERR_INVALIDCALL;
    gpu_thread_priority_ = priority;
    return S_OK;
  }

  // waits for the display's next vertical blank, through the output's own WaitForVBlank where DXGI has one
  // (Microsoft Learn, IDirect3DDevice9Ex::WaitForVBlank / IDXGIOutput::WaitForVBlank)
  HRESULT STDMETHODCALLTYPE WaitForVBlank(UINT swap_chain) override;

  // every resource lives in the Metal device's memory, which the GPU reads without a residency transition: a resource
  // this device made is resident, and the call checks its arguments rather than assuming them (Microsoft Learn,
  // IDirect3DDevice9Ex::CheckResourceResidency)
  HRESULT STDMETHODCALLTYPE CheckResourceResidency(IDirect3DResource9 **resources, UINT32 count) override;

  // a device whose frames the GPU failed is lost (lost_reason), and any other is fine

  HRESULT STDMETHODCALLTYPE SetConvolutionMonoKernel(UINT, UINT, float *, float *) override {
    ERR_ONCE("D3D9: SetConvolutionMonoKernel is not provided by this build.");
    return D3DERR_INVALIDCALL;
  }

  HRESULT STDMETHODCALLTYPE ComposeRects(IDirect3DSurface9 *, IDirect3DSurface9 *, IDirect3DVertexBuffer9 *, UINT,
                                         IDirect3DVertexBuffer9 *, D3DCOMPOSERECTSOP, INT, INT) override {
    ERR_ONCE("D3D9: ComposeRects is not provided by this build.");
    return D3DERR_INVALIDCALL;
  }

  // whether the device is recording a state block (BeginStateBlock until EndStateBlock), which a block's Capture and
  // Apply refuse, as D3D9's do
  bool state_block_recording() const {
    return recording_;
  }

private:
  // Let go of the children the device owned, so their private references can run down; the object stays alive while
  // any child still holds one, and that child can still name a valid device. The D3D11 device, context and DXGI chain
  // stay: they hold no D3D9 reference, and a retained swap chain's calls reach the device through them.
  void release_device_children();
  std::atomic<ULONG> app_refs_{1};
  std::atomic<ULONG> child_refs_{0};
  std::atomic<bool> torn_down_{false};

  // the state a Reset loses: the bindings, the shaders set, the textures, the constants, the render states and the
  // texture stages go back to the defaults a device is made with. the shader objects an application made survive, as
  // D3D9's do; they are only unbound here.
  void reset_state();
  // the chain the device presents through, over the device it has: a Reset that recreates the device makes a new one,
  // and the chain object an application may still hold answers the same device's frames through it
  class On12;
  HRESULT query_on12(void **out);
  HRESULT create_backend();
  void apply_frame_latency();
  friend class MTLD3D9SwapChain;
  friend class MTLD3D9Surface;
  friend class MTLD3D9StateBlock;
  HRESULT create_chain(D3DPRESENT_PARAMETERS &parameters, IDirect3DSwapChain9 **additional = nullptr);
  // the device once its chain is the present parameters': the state is lost, the viewport and the scissor rectangle are
  // the whole of the new frame, a chain with an automatic depth-stencil surface gets one of the new size, and the
  // caller's parameters report the fields D3D9 says a reset leaves to be queried again
  HRESULT reset_chain(D3DPRESENT_PARAMETERS *parameters);
  HRESULT finish_reset(D3DPRESENT_PARAMETERS *parameters);
  // a lost device's Reset: the failed Direct3D 11 device and everything the device held on it are released, a new one
  // is made over the same adapter with the same chain, and the managed pool's contents are put back on it. The caller
  // has already checked the present parameters and set present_
  void discard_backend();
  HRESULT recreate_after_loss();
  bool removed() const { return !d3d11_device_ || FAILED(d3d11_device_->GetDeviceRemovedReason()); }
  HRESULT ensure_render_target();
  // the depth-stencil view when it can be bound with the current target set. D3D9 keeps the surface bound across a
  // target of another size and clips it; D3D11 needs one at least as large with the same sample count, so while it is
  // not the view is left out of a draw and comes back when a matching target is set again -- the binding itself is not
  // dropped (Wine visual.c test_mipmap_autogen sets a 1024x1024 target, then the back buffer, and clears depth)
  ID3D11DepthStencilView *bound_depth_stencil() const;
  // whether slot 0 holds a NULL-format target, which a draw writes no colour to
  bool null_target() const;
  void bind_targets(bool srgb);
  // let go of the private reference on a slot's target, if this device holds one
  void release_render_target(UINT index);
  // let go of the bound depth-stencil surface: an application-created one through its private reference, the automatic
  // one (implicit, and the device's) without one
  void clear_depth_stencil();
  // destroy the automatic depth-stencil surface with the device or the chain that made it
  void destroy_depth_stencil();
  // D3DERR_DEVICELOST while the D3D11 device under this one is removed, S_OK otherwise: the calls that draw or present
  // answer it, and TestCooperativeLevel is it
  HRESULT lost_reason() const;
  // a surface of this device's, of the kind a target or a depth-stencil surface has to be; reached through
  // QueryInterface, so a surface of someone else's is refused rather than misread
  HRESULT device_surface(IDirect3DSurface9 *surface, bool depth_stencil, IMTLD3D9Surface **out);
  // the render target view of the level and slice a surface is, and the scaled copy StretchRect draws into it
  // (d3d9_device_transfer.cpp)
  ID3D11RenderTargetView *surface_render_view(IMTLD3D9Surface *surface);
  HRESULT stretch_blit(IMTLD3D9Surface *source, const D3D11_BOX &source_box, IMTLD3D9Surface *target,
                       const RECT &destination, bool linear);
  HRESULT stretch_yuv(IDirect3DSurface9 *source, const RECT &src, IDirect3DSurface9 *destination, const RECT &dst,
                      bool linear);
  HRESULT ensure_blit_objects();
  void release_blit_objects();
  HRESULT read_surface(ID3D11Texture2D *source, UINT subresource, IDirect3DSurface9 *destination,
                       D3DFORMAT display_format);
  ID3D11Texture2D *blit_scratch(UINT width, UINT height, DXGI_FORMAT format,
                               D3D11_USAGE usage = D3D11_USAGE_DEFAULT);
  bool multisampled_chain() const { return present_.MultiSampleType != D3DMULTISAMPLE_NONE; }

  ComPtr<IDirect3D9> direct3d_;
  // Direct3DCreate9Ex made this device: only then does QueryInterface answer IDirect3DDevice9Ex
  bool extended_ = false;
  const Adapter9 &adapter_; // owned by direct3d_
  UINT adapter_ordinal_ = 0;
  D3DCAPS9 caps_{};
  // CreateDevice's hFocusWindow: GetCreationParameters reports it and it must not receive device-window style
  // changes when hDeviceWindow is a different HWND (Wine device.c test_window_styles).
  HWND window_ = nullptr;
  bool owns_focus_ = false;
  // The HWND the implicit chain presents through: present_.hDeviceWindow when set, otherwise the focus window.
  HWND present_hwnd() const {
    if (present_.hDeviceWindow && IsWindow(present_.hDeviceWindow))
      return present_.hDeviceWindow;
    return window_;
  }
  DWORD behavior_flags_ = 0;
  WINBOOL software_vertex_processing_ = FALSE;
  static constexpr DWORD kSoftwareProcessing = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_MIXED_VERTEXPROCESSING;
  // the GPU processes the vertices all the same. what the mode gives a program is its larger register files
  bool processes_in_software() const {
    return software_vertex_processing_ || (behavior_flags_ & D3DCREATE_SOFTWARE_VERTEXPROCESSING);
  }
  // Fullscreen focus-loss: DEVICELOST while another window is foreground; DEVICENOTRESET once focus returns until Reset.
  enum class Cooperative { Ok, Lost, NotReset };
  Cooperative cooperative_ = Cooperative::Ok;
  // the display is in the mode a full-screen chain asked for
  bool mode_changed_ = false;
  void change_display_mode(const D3DPRESENT_PARAMETERS &parameters);
  void restore_display_mode();
  // Fullscreen window management (Wine device.c test_window_style / wndproc).
  bool styles_saved_ = false;
  bool focus_subclassed_ = false;
  // the focus window's application is not the active one, as WM_ACTIVATEAPP told it
  bool occluded_ = false;
  bool fullscreen_restore_used_ = false;
  LONG saved_device_style_ = 0;
  LONG saved_device_exstyle_ = 0;
  RECT saved_device_rect_{};
  WNDPROC focus_wndproc_ = nullptr;
  void apply_fullscreen_window_state(bool fullscreen);
  void save_device_window_styles_if_needed();
  RECT fullscreen_monitor_rect() const;
  WNDPROC focus_wndproc_for_forward() const { return focus_wndproc_; }

public:
  void notify_focus_lost();
  void notify_focus_gained();
  void restore_fullscreen_window_if_needed();
  bool exclusive_occluded() const;

private:
  D3DPRESENT_PARAMETERS present_{};
  UINT width_ = 0, height_ = 0;
  using Palette = std::array<PALETTEENTRY, UINT8_MAX + 1>;
  std::map<UINT16, Palette> palettes_;
  UINT16 current_palette_ = 0;
  float npatch_segments_ = 0.0f;

  // the factory the device makes its chain through: a Reset that recreates the device makes a new chain, since a DXGI
  // chain belongs to the device that made it
  ComPtr<IDXGIFactory2> factory_;
  ComPtr<ID3D11Device> d3d11_device_;
  ComPtr<ID3D11DeviceContext> context_;
  // the same context, as the one that clears a part of a view (ID3D11DeviceContext1::ClearView): D3D11's own
  // ClearRenderTargetView and ClearDepthStencilView clear the whole of it
  ComPtr<ID3D11DeviceContext1> context1_;
  std::unique_ptr<MTLD3D9SwapChain> swap_chain_;
  std::vector<MTLD3D9SwapChain *> additional_chains_;
  // the resources a Reset rebuilds on the device it makes (the managed pool): each registers itself when it is made and
  // unregisters itself when it is destroyed (d3d9_texture.cpp)
  DeviceResourceRef *reset_targets_ = nullptr;

  // SetCursorProperties builds an HCURSOR from the surface bits (Wine device.c GetCursorInfo).
  bool cursor_set_ = false;
  HCURSOR cursor_handle_ = nullptr;
  UINT cursor_hotspot_x_ = 0, cursor_hotspot_y_ = 0;
  bool cursor_visible_ = false;
  int cursor_x_ = 0, cursor_y_ = 0;
  bool in_scene_ = false;
  // what SetMaximumFrameLatency and SetGPUThreadPriority were given: D3D9Ex's defaults until they are called
  UINT max_frame_latency_ = 3;
  INT gpu_thread_priority_ = 0;

  // the surfaces the frame is drawn into, from 0 to the highest SetRenderTarget set: slot 0 is the back buffer until
  // SetRenderTarget names another one, and is the one the viewport, the scissor rectangle and the depth-stencil pair are
  // sized by. A pixel shader writes oC0 to the first and oC3 to the last (d3d9_device_targets.cpp)
  IDirect3DSurface9 *render_targets_[kMaxRenderTargets]{};
  // the private reference this device holds on a target the application made; the implicit back buffer is the device's
  // own and has none, so binding it is not counted in the slot
  IMTLD3D9Surface *render_target_objects_[kMaxRenderTargets]{};
  ComPtr<ID3D11RenderTargetView> render_target_views_[kMaxRenderTargets];
  // the sRGB view of a target, which a draw under D3DRS_SRGBWRITEENABLE writes through
  ID3D11RenderTargetView *srgb_target_view(UINT at);
  UINT render_target_count_ = 0;
  // whether the targets were last bound through their sRGB views: Metal keeps a render pass's attachments, so binding
  // the other view ends the pass (d3d9_device_draw.cpp prepare_draw)
  bool bound_srgb_ = false;
  // this draw's D3DRS_SRGBWRITEENABLE is done by its pixel program, through the plain view (prepare_draw)
  bool srgb_in_shader_ = false;
  uint64_t srgb_switches_ = 0;
  UINT target_width_ = 0, target_height_ = 0;
  // the sample count of the render target set's slot 0, which every other target and the depth surface must match
  UINT target_samples_ = 1;
  MTLD3D9Surface *depth_stencil_ = nullptr;
  // whether this device holds a private reference on the bound depth-stencil surface (an application-created one);
  // the automatic surface is implicit and the device owns it without a counted reference
  bool depth_stencil_held_ = false;
  ComPtr<ID3D11DepthStencilView> depth_stencil_view_;
  D3DVIEWPORT9 viewport_{};
  // the application's scissor rectangle, which D3DRS_SCISSORTESTENABLE clips a draw to: the intersection of it and the
  // viewport is the draw's clip rectangle (IDirect3DDevice9::SetScissorRect)
  RECT scissor_rect_{};
  // the clip rectangle a draw runs under: the viewport, narrowed by the scissor rectangle while the scissor test is on
  RECT clip_rect() const;
  // the state a draw is made from: the render states, the world, view and projection transforms with their composition,
  // and the eight lights with their enables and the material. One object, one owner (d3d9_device_state.hpp); a Reset
  // is its reset, and a state block captures and restores it through the interface above
  DeviceState state_;

  // the state a draw reads: the FVF or the declaration, the streams a declaration names and the indices
  DWORD fvf_ = 0;
  // held through a private reference: SetVertexDeclaration must not change the application's refcount (Wine's device
  // test checks it), and a declaration released while it is set still draws (Wine visual.c test_color_vertex)
  IDirect3DVertexDeclaration9 *declaration_ = nullptr;
  Rc<IMTLD3D9VertexDeclaration> declaration_inputs_;
  // SetFVF's declarations, one per format for the device's lifetime, as D3D9 keeps them: the application's counts on
  // them are its own (they can fall to zero while the device still holds the format), and the cache frees them.
  std::map<DWORD, MTLD3D9VertexDeclaration *> fvf_declarations_;
  struct StreamSlot {
    // borrowed from the application and held through a private reference on the buffer: SetStreamSource does not change
    // the count the application sees, and the device can still draw from a buffer it released
    IDirect3DVertexBuffer9 *source = nullptr;
    IMTLD3D9Buffer *buffer = nullptr;
    UINT offset = 0;
    UINT stride = 0;
  };
  StreamSlot streams_[kMaxStreams];
  UINT dirty_streams_ = 0;
  // read by the buffers' locks (Buffer9Storage)
  std::atomic<UINT> draws_ = 0;
  HRESULT upload_open_buffers();
  void bind_streams();
  // stream zero of one draw: what vertex_ring_ was last given
  void bind_ring_vertices(UINT stride);
  void release_stream(UINT stream);
  void clear_stream(UINT stream);
  IDirect3DIndexBuffer9 *indices_ = nullptr;
  IMTLD3D9Buffer *index_buffer_ = nullptr;
  void release_indices();
  // the vertices a UP draw carries, and its indices and the triangle list a fan is expanded into
  UploadRing vertex_ring_{D3D11_BIND_VERTEX_BUFFER}, index_ring_{D3D11_BIND_INDEX_BUFFER};
  // ProcessVertices completes its readback before returning, so every shader can reuse one pair.
  struct VertexReadback {
    ComPtr<ID3D11Buffer> output, staging;
    UINT capacity = 0;
    HRESULT reserve(ID3D11Device *device, UINT bytes);
  } vertex_readback_;
  // SetTexture holds a private reference: the application's public count is unchanged (Wine's test_refcount)
  IDirect3DBaseTexture9 *textures_[kTotalTextureStages]{};
  IMTLD3D9Texture *texture_sources_[kTotalTextureStages]{};
  // the slots whose texture is comparison-sampled, a bit each
  UINT depth_textures_ = 0;
  // the slots whose texture has levels of the device's making under the game's one (D3DUSAGE_AUTOGENMIPMAP), a bit each
  UINT generated_textures_ = 0;
  // the slots whose sampler asks for FETCH4 of a texture that has it
  UINT fetch4_textures_ = 0;
  void update_fetch4(UINT slot);
  void generate_levels();
  void clear_texture(UINT slot);
  static constexpr UINT kPixelTextures = (1u << kTextureStages) - 1;
  static constexpr UINT kAllTextures = (1u << kTotalTextureStages) - 1;
  // the slots a program's draw has to bind again, and those where D3D11 may still hold a texture and sampler
  UINT dirty_textures_ = kAllTextures;
  UINT bound_textures_ = 0;
  // the slots whose texture is a target of the draw too. they stay dirty, since each draw changes what the next samples
  UINT attached_textures_ = 0;
  bool attached(IMTLD3D9Texture &texture) const;
  void mark_attached_written();
  // the slots bound to a blank view, for want of a texture, and that view's colour and dimension
  UINT blank_textures_ = 0;
  UINT blank_whites_ = 0;
  UINT blank_cubes_ = 0;
  UINT blank_volumes_ = 0;
  // black and white, each 2D, cube and volume
  ComPtr<ID3D11ShaderResourceView> blank_views_[2][3];
  // the texture, the sampler or the D3D11 binding of a slot changed. binding targets counts for every slot: D3D11
  // unbinds a texture that is a target, and leaves it unbound once it no longer is
  void touch_textures(UINT slots);
  SamplerState9 sampler_states_[kTotalTextureStages];
  TextureStageState9 texture_stages_[kMaxBlendStages];
  StreamFrequencies stream_freq_{};
  // the shaders a game made and set, and the constants it set for them: D3D9's tables are 256 float4s, 16 int4s and
  // 16 bools for a vertex shader, and the same for a pixel shader (IDirect3DDevice9::Set*ShaderConstant*). a device with
  // software vertex processing has more for a vertex shader
  // D3D9 SetVertexShader/SetPixelShader do not AddRef publicly (Wine device.c); they hold a private reference so a
  // bound shader survives a public Release (Wine visual.c alphatest_test).
  IDirect3DVertexShader9 *vertex_shader_ = nullptr;
  IDirect3DPixelShader9 *pixel_shader_ = nullptr;
  Rc<IMTLD3D9VertexShader> bound_vertex_;
  Rc<IMTLD3D9PixelShader> bound_pixel_;
  // the vertex shader a draw runs. one that needs software vertex processing fails the first draw without it, and the
  // fixed function makes the ones after (Wine visual.c test_mvp_software_vertex_shaders)
  IMTLD3D9VertexShader *drawn_vertex_ = nullptr;
  bool refused_vertex_ = false;
  void select_vertex_shader();
  void clear_bound_shaders() {
    vertex_shader_ = nullptr;
    bound_vertex_ = nullptr;
    select_vertex_shader();
    pixel_shader_ = nullptr;
    bound_pixel_ = nullptr;
  }
  ShaderConstants vertex_constants_{(behavior_flags_ & kSoftwareProcessing) != 0}, pixel_constants_;

  // what a pixel program with D3D9's alpha test and fog reads (register b3: c0 = ALPHAREF, c1 = fog
  // start/end/density, c2 = fog colour)
  ConstantBlock ps_alpha_constants_;
  // the BumpEnvState a ps_1.x bump instruction reads (register b4)
  ConstantBlock ps_bump_constants_;
  // the viewport a transformed (POSITIONT) vertex shader maps its screen-space position through (d3d9_shader_translator.cpp)
  ConstantBlock vs_viewport_;
  // the user clip planes, in clip space, a vertex program translated with them reads (register b3)
  ConstantBlock vs_clip_planes_;

  // the states a state block records: every call a block of that kind carries adds its state while the device is in
  // BeginStateBlock's recording mode (d3d9_state_block.cpp)
  void record(StateKey key);
  bool recording_ = false;
  std::vector<StateKey> recorded_keys_;
  // the state the device had when BeginStateBlock was called: every recorded setter captures its new value and then
  // restores this snapshot, because recording a block is not applying it to the device (Microsoft Learn, BeginStateBlock)
  ComPtr<MTLD3D9StateBlock> recording_snapshot_;
  std::vector<StateValue> recorded_values_;

  // the declaration a draw reads its vertices through, null while there is none
  IMTLD3D9VertexDeclaration *draw_declaration() const;
  // how D3DRS_VERTEXBLEND places vertices like these, and by how many weights
  UINT blend_weights(const FixedInputs &inputs) const;
  FixedVertexKey::Blend vertex_blend(const FixedInputs &inputs) const;
  VertexWorld vertex_world(const FixedInputs &inputs) const;
  // what every draw needs: the chain's back buffer as it is now, and the pipeline that draws it
  HRESULT prepare_draw();
  // the programs of the draw, a game's own or the fixed function's (d3d9_ff_program.hpp), and what they read
  HRESULT prepare_shader_draw();
  // the fixed function's programs for the state as it is, with their constants written. what no change of state left out
  // of date is kept
  void prepare_fixed_pixel();
  void prepare_fixed_vertex(const FixedInputs &inputs, UINT stages);
  FixedPixelKey fixed_pixel_key() const;
  FixedVertexKey fixed_vertex_key(const FixedInputs &inputs, UINT stages, bool divides) const;
  void write_fixed_pixel_constants();
  void write_fixed_vertex_constants();
  void write_fixed_vertex_matrices();
  // what the fixed function's pixel program takes from a texture: its dimension, and whether it has two channels only
  static std::pair<FixedPixelKey::Texture, bool> fixed_texture(const IMTLD3D9Texture *texture);
  void touch_fixed(Stale vertex, Stale pixel) {
    fixed_vertex_stale_ = std::max(fixed_vertex_stale_, vertex);
    fixed_pixel_stale_ = std::max(fixed_pixel_stale_, pixel);
  }
  // a vs_3_0 passthrough whose dcls match the declaration it is drawn over: one element per declaration input,
  // POSITION as the position, each colour and texture coordinate and any other usage the pixel stage reads as the
  // output its usage names (Wine visual.c pretransformed_varying_test draws a transformed monster declaration under
  // game pixel shaders that read blendweight, normal, fog, depth, tangent and binormal)
  HRESULT ensure_declaration_passthrough_vs(IMTLD3D9VertexDeclaration &declaration,
                                            IDirect3DVertexShader9 **shader);
  // a view of one white or opaque black texel, for a sampler without a texture
  HRESULT blank_view(D3D11_SRV_DIMENSION dimension, bool white, ID3D11ShaderResourceView *&view);
  // binds the slots of one stage, `count` from `first`, that changed since they were last bound
  HRESULT bind_program_textures(UINT first, UINT count, const ShaderBindings &program);
  HRESULT bind_pixel_program(const PixelProgram &program, ShaderConstants &constants);
  HRESULT bind_vertex_program(const VertexProgram &program, ShaderConstants &constants, const float *planes);
  // the viewport every draw is placed in and cut by (d3d9_device_shader.cpp)
  void bind_viewport_state();
  std::unordered_map<FixedVertexKey, ComPtr<MTLD3D9VertexShader>, FixedKeyHash<FixedVertexKey>> fixed_vertex_shaders_;
  std::unordered_map<FixedPixelKey, ComPtr<MTLD3D9PixelShader>, FixedKeyHash<FixedPixelKey>> fixed_pixel_shaders_;
  ShaderConstants fixed_vertex_constants_, fixed_pixel_constants_;
  // the programs of the last draw that ran the fixed function's, and what the state changed of them since
  struct {
    FixedPixelKey key;
    MTLD3D9PixelShader *shader = nullptr;
    UINT sampled = 0; // the stages it samples, a bit each
  } fixed_pixel_;
  struct {
    FixedInputs inputs;
    UINT stages = 0;
    bool divides = false;
    FixedVertexKey key;
    MTLD3D9VertexShader *shader = nullptr;
  } fixed_vertex_;
  Stale fixed_pixel_stale_ = Stale::Program, fixed_vertex_stale_ = Stale::Program;
  // a declaration-shaped passthrough is one per declaration: each is kept until the device ends
  std::unordered_map<VertexElements, ComPtr<IDirect3DVertexShader9>, VertexElements::Hash> declaration_passthroughs_;
  // the vertices or indices a primitive count is made of, with whether this milestone draws the topology at all
  static bool topology_count(D3DPRIMITIVETYPE type, UINT primitive_count, UINT &count);
  // the triangle list a D3DPT_TRIANGLEFAN draw is expanded into, in index_ring_ (D3D11 has no fan topology)
  HRESULT bind_fan_triangle_list(const void *indices, UINT index_size, UINT start_index, UINT primitive_count);
  static bool needs_wide_strip(D3DPRIMITIVETYPE type, UINT index_size, UINT min_vertex, UINT vertex_count);
  HRESULT bind_wide_strip(const uint16_t *indices, UINT count);
  // whether a primitive count is within D3DCAPS9::MaxPrimitiveCount
  bool primitive_count_fits(UINT primitive_count) const;
  HRESULT upload_up_vertices(const void *data, UINT first, UINT count, UINT stride);
  static D3D11_PRIMITIVE_TOPOLOGY topology_of(D3DPRIMITIVETYPE type);
  HRESULT draw_vertices(D3DPRIMITIVETYPE type, UINT primitive_count, UINT count, UINT start_vertex);
  // a rectangle's stencil: D3D11's ClearView writes depth of a DSV, not stencil, so a partial stencil clear is a draw
  // that replaces the stencil under each rectangle. it binds the backend's own objects, as stretch_blit does: a clear
  // neither reads the application's shaders, streams and stencil masks nor changes them
  HRESULT clear_stencil_rects(const D3D11_RECT *rects, UINT count, UINT8 stencil);

  // the objects StretchRect's scaled copy and clear_stencil_rects draw with, and the single-sample texture the copy
  // samples when the source cannot be sampled as it is
  ComPtr<ID3D11VertexShader> blit_vertex_shader_;
  ComPtr<ID3D11PixelShader> blit_pixel_shader_;
  ComPtr<ID3D11SamplerState> blit_point_sampler_, blit_linear_sampler_;
  ComPtr<ID3D11Buffer> blit_constants_;
  ComPtr<ID3D11BlendState> blit_blend_;
  ComPtr<ID3D11DepthStencilState> blit_depth_, stencil_fill_;
  ComPtr<ID3D11RasterizerState> blit_raster_;
  ComPtr<ID3D11Texture2D> blit_scratch_;
};

// makes a device over `adapter` for `window`, with the implicit swap chain
// CreateDevice's present parameters ask for
HRESULT create_device(IDirect3D9 *direct3d, IDXGIFactory2 *factory, const Adapter9 &adapter, UINT adapter_ordinal,
                      ComPtr<ID3D11Device> prepared, HWND window, DWORD behavior_flags,
                      D3DPRESENT_PARAMETERS &present,
                      IDirect3DDevice9 **device, bool extended = false);

} // namespace mullion::d3d9
