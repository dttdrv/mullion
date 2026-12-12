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
#include <new>
#include <unordered_map>

namespace mullion {

// lists can record the resolve before the writer. both must bind the same buffer for the life of the heap.
struct MTLD3D12QueryHeap::StatisticsPages {
  struct Page {
    WMT::Reference<WMT::Buffer> buffer;
    const void *memory;
  };
  WMT::Device metal;
  mullion::mutex mutex;
  std::unordered_map<UINT, Page> pages;
};

MTLD3D12QueryHeap::ResultPage
MTLD3D12QueryHeap::StatisticsAt(UINT index) {
  // whole results per allocation, so a sum never straddles buffers
  const UINT capacity = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT / result_size;
  const UINT first = index - index % capacity;
  const UINT count = std::min(capacity, desc.Count - first);
  std::lock_guard lock(statistics->mutex);
  try {
    auto &page = statistics->pages[first];
    if (!page.buffer) {
      auto storage = flags & D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE ? WMTResourceStorageModeShared
                                                              : WMTResourceStorageModePrivate;
      WMTBufferInfo info{uint64_t(count) * result_size, storage};
      page.buffer = statistics->metal.newBuffer(info);
      if (!page.buffer)
        return {};
      page.memory = info.memory.get();
    }
    return {page.buffer, page.memory, first, count};
  } catch (const std::bad_alloc &) {
    return {};
  }
}

class MTLD3D12QueryHeapImpl : public MTLD3D12Pageable<MTLD3D12QueryHeap> {
public:
  MTLD3D12QueryHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12QueryHeap>(pDevice) {}

  ~MTLD3D12QueryHeapImpl() {
    // a queue may still have the raw handles in a submission waiting on a fence
    if (statistics && !statistics->pages.empty())
      OutlastCommandQueues(this->device_, statistics);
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
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
    case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1: {
      result_size = pDesc->Type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS)
                                                                             : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
      try {
        statistics = std::make_shared<StatisticsPages>();
      } catch (const std::bad_alloc &) {
        return FAIL(E_OUTOFMEMORY);
      }
      statistics->metal = metal;
      return S_OK;
    }
    case D3D12_QUERY_HEAP_TYPE_VIDEO_DECODE_STATISTICS:
      return E_NOTIMPL;
    default:
      return E_INVALIDARG;
    }
  }

  HRESULT STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    return QueryObject<MTLD3D12Pageable, ID3D12QueryHeap, ID3D12Pageable>(this, "D3D12QueryHeap", riid, ppvObject);
  }
};

HRESULT
CreateQueryHeap(
    MTLD3D12Device *pDevice, const D3D12_QUERY_HEAP_DESC *pDesc, D3D12_QUERY_HEAP_FLAGS Flags, REFIID riid,
    void **ppQueryHeap
) {
  InitReturnPtr(ppQueryHeap);
  if (!pDesc || !pDesc->Count || (Flags & ~D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE))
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
  if (!heap || !(heap->flags & D3D12_QUERY_HEAP_FLAG_CPU_RESOLVE) || !heap->Contains(Type, StartIndex, NumQueries) ||
      (NumQueries && !pResolvedQueryData))
    return E_INVALIDARG;
  if (!NumQueries)
    return S_OK;
  if (!heap->timestamps.empty()) {
    memcpy(pResolvedQueryData, &heap->timestamps[StartIndex], NumQueries * sizeof(uint64_t));
    return S_OK;
  }
  if (heap->statistics) {
    auto dst = static_cast<char *>(pResolvedQueryData);
    return heap->CopyStatistics(StartIndex, NumQueries, [&](auto page, UINT offset, UINT bytes) {
      memcpy(dst, static_cast<const char *>(page.memory) + offset, bytes);
      dst += bytes;
    });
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
