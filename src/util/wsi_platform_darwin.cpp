#include "wsi_platform.hpp"
#include <cstdlib>
#include <unistd.h>

namespace mullion::wsi {

size_t page_size() { return getpagesize(); }

void *aligned_malloc(size_t size, size_t alignment) {
  return aligned_alloc(alignment, size);
}

void aligned_free(void *ptr) { return free(ptr); }

} // namespace mullion::wsi