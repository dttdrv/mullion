/*
 * This file is part of DXMT, Copyright (c) 2023 Feifan He
 *
 * Derived from a part of DXVK (originally under zlib License),
 * Copyright (c) 2017 Philip Rebohle
 * Copyright (c) 2019 Joshua Ashton
 *
 * See <https://github.com/doitsujin/dxvk/blob/master/LICENSE>
 */

#pragma once

#include <atomic>

#include "../util_likely.hpp"

namespace mullion {

template <class T> class RcObject {
public:
  force_inline void incRef() { ++m_refCount; }

  force_inline void decRef() {
    if (!--m_refCount)
      delete static_cast<T *>(this);
  }

private:
  std::atomic<uint32_t> m_refCount = {0u};
};

} // namespace mullion