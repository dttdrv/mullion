#pragma once

#include "mullion_api.hpp"
#include <d3d11_1.h>
#include <cstdint>

struct IMTLD3D11DeviceContext;

namespace mullion {

enum class ImmediateApi : uint8_t { D3D9 = 9, D3D10 = 10, D3D11 = 11 };

struct ImmediateOptions {
  ImmediateApi api;
  UINT flags;
};

MULLION_API HRESULT CreateImmediateDevice(
    IDXGIAdapter *adapter, ImmediateOptions options, const D3D_FEATURE_LEVEL *levels, UINT count,
    D3D_FEATURE_LEVEL &level, REFIID iid, void **object, IMTLD3D11DeviceContext **context = nullptr
);

MULLION_API HRESULT CreateImmediateOn12(
    IUnknown *device, ImmediateOptions options, const D3D_FEATURE_LEVEL *levels, UINT count, IUnknown *const *queues,
    UINT queue_count, UINT node, ID3D11Device **result, IMTLD3D11DeviceContext **context, D3D_FEATURE_LEVEL *level
);

class DepthStencilStates;
class BlendBinding;

// an ALWAYS test with writes off shares Metal state with a disabled test, but can change shader selection.
struct DepthStencilBinding {
  const DepthStencilStates *states;
  bool enabled;
  bool operator==(const DepthStencilBinding &) const = default;
};

MULLION_API const BlendBinding *ResolveBlend(ID3D11Device *device, const D3D11_BLEND_DESC1 &desc);
MULLION_API void BindBlend(
    IMTLD3D11DeviceContext *context, const BlendBinding *state, const float *factor, UINT sample_mask
);
MULLION_API DepthStencilBinding ResolveDepthStencil(ID3D11Device *device, const D3D11_DEPTH_STENCIL_DESC &desc);
MULLION_API void BindRasterizer(IMTLD3D11DeviceContext *context, const D3D11_RASTERIZER_DESC &desc);
MULLION_API void BindDepthStencil(IMTLD3D11DeviceContext *context, DepthStencilBinding state, UINT stencil_ref);

// borrowed until the recorder takes its private reference
struct IndexSource {
  ID3D11Buffer *buffer;
  DXGI_FORMAT format;
  UINT offset;
};

MULLION_API void RecordVertices(IMTLD3D11DeviceContext *context, D3D_PRIMITIVE_TOPOLOGY topology, UINT count, UINT start);
MULLION_API void RecordIndices(
    IMTLD3D11DeviceContext *context, D3D_PRIMITIVE_TOPOLOGY topology, IndexSource indices, UINT count, UINT start, INT base,
    UINT instances = 1
);
MULLION_API void RecordVertices(IMTLD3D11DeviceContext *context, UINT count, UINT start, UINT instances = 1, UINT first = 0);
MULLION_API void RecordIndices(
    IMTLD3D11DeviceContext *context, UINT count, UINT start, INT base, UINT instances = 1, UINT first = 0
);
void RecordAuto(IMTLD3D11DeviceContext *context);

} // namespace mullion
