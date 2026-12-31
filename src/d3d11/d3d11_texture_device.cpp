/*
 * Copyright 2026 Feifan He for CodeWeavers
 * Copyright 2026 Marc-Aurel Zent for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "com/com_pointer.hpp"
#include "mullion_memory.hpp"
#include "d3d11_device.hpp"
#include "d3d11_enumerable.hpp"
#include "d3d11_view.hpp"
#include "mullion_dynamic.hpp"
#include "mullion_fence.hpp"
#include "mullion_shared_texture.hpp"
#include "mullion_staging.hpp"
#include "mullion_texture.hpp"
#include "mullion_texture_info.hpp"
#include "d3d11_resource.hpp"
#include "util_win32_compat.h"

#include <limits>

namespace mullion {

#pragma region Shared Texture

// "dwDesiredAccess ... accepts the same flags as dxgi.IDXGIResource1::CreateSharedHandle's dwAccess" (Microsoft
// Learn, IDXGIResource1::OpenSharedResourceByName)
static bool
WriteRequested(DWORD access) {
  return (access & (DXGI_SHARED_RESOURCE_WRITE | GENERIC_WRITE | GENERIC_ALL)) != 0;
}

// the carrier a name resolves to is a file mapping, so the DXGI access an open asks for is the file mapping
// access it means: a reader opens the mapping for reading, and a caller that asked for writing opens it for both
static DWORD
MappingAccess(DWORD access) {
  return WriteRequested(access) ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ;
}

#pragma endregion

#pragma region DeviceTexture

template <typename tag_texture>
class DeviceTexture : public TResourceBase<tag_texture> {
private:
  Rc<RenamableTexturePool> renamable_;
  float min_lod = 0.0;
  Rc<TextureShare> share_;

  using SRVBase =
      TResourceViewBase<tag_shader_resource_view<DeviceTexture<tag_texture>>>;
  class TextureSRV : public SRVBase {
  public:
    TextureSRV(const TextureViewDescriptor &descriptor,
               const tag_shader_resource_view<>::DESC1 *pDesc,
               DeviceTexture *pResource, MTLD3D11Device *pDevice)
        : SRVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
    }

  };

  using UAVBase =
      TResourceViewBase<tag_unordered_access_view<DeviceTexture<tag_texture>>>;
  class TextureUAV : public UAVBase {
  public:
    TextureUAV(const TextureViewDescriptor &descriptor,
               const tag_unordered_access_view<>::DESC1 *pDesc,
               DeviceTexture *pResource, MTLD3D11Device *pDevice)
        : UAVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
      if constexpr (std::is_same_v<typename tag_texture::DESC1, D3D11_TEXTURE3D_DESC1>)
        this->w_range_ =
            (uint64_t(pDesc->Texture3D.FirstWSlice) << std::numeric_limits<decltype(pDesc->Texture3D.WSize)>::digits) |
            pDesc->Texture3D.WSize;
    }
  };

  using RTVBase =
      TResourceViewBase<tag_render_target_view<DeviceTexture<tag_texture>>>;
  class TextureRTV : public RTVBase {
  public:
    TextureRTV(
        const TextureViewDescriptor &descriptor, WMTPixelFormat view_format, const tag_render_target_view<>::DESC1 *pDesc,
        DeviceTexture *pResource, MTLD3D11Device *pDevice, const MTL_RENDER_PASS_ATTACHMENT_DESC &mtl_rtv_desc
    ) :
        RTVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->viewTexture(pDesc->Format), descriptor);
      this->format_ = view_format;
      this->pass_desc_ = mtl_rtv_desc;
    }
  };

  using DSVBase =
      TResourceViewBase<tag_depth_stencil_view<DeviceTexture<tag_texture>>>;
  class TextureDSV : public DSVBase {
  public:
    TextureDSV(
        const TextureViewDescriptor &descriptor, WMTPixelFormat view_format, const tag_depth_stencil_view<>::DESC1 *pDesc,
        DeviceTexture *pResource, MTLD3D11Device *pDevice, const MTL_RENDER_PASS_ATTACHMENT_DESC &attachment_desc
    ) :
        DSVBase(pDesc, pResource, pDevice) {
      this->readonly_flags_ = this->desc.Flags & 0b11;
      this->ViewTexture(pResource->texture_.ptr(), descriptor, this->readonly_flags_);
      this->format_ = view_format;
      this->pass_desc_ = attachment_desc;
      this->renamable_ = pResource->renamable_.ptr();
    }
  };

  Texture *
  viewTexture(DXGI_FORMAT format) {
    if (!this->texture_->chroma)
      return this->texture_.ptr();
    switch (format) {
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8_UINT:
      return this->texture_.ptr();
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8_UINT:
      return this->texture_->chroma.ptr();
    default:
      return nullptr;
    }
  }

public:
  DeviceTexture(const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, MTLD3D11Device *pDevice) :
      TResourceBase<tag_texture>(*pDesc, pDevice) {
    this->texture_ = std::move(u_texture);
    if constexpr (requires { pDesc->SampleDesc; })
      DescribeSamples(*this->texture_, pDesc->SampleDesc);
  }

  DeviceTexture(
      const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, Rc<RenamableTexturePool> &&renamable,
      MTLD3D11Device *pDevice
  ) :
      DeviceTexture(pDesc, std::move(u_texture), pDevice) {
    renamable_ = std::move(renamable);
  }

  DeviceTexture(
      const tag_texture::DESC1 *pDesc, Rc<Texture> &&u_texture, Rc<TextureShare> &&share,
      Rc<KeyedMutex> &&keyed_mutex, MTLD3D11Device *pDevice
  ) :
      DeviceTexture(pDesc, std::move(u_texture), pDevice) {
    share_ = std::move(share);
    this->keyed_mutex_ = std::move(keyed_mutex);
  }

  // the slices a view's range is in: a volume's depth, or the array's
  UINT
  ViewSlices() const {
    if constexpr (std::is_same_v<typename tag_texture::DESC1, D3D11_TEXTURE3D_DESC1>)
      return this->desc.Depth;
    else
      return this->desc.ArraySize;
  }

  // a view of the description, or of the whole resource where none is given, of the format's plane: `make` makes
  // it from the texture, the full description, the view's descriptor and, for an attachment, its pass description;
  // without `ppView` the view is only validated (S_FALSE)
  template <typename Desc, typename View, typename Make>
  HRESULT
  CreateTextureView(const Desc *pDesc, View **ppView, Make make) {
    Desc finalDesc;
    if (FAILED(ExtractEntireResourceViewDescription(this->m_parent, &this->desc, pDesc, &finalDesc, this->dxgi_usage_)))
      return E_INVALIDARG;
    auto texture = viewTexture(finalDesc.Format);
    if (!texture)
      return E_INVALIDARG;
    TextureViewDescriptor descriptor;
    MTL_RENDER_PASS_ATTACHMENT_DESC attachment{};
    HRESULT hr;
    // an attachment's view has its pass description too
    if constexpr (
        std::is_same_v<Desc, D3D11_RENDER_TARGET_VIEW_DESC1> || std::is_same_v<Desc, D3D11_DEPTH_STENCIL_VIEW_DESC>
    )
      hr = InitializeAndNormalizeViewDescriptor(
          this->m_parent, this->desc.MipLevels, ViewSlices(), texture, finalDesc, attachment, descriptor
      );
    else
      hr = InitializeAndNormalizeViewDescriptor(
          this->m_parent, this->desc.MipLevels, ViewSlices(), texture, finalDesc, descriptor
      );
    if (FAILED(hr))
      return hr;
    if (!ppView)
      return S_FALSE;
    return make(texture, finalDesc, descriptor, attachment);
  }

  HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D11_RENDER_TARGET_VIEW_DESC1 *pDesc, ID3D11RenderTargetView1 **ppView) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto descriptor, auto &attachment) {
      // a swizzled view is read only: an attachment stores the channels as they are (RenderTargetChannels)
      auto format = descriptor.format;
      descriptor.format = WMTPixelFormat(ORIGINAL_FORMAT(format));
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureRTV(descriptor, format, &desc, this, this->m_parent, attachment));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D11DepthStencilView **ppView) override {
    // a planar format's planes are color (viewTexture)
    return CreateTextureView(pDesc, ppView, [&](Texture *, auto &desc, auto &descriptor, auto &attachment) {
      *ppView = ref(new TextureDSV(descriptor, descriptor.format, &desc, this, this->m_parent, attachment));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D11ShaderResourceView1 **ppView) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto &descriptor, auto &) {
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureSRV(descriptor, &desc, this, this->m_parent));
      return S_OK;
    });
  }

  HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc, ID3D11UnorderedAccessView1 **ppView
  ) override {
    return CreateTextureView(pDesc, ppView, [&](Texture *texture, auto &desc, auto &descriptor, auto &) {
      if (!this->m_parent->PrepareFormatView(texture, descriptor.format))
        return E_OUTOFMEMORY;
      *ppView = ref(new TextureUAV(descriptor, &desc, this, this->m_parent));
      return S_OK;
    });
  }

  virtual HRESULT
  GetSharedHandle(HANDLE *pSharedHandle) override {
    if (pSharedHandle == nullptr || (this->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) {
      return E_INVALIDARG;
    }

    if (!(this->desc.MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX))) {
      *pSharedHandle = NULL;
      return S_OK;
    }

    if (!share_) {
      return E_INVALIDARG;
    }

    *pSharedHandle = LegacyShareHandle(share_->identity().share_id);
    return S_OK;
  }

  virtual HRESULT
  CreateSharedHandle(const SECURITY_ATTRIBUTES *Attributes, DWORD Access, const WCHAR *pName, HANDLE *pNTHandle)
      override {
    if (this->wrapped_resource)
      return TResourceBase<tag_texture>::CreateSharedHandle(Attributes, Access, pName, pNTHandle);
    InitReturnPtr(pNTHandle);
    if (!pNTHandle || !share_ || !(this->desc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_NTHANDLE))
      return E_INVALIDARG;
    // "The name is limited to MAX_PATH characters." (Microsoft Learn, ID3D11Fence::CreateSharedHandle)
    if (pName && wcslen(pName) > MAX_PATH)
      return DXGI_ERROR_INVALID_CALL;
    return share_->createHandle(Attributes, Access, pName, pNTHandle);
  }

  float *minLOD() final { return &min_lod; }
};

template <typename tag>
static HRESULT
MakeDeviceTexture(
    MTLD3D11Device *pDevice, const DescribedTexture<typename tag::DESC1> &described,
    const D3D11_SUBRESOURCE_DATA *pInitialData, typename tag::COM_IMPL **ppTexture
) try {
  const auto &finalDesc = described.desc;
  auto info = described.info;
  const bool defers = described.defers_format_view;
  // the allocation stays within the working set where going past it panics the kernel (mullion_memory.hpp)
  if (!memory::Admit(pDevice->GetMTLDevice(), [&] { return pDevice->GetMTLDevice().heapTextureSizeAndAlign(info).size; }))
    return E_OUTOFMEMORY;
  // a renamed texture would leave the Direct3D 12 resource Direct3D 11 on 12 makes of it
  bool single_subresource = info.mipmap_level_count == 1 && info.array_length == 1 &&
                            !(finalDesc.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) && !pDevice->shares_with_d3d12;
  auto texture = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
  if (defers && !(info.usage & WMTTextureUsagePixelFormatView))
    texture->deferFormatView();

  MTL_DXGI_FORMAT_DESC format_desc;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format_desc);

  if (format_desc.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)
    texture->chroma = new Texture(ChromaInfo(pDevice->GetMTLDevice(), finalDesc.Format, info), pDevice->GetMTLDevice());

  auto &queue = pDevice->GetMullionDevice().queue();
  auto &initializer = queue.initializer;

  auto initialize = [&](Rc<TextureAllocation> &&allocation) -> HRESULT {
    if (!allocation->texture())
      return E_OUTOFMEMORY;
    texture->rename(std::move(allocation));
    if (texture->chroma) {
      auto chroma = texture->chroma;
      chroma->rename(chroma->allocate(texture->current()->flags()));
      if (!chroma->current()->texture())
        return E_OUTOFMEMORY;
      for (auto sub : EnumerateSubresources(finalDesc)) {
        if (!pInitialData) {
          initializer.initWithZero(chroma.ptr(), chroma->current(), sub.ArraySlice, sub.MipLevel);
        } else {
          auto &data = pInitialData[sub.SubresourceId];
          initializer.initWithData(
              chroma.ptr(), chroma->current(), sub.ArraySlice, sub.MipLevel,
              ptr_add(data.pSysMem, std::uintptr_t(data.SysMemPitch) * texture->height()), data.SysMemPitch, 0, 0
          );
        }
      }
    }
    if (!pInitialData) {
      for (auto sub : EnumerateSubresources(finalDesc)) {
        initializer.initWithZero(texture.ptr(), texture->current(), sub.ArraySlice, sub.MipLevel);
      }
    } else {
      for (auto sub : EnumerateSubresources(finalDesc)) {
        auto data = pInitialData[sub.SubresourceId];
        // a Texture1D's pitches have no meaning (D3D11_SUBRESOURCE_DATA) and may be anything, 0 among them; its Metal
        // texture is a 2D one, one row high, whose row is as wide as the level
        if constexpr (tag::dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
          uint32_t row, image, length;
          if (FAILED(GetLinearTextureLayout(pDevice, finalDesc, sub.MipLevel, row, image, length, false)))
            return E_FAIL;
          data.SysMemPitch = data.SysMemSlicePitch = row;
        }
        initializer.initWithData(
            texture.ptr(), texture->current(), sub.ArraySlice, sub.MipLevel, data.pSysMem, data.SysMemPitch,
            data.SysMemSlicePitch, format_desc.Flag
        );
      }
    }
    return S_OK;
  };

  if (finalDesc.MiscFlags & kSharedResourceFlags) {
    // use a dedicated path for now, because there are other works for private storage mode

    Flags<TextureAllocationFlag> flags;
    flags.set(TextureAllocationFlag::GpuPrivate);
    if (finalDesc.Usage == D3D11_USAGE_IMMUTABLE)
      flags.set(TextureAllocationFlag::GpuReadonly);
    if (!(finalDesc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
      flags.set(TextureAllocationFlag::ShaderReadonly);
    flags.set(TextureAllocationFlag::Shared);
    auto allocation = texture->allocate(flags);

    if (!allocation->texture())
      return E_OUTOFMEMORY;
    HRESULT hr = initialize(std::move(allocation));
    if (FAILED(hr))
      return hr;
    // other devices cannot order their reads against this queue. finish both planes before registering either.
    auto upload = initializer.flushToWait();
    if (!queue.WaitForUpload(upload))
      return E_FAIL;
    auto share = TextureShare::create(*texture, finalDesc, 0);
    if (!share)
      return E_FAIL;
    Rc<KeyedMutex> keyed_mutex;
    if ((finalDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) &&
        !(keyed_mutex = share->createMutex(pDevice->GetMTLDevice())))
      return E_FAIL;

    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), std::move(share), std::move(keyed_mutex), pDevice))
    );
    return S_OK;
  }

  Flags<TextureAllocationFlag> flags;
  flags.set(finalDesc.CPUAccessFlags ? TextureAllocationFlag::GpuManaged : TextureAllocationFlag::GpuPrivate);
  if (!(finalDesc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
    flags.set(TextureAllocationFlag::ShaderReadonly);
  if (finalDesc.Usage == D3D11_USAGE_IMMUTABLE)
    flags.set(TextureAllocationFlag::GpuReadonly);
  if (single_subresource && (finalDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
    Rc<RenamableTexturePool> renamable = new RenamableTexturePool(texture.ptr(), 32, flags);
    HRESULT hr = initialize(renamable->getNext(0));
    if (FAILED(hr))
      return hr;
    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), std::move(renamable), pDevice)));
  } else {
    // only a device-private allocation with one subresource and no other layout can lend
    // earlier draws a snapshot of its contents (SnapshotUpdate).
    if (finalDesc.Usage == D3D11_USAGE_DEFAULT && !pDevice->shares_with_d3d12 && single_subresource && !defers &&
        !finalDesc.CPUAccessFlags && !finalDesc.MiscFlags && finalDesc.BindFlags == D3D11_BIND_SHADER_RESOURCE &&
        info.type == WMTTextureType2D && !(format_desc.Flag & ~MTL_DXGI_FORMAT_BACKBUFFER))
      texture->storage = Texture::Storage::PrivateSampled;

    // a private render target, made zeroed, whose memory a released one of its description may give
    // (TexturePool)
    auto &pool = pDevice->texture_pool;
    const bool recyclable = pool && !pInitialData && (finalDesc.BindFlags & D3D11_BIND_RENDER_TARGET) &&
                            !(finalDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL) &&
                            finalDesc.Usage == D3D11_USAGE_DEFAULT && !finalDesc.CPUAccessFlags && !texture->chroma &&
                            !defers && !pDevice->shares_with_d3d12 &&
                            pDevice->GetMTLDevice().heapTextureSizeAndAlign(info).size >= memory::kPoolMinBytes;
    if (pool)
      pool->age();
    Rc<TextureAllocation> allocation = recyclable ? pool->take(texture->info()) : nullptr;
    if (allocation) {
      allocation->rebind(*texture);
    } else {
      allocation = texture->allocate(flags);
      if (recyclable && allocation->texture() && TexturePool::describe(*allocation, texture->info()))
        allocation->recycler = pool;
    }
    HRESULT hr = initialize(std::move(allocation));
    if (FAILED(hr))
      return hr;
    *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
        ref(new DeviceTexture<tag>(&finalDesc, std::move(texture), pDevice)));
  }
  return S_OK;
} catch (const std::bad_alloc &) {
  return E_OUTOFMEMORY;
}

template <typename tag>
HRESULT
CreateDeviceTexture(
    MTLD3D11Device *pDevice, const DescribedTexture<typename tag::DESC1> &described,
    const D3D11_SUBRESOURCE_DATA *pInitialData, typename tag::COM_IMPL **ppTexture
) {
  return pDevice->texture_pool->retryWithoutPool([&] {
    return MakeDeviceTexture<tag>(pDevice, described, pInitialData, ppTexture);
  });
}

template <typename tag>
HRESULT
CreateDeviceTexture(
    MTLD3D11Device *pDevice, const typename tag::DESC1 *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData,
    typename tag::COM_IMPL **ppTexture, WMTTextureUsage usage
) {
  DescribedTexture<typename tag::DESC1> described;
  if (FAILED(DescribeTexture(pDevice, *pDesc, described)))
    return E_INVALIDARG;
  described.info.usage = WMTTextureUsage(described.info.usage | usage);
  return CreateDeviceTexture<tag>(pDevice, described, pInitialData, ppTexture);
}

template HRESULT CreateDeviceTexture<tag_texture_1d>(
    MTLD3D11Device *, const DescribedTexture<tag_texture_1d::DESC1> &, const D3D11_SUBRESOURCE_DATA *,
    tag_texture_1d::COM_IMPL **
);
template HRESULT CreateDeviceTexture<tag_texture_2d>(
    MTLD3D11Device *, const DescribedTexture<tag_texture_2d::DESC1> &, const D3D11_SUBRESOURCE_DATA *,
    tag_texture_2d::COM_IMPL **
);
template HRESULT CreateDeviceTexture<tag_texture_3d>(
    MTLD3D11Device *, const DescribedTexture<tag_texture_3d::DESC1> &, const D3D11_SUBRESOURCE_DATA *,
    tag_texture_3d::COM_IMPL **
);
template HRESULT CreateDeviceTexture<tag_texture_2d>(
    MTLD3D11Device *, const tag_texture_2d::DESC1 *, const D3D11_SUBRESOURCE_DATA *, tag_texture_2d::COM_IMPL **, WMTTextureUsage
);

template <typename tag>
HRESULT
ImportSharedTextureInternal(
    MTLD3D11Device *pDevice, const Rc<TextureShare> &share, const typename tag::DESC1 *pDescUnchecked, REFIID riid,
    void **ppTexture
) {
  DescribedTexture<typename tag::DESC1> described;
  if (FAILED(DescribeTexture(pDevice, *pDescUnchecked, described)))
    return E_INVALIDARG;
  const auto &[finalDesc, info, defers] = described;

  auto texture = Rc<Texture>(new Texture(info, pDevice->GetMTLDevice()));
  MTL_DXGI_FORMAT_DESC format;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format);
  if (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR)
    texture->chroma = new Texture(ChromaInfo(pDevice->GetMTLDevice(), finalDesc.Format, info), pDevice->GetMTLDevice());
  if (HRESULT hr = share->import(*texture); FAILED(hr))
    return hr;

  Rc<KeyedMutex> keyed_mutex;
  if ((finalDesc.MiscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) &&
      !(keyed_mutex = share->openMutex(pDevice->GetMTLDevice())))
    return E_FAIL;

  Com<DeviceTexture<tag>> device_texture =
      new DeviceTexture<tag>(&finalDesc, std::move(texture), Rc<TextureShare>(share), std::move(keyed_mutex), pDevice);
  return device_texture->QueryInterface(riid, ppTexture);
}

// a texture over a Metal texture another API made (D3D11On12's CreateWrappedResource): the description must make
// the same Metal texture, which its format and size check
template <typename tag>
static HRESULT
WrapTextureInternal(
    MTLD3D11Device *pDevice, const typename tag::DESC1 *pDescUnchecked, WMT::Reference<WMT::Texture> &&metal,
    const MullionMetalResource &Info, REFIID riid, void **ppTexture
) {
  DescribedTexture<typename tag::DESC1> described;
  if (FAILED(DescribeTexture(pDevice, *pDescUnchecked, described)))
    return E_INVALIDARG;
  const auto &[finalDesc, info, defers] = described;
  MTL_DXGI_FORMAT_DESC format;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), finalDesc.Format, format);
  if (format.Flag & MTL_DXGI_FORMAT_VIDEO_PLANAR) {
    ERR("WrapTexture: planar video formats are not supported");
    return E_INVALIDARG;
  }
  if (metal.pixelFormat() != info.pixel_format || metal.width() != info.width || metal.height() != info.height) {
    ERR("WrapTexture: the description does not make the texture it wraps");
    return E_INVALIDARG;
  }
  auto texture = Rc<Texture>(new Texture(Info.texture_info, pDevice->GetMTLDevice()));
  auto allocation = texture->wrap(std::move(metal), Info.texture_info, Info.flags);
  if (!allocation)
    return E_INVALIDARG;
  texture->rename(std::move(allocation));
  Com<DeviceTexture<tag>> device_texture = new DeviceTexture<tag>(&finalDesc, std::move(texture), pDevice);
  return device_texture->QueryInterface(riid, ppTexture);
}

HRESULT
WrapTexture(
    MTLD3D11Device *pDevice, D3D11_RESOURCE_DIMENSION Dimension, const void *pDesc1, WMT::Reference<WMT::Texture> &&Metal,
    const MullionMetalResource &Info, REFIID riid, void **ppTexture
) {
  InitReturnPtr(ppTexture);
  switch (Dimension) {
  case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
    return WrapTextureInternal<tag_texture_1d>(
        pDevice, static_cast<const D3D11_TEXTURE1D_DESC *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    return WrapTextureInternal<tag_texture_2d>(
        pDevice, static_cast<const D3D11_TEXTURE2D_DESC1 *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
    return WrapTextureInternal<tag_texture_3d>(
        pDevice, static_cast<const D3D11_TEXTURE3D_DESC1 *>(pDesc1), std::move(Metal), Info, riid, ppTexture
    );
  default:
    return E_INVALIDARG;
  }
}

// this device's texture of a share, of the share's dimension
static HRESULT
ImportShare(MTLD3D11Device *pDevice, const Rc<TextureShare> &share, REFIID riid, void **ppTexture) {
  const auto &desc = share->identity().desc;
  switch (share->identity().dimension) {
  case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
    return ImportSharedTextureInternal<tag_texture_1d>(pDevice, share, &desc.desc1d, riid, ppTexture);
  case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
    return ImportSharedTextureInternal<tag_texture_2d>(pDevice, share, &desc.desc2d, riid, ppTexture);
  case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
    return ImportSharedTextureInternal<tag_texture_3d>(pDevice, share, &desc.desc3d, riid, ppTexture);
  default:
    ERR("ImportSharedTexture: Unsupported resource dimension");
    return E_INVALIDARG;
  }
}

HRESULT
ImportSharedTexture(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppTexture) {
  InitReturnPtr(ppTexture);

  const uint64_t id = LegacyShareId(hResource);
  if (!id) {
    WARN("ImportSharedTexture: Invalid shared handle type");
    return E_INVALIDARG;
  }

  if (ppTexture == nullptr)
    return S_FALSE;

  // the marshalled handle names its share's mapping, so it resolves in this process as it did in the one that
  // made it, for as long as any device anywhere still holds a resource of the share
  char mapping_name[64];
  ShareMappingName(id, mapping_name);
  HANDLE mapping = OpenFileMappingA(FILE_MAP_READ, FALSE, mapping_name);
  if (!mapping) {
    // "released sharing chain retained its handle": no resource of the share exists anywhere any more
    WARN("ImportSharedTexture: shared handle is no longer valid");
    return E_INVALIDARG;
  }
  SharedTextureData data = {};
  bool shared = TextureShare::read(mapping, data);
  CloseHandle(mapping);
  if (!shared) {
    WARN("ImportSharedTexture: handle is not a shared texture");
    return E_INVALIDARG;
  }
  return ImportShare(pDevice, TextureShare::join(data), riid, ppTexture);
}

HRESULT
ImportSharedTextureFromNtHandle(MTLD3D11Device *pDevice, HANDLE hResource, REFIID riid, void **ppTexture) {
  InitReturnPtr(ppTexture);

  if (LegacyShareId(hResource)) {
    WARN("ImportSharedTextureFromNtHandle: Invalid shared handle type");
    return E_INVALIDARG;
  }

  if (ppTexture == nullptr)
    return S_FALSE;

  SharedTextureData data = {};
  if (!TextureShare::read(hResource, data)) {
    WARN("ImportSharedTextureFromNtHandle: handle is not a shared texture");
    return E_INVALIDARG;
  }
  // the handle carries the share's object, so this process's entry is that object even where nothing else of the
  // share is left anywhere
  return ImportShare(pDevice, TextureShare::join(data, hResource), riid, ppTexture);
}

HRESULT
ImportSharedTextureByName(
    MTLD3D11Device *pDevice, LPCWSTR lpName, DWORD dwDesiredAccess, REFIID riid, void **ppTexture
) {
  // "opens a shared resource using a name of a shared resource that was created with the NT handle sharing flag"
  // (Microsoft Learn, IDXGIResource1::OpenSharedResourceByName): the name a CreateSharedHandle published resolves
  // to the share's identity, which names the carrier that holds the share's keyed mutex state
  HANDLE mapping = nullptr;
  if (FAILED(openHandleByName(lpName, MappingAccess(dwDesiredAccess), &mapping))) {
    WARN("ImportSharedTextureByName: Failed to open shared texture by name");
    return E_INVALIDARG;
  }

  SharedTextureData data = {};
  if (!TextureShare::read(mapping, data)) {
    WARN("ImportSharedTextureByName: the name is no shared texture's");
    CloseHandle(mapping);
    return E_INVALIDARG;
  }
  // "returns E_ACCESSDENIED if permissions to access the resource are invalid": the access the share was published
  // with is what an open that asks for more is refused with
  if (WriteRequested(dwDesiredAccess) && !WriteRequested(data.granted_access)) {
    WARN("ImportSharedTextureByName: the share was not published for writing");
    CloseHandle(mapping);
    return E_ACCESSDENIED;
  }

  HRESULT res = ImportSharedTextureFromNtHandle(pDevice, mapping, riid, ppTexture);
  CloseHandle(mapping);
  return res;
}

#pragma endregion

} // namespace mullion
