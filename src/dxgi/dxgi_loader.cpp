#include "dxgi_runtime.hpp"
#include <atomic>

namespace mullion {

// NGX searches relative to the DXGI image the application actually loaded.
static HMODULE module;

#ifdef _WIN32
extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    module = instance;
    DisableThreadLibraryCalls(instance);
    dxgi::InitializeMetalCachePath();
  }
  return TRUE;
}
#endif

extern "C" HRESULT __stdcall CreateDXGIFactory2(UINT flags, REFIID iid, void **factory) {
  return dxgi::CreateFactory(module, flags, true, iid, factory);
}

extern "C" HRESULT __stdcall CreateDXGIFactory1(REFIID iid, void **factory) {
  return dxgi::CreateFactory(module, 0, true, iid, factory);
}

extern "C" HRESULT __stdcall CreateDXGIFactory(REFIID iid, void **factory) {
  return dxgi::CreateFactory(module, 0, false, iid, factory);
}

extern "C" HRESULT __stdcall DXGIGetDebugInterface1(UINT, REFIID iid, void **) {
  return dxgi::DebugInterface(module, iid);
}

extern "C" HRESULT __stdcall DXGIDeclareAdapterRemovalSupport() {
  static std::atomic_bool enabled = false;
  return dxgi::DXGIDeclareAdapterRemovalSupport(enabled.exchange(true));
}

} // namespace mullion
