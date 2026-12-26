// Direct3D 9's exports: the create calls, the PIX event markers games import
// from d3d9.dll (Alien Swarm's D3DPERF_SetOptions, CS2's BeginEvent/EndEvent/
// SetMarker), the shader validator, and the maximized-
// windowed shims modern Windows tables carry. ordinals match the NT 10.0 table
// (and DXVK's d3d9.def): Create9On12 @20/@21, validator @24, PERF @27-33,
// Debug @34-35, maximized shim @36, Create9 @37, Create9Ex @38, and the
// nameless ForceHybridEnumeration @16.
#include "d3d9_direct3d.hpp"
#include "../mullion/mullion_router.hpp"

using namespace mullion;

Logger Logger::s_instance("d3d9.log");

namespace {

HRESULT
create(UINT sdk_version, bool extended, const D3D9ON12_ARGS *args, UINT count, IDirect3D9Ex **out) {
  if (!out)
    return D3DERR_INVALIDCALL;
  *out = nullptr;
  // the high bit asks for the debug runtime (d3d9.h), and programs of the first Direct3D 9 SDK pass 31
  const UINT sdk = sdk_version & ~0x80000000u;
  if ((sdk != D3D_SDK_VERSION && sdk != 31) || (count && !args) ||
      !router::offered(router::Request{router::Api::D3D9, extended, count != 0}))
    return D3DERR_NOTAVAILABLE;
  try {
    return d3d9::create_direct3d(extended, args, count, out);
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
}

} // namespace

extern "C" IDirect3D9 *WINAPI Direct3DCreate9On12(UINT sdk_version, D3D9ON12_ARGS *args, UINT count) {
  IDirect3D9Ex *result;
  create(sdk_version, false, args, count, &result);
  return result;
}

extern "C" IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk_version) {
  return Direct3DCreate9On12(sdk_version, nullptr, 0);
}

extern "C" HRESULT WINAPI Direct3DCreate9On12Ex(UINT sdk_version, D3D9ON12_ARGS *args, UINT count,
                                                IDirect3D9Ex **out) {
  return create(sdk_version, true, args, count, out);
}

extern "C" HRESULT WINAPI Direct3DCreate9Ex(UINT sdk_version, IDirect3D9Ex **out) {
  return Direct3DCreate9On12Ex(sdk_version, nullptr, 0, out);
}

// negative is an error, which is what a program gets with no capture tool attached. a level of 0 makes Source 2 take one
// for attached and leave NVAPI alone
extern "C" int WINAPI D3DPERF_BeginEvent(D3DCOLOR, const WCHAR *) {
  return -1;
}

extern "C" int WINAPI D3DPERF_EndEvent(void) {
  return -1;
}

extern "C" DWORD WINAPI D3DPERF_GetStatus(void) {
  return 0;
}

extern "C" WINBOOL WINAPI D3DPERF_QueryRepeatFrame(void) {
  return FALSE;
}

extern "C" void WINAPI D3DPERF_SetMarker(D3DCOLOR, const WCHAR *) {}

extern "C" void WINAPI D3DPERF_SetOptions(DWORD) {}

extern "C" void WINAPI D3DPERF_SetRegion(D3DCOLOR, const WCHAR *) {}

extern "C" int WINAPI DebugSetLevel(void) {
  return 0;
}

extern "C" void WINAPI DebugSetMute(void) {}

extern "C" BOOL WINAPI Direct3D9EnableMaximizedWindowedModeShim(UINT) {
  return TRUE;
}

// ordinal 16, exported without a name as in Windows: hybrid-GPU enumeration has one GPU to enumerate here
extern "C" void WINAPI Direct3D9ForceHybridEnumeration(UINT) {}

// processor-specific geometry pipeline stubs (Windows XP era); never called on a HAL device
class D3DFE_PROCESSVERTICES;
using PSGPERRORID = UINT;

extern "C" void WINAPI PSGPError(D3DFE_PROCESSVERTICES *, PSGPERRORID, UINT) {}

extern "C" void WINAPI PSGPSampleTexture(D3DFE_PROCESSVERTICES *, UINT, float (*const)[4], UINT, float (*const)[4]) {}
