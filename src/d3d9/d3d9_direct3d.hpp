// the Direct3D 9 object itself: what Direct3DCreate9 makes, the adapters it
// enumerates and the devices it makes.
#pragma once
#include "d3d9_common.hpp"
#include "mullion_immediate.hpp"
#include "d3d9_on12.hpp"
#include <optional>
#include <span>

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

  HRESULT configure(std::span<const D3D9ON12_ARGS> overrides);
  HRESULT native(ID3D11Device **device, D3D_FEATURE_LEVEL &feature, IMTLD3D11DeviceContext **context = nullptr) const;
  HRESULT create(ID3D11Device **device, IMTLD3D11DeviceContext **context) const;
};

HRESULT create_direct3d(bool extended, const D3D9ON12_ARGS *args, UINT count, IDirect3D9Ex **out);


} // namespace mullion::d3d9
