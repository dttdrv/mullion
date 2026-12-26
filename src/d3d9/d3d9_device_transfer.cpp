// the copies between surfaces a frame is read back through and the surfaces a frame is drawn from: ColorFill, which
// fills a default surface with a colour, StretchRect, which copies a rectangle of one surface to another (a scaled one
// is a draw of the source into the destination), UpdateSurface, which copies the CPU's bytes of a system-memory surface
// into a default one, and UpdateTexture, which does the same for the levels of a managed texture (Microsoft Learn,
// IDirect3DDevice9::ColorFill, ::StretchRect, ::UpdateSurface, ::UpdateTexture).
#include "d3d9_device.hpp"
#include "util_math.hpp"
#include "d3d9_clip_blit_shaders.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace mullion::d3d9 {

namespace {

float channel(D3DCOLOR colour, unsigned shift) { return (float)((colour >> shift) & 0xFF) / 255.0f; }

// equal endpoints and zero selectors yield one colour for all sixteen texels
std::array<uint64_t, 2>
solid_block(D3DFORMAT format, D3DCOLOR colour) {
  const auto endpoints = [](uint8_t value) -> uint64_t { return value | (value << 8); };
  if (DWORD(format) == kATI1Format)
    return {endpoints(colour >> 16), 0};
  if (DWORD(format) == kATI2Format)
    return {endpoints(colour >> 8), endpoints(colour >> 16)}; // the sampling view swaps R and G

  const auto alpha = uint8_t(colour >> 24);
  if (format == D3DFMT_DXT1 && alpha < 128)
    return {uint64_t(UINT32_MAX) << 32, 0}; // selector 3 is transparent in three-colour mode
  const float scale = (format == D3DFMT_DXT2 || format == D3DFMT_DXT4) ? channel(colour, 24) : 1.0f;
  const UINT rgb = (UINT(channel(colour, 16) * scale * 31 + 0.5f) << 11) |
                   (UINT(channel(colour, 8) * scale * 63 + 0.5f) << 5) | UINT(channel(colour, 0) * scale * 31 + 0.5f);
  const uint64_t colours = rgb | (rgb << 16);
  if (format == D3DFMT_DXT1)
    return {colours, 0};
  if (format == D3DFMT_DXT2 || format == D3DFMT_DXT3)
    return {((alpha * 15 + 127) / 255) * (UINT64_MAX / 15), colours};
  return {endpoints(alpha), colours};
}

// a rectangle of a surface, clamped to it: D3D9's calls take NULL for the whole of it
bool clamp_rect(const RECT *rect, UINT width, UINT height, D3D11_BOX &box) {
  const int64_t left = rect ? std::max<int64_t>(rect->left, 0) : 0;
  const int64_t top = rect ? std::max<int64_t>(rect->top, 0) : 0;
  const int64_t right = rect ? std::min<int64_t>(rect->right, width) : width;
  const int64_t bottom = rect ? std::min<int64_t>(rect->bottom, height) : height;
  if (right <= left || bottom <= top)
    return false;
  box = D3D11_BOX{(UINT)left, (UINT)top, 0, (UINT)right, (UINT)bottom, 1};
  return true;
}

// a whole level's lock with the pitch its blocks have, which is not the one a lock of ATI1 or ATI2 answers with
D3DLOCKED_RECT
packed_rows(D3DFORMAT format, UINT width, D3DLOCKED_RECT locked) {
  if (blocks_unknown(format))
    locked.Pitch = INT(format_row_pitch(format, width));
  return locked;
}

void
copy_texture_rows(D3DFORMAT format, UINT width, UINT height, D3DLOCKED_RECT dst, D3DLOCKED_RECT src) {
  const size_t bytes = format_row_pitch(format, width);
  const UINT rows = format_height_blocks(format, height);
  if (bytes == size_t(dst.Pitch) && bytes == size_t(src.Pitch)) {
    std::memcpy(dst.pBits, src.pBits, rows * bytes);
    return;
  }
  for (UINT row = 0; row < rows; ++row)
    std::memcpy(static_cast<char *>(dst.pBits) + size_t(row) * dst.Pitch,
                static_cast<const char *>(src.pBits) + size_t(row) * src.Pitch, bytes);
}

// what UpdateTexture copies of a level into the destination's: their texels as they are, of the part both have, and
// nothing into a format whose texels are another size (Wine device.c test_update_volumetexture: "behaves like a
// memcpy"; visual.c test_updatetexture)
template <typename Desc>
D3D11_BOX
shared_texels(const Desc &source, const Desc &destination) {
  if (source.Format != destination.Format &&
      (!pixel_size(source.Format) || pixel_size(source.Format) != pixel_size(destination.Format)))
    return {};
  const UINT block = block_size(source.Format) ? 4 : 1;
  D3D11_BOX box{0, 0, 0, std::min(align(source.Width, block), destination.Width),
                std::min(align(source.Height, block), destination.Height), 1};
  if constexpr (std::is_same_v<Desc, D3DVOLUME_DESC>)
    box.back = std::min(source.Depth, destination.Depth);
  return box;
}

// UpdateTexture copies a source's dirty regions alone, each scaled to the level
template <typename Copy>
void
for_each_dirty_part(const IMTLD3D9Texture &source, UINT face, UINT level, const D3D11_BOX &shared, Copy copy) {
  for (const auto &region : source.dirty_regions().regions) {
    if (region.face != face)
      continue;
    const D3D11_BOX part = level_region(source.d3d9_format(), region.box, level, shared);
    if (part.left < part.right && part.top < part.bottom && part.front < part.back)
      copy(part);
  }
}

D3DLOCKED_RECT
rows_at(D3DFORMAT format, D3DLOCKED_RECT rows, const D3D11_BOX &part) {
  return {rows.Pitch, static_cast<char *>(rows.pBits) + lock_offset(format, rows.Pitch, part.left, part.top)};
}

// BT.601 at video range (Microsoft Learn, "Recommended 8-Bit YUV Formats for Video Rendering"), in its integer form
void
yuv_to_rgb(D3DFORMAT format, UINT width, UINT height, const D3DLOCKED_RECT &from, const D3D11_MAPPED_SUBRESOURCE &to) {
  const UINT luma = format == D3DFMT_UYVY, chroma = 1 - luma;
  const auto byte = [](int value) { return uint32_t(std::clamp(value >> 8, 0, 255)); };
  for (UINT y = 0; y < height; ++y) {
    const auto *source = static_cast<const BYTE *>(from.pBits) + size_t(y) * from.Pitch;
    auto *target = reinterpret_cast<uint32_t *>(static_cast<BYTE *>(to.pData) + size_t(y) * to.RowPitch);
    for (UINT x = 0; x < width; ++x) {
      const BYTE *pair = source + size_t(x / 2) * 4;
      const int c = 298 * (pair[(x & 1) * 2 + luma] - 16) + 128, d = pair[chroma] - 128, e = pair[chroma + 2] - 128;
      target[x] = 0xFF000000 | byte(c + 409 * e) << 16 | byte(c - 100 * d - 208 * e) << 8 | byte(c + 516 * d);
    }
  }
}

bool
overlaps(const RECT &a, const RECT &b) {
  return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

} // namespace

// The render target view of one surface: the level and slice of its texture the surface is, which is how a surface of a
// cube face or a mip is drawn into at its own size. A format with no render target view has none.
ID3D11RenderTargetView *
MTLD3D9Device::surface_render_view(IMTLD3D9Surface *surface) {
  auto &view = surface->views().target;
  if (view)
    return view.Get();
  D3D11_TEXTURE2D_DESC texture_desc{};
  surface->texture()->GetDesc(&texture_desc);
  D3D11_RENDER_TARGET_VIEW_DESC view_desc{};
  view_desc.Format = to_dxgi_target_format(surface->format(), texture_desc.Format);
  if (texture_desc.SampleDesc.Count > 1) {
    if (texture_desc.ArraySize == 1) {
      view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
    } else {
      view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
      view_desc.Texture2DMSArray.FirstArraySlice = surface->array_slice();
      view_desc.Texture2DMSArray.ArraySize = 1;
    }
  } else if (texture_desc.ArraySize == 1) {
    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MipSlice = surface->level();
  } else {
    view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    view_desc.Texture2DArray.MipSlice = surface->level();
    view_desc.Texture2DArray.FirstArraySlice = surface->array_slice();
    view_desc.Texture2DArray.ArraySize = 1;
  }
  d3d11_device_->CreateRenderTargetView(surface->texture(), &view_desc, &view);
  return view.Get();
}

HRESULT
MTLD3D9Device::ColorFill(IDirect3DSurface9 *surface, const RECT *rect, D3DCOLOR colour) {
  if (!surface)
    return D3DERR_INVALIDCALL;
  ComPtr<IMTLD3D9Surface> ours;
  if (FAILED(device_surface(surface, false, &ours)))
    return D3DERR_INVALIDCALL;
  D3DSURFACE_DESC desc{};
  if (FAILED(surface->GetDesc(&desc)) || desc.Pool != D3DPOOL_DEFAULT || ours->locked() ||
      (ours->texture_surface() && !(desc.Usage & D3DUSAGE_RENDERTARGET)))
    return D3DERR_INVALIDCALL;
  D3D11_BOX box{};
  if (!clamp_rect(rect, desc.Width, desc.Height, box))
    return S_OK;

  // compressed surfaces have no render target view. upload just the touched blocks.
  if (const UINT bytes = block_size(desc.Format)) {
    if (!block_aligned(box.left, box.right, desc.Width) || !block_aligned(box.top, box.bottom, desc.Height))
      return D3DERR_INVALIDCALL;
    const UINT pitch = UINT(format_row_pitch(desc.Format, box.right - box.left));
    const UINT rows = format_height_blocks(desc.Format, box.bottom - box.top);
    const auto block = solid_block(desc.Format, colour);
    const auto upload = [&](auto value) {
      std::vector<decltype(value)> data(size_t(pitch) * rows / sizeof(value), value);
      ours->invalidate_readback();
      context_->UpdateSubresource(ours->texture(), ours->subresource(), &box, data.data(), pitch, 0);
    };
    try {
      if (bytes == sizeof(block[0]))
        upload(block[0]);
      else
        upload(block);
    } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
    }
    return S_OK;
  }

  if (packed_yuv(desc.Format)) {
    // the colour's red, green and blue are Y, U and V (Wine visual.c yuv_layout_test)
    const RECT part{LONG(box.left), LONG(box.top), LONG(box.right), LONG(box.bottom)};
    D3DLOCKED_RECT locked{};
    if (FAILED(surface->LockRect(&locked, &part, 0)))
      return D3DERR_INVALIDCALL;
    const uint32_t y = (colour >> 16) & 0xFF, u = (colour >> 8) & 0xFF, v = colour & 0xFF;
    const uint32_t pair = desc.Format == D3DFMT_YUY2 ? y | u << 8 | y << 16 | v << 24 : u | y << 8 | v << 16 | y << 24;
    for (UINT row = 0; row < box.bottom - box.top; ++row)
      std::fill_n(reinterpret_cast<uint32_t *>(static_cast<BYTE *>(locked.pBits) + size_t(row) * locked.Pitch),
                  (box.right - box.left + 1) / 2, pair);
    return surface->UnlockRect();
  }

  ID3D11RenderTargetView *view = surface_render_view(ours.Get());
  if (!view) {
    ERR_ONCE("D3D9: this surface's format takes no render target view, so ColorFill cannot fill it.");
    return D3DERR_INVALIDCALL;
  }
  ours->invalidate_readback();
  const float rgba[4] = {channel(colour, 16), channel(colour, 8), channel(colour, 0), channel(colour, 24)};
  if (!rect) {
    context_->ClearRenderTargetView(view, rgba);
    return S_OK;
  }
  // a part of the surface is a clear of part of the view, which the 11.1 context has
  if (!context1_) {
    ERR_ONCE("D3D9: ColorFill of part of a surface needs the context's ClearView, which this device's Direct3D 11 "
             "context has not.");
    return D3DERR_INVALIDCALL;
  }
  const D3D11_RECT region{(LONG)box.left, (LONG)box.top, (LONG)box.right, (LONG)box.bottom};
  context1_->ClearView(view, rgba, &region, 1);
  return S_OK;
}

// The objects a scaled copy and a stencil fill (clear_stencil_rects) draw with, made the first time one is asked for:
// the blit's two shaders (a strip of four vertices over the viewport, which samples the source at the rectangle its
// constant holds), the two samplers StretchRect's filters pick between, the one constant, and the states that keep the
// draw from being anything but a copy or a fill -- no blend, no depth, no cull, no scissor
// (d3d9_clip_blit_shaders.hpp).
HRESULT
MTLD3D9Device::ensure_blit_objects() {
  if (blit_vertex_shader_ && blit_pixel_shader_ && blit_point_sampler_ && blit_linear_sampler_ && blit_constants_ &&
      blit_blend_ && blit_depth_ && stencil_fill_ && blit_raster_)
    return S_OK;
  HRESULT hr = d3d11_device_->CreateVertexShader(
      kBlitVertexShader, sizeof(kBlitVertexShader), nullptr, &blit_vertex_shader_
  );
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreatePixelShader(kBlitPixelShader, sizeof(kBlitPixelShader), nullptr, &blit_pixel_shader_);
  D3D11_SAMPLER_DESC sampler{};
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sampler.MaxLOD = D3D11_FLOAT32_MAX;
  sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateSamplerState(&sampler, &blit_point_sampler_);
  sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateSamplerState(&sampler, &blit_linear_sampler_);
  D3D11_BUFFER_DESC constants{};
  constants.ByteWidth = 4 * sizeof(float);
  constants.Usage = D3D11_USAGE_DYNAMIC;
  constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  constants.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateBuffer(&constants, nullptr, &blit_constants_);
  D3D11_BLEND_DESC blend{};
  blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateBlendState(&blend, &blit_blend_);
  D3D11_DEPTH_STENCIL_DESC depth{};
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateDepthStencilState(&depth, &blit_depth_);
  depth.StencilEnable = TRUE;
  depth.StencilReadMask = depth.StencilWriteMask = 0xFF;
  depth.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
  depth.FrontFace.StencilFailOp = depth.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
  depth.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
  depth.BackFace = depth.FrontFace;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateDepthStencilState(&depth, &stencil_fill_);
  D3D11_RASTERIZER_DESC raster{};
  raster.FillMode = D3D11_FILL_SOLID;
  raster.CullMode = D3D11_CULL_NONE;
  raster.DepthClipEnable = TRUE;
  if (SUCCEEDED(hr))
    hr = d3d11_device_->CreateRasterizerState(&raster, &blit_raster_);
  if (FAILED(hr)) {
    ERR("D3D9: the objects StretchRect's scaled copy and a stencil clear draw with are not made: 0x", std::hex, hr);
    release_blit_objects();
    return D3DERR_INVALIDCALL;
  }
  return S_OK;
}

// The blit's objects belong to the Direct3D 11 device that made them, so a Reset that makes a new device lets them go.
void
MTLD3D9Device::release_blit_objects() {
  blit_vertex_shader_.Reset();
  blit_pixel_shader_.Reset();
  blit_point_sampler_.Reset();
  blit_linear_sampler_.Reset();
  blit_constants_.Reset();
  blit_blend_.Reset();
  blit_depth_.Reset();
  stencil_fill_.Reset();
  blit_raster_.Reset();
  blit_scratch_.Reset();
}

// at most one scratch texture, sized to the transfer that is about to use it.
ID3D11Texture2D *
MTLD3D9Device::blit_scratch(UINT width, UINT height, DXGI_FORMAT format, D3D11_USAGE usage) {
  if (blit_scratch_) {
    D3D11_TEXTURE2D_DESC held{};
    blit_scratch_->GetDesc(&held);
    if (held.Width == width && held.Height == height && held.Format == format && held.Usage == usage)
      return blit_scratch_.Get();
    blit_scratch_.Reset();
  }
  D3D11_TEXTURE2D_DESC desc{};
  desc.Width = width;
  desc.Height = height;
  desc.MipLevels = 1;
  desc.ArraySize = 1;
  desc.Format = format;
  desc.SampleDesc.Count = 1;
  desc.Usage = usage;
  if (usage == D3D11_USAGE_STAGING)
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  else
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  if (usage == D3D11_USAGE_DYNAMIC)
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  if (FAILED(d3d11_device_->CreateTexture2D(&desc, nullptr, &blit_scratch_)))
    return nullptr;
  return blit_scratch_.Get();
}

// The source's rectangle drawn over the destination's: a strip of four vertices covers the viewport, which is set to the
// destination rectangle of the destination's level, and each pixel of it samples the source at the matching point of the
// source rectangle through the filter the call named (point for D3DTEXF_NONE and D3DTEXF_POINT, linear for
// D3DTEXF_LINEAR). The destination is a render target of this device and the draw is its own: what the frame had bound is
// not read, and the next draw binds its own state again.
HRESULT
MTLD3D9Device::stretch_blit(IMTLD3D9Surface *source, const D3D11_BOX &box, IMTLD3D9Surface *target, const RECT &destination,
                            bool linear) {
  HRESULT hr = ensure_blit_objects();
  if (FAILED(hr))
    return hr;

  D3D11_TEXTURE2D_DESC source_desc{};
  source->texture()->GetDesc(&source_desc);
  const UINT source_sub = source->subresource();
  const UINT target_sub = target->subresource();

  ID3D11RenderTargetView *target_view = surface_render_view(target);
  if (!target_view) {
    ERR_ONCE("D3D9: StretchRect's destination takes no render target view, so a scaled copy cannot be drawn into it.");
    return D3DERR_INVALIDCALL;
  }

  // what the draw samples: the source's own level when it can be sampled, or a single-sample copy of it
  ID3D11Texture2D *sampled = source->texture();
  UINT sampled_width = std::max(1u, source_desc.Width >> source->level());
  UINT sampled_height = std::max(1u, source_desc.Height >> source->level());
  D3D11_BOX rectangle = box;
  D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
  view_desc.Format = source_desc.Format;
  if (source_desc.ArraySize == 1) {
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MostDetailedMip = source->level();
    view_desc.Texture2D.MipLevels = 1;
  } else {
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    view_desc.Texture2DArray.MostDetailedMip = source->level();
    view_desc.Texture2DArray.MipLevels = 1;
    view_desc.Texture2DArray.FirstArraySlice = source->array_slice();
    view_desc.Texture2DArray.ArraySize = 1;
  }
  if (source_desc.SampleDesc.Count > 1) {
    // a multisampled source is resolved whole, and the rectangle is taken from the resolved texture
    ID3D11Texture2D *resolved = blit_scratch(sampled_width, sampled_height, source_desc.Format);
    if (!resolved)
      return D3DERR_INVALIDCALL;
    context_->ResolveSubresource(resolved, 0, source->texture(), source_sub, source_desc.Format);
    sampled = resolved;
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MostDetailedMip = 0;
    view_desc.Texture2D.MipLevels = 1;
  } else if (!(source_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
             (source->texture() == target->texture() && source_sub == target_sub)) {
    // the rectangle alone is copied into a texture that can be sampled, and that texture is sampled whole
    sampled_width = box.right - box.left;
    sampled_height = box.bottom - box.top;
    ID3D11Texture2D *copy = blit_scratch(sampled_width, sampled_height, source_desc.Format);
    if (!copy)
      return D3DERR_INVALIDCALL;
    context_->CopySubresourceRegion(copy, 0, 0, 0, 0, source->texture(), source_sub, &box);
    sampled = copy;
    rectangle = D3D11_BOX{0, 0, 0, sampled_width, sampled_height, 1};
    view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view_desc.Texture2D.MostDetailedMip = 0;
    view_desc.Texture2D.MipLevels = 1;
  }
  ComPtr<ID3D11ShaderResourceView> source_view;
  if (FAILED(d3d11_device_->CreateShaderResourceView(sampled, &view_desc, &source_view))) {
    ERR_ONCE("D3D9: StretchRect's source takes no shader resource view, so a scaled copy cannot sample it.");
    return D3DERR_INVALIDCALL;
  }

  // the source rectangle, as the texture coordinates the blit's constant holds
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (FAILED(context_->Map(blit_constants_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
    return D3DERR_INVALIDCALL;
  const float coordinates[4] = {(float)rectangle.left / (float)sampled_width, (float)rectangle.top / (float)sampled_height,
                                (float)rectangle.right / (float)sampled_width,
                                (float)rectangle.bottom / (float)sampled_height};
  memcpy(mapped.pData, coordinates, sizeof(coordinates));
  context_->Unmap(blit_constants_.Get(), 0);

  const D3D11_VIEWPORT viewport{(float)destination.left, (float)destination.top,
                                (float)(destination.right - destination.left),
                                (float)(destination.bottom - destination.top), 0.0f, 1.0f};
  state_.render().invalidate();
  context_->OMSetRenderTargets(1, &target_view, nullptr);
  context_->OMSetBlendState(blit_blend_.Get(), nullptr, 0xFFFFFFFF);
  context_->OMSetDepthStencilState(blit_depth_.Get(), 0);
  context_->RSSetState(blit_raster_.Get());
  context_->RSSetViewports(1, &viewport);
  context_->IASetInputLayout(nullptr);
  context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  context_->VSSetShader(blit_vertex_shader_.Get(), nullptr, 0);
  ID3D11Buffer *constants = blit_constants_.Get();
  context_->VSSetConstantBuffers(0, 1, &constants);
  context_->PSSetShader(blit_pixel_shader_.Get(), nullptr, 0);
  ID3D11ShaderResourceView *resources[1] = {source_view.Get()};
  context_->PSSetShaderResources(0, 1, resources);
  ID3D11SamplerState *sampler = linear ? blit_linear_sampler_.Get() : blit_point_sampler_.Get();
  context_->PSSetSamplers(0, 1, &sampler);
  context_->Draw(4, 0);

  // nothing of the blit stays bound for the draw that follows to find
  resources[0] = nullptr;
  context_->PSSetShaderResources(0, 1, resources);
  context_->OMSetRenderTargets(0, nullptr, nullptr);
  touch_textures(kAllTextures);
  return S_OK;
}

// a packed YUV source: its bytes go to a surface of its own format as they are, and to any other as RGB
HRESULT
MTLD3D9Device::stretch_yuv(IDirect3DSurface9 *source, const RECT &src, IDirect3DSurface9 *destination, const RECT &dst,
                           bool linear) {
  D3DSURFACE_DESC from{}, to{};
  source->GetDesc(&from);
  destination->GetDesc(&to);
  if (source == destination || (packed_yuv(to.Format) && to.Format != from.Format))
    return D3DERR_INVALIDCALL;
  const UINT width = src.right - src.left, height = src.bottom - src.top;
  D3DLOCKED_RECT read{};
  if (FAILED(source->LockRect(&read, &src, D3DLOCK_READONLY)))
    return D3DERR_INVALIDCALL;
  if (to.Format == from.Format) {
    D3DLOCKED_RECT written{};
    HRESULT hr = destination->LockRect(&written, &dst, 0);
    if (SUCCEEDED(hr)) {
      copy_texture_rows(from.Format, width, height, written, read);
      hr = destination->UnlockRect();
    }
    source->UnlockRect();
    return hr;
  }
  ComPtr<ID3D11Texture2D> frame = blit_scratch(width, height, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_USAGE_DYNAMIC);
  D3D11_MAPPED_SUBRESOURCE mapped{};
  const bool made = frame && SUCCEEDED(context_->Map(frame.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
  if (made) {
    yuv_to_rgb(from.Format, width, height, read, mapped);
    context_->Unmap(frame.Get(), 0);
  }
  source->UnlockRect();
  ComPtr<IMTLD3D9Surface> target;
  if (!made || FAILED(device_surface(destination, false, &target)))
    return D3DERR_INVALIDCALL;
  target->invalidate_readback();
  MTLD3D9Surface rgb(this, frame, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, false, context_);
  return stretch_blit(&rgb, D3D11_BOX{0, 0, 0, width, height, 1}, target.Get(), dst, linear);
}

HRESULT
MTLD3D9Device::StretchRect(IDirect3DSurface9 *src_surface, const RECT *src_rect, IDirect3DSurface9 *dst_surface,
                           const RECT *dst_rect, D3DTEXTUREFILTERTYPE filter) {
  if (!src_surface || !dst_surface)
    return D3DERR_INVALIDCALL;
  if (filter != D3DTEXF_NONE && filter != D3DTEXF_POINT && filter != D3DTEXF_LINEAR)
    return D3DERR_INVALIDCALL;
  if (HRESULT lost = lost_reason(); FAILED(lost))
    return lost;

  D3DSURFACE_DESC src_desc{}, dst_desc{};
  if (FAILED(src_surface->GetDesc(&src_desc)) || FAILED(dst_surface->GetDesc(&dst_desc)))
    return D3DERR_INVALIDCALL;
  // a depth-stencil surface is a surface StretchRect copies or resolves, so it is asked for as one
  const bool src_depth = (src_desc.Usage & D3DUSAGE_DEPTHSTENCIL) != 0;
  const bool dst_depth = (dst_desc.Usage & D3DUSAGE_DEPTHSTENCIL) != 0;
  ComPtr<IMTLD3D9Surface> source, target;
  if (FAILED(device_surface(src_surface, src_depth, &source)) ||
      FAILED(device_surface(dst_surface, dst_depth, &target)))
    return D3DERR_INVALIDCALL;

  const auto whole_rect = [](const RECT *rect, const D3DSURFACE_DESC &desc) {
    return !rect ||
           (rect->left == 0 && rect->top == 0 && rect->right == (LONG)desc.Width && rect->bottom == (LONG)desc.Height);
  };
  const bool whole = whole_rect(src_rect, src_desc) && whole_rect(dst_rect, dst_desc);

  // a depth-stencil surface is not a render target: it is copied to another of the same format and size, or a
  // multisampled one resolves into a single-sample one, and no rectangle is a part of it (Microsoft Learn,
  // IDirect3DDevice9::StretchRect: a depth-stencil surface supports only these, and Wine visual.c depth_blit_test and
  // multisampled_depth_test do both)
  if (src_depth || dst_depth) {
    if (!src_depth || !dst_depth || src_desc.Format != dst_desc.Format || src_desc.Width != dst_desc.Width ||
        src_desc.Height != dst_desc.Height)
      return D3DERR_INVALIDCALL;
    if (!whole)
      return D3DERR_INVALIDCALL;
    D3D11_TEXTURE2D_DESC source_texture{}, target_texture{};
    source->texture()->GetDesc(&source_texture);
    target->texture()->GetDesc(&target_texture);
    if (target_texture.SampleDesc.Count > 1 || source_texture.Format != target_texture.Format)
      return D3DERR_INVALIDCALL;
    const UINT source_sub = source->subresource();
    const UINT target_sub = target->subresource();
    if (source->texture() == target->texture() && source_sub == target_sub)
      return D3DERR_INVALIDCALL;
    target->invalidate_readback();
    if (source_texture.SampleDesc.Count > 1)
      context_->ResolveSubresource(
          target->texture(), target_sub, source->texture(), source_sub, to_dxgi_depth_format(src_desc.Format)
      );
    else
      context_->CopySubresourceRegion(target->texture(), target_sub, 0, 0, 0, source->texture(), source_sub, nullptr);
    return S_OK;
  }

  if (src_desc.Pool != D3DPOOL_DEFAULT || dst_desc.Pool != D3DPOOL_DEFAULT || target->locked() || source->locked())
    return D3DERR_INVALIDCALL;

  const RECT src = src_rect ? *src_rect : RECT{0, 0, LONG(src_desc.Width), LONG(src_desc.Height)};
  const RECT dst = dst_rect ? *dst_rect : RECT{0, 0, LONG(dst_desc.Width), LONG(dst_desc.Height)};
  if (!valid_surface_rect(src, src_desc.Width, src_desc.Height, src_desc.Format) ||
      !valid_surface_rect(dst, dst_desc.Width, dst_desc.Height, dst_desc.Format))
    return D3DERR_INVALIDCALL;
  const bool scaled = src.right - src.left != dst.right - dst.left || src.bottom - src.top != dst.bottom - dst.top;

  // the only non-render-target destination in the D3D9 table is an unscaled plain-to-plain copy
  if (!(dst_desc.Usage & D3DUSAGE_RENDERTARGET) &&
      (scaled || (src_desc.Usage & D3DUSAGE_RENDERTARGET) || source->texture_surface() || target->texture_surface()))
    return D3DERR_INVALIDCALL;
  if (scaled && (block_size(src_desc.Format) || block_size(dst_desc.Format)))
    return D3DERR_INVALIDCALL;

  if (packed_yuv(src_desc.Format) || packed_yuv(dst_desc.Format))
    return stretch_yuv(src_surface, src, dst_surface, dst, filter == D3DTEXF_LINEAR);

  const UINT source_sub = source->subresource();
  const UINT target_sub = target->subresource();
  const D3D11_BOX source_box{UINT(src.left), UINT(src.top), 0, UINT(src.right), UINT(src.bottom), 1};
  if (source->texture() == target->texture() && source_sub == target_sub && (scaled || overlaps(src, dst)))
    return D3DERR_INVALIDCALL;

  target->invalidate_readback();
  // a multisampled destination needs a draw into every sample
  if (scaled || src_desc.Format != dst_desc.Format || dst_desc.MultiSampleType != D3DMULTISAMPLE_NONE)
    return stretch_blit(source.Get(), source_box, target.Get(), dst, filter == D3DTEXF_LINEAR);

  if (src_desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
    D3D11_TEXTURE2D_DESC source_texture{};
    source->texture()->GetDesc(&source_texture);
    // the whole of a surface resolves in place; a rectangle of one resolves into a texture of the source's size and
    // is copied from there, since a resolve takes no rectangle. A scaled copy is the blit, which resolves the source
    // itself (Wine visual.c test_multisample_stretch_rect stretches a 128 by 128 multisampled surface into 64 by 64)
    if (whole) {
      context_->ResolveSubresource(target->texture(), target_sub, source->texture(), source_sub, source_texture.Format);
      return S_OK;
    }
    ID3D11Texture2D *resolved = blit_scratch(src_desc.Width, src_desc.Height, source_texture.Format);
    if (!resolved)
      return D3DERR_INVALIDCALL;
    context_->ResolveSubresource(resolved, 0, source->texture(), source_sub, source_texture.Format);
    context_->CopySubresourceRegion(
        target->texture(), target_sub, UINT(dst.left), UINT(dst.top), 0, resolved, 0, &source_box
    );
    return S_OK;
  }
  context_->CopySubresourceRegion(
      target->texture(), target_sub, UINT(dst.left), UINT(dst.top), 0, source->texture(), source_sub, &source_box
  );
  return S_OK;
}

// A system-memory texture's levels copied into a default-pool texture's, which is D3D9's UpdateTexture (Wine
// device.c test_update_texture_pool: only SYSTEMMEM → DEFAULT succeeds). The source's top levels larger than the
// destination are skipped (wined3d_device_update_texture's src_skip_levels), and of the levels both have the regions
// changed since the last copy are copied, each as shared_texels has it. A cube copies its six faces level by level; a volume locks each level and uploads into the
// default-pool resource.
HRESULT
MTLD3D9Device::UpdateTexture(IDirect3DBaseTexture9 *source, IDirect3DBaseTexture9 *destination) {
  if (!source || !destination || source == destination)
    return D3DERR_INVALIDCALL;

  ComPtr<IDirect3DCubeTexture9> source_cube, destination_cube;
  const bool source_is_cube = SUCCEEDED(source->QueryInterface(
      __uuidof(IDirect3DCubeTexture9), reinterpret_cast<void **>(source_cube.GetAddressOf())
  ));
  const bool destination_is_cube = SUCCEEDED(destination->QueryInterface(
      __uuidof(IDirect3DCubeTexture9), reinterpret_cast<void **>(destination_cube.GetAddressOf())
  ));
  if (source_is_cube || destination_is_cube) {
    // a cube is copied to a cube: a face has no other texture to be a face of
    if (!source_is_cube || !destination_is_cube) {
      ERR_ONCE("D3D9: UpdateTexture copies a cube texture to a cube texture, not to another kind.");
      return D3DERR_INVALIDCALL;
    }
    ComPtr<IMTLD3D9Texture> source_ours, destination_ours;
    if (FAILED(source_cube->QueryInterface(IID_IMTLD3D9Texture, reinterpret_cast<void **>(source_ours.GetAddressOf()))) ||
        FAILED(destination_cube->QueryInterface(
            IID_IMTLD3D9Texture, reinterpret_cast<void **>(destination_ours.GetAddressOf())
        )))
      return D3DERR_INVALIDCALL;
    // Wine device.c test_update_texture_pool: only SYSTEMMEM → DEFAULT succeeds (MANAGED sources are refused).
    if (source_ours->pool() != D3DPOOL_SYSTEMMEM || destination_ours->pool() != D3DPOOL_DEFAULT) {
      ERR_ONCE("D3D9: UpdateTexture's source is a system-memory texture and its destination a default-pool one.");
      return D3DERR_INVALIDCALL;
    }
    D3DSURFACE_DESC source_desc{}, destination_desc{};
    if (FAILED(destination_cube->GetLevelDesc(0, &destination_desc)))
      return D3DERR_INVALIDCALL;
    UINT skip = 0;
    while (SUCCEEDED(source_cube->GetLevelDesc(skip, &source_desc)) && source_desc.Width > destination_desc.Width)
      skip++;
    if (skip >= source_cube->GetLevelCount())
      return D3DERR_INVALIDCALL;
    const UINT destination_levels = destination_cube->GetLevelCount();
    const UINT levels = std::min<UINT>(source_cube->GetLevelCount() - skip, destination_levels);
    // each face's level as the application authored it, uploaded into the same face and level of the destination: the
    // subresource of a cube is its face's slice, and the slice's levels follow one another
    ID3D11Texture2D *target = destination_ours->texture();
    D3D11_TEXTURE2D_DESC resource{};
    target->GetDesc(&resource);
    for (UINT face = 0; face < 6; face++) {
      for (UINT level = 0; level < levels; level++) {
        source_cube->GetLevelDesc(level + skip, &source_desc);
        destination_cube->GetLevelDesc(level, &destination_desc);
        const D3D11_BOX box = shared_texels(source_desc, destination_desc);
        if (!box.right)
          continue;
        D3DLOCKED_RECT locked{};
        if (FAILED(source_cube->LockRect((D3DCUBEMAP_FACES)face, level + skip, &locked, nullptr, D3DLOCK_READONLY))) {
          ERR_ONCE("D3D9: UpdateTexture's source face ", face, " level ", level, " could not be locked.");
          return D3DERR_INVALIDCALL;
        }
        locked = packed_rows(source_desc.Format, source_desc.Width, locked);
        D3DLOCKED_RECT dest_locked{};
        if (SUCCEEDED(destination_cube->LockRect((D3DCUBEMAP_FACES)face, level, &dest_locked, nullptr, 0))) {
          dest_locked = packed_rows(destination_desc.Format, destination_desc.Width, dest_locked);
          for_each_dirty_part(*source_ours.Get(), face, level + skip, box, [&](const D3D11_BOX &part) {
            copy_texture_rows(source_desc.Format, part.right - part.left, part.bottom - part.top,
                              rows_at(destination_desc.Format, dest_locked, part),
                              rows_at(source_desc.Format, locked, part));
          });
          destination_cube->UnlockRect((D3DCUBEMAP_FACES)face, level);
        } else if (target && !(destination_desc.Usage & D3DUSAGE_DYNAMIC)) {
          for_each_dirty_part(*source_ours.Get(), face, level + skip, box, [&](const D3D11_BOX &part) {
            context_->UpdateSubresource(target, D3D11CalcSubresource(level, face, resource.MipLevels), &part,
                                        rows_at(source_desc.Format, locked, part).pBits, (UINT)locked.Pitch, 0);
          });
        } else {
          source_cube->UnlockRect((D3DCUBEMAP_FACES)face, level + skip);
          return D3DERR_INVALIDCALL;
        }
        source_cube->UnlockRect((D3DCUBEMAP_FACES)face, level + skip);
      }
    }
    source_ours->clear_dirty_regions();
    destination_ours->sampling_changed();
    return S_OK;
  }

  ComPtr<IDirect3DVolumeTexture9> source_volume, destination_volume;
  if (SUCCEEDED(source->QueryInterface(
          __uuidof(IDirect3DVolumeTexture9), reinterpret_cast<void **>(source_volume.GetAddressOf())
      )) &&
      SUCCEEDED(destination->QueryInterface(
          __uuidof(IDirect3DVolumeTexture9), reinterpret_cast<void **>(destination_volume.GetAddressOf())
      ))) {
    ComPtr<IMTLD3D9Texture> source_ours, destination_ours;
    if (FAILED(source_volume->QueryInterface(IID_IMTLD3D9Texture, reinterpret_cast<void **>(source_ours.GetAddressOf()))) ||
        FAILED(destination_volume->QueryInterface(
            IID_IMTLD3D9Texture, reinterpret_cast<void **>(destination_ours.GetAddressOf())
        )))
      return D3DERR_INVALIDCALL;
    if (source_ours->pool() != D3DPOOL_SYSTEMMEM || destination_ours->pool() != D3DPOOL_DEFAULT ||
        !destination_ours->volume())
      return D3DERR_INVALIDCALL;
    D3DVOLUME_DESC source_top{}, destination_top{};
    if (FAILED(destination_volume->GetLevelDesc(0, &destination_top)))
      return D3DERR_INVALIDCALL;
    UINT skip = 0;
    while (SUCCEEDED(source_volume->GetLevelDesc(skip, &source_top)) &&
           std::max<UINT>({source_top.Width, source_top.Height, source_top.Depth}) >
               std::max<UINT>({destination_top.Width, destination_top.Height, destination_top.Depth}))
      skip++;
    if (skip >= source_volume->GetLevelCount())
      return D3DERR_INVALIDCALL;
    const UINT levels = std::min<UINT>(source_volume->GetLevelCount() - skip, destination_volume->GetLevelCount());
    ID3D11Texture3D *target = destination_ours->volume();
    for (UINT level = 0; level < levels; level++) {
      source_volume->GetLevelDesc(level + skip, &source_top);
      destination_volume->GetLevelDesc(level, &destination_top);
      const D3D11_BOX box = shared_texels(source_top, destination_top);
      if (!box.right)
        continue;
      D3DLOCKED_BOX locked{};
      if (FAILED(source_volume->LockBox(level + skip, &locked, nullptr, D3DLOCK_READONLY)))
        return D3DERR_INVALIDCALL;
      // the rows of a slice as the memory holds them, which is not how a lock of ATI1 or ATI2 answers
      auto slice = [](const D3DVOLUME_DESC &desc, const D3DLOCKED_BOX &level, UINT z) -> D3DLOCKED_RECT {
        const UINT row_pitch = UINT(format_row_pitch(desc.Format, desc.Width));
        const size_t slice_pitch = size_t(row_pitch) * format_height_blocks(desc.Format, desc.Height);
        return {INT(row_pitch), static_cast<char *>(level.pBits) + z * slice_pitch};
      };
      D3DLOCKED_BOX dest_locked{};
      if (SUCCEEDED(destination_volume->LockBox(level, &dest_locked, nullptr, 0))) {
        for_each_dirty_part(*source_ours.Get(), 0, level + skip, box, [&](const D3D11_BOX &part) {
          for (UINT z = part.front; z < part.back; ++z)
            copy_texture_rows(source_top.Format, part.right - part.left, part.bottom - part.top,
                              rows_at(destination_top.Format, slice(destination_top, dest_locked, z), part),
                              rows_at(source_top.Format, slice(source_top, locked, z), part));
        });
        destination_volume->UnlockBox(level);
      } else if (target && !(destination_top.Usage & D3DUSAGE_DYNAMIC)) {
        for_each_dirty_part(*source_ours.Get(), 0, level + skip, box, [&](const D3D11_BOX &part) {
          const D3DLOCKED_RECT rows = slice(source_top, locked, part.front);
          context_->UpdateSubresource(target, level, &part, rows_at(source_top.Format, rows, part).pBits, rows.Pitch,
                                      rows.Pitch * format_height_blocks(source_top.Format, source_top.Height));
        });
      } else {
        source_volume->UnlockBox(level + skip);
        return D3DERR_INVALIDCALL;
      }
      source_volume->UnlockBox(level + skip);
    }
    source_ours->clear_dirty_regions();
    destination_ours->sampling_changed();
    return S_OK;
  }

  ComPtr<IDirect3DTexture9> source_texture, destination_texture;
  if (FAILED(source->QueryInterface(
          __uuidof(IDirect3DTexture9), reinterpret_cast<void **>(source_texture.GetAddressOf())
      )) ||
      FAILED(destination->QueryInterface(
          __uuidof(IDirect3DTexture9), reinterpret_cast<void **>(destination_texture.GetAddressOf())
      ))) {
    ERR_ONCE("D3D9: UpdateTexture copies between textures of one kind: 2D, cube or volume.");
    return D3DERR_INVALIDCALL;
  }

  ComPtr<IMTLD3D9Texture> source_ours, destination_ours;
  if (FAILED(source_texture->QueryInterface(IID_IMTLD3D9Texture, reinterpret_cast<void **>(source_ours.GetAddressOf()))) ||
      FAILED(destination_texture->QueryInterface(
          IID_IMTLD3D9Texture, reinterpret_cast<void **>(destination_ours.GetAddressOf())
      )))
    return D3DERR_INVALIDCALL;
  // Wine device.c test_update_texture_pool: only SYSTEMMEM → DEFAULT succeeds.
  if (source_ours->pool() != D3DPOOL_SYSTEMMEM || destination_ours->pool() != D3DPOOL_DEFAULT) {
    ERR_ONCE("D3D9: UpdateTexture's source is a system-memory texture and its destination a default-pool one.");
    return D3DERR_INVALIDCALL;
  }

  D3DSURFACE_DESC source_desc{}, destination_desc{};
  if (FAILED(destination_texture->GetLevelDesc(0, &destination_desc)))
    return D3DERR_INVALIDCALL;
  UINT skip = 0;
  while (SUCCEEDED(source_texture->GetLevelDesc(skip, &source_desc)) &&
         std::max<UINT>(source_desc.Width, source_desc.Height) > std::max<UINT>(destination_desc.Width, destination_desc.Height))
    skip++;
  if (skip >= source_texture->GetLevelCount())
    return D3DERR_INVALIDCALL;
  const UINT levels = std::min<UINT>(source_texture->GetLevelCount() - skip, destination_texture->GetLevelCount());

  // Prefer locking the destination when it is CPU-authored (DYNAMIC): Wine's pool test reads back through LockRect,
  // which sees the CPU shadow, not a lone UpdateSubresource into the GPU texture.
  ID3D11Texture2D *target = destination_ours->texture();
  IMTLD3D9LockTarget *source_lock = nullptr;
  if (SUCCEEDED(source_texture->QueryInterface(IID_IMTLD3D9LockTarget, reinterpret_cast<void **>(&source_lock))))
    source_texture->Release(); // QI AddRef'd the texture; keep an uncounted view for peek_level
  for (UINT level = 0; level < levels; level++) {
    source_texture->GetLevelDesc(level + skip, &source_desc);
    destination_texture->GetLevelDesc(level, &destination_desc);
    const D3D11_BOX box = shared_texels(source_desc, destination_desc);
    if (!box.right)
      continue;
    D3DLOCKED_RECT locked{};
    bool unlock_source = false;
    if (SUCCEEDED(source_texture->LockRect(level + skip, &locked, nullptr, D3DLOCK_READONLY))) {
      unlock_source = true;
    } else if (!source_lock || FAILED(source_lock->peek_level(level + skip, &locked))) {
      // Sibling mip still LockRect'd: peek the CPU shadow without taking another lock (Wine device.c).
      ERR_ONCE("D3D9: UpdateTexture's source level ", level, " could not be locked.");
      return D3DERR_INVALIDCALL;
    }
    locked = packed_rows(source_desc.Format, source_desc.Width, locked);
    D3DLOCKED_RECT dest_locked{};
    if (SUCCEEDED(destination_texture->LockRect(level, &dest_locked, nullptr, 0))) {
      dest_locked = packed_rows(destination_desc.Format, destination_desc.Width, dest_locked);
      for_each_dirty_part(*source_ours.Get(), 0, level + skip, box, [&](const D3D11_BOX &part) {
        copy_texture_rows(source_desc.Format, part.right - part.left, part.bottom - part.top,
                          rows_at(destination_desc.Format, dest_locked, part),
                          rows_at(source_desc.Format, locked, part));
      });
      destination_texture->UnlockRect(level);
    } else if (target && !(destination_desc.Usage & D3DUSAGE_DYNAMIC)) {
      for_each_dirty_part(*source_ours.Get(), 0, level + skip, box, [&](const D3D11_BOX &part) {
        context_->UpdateSubresource(target, level, &part, rows_at(source_desc.Format, locked, part).pBits,
                                    (UINT)locked.Pitch, 0);
      });
    } else {
      if (unlock_source)
        source_texture->UnlockRect(level + skip);
      return D3DERR_INVALIDCALL;
    }
    if (unlock_source)
      source_texture->UnlockRect(level + skip);
  }
  // a destination written through texture() has changed under any sampling twin (an L8 texture's)
  source_ours->clear_dirty_regions();
  destination_ours->sampling_changed();
  return S_OK;
}

// A system-memory surface's bytes copied into a default-pool one at a point, which is D3D9's UpdateSurface: no stretch,
// no format conversion, and the destination's bytes stay the device's. The source is mapped and its rectangle written
// into the destination with the mapped row pitch, so the copy is the pixels the application wrote and no others.
HRESULT
MTLD3D9Device::UpdateSurface(IDirect3DSurface9 *src_surface, const RECT *src_rect, IDirect3DSurface9 *dst_surface,
                             const POINT *dst_point) {
  if (!src_surface || !dst_surface)
    return D3DERR_INVALIDCALL;
  const POINT origin{0, 0};
  if (!dst_point)
    dst_point = &origin;
  ComPtr<IMTLD3D9Surface> source, target;
  if (FAILED(device_surface(src_surface, false, &source)) || FAILED(device_surface(dst_surface, false, &target)))
    return D3DERR_INVALIDCALL;

  D3DSURFACE_DESC src_desc{}, dst_desc{};
  if (FAILED(src_surface->GetDesc(&src_desc)) || FAILED(dst_surface->GetDesc(&dst_desc)))
    return D3DERR_INVALIDCALL;
  if (src_desc.Pool != D3DPOOL_SYSTEMMEM || dst_desc.Pool != D3DPOOL_DEFAULT ||
      src_desc.Format != dst_desc.Format || dst_desc.MultiSampleType != D3DMULTISAMPLE_NONE || target->locked())
    return D3DERR_INVALIDCALL;

  const UINT x = dst_point->x, y = dst_point->y;
  UINT width = src_desc.Width, height = src_desc.Height;
  if (src_rect) {
    if (!valid_surface_rect(*src_rect, src_desc.Width, src_desc.Height, src_desc.Format))
      return D3DERR_INVALIDCALL;
    width = src_rect->right - src_rect->left;
    height = src_rect->bottom - src_rect->top;
  }
  if (x > dst_desc.Width || y > dst_desc.Height || width > dst_desc.Width - x || height > dst_desc.Height - y)
    return D3DERR_INVALIDCALL;
  if (block_size(dst_desc.Format) &&
      (!block_aligned(x, x + width, dst_desc.Width) || !block_aligned(y, y + height, dst_desc.Height)))
    return D3DERR_INVALIDCALL;
  const bool whole = blocks_unknown(src_desc.Format);
  // where a rectangle's blocks are in a lock of the whole surface, which ATI1 and ATI2 need: the lock of a rectangle
  // points to no block of theirs
  const auto at = [](const D3DSURFACE_DESC &desc, D3DLOCKED_RECT rows, UINT left, UINT top) {
    rows = packed_rows(desc.Format, desc.Width, rows);
    rows.pBits = static_cast<char *>(rows.pBits) + size_t(top / 4) * rows.Pitch + size_t(left / 4) * block_size(desc.Format);
    return rows;
  };
  D3DLOCKED_RECT locked{};
  if (FAILED(src_surface->LockRect(&locked, whole ? nullptr : src_rect, D3DLOCK_READONLY)))
    return D3DERR_INVALIDCALL;
  if (whole)
    locked = at(src_desc, locked, src_rect ? src_rect->left : 0, src_rect ? src_rect->top : 0);
  // a dynamic level's next lock reads its CPU copy, including partial updates. a level of ATI1 or ATI2 has one too.
  // a packed YUV surface has nothing else.
  if ((dst_desc.Usage & D3DUSAGE_DYNAMIC) || whole || packed_yuv(dst_desc.Format)) {
    RECT dest{LONG(x), LONG(y), LONG(x + width), LONG(y + height)};
    D3DLOCKED_RECT output{};
    HRESULT hr = dst_surface->LockRect(&output, whole ? nullptr : &dest, 0);
    if (SUCCEEDED(hr)) {
      if (whole)
        output = at(dst_desc, output, x, y);
      copy_texture_rows(dst_desc.Format, width, height, output, locked);
      hr = dst_surface->UnlockRect();
    }
    HRESULT unlock = src_surface->UnlockRect();
    return FAILED(hr) ? hr : unlock;
  }
  D3D11_BOX box{x, y, 0, x + width, y + height, 1};
  target->invalidate_readback();
  context_->UpdateSubresource(target->texture(), target->subresource(), &box, locked.pBits, locked.Pitch, 0);
  return src_surface->UnlockRect();
}

} // namespace mullion::d3d9
