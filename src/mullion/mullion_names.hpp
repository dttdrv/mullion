#pragma once
#include "mullion_api.hpp"

#include <ostream>
#include "dxgi.h"
#include "d3d11.h"
#include "winemetal.h"

MULLION_API std::ostream &operator<<(std::ostream &os, WMTPixelFormat e);

MULLION_API std::ostream &operator<<(std::ostream &os, DXGI_FORMAT e);
MULLION_API std::ostream &operator<<(std::ostream &os, D3D_FEATURE_LEVEL e);
MULLION_API std::ostream &operator<<(std::ostream &os, D3D11_RESOURCE_DIMENSION e);