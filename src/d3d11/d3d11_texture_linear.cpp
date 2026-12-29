#include "d3d11_private.h"
#include "com/com_pointer.hpp"
#include "d3d11_device.hpp"
#include "mullion_dynamic.hpp"
#include "mullion_format.hpp"
#include "mullion_staging.hpp"
#include "mullion_texture.hpp"
#include "d3d11_resource.hpp"

namespace mullion {

#pragma region DynamicLinearTexture

template <typename tag_texture>
class TDynamicLinearTexture : public TResourceBase<tag_texture> {
private:
  Rc<DynamicLinearTexture> dynamic_;
  size_t bytes_per_image_;
  size_t bytes_per_row_;

  using SRVBase = TResourceViewBase<tag_shader_resource_view<TDynamicLinearTexture>>;

  class SRV : public SRVBase {
  public:
    SRV(const tag_shader_resource_view<>::DESC1 *pDesc, TDynamicLinearTexture *pResource, MTLD3D11Device *pDevice,
        const TextureViewDescriptor &descriptor) :
        SRVBase(pDesc, pResource, pDevice) {
      this->ViewTexture(pResource->texture_.ptr(), descriptor);
    }

    ~SRV() {}
  };

public:
TDynamicLinearTexture(
      const tag_texture::DESC1 *pDesc, const WMTTextureInfo &descriptor,
      const D3D11_SUBRESOURCE_DATA *pInitialData, UINT bytes_per_image, UINT bytes_per_row, MTLD3D11Device *device
  ) :
      TResourceBase<tag_texture>(*pDesc, device),
      bytes_per_image_(bytes_per_image),
      bytes_per_row_(bytes_per_row) {
    this->texture_ = new Texture(bytes_per_image, bytes_per_row, descriptor, device->GetMTLDevice());
    Flags<TextureAllocationFlag> flags;
    flags.set(TextureAllocationFlag::ShaderReadonly);
    if (!this->m_parent->IsTraced() && pDesc->Usage == D3D11_USAGE_DYNAMIC)
      flags.set(TextureAllocationFlag::CpuWriteCombined);
    // if (pDesc->Usage != D3D11_USAGE_DEFAULT)
    if (pDesc->Usage == D3D11_USAGE_IMMUTABLE)
      flags.set(TextureAllocationFlag::GpuReadonly);
    if (pDesc->Usage != D3D11_USAGE_DYNAMIC)
      flags.set(TextureAllocationFlag::GpuManaged);
    auto allocation = this->texture_->allocate(flags);
    if (!allocation->texture() || !allocation->mappedMemory)
      throw std::bad_alloc();
    auto _ = this->texture_->rename(Rc(allocation));
    D3D11_ASSERT(_.ptr() == nullptr);

    if (pInitialData) {
      const UINT row_bytes = this->texture_->width() * MTLGetTexelSize(descriptor.pixel_format);
      CopyTextureRows(
          allocation->mappedMemory, bytes_per_row_, pInitialData->pSysMem, pInitialData->SysMemPitch, row_bytes,
          this->texture_->height()
      );
    }
    dynamic_ = new DynamicLinearTexture(this->texture_.ptr(), flags);
  }
  Rc<DynamicLinearTexture> dynamicLinearTexture(UINT* pBytesPerRow, UINT* pBytesPerImage) final {
    *pBytesPerRow = bytes_per_row_;
    *pBytesPerImage = bytes_per_image_;
    return dynamic_; 
  };

  HRESULT
  STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D11ShaderResourceView1 **ppView) override;
};

template <typename tag>
HRESULT STDMETHODCALLTYPE TDynamicLinearTexture<tag>::CreateShaderResourceView(const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D11ShaderResourceView1 **ppView){
  D3D11_SHADER_RESOURCE_VIEW_DESC1 finalDesc;
  if (FAILED(ExtractEntireResourceViewDescription(this->m_parent, &this->desc, pDesc, &finalDesc, this->dxgi_usage_))) {
    return E_INVALIDARG;
  }
  TextureViewDescriptor descriptor;
  auto hr = InitializeAndNormalizeViewDescriptor(this->m_parent, this->desc.MipLevels, this->desc.ArraySize,
                                                this->texture_.ptr(), finalDesc, descriptor);
  if (FAILED(hr))
    return hr;
  if (!ppView) {
    return S_FALSE;
  }
  auto srv = ref(new SRV(&finalDesc, this, this->m_parent, descriptor));

  *ppView = srv;
  return S_OK;
};

#pragma endregion

template <typename tag>
HRESULT
CreateDynamicLinearTexture(
    MTLD3D11Device *pDevice, const DescribedTexture<typename tag::DESC1> &described,
    const D3D11_SUBRESOURCE_DATA *pInitialData, typename tag::COM_IMPL **ppTexture
) {
  const auto &[desc, info, defers] = described;
  MTL_DXGI_FORMAT_DESC format;
  MTLQueryDXGIFormat(pDevice->GetMTLDevice(), desc.Format, format);
  if (info.type != WMTTextureType2D || info.mipmap_level_count > 1 ||
      (format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_VIDEO_PLANAR | MTL_DXGI_FORMAT_EMULATED_RGB32 |
                      MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL)))
    return E_FAIL;
  uint32_t row, image, length;
  if (FAILED(GetLinearTextureLayout(pDevice, desc, 0, row, image, length)))
    return E_FAIL;
  *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(
      ref(new TDynamicLinearTexture<tag>(&desc, info, pInitialData, length, row, pDevice))
  );
  return S_OK;
}

template HRESULT CreateDynamicLinearTexture<tag_texture_1d>(
    MTLD3D11Device *, const DescribedTexture<tag_texture_1d::DESC1> &, const D3D11_SUBRESOURCE_DATA *,
    tag_texture_1d::COM_IMPL **
);
template HRESULT CreateDynamicLinearTexture<tag_texture_2d>(
    MTLD3D11Device *, const DescribedTexture<tag_texture_2d::DESC1> &, const D3D11_SUBRESOURCE_DATA *,
    tag_texture_2d::COM_IMPL **
);

} // namespace mullion
