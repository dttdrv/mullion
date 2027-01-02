#pragma once
#include "dxgi_interfaces.h"
#include "dxgi_object.hpp"
#include "mullion_presenter.hpp"
#include "log/log.hpp"
#include "util_string.hpp"

namespace mullion {

/*
 * \see
 * https://github.com/microsoft/DirectXTex/blob/main/DirectXTex/DirectXTexUtil.cpp
 */
template <typename Channel = Logger>
inline uint32_t GetMonitorFormatBpp(DXGI_FORMAT Format) {
  switch (Format) {
  case DXGI_FORMAT_R8G8B8A8_UNORM:
  case DXGI_FORMAT_B8G8R8A8_UNORM:
  case DXGI_FORMAT_B8G8R8X8_UNORM:
  case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
  case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
  case DXGI_FORMAT_R10G10B10A2_UNORM:
  case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
  // a display's modes are what the desktop has them as, whatever a swap chain's
  // buffers hold
  case DXGI_FORMAT_R16G16B16A16_FLOAT:
    return 32;

  default:
    Channel::warn(str::format("GetMonitorFormatBpp: Unknown format: ", Format));
    return 32;
  }
}

struct MTLDXGIOutput : public MTLDXGIObject<IMTLDXGIOutput> {
  virtual const MullionGammaRamp *STDMETHODCALLTYPE GetGammaRamp() = 0;
  // `chain` takes the monitor in full screen, or leaves it, which it does before it is destroyed
  virtual void STDMETHODCALLTYPE SetFullscreen(IDXGISwapChain *chain, bool fullscreen) = 0;
};

} // namespace mullion
