#pragma once
#include <windows.h>
#include <cstdio>
#include <type_traits>

// also used inside HRESULT helpers. returning 1 there would mean S_FALSE, a successful call.
#define CHECK(x)                                                                                                       \
  if (const auto result_ = (x); FAILED(result_)) {                                                                     \
    static_assert(std::is_same_v<decltype(result_), const HRESULT>, "CHECK expects an HRESULT");                       \
    printf("failed: %s (line %d, hr %#lx)\n", #x, __LINE__, (unsigned long)result_);                                   \
    return E_FAIL;                                                                                                     \
  }
