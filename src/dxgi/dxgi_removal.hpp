#pragma once

#include "dxgi_interfaces.h"
#include <string_view>

namespace mullion {

inline bool
IsEventHandle(HANDLE event) {
  // ObjectTypeInformation begins with a UNICODE_STRING naming the kernel object type.
  using Query = LONG(WINAPI *)(HANDLE, int, void *, ULONG, ULONG *);
  static auto query = (Query)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryObject");
  alignas(UNICODE_STRING) char info[512];
  auto &name = *reinterpret_cast<UNICODE_STRING *>(info);
  return event && query && query(event, 2, info, sizeof(info), nullptr) >= 0 &&
         std::wstring_view(name.Buffer, name.Length / sizeof(WCHAR)) == L"Event";
}

struct DeviceRemovalListener {
  virtual void STDMETHODCALLTYPE DeviceRemoved(HRESULT reason) = 0;
  DeviceRemovalListener *next = nullptr;
};

} // namespace mullion

// the listener belongs to the D3D11 device. unregister waits for a notification in progress.
DEFINE_COM_INTERFACE("43634f42-624c-4bcf-bbef-e7a478d32946", IMTLD3D11On12Source2)
    : public IMTLD3D11On12Source {
  virtual void STDMETHODCALLTYPE RegisterRemoval(mullion::DeviceRemovalListener *listener) = 0;
  virtual void STDMETHODCALLTYPE UnregisterRemoval(mullion::DeviceRemovalListener *listener) = 0;
};
