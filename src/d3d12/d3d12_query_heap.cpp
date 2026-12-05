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

#include "com/com_pointer.hpp"
#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include <algorithm>
#include <cstring>
#include <limits>

namespace mullion {

class MTLD3D12QueryHeapImpl : public MTLD3D12Pageable<MTLD3D12QueryHeap> {
public:
  MTLD3D12QueryHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12QueryHeap>(pDevice) {}

  ~MTLD3D12QueryHeapImpl() {
    // stream output adds to the results by their address: they stay for the work in flight (~MTLD3D12Buffer)
    if (results && desc.Type == D3D12_QUERY_HEAP_TYPE_SO_STATISTICS)
      EndAfterWorkInFlight(this->device_, [device = this->device_, buffer = std::move(results)] {
        device->UnregisterResidency(buffer);
      });
  }

  HRESULT
  Initialize(const D3D12_QUERY_HEAP_DESC *pDesc, D3D12_QUERY_HEAP_FLAGS Flags) {
    desc = *pDesc;
    flags = Flags;
    auto metal = this->device_->GetMTLDevice();
    // what the GPU alone reads stays in its own memory
    auto storage = Flags & D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE ? WMTResourceStorageModeShared
                                                              : WMTResourceStorageModePrivate;
    switch (pDesc->Type) {
    case D3D12_QUERY_HEAP_TYPE_OCCLUSION: {
      WMTBufferInfo info{pDesc->Count * sizeof(uint64_t), storage};
      results = metal.newBuffer(info);
      cpu_results = info.memory.get();
      return results ? S_OK : FAIL(E_OUTOFMEMORY);
    }
    // stream output's last pass adds to these by address (dxbc_converter_gs.cpp)
    case D3D12_QUERY_HEAP_TYPE_SO_STATISTICS: {
      result_size = sizeof(D3D12_QUERY_DATA_SO_STATISTICS);
      WMTBufferInfo info{uint64_t(pDesc->Count) * result_size, storage};
      results = metal.newBuffer(info);
      if (!results)
        return FAIL(E_OUTOFMEMORY);
      cpu_results = info.memory.get();
      results_address = info.gpu_address;
      return this->device_->RegisterResidency(results);
    }
    case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
    case D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP:
      timestamps.resize(pDesc->Count);
      return S_OK;
    // command lists sum ended pipeline statistics into the heap (sum_pipeline_statistics). a query never ended reads
    // zeros: Metal makes a new buffer "with zero values" (newBufferWithLength), and writing them again here would make
    // every page of it resident before the GPU uses any
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1: {
      result_size = pDesc->Type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                                                                             : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
      if (pDesc->Count > std::numeric_limits<size_t>::max() / result_size)
        return FAIL(E_OUTOFMEMORY);
      WMTBufferInfo info{uint64_t(pDesc->Count) * result_size, WMTResourceStorageModeShared};
      results = metal.newBuffer(info);
      cpu_results = info.memory.get();
      return results ? S_OK : FAIL(E_OUTOFMEMORY);
    }
    default:
      ERR("CreateQueryHeap: query heap type ", pDesc->Type, " is not implemented");
      return E_NOTIMPL;
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return FAIL(E_POINTER);

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12QueryHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12QueryHeap), riid)) {
      WARN("D3D12QueryHeap: Unknown interface query ", str::format(riid));
    }

    return MTLD3D12Pageable::QueryInterface(riid, ppvObject);
  }
};

HRESULT
CreateQueryHeap(
    MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, D3D12_QUERY_HEAP_FLAGS Flags, REFIID riid,
    void **ppQueryHeap
) {
  InitReturnPtr(ppQueryHeap);
  if (Flags & ~D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE)
    return E_INVALIDARG;
  auto heap = Com(new MTLD3D12QueryHeapImpl(pDevice));
  HRESULT hr = heap->Initialize(pDesc, Flags);
  if (FAILED(hr))
    return hr;
  if (!ppQueryHeap)
    return S_FALSE;
  return heap->QueryInterface(riid, ppQueryHeap);
}

// the CPU reads what the work the application has waited for left in the heap: it neither waits nor orders
// (D3D12CpuTimelineQueryResolution.md). occlusion, statistics and stream output results are in the heap's shared
// memory, and timestamps where the queue wrote them as their command buffers completed
HRESULT
ResolveQueryHeap(
    ID3D12QueryHeap *pQueryHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT NumQueries, void *pResolvedQueryData
) {
  auto heap = static_cast<MTLD3D12QueryHeap *>(pQueryHeap);
  if (!heap || !(heap->flags & D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE) || StartIndex > heap->desc.Count ||
      NumQueries > heap->desc.Count - StartIndex || (NumQueries && !pResolvedQueryData))
    return E_INVALIDARG;
  auto heap_type = heap->desc.Type;
  switch (Type) {
  case D3D12_QUERY_TYPE_OCCLUSION:
  case D3D12_QUERY_TYPE_BINARY_OCCLUSION:
    if (heap_type != D3D12_QUERY_HEAP_TYPE_OCCLUSION)
      return E_INVALIDARG;
    break;
  case D3D12_QUERY_TYPE_TIMESTAMP:
    if (heap_type != D3D12_QUERY_HEAP_TYPE_TIMESTAMP && heap_type != D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP)
      return E_INVALIDARG;
    break;
  case D3D12_QUERY_TYPE_PIPELINE_STATISTICS:
    if (heap_type != D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS)
      return E_INVALIDARG;
    break;
  case D3D12_QUERY_TYPE_PIPELINE_STATISTICS1:
    if (heap_type != D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1)
      return E_INVALIDARG;
    break;
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM0:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM1:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM2:
  case D3D12_QUERY_TYPE_SO_STATISTICS_STREAM3:
    if (heap_type != D3D12_QUERY_HEAP_TYPE_SO_STATISTICS)
      return E_INVALIDARG;
    break;
  default:
    return E_INVALIDARG;
  }
  if (!NumQueries)
    return S_OK;
  if (!heap->timestamps.empty()) {
    memcpy(pResolvedQueryData, &heap->timestamps[StartIndex], NumQueries * sizeof(uint64_t));
    return S_OK;
  }
  auto results = static_cast<const char *>(heap->cpu_results) + uint64_t(StartIndex) * heap->result_size;
  // "the least significant bit is either 0 ... or 1 ... The rest of the bits are 0" (ResolveQueryData)
  if (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
    auto counts = reinterpret_cast<const uint64_t *>(results);
    std::transform(counts, counts + NumQueries, static_cast<uint64_t *>(pResolvedQueryData),
                   [](uint64_t count) { return uint64_t(count != 0); });
    return S_OK;
  }
  memcpy(pResolvedQueryData, results, uint64_t(NumQueries) * heap->result_size);
  return S_OK;
}

} // namespace mullion