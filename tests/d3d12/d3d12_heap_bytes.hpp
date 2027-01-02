#pragma once
#include <windows.h>
#include <vector>

// the bytes of the blocks in use in the process's heaps
inline HRESULT
heap_bytes(INT64 &bytes) {
  std::vector<HANDLE> heaps;
  for (;;) {
    DWORD count = GetProcessHeaps(heaps.size(), heaps.data());
    if (!count)
      return E_FAIL;
    // a short buffer receives no handles. retry if another thread created a heap.
    bool complete = count <= heaps.size();
    heaps.resize(count);
    if (complete)
      break;
  }
  bytes = 0;
  for (HANDLE heap : heaps) {
    if (!HeapLock(heap))
      return E_FAIL;
    PROCESS_HEAP_ENTRY entry{};
    while (HeapWalk(heap, &entry))
      if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY)
        bytes += entry.cbData;
    DWORD end = GetLastError();
    if (!HeapUnlock(heap) || end != ERROR_NO_MORE_ITEMS)
      return E_FAIL;
  }
  return bytes ? S_OK : E_FAIL;
}
