#pragma once

#include "mullion_api.hpp"
#include <dxgi.h>

namespace mullion::dxgi {

#ifdef _WIN32
MULLION_API void InitializeMetalCachePath();
#endif

MULLION_API HRESULT CreateFactory(HMODULE module, UINT flags, bool extended, REFIID iid, void **factory);
MULLION_API HRESULT DebugInterface(HMODULE module, REFIID iid);
MULLION_API HRESULT DXGIDeclareAdapterRemovalSupport(bool already_enabled);

} // namespace mullion::dxgi
