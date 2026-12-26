#pragma once
#include <cstddef>

namespace mullion::wsi {

size_t page_size();

void *aligned_malloc(size_t size, size_t alignment);

void aligned_free(void *ptr);

}; // namespace mullion::wsi