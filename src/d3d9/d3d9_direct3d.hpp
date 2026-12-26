// the Direct3D 9 object itself: what Direct3DCreate9 makes, the adapters it
// enumerates and the devices it makes.
#pragma once
#include "d3d9_common.hpp"
#include "d3d9_on12.hpp"
#include <optional>
#include <span>
#include <vector>

namespace mullion::d3d9 {

inline constexpr UINT presentation_intervals = D3DPRESENT_INTERVAL_IMMEDIATE | D3DPRESENT_INTERVAL_ONE;
D3DCAPS9 caps_of(UINT adapter, D3D_FEATURE_LEVEL level);
struct Adapter9 {
  struct On12 {
    ComPtr<IUnknown> device;
    ComPtr<IUnknown> queue;
    UINT node;
  };
  ComPtr<IDXGIAdapter1> dxgi;
  std::optional<On12> on12;
  D3D_FEATURE_LEVEL level{};
  // only MSAA queries need a device. the next CreateDevice can take it over.
  ComPtr<ID3D11Device> probe;
  // the display's X8R8G8B8 modes by width, height and refresh rate, listed the first time a question needs them
  std::vector<D3DDISPLAYMODEEX> modes;

  HRESULT configure(std::span<const D3D9ON12_ARGS> overrides);
  HRESULT native(ID3D11Device **device, D3D_FEATURE_LEVEL *feature) const;
  HRESULT create(ID3D11Device **device) const;
};

HRESULT create_direct3d(bool extended, const D3D9ON12_ARGS *args, UINT count, IDirect3D9Ex **out);


} // namespace mullion::d3d9
