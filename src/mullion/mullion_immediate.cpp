/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "mullion_names.hpp"
#include "com/com_object.hpp"
#include "com/com_pointer.hpp"
#include "config/config.hpp"
#include "mullion_immediate.hpp"
#include "../d3d11/d3d11_device.hpp"
#include "../d3d11/d3d11_on12.hpp"
#include <bit>
#include "log/log.hpp"
#include "util_string.hpp"
#include "mullion_capture.hpp"
#include "mullion_info.hpp"
#include <exception>
#include <utility>

namespace mullion {
Logger Logger::s_instance("d3d11.log");

D3D_FEATURE_LEVEL
GetMaxFeatureLevel() {
  D3D_FEATURE_LEVEL maxFeatureLevel = D3D_FEATURE_LEVEL_11_1;

  if (auto fl_override = Config::getInstance().getOption<std::string>("d3d11.maxFeatureLevel", "");
      fl_override != "") {
    static const std::unordered_map<std::string, D3D_FEATURE_LEVEL> s_feature_levels = {{
        {"12_1", D3D_FEATURE_LEVEL_12_1},
        {"12_0", D3D_FEATURE_LEVEL_12_0},
        {"11_1", D3D_FEATURE_LEVEL_11_1},
        {"11_0", D3D_FEATURE_LEVEL_11_0},
        {"10_1", D3D_FEATURE_LEVEL_10_1},
        {"10_0", D3D_FEATURE_LEVEL_10_0},
        {"9_3", D3D_FEATURE_LEVEL_9_3},
        {"9_2", D3D_FEATURE_LEVEL_9_2},
        {"9_1", D3D_FEATURE_LEVEL_9_1},
    }};
    if (auto iter = s_feature_levels.find(fl_override); iter != s_feature_levels.end()) {
      maxFeatureLevel = iter->second;
    }
  }

  return maxFeatureLevel;
}

// the first of the feature levels asked for (or D3D11's default ones) that the device has
static HRESULT
SelectFeatureLevel(
    const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, D3D_FEATURE_LEVEL &devFeatureLevel
) {
  // Feature levels to probe if the
  // application does not specify any.
  std::array<D3D_FEATURE_LEVEL, 6> defaultFeatureLevels = {
      D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
      D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1,
  };

  if (!pFeatureLevels || !FeatureLevels) {
    pFeatureLevels = defaultFeatureLevels.data();
    FeatureLevels = defaultFeatureLevels.size();
  }

  D3D_FEATURE_LEVEL maxFeatureLevel = GetMaxFeatureLevel();
  D3D_FEATURE_LEVEL minFeatureLevel = D3D_FEATURE_LEVEL();
  devFeatureLevel = D3D_FEATURE_LEVEL();

  Logger::info(
      str::format("Maximum supported feature level: ", maxFeatureLevel));

  for (uint32_t flId = 0; flId < FeatureLevels; flId++) {
    minFeatureLevel = pFeatureLevels[flId];

    switch (minFeatureLevel) {
    case D3D_FEATURE_LEVEL_9_1:
    case D3D_FEATURE_LEVEL_9_2:
    case D3D_FEATURE_LEVEL_9_3:
    case D3D_FEATURE_LEVEL_10_0:
    case D3D_FEATURE_LEVEL_10_1:
    case D3D_FEATURE_LEVEL_11_0:
    case D3D_FEATURE_LEVEL_11_1:
    case D3D_FEATURE_LEVEL_12_0:
    case D3D_FEATURE_LEVEL_12_1:
    case D3D_FEATURE_LEVEL_12_2:
      break;
    default:
      return E_INVALIDARG;
    }
    if (!devFeatureLevel && minFeatureLevel <= maxFeatureLevel)
      devFeatureLevel = minFeatureLevel;
  }

  if (!devFeatureLevel) {
    Logger::err(str::format("Minimum required feature level ", minFeatureLevel,
                            " not supported"));
    return DXGI_ERROR_UNSUPPORTED;
  }

  return S_OK;
}

HRESULT
CreateImmediateDevice(
    IDXGIAdapter *pAdapter, ImmediateOptions options, const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels,
    D3D_FEATURE_LEVEL &devFeatureLevel, REFIID iid, void **object, IMTLD3D11DeviceContext **context
) {
  Com<IMTLDXGIAdapter> dxgi_adapter;

  // Try to find the corresponding Metal device for the DXGI adapter
  if (FAILED(pAdapter->QueryInterface(IID_PPV_ARGS(&dxgi_adapter)))) {
    ERR("Not a Mullion adapter");
    return E_INVALIDARG;
  }
  if (!HasMetal4(dxgi_adapter->GetMTLDevice()))
    return DXGI_ERROR_UNSUPPORTED;

  if (HRESULT hr = SelectFeatureLevel(pFeatureLevels, FeatureLevels, devFeatureLevel);
      FAILED(hr))
    return hr;
  if (!object)
    return S_FALSE;

  try {
    Logger::info(str::format("Using feature level ", devFeatureLevel));

    auto device = CreateImmediateContainer(dxgi_adapter.ptr(), devFeatureLevel, options);
    HRESULT hr = device->QueryInterface(iid, object);
    if (SUCCEEDED(hr) && context)
      *context = ref(device->GetImmediateContextPrivate());
    return hr;
  } catch (const MTLD3DError &e) {
    Logger::err("Failed to create immediate device");
    return E_FAIL;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
}

HRESULT
CreateImmediateOn12(
    IUnknown *pDevice, ImmediateOptions options, const D3D_FEATURE_LEVEL *pFeatureLevels,
    UINT FeatureLevels, IUnknown *const *ppCommandQueues, UINT NumQueues,
    UINT NodeMask, ID3D11Device **ppDevice,
    IMTLD3D11DeviceContext **ppImmediateContext,
    D3D_FEATURE_LEVEL *pChosenFeatureLevel) {
  InitReturnPtr(ppDevice);
  InitReturnPtr(ppImmediateContext);
  if (pChosenFeatureLevel)
    *pChosenFeatureLevel = D3D_FEATURE_LEVEL();

  if (!pDevice || !ppCommandQueues || !NumQueues || !pFeatureLevels != !FeatureLevels)
    return E_INVALIDARG;

  Com<IMTLD3D11On12Source2> source;
  Com<ID3D12Device> d3d12;
  Com<ID3D12CommandQueue> queue;
  if (FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&source))) || FAILED(pDevice->QueryInterface(IID_PPV_ARGS(&d3d12)))) {
    ERR("D3D11On12CreateDevice: not a Mullion D3D12 device");
    return E_INVALIDARG;
  }
  if (NodeMask && (!std::has_single_bit(NodeMask) ||
                   std::cmp_greater_equal(std::countr_zero(NodeMask), d3d12->GetNodeCount())))
    return E_INVALIDARG;
  std::vector<Com<ID3D12CommandQueue>> queues;
  for (UINT i = 0; i < NumQueues; i++) {
    Com<ID3D12CommandQueue> candidate;
    Com<ID3D12Device> owner;
    if (!ppCommandQueues[i] || FAILED(ppCommandQueues[i]->QueryInterface(IID_PPV_ARGS(&candidate))) ||
        candidate->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
        FAILED(candidate->GetDevice(IID_PPV_ARGS(&owner))) || owner != d3d12 ||
        std::find(queues.begin(), queues.end(), candidate) != queues.end())
      return E_INVALIDARG;
    queues.push_back(std::move(candidate));
  }
  queue = queues.front();

  // with none asked for, the D3D12 device's feature level, as far as D3D11 has it
  D3D_FEATURE_LEVEL d3d12FeatureLevel[1];
  if (!pFeatureLevels || !FeatureLevels) {
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS query = {std::size(levels), levels};
    if (FAILED(d3d12->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &query, sizeof(query))))
      return E_INVALIDARG;
    d3d12FeatureLevel[0] = std::min(query.MaxSupportedFeatureLevel, GetMaxFeatureLevel());
    pFeatureLevels = d3d12FeatureLevel;
    FeatureLevels = 1;
  }

  D3D_FEATURE_LEVEL devFeatureLevel;
  if (HRESULT hr = SelectFeatureLevel(pFeatureLevels, FeatureLevels, devFeatureLevel);
      FAILED(hr))
    return hr;

  if (!ppDevice && !ppImmediateContext) {
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = devFeatureLevel;
    return S_FALSE;
  }

  try {
    Logger::info(str::format("D3D11On12: using feature level ", devFeatureLevel));
    Com<MTLD3D11Device> device;
    if (HRESULT hr = CreateD3D11On12Device(source.ptr(), d3d12.ptr(), queue.ptr(), devFeatureLevel, options, &device);
        FAILED(hr))
      return hr;
    if (pChosenFeatureLevel)
      *pChosenFeatureLevel = devFeatureLevel;
    if (ppImmediateContext)
      *ppImmediateContext = ref(device->GetImmediateContextPrivate());
    if (ppDevice)
      *ppDevice = device.ref();
    return S_OK;
  } catch (const MTLD3DError &e) {
    Logger::err("D3D11On12CreateDevice: Failed to create D3D11 device");
    return E_FAIL;
  } catch (const std::bad_alloc &) {
    return E_OUTOFMEMORY;
  }
}

} // namespace mullion

#ifdef _WIN32

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  if (reason != DLL_PROCESS_ATTACH)
    return TRUE;

  DisableThreadLibraryCalls(instance);
  return TRUE;
}

#endif

extern "C" void _massert(const char *_Message, const char *_File,
                         unsigned _Line) {
  mullion::Logger::err(mullion::str::format("Assertion failed: ", _Message,
                                      "\nfile: ", _File, ":", _Line));
  std::terminate();
}

extern "C" void __cxa_pure_virtual() {
  mullion::Logger::err(mullion::str::format("Pure virtual function called"));
#ifndef NDEBUG
  __builtin_trap();
#endif
}
