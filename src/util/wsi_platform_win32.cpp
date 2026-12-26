#include "wsi_platform.hpp"
#include <cstdlib>
#include <windows.h>

namespace mullion::wsi {

size_t page_size() {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwPageSize;
}

void *aligned_malloc(size_t size, size_t alignment) {
  return _aligned_malloc(size, alignment);
}

void aligned_free(void *ptr) { return _aligned_free(ptr); }

} // namespace mullion::wsi