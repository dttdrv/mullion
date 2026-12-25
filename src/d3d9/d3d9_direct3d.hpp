// the Direct3D 9 object itself: what Direct3DCreate9 makes, the adapters it
// enumerates and the devices it makes.
#pragma once
#include "d3d9_common.hpp"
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
  D3D_FEATURE_LEVEL level{};
  // only MSAA queries need a device. the next CreateDevice can take it over.
  ComPtr<ID3D11Device> probe;

  HRESULT configure(std::span<const D3D9ON12_ARGS> overrides);
  HRESULT native(ID3D11Device **device, D3D_FEATURE_LEVEL *feature) const;
  HRESULT create(ID3D11Device **device) const;
};

HRESULT create_direct3d(bool extended, const D3D9ON12_ARGS *args, UINT count, IDirect3D9Ex **out);

// Fullscreen exclusive mode tracking for GetAdapterDisplayMode (Wine device.c test_display_modes).
void d3d9_enter_exclusive_mode(IDirect3D9 *d3d, UINT width, UINT height);
void d3d9_leave_exclusive_mode(IDirect3D9 *d3d);

} // namespace mullion::d3d9
