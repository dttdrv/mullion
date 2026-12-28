#include "d3d11_input_layout.hpp"
#include "d3d11_device_child.hpp"
#include "d3d11_shader.hpp"
#include "d3d11_state_object.hpp"
#include "../d3d10/d3d10_shader.hpp"
#include "sha1/sha1_util.hpp"
#include "log/log.hpp"

namespace mullion {

class MTLD3D11StreamOutputLayout final
    : public ManagedDeviceChild<IMTLD3D11StreamOutputLayout> {
public:
  MTLD3D11StreamOutputLayout(MTLD3D11Device *device,
                             const MTL_STREAM_OUTPUT_DESC &desc)
      : ManagedDeviceChild<IMTLD3D11StreamOutputLayout>(device), desc_(desc),
        null_gs(this), d3d10(this) {
    Sha1HashState h;
    h.update(desc.Strides);
    h.update(desc.RasterizedStream);
    h.update(desc.Elements.size());
    for (auto &el : desc.Elements) {
        h.update(el);
    }
    sha1_ = h.final();
    null_gs.shader = desc.GeometryShader;
  }

  ~MTLD3D11StreamOutputLayout() {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid,
                                           void **ppvObject) final {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11DeviceChild) ||
        riid == __uuidof(ID3D11GeometryShader) ||
        riid == __uuidof(IMTLD3D11StreamOutputLayout)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (riid == __uuidof(IMTLD3D11Shader)) {
      *ppvObject = ref(&null_gs);
      return S_OK;
    }

    // what ID3D10Device::CreateGeometryShaderWithStreamOutput returns
    if (riid == __uuidof(ID3D10DeviceChild) || riid == __uuidof(ID3D10GeometryShader)) {
      *ppvObject = ref(&d3d10);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(IMTLD3D11StreamOutputLayout), riid)) {
      WARN("IMTLD3D11StreamOutputLayout: Unknown interface query ",
           str::format(riid));
    }

    return E_NOINTERFACE;
  };

  uint32_t STDMETHODCALLTYPE
  GetStreamOutputElements(const SM50_STREAM_OUTPUT_ELEMENT2 **ppElements,
                          uint32_t Strides[4]) override {
    *ppElements = desc_.Elements.data();
    memcpy(Strides, desc_.Strides, sizeof(desc_.Strides));
    return desc_.Elements.size();
  }

  Sha1Digest &Digest() override {
    return sha1_;
  };

  virtual UINT RasterizedStream() override {
    return desc_.RasterizedStream;
  }

private:
  MTL_STREAM_OUTPUT_DESC desc_;
  Sha1Digest sha1_;

  class NullGeometryShader : public IMTLD3D11Shader {
    MTLD3D11StreamOutputLayout *container;

  public:
    NullGeometryShader(MTLD3D11StreamOutputLayout *container) : container(container) {};

    ULONG STDMETHODCALLTYPE AddRef() override { return container->AddRef(); }
    ULONG STDMETHODCALLTYPE Release() override { return container->Release(); }
    void AddRefPrivate() override { container->AddRefPrivate(); }
    void ReleasePrivate() override { container->ReleasePrivate(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override {
      return container->QueryInterface(riid, ppvObject);
    }

    virtual ManagedShader GetManagedShader() override { return shader; };
    IMTLD3D11Shader::Interfaces
    GetInterfaces() const override {
      return {container, container};
    }
    ManagedShader shader = nullptr;
  };

  // the layout is the context's geometry shader: the real one it was created with, or none
  NullGeometryShader null_gs;
  MTLD3D10GeometryShader d3d10;
};

template <>
HRESULT StateObjectCache<MTL_STREAM_OUTPUT_DESC, IMTLD3D11StreamOutputLayout>::
    CreateStateObject(const MTL_STREAM_OUTPUT_DESC *pSOLayoutDesc,
                      IMTLD3D11StreamOutputLayout **ppSOLayout) {
  std::lock_guard<mullion::mutex> lock(mutex_cache);
  InitReturnPtr(ppSOLayout);

  if (!pSOLayoutDesc)
    return E_INVALIDARG;

  if (!ppSOLayout)
    return S_FALSE;

  if (cache.contains(*pSOLayoutDesc)) {
    cache.at(*pSOLayoutDesc)->QueryInterface(IID_PPV_ARGS(ppSOLayout));
    return S_OK;
  }

  cache.emplace(*pSOLayoutDesc, std::make_unique<MTLD3D11StreamOutputLayout>(
                                    device, *pSOLayoutDesc));
  cache.at(*pSOLayoutDesc)->QueryInterface(IID_PPV_ARGS(ppSOLayout));

  return S_OK;
}

} // namespace mullion