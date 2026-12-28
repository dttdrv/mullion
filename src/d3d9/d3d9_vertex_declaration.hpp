// a vertex declaration: the elements a draw's vertices are made of, as D3D11's input layout and the vertex shader's
// input signature both read them. D3D9 gives a shader its inputs by register (v0, v1, ...), and the declaration is what
// says which element of a vertex feeds which register, so a draw translates its shader against the declaration it has
// (d3d9_device_draw.cpp).
#pragma once
#include "d3d9_common.hpp"
#include "d3d9_ff_program.hpp"
#include "d3d9_shader_translator.hpp"
#include <atomic>
#include <string>
#include <vector>

namespace mullion::d3d9 {

inline constexpr UINT kMaxTexcoords = D3DFVF_TEX8 >> D3DFVF_TEXCOUNT_SHIFT;

// texture widths are encoded out of order in two bits per set.
constexpr UINT
fvf_texcoord_width(DWORD fvf, UINT set = 0) {
  if (set >= kMaxTexcoords || set >= ((fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT))
    return 0;
  switch ((fvf >> (16 + set * 2)) & 3) {
  case D3DFVF_TEXTUREFORMAT1:
    return 1;
  case D3DFVF_TEXTUREFORMAT3:
    return 3;
  case D3DFVF_TEXTUREFORMAT4:
    return 4;
  default:
    return 2;
  }
}

struct VertexStreams {
  UINT mask = 0;
  std::array<UINT, std::tuple_size_v<StreamFrequencies>> extent{};
};

// what the device asks a declaration of this build for
struct IMTLD3D9VertexDeclaration {
  virtual ULONG STDMETHODCALLTYPE AddRef() = 0;
  virtual ULONG STDMETHODCALLTYPE Release() = 0;
  virtual void incRef() = 0;
  virtual void decRef() = 0;
  virtual const std::vector<D3DVERTEXELEMENT9> &elements() = 0;
  virtual const VertexElements &interned_elements() = 0;
  virtual const VertexStreams &streams() const = 0;
  virtual const FixedInputs &fixed_inputs() const = 0;
  // the shader's view of it: the register each element feeds, and what it means in a signature
  virtual const std::vector<VertexInput> &inputs() = 0;
  // the layout a D3D11 draw reads it with, whose semantic names are the declaration's usages
  virtual const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout() = 0;
  // the object the device keeps as SetFVF's declaration for a format: it frees it with its cache, and the
  // application's last reference leaves the object alive (D3D9's own ownership and counts)
  virtual void hold_device_cache() = 0;
  virtual void free_device_cache() = 0;
};

extern const IID IID_IMTLD3D9VertexDeclaration;

class MTLD3D9VertexDeclaration final : private Object9,
                                       public IDirect3DVertexDeclaration9,
                                       public IMTLD3D9VertexDeclaration {
public:
  // `counted_device` is false for the declarations SetFVF caches: the device owns those, and only a declaration the
  // application made adds a reference to the device's count
  MTLD3D9VertexDeclaration(IDirect3DDevice9 *device, std::vector<D3DVERTEXELEMENT9> elements,
                           bool counted_device = true);

  // IUnknown
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;
  ULONG STDMETHODCALLTYPE AddRef() override {
    const ULONG now = Object9::AddRef();
    if (now == 1)
      device_ref_.attach(device_, counted_device_);
    return now;
  }
  ULONG STDMETHODCALLTYPE Release() override { return Object9::Release(); }
  // the device's reference goes with the application's last one, though the device may still draw with the declaration
  void on_last_reference() override { device_ref_.detach(); }
  void incRef() override { Object9::AddRefPrivate(); }
  void decRef() override { Object9::ReleasePrivate(); }

  // IDirect3DVertexDeclaration9
  HRESULT STDMETHODCALLTYPE GetDevice(IDirect3DDevice9 **device) override;
  HRESULT STDMETHODCALLTYPE GetDeclaration(D3DVERTEXELEMENT9 *elements, UINT *count) override;

  // IMTLD3D9VertexDeclaration
  const std::vector<D3DVERTEXELEMENT9> &
  elements() override {
    return *elements_;
  }
  const VertexElements &
  interned_elements() override {
    return elements_;
  }
  const VertexStreams &streams() const override { return streams_; }
  const FixedInputs &
  fixed_inputs() const override {
    return fixed_inputs_;
  }
  const std::vector<VertexInput> &inputs() override { return inputs_; }
  const std::vector<D3D11_INPUT_ELEMENT_DESC> &layout() override { return layout_; }
  void hold_device_cache() override;
  void free_device_cache() override;

private:
  IDirect3DDevice9 *device_ = nullptr;
  bool counted_device_ = true;
  DeviceChildRef device_ref_;
  VertexElements elements_;
  FixedInputs fixed_inputs_;
  VertexStreams streams_;
  std::vector<VertexInput> inputs_;
  // the semantic names the layout points into, and the layout itself
  std::vector<std::string> names_;
  std::vector<D3D11_INPUT_ELEMENT_DESC> layout_;
};

// the DXGI format an element's D3DDECLTYPE is read as, DXGI_FORMAT_UNKNOWN for a type this build has no format for
DXGI_FORMAT to_dxgi_declaration_format(UINT type);
// SetFVF's format as the declaration a programmable draw reads (Microsoft Learn, D3DFVF)
bool elements_from_fvf(DWORD fvf, std::vector<D3DVERTEXELEMENT9> &elements);
// The bytes one element of `type` takes, as D3D9's declaration conversion lays them out.
UINT declaration_element_size(BYTE type);

} // namespace mullion::d3d9
