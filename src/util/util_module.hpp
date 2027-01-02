#pragma once

#include <windows.h>

namespace mullion {

// detached workers can outlive the last COM object. pin the DLL that owns their code once per image.
inline HRESULT
KeepModuleLoaded() {
  static const HRESULT result = []() -> HRESULT {
    HMODULE module;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&result), &module))
      return S_OK;
    return HRESULT_FROM_WIN32(GetLastError());
  }();
  return result;
}

} // namespace mullion
