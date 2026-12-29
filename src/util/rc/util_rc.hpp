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

// an object Rc<T> counts the references of, deleted with the last
template <class T> class RcObject {
public:
  force_inline void incRef() { m_refCount.fetch_add(1, std::memory_order_relaxed); }

  force_inline void decRef() {
    if (dropRef())
      delete static_cast<T *>(this);
  }

  uint32_t refCount() const { return m_refCount.load(std::memory_order_acquire); }

protected:
  // whether that was the last reference: the thread that lets go of it has seen what the others did to the object
  force_inline bool dropRef() {
    if (m_refCount.fetch_sub(1, std::memory_order_release) != 1)
      return false;
    std::atomic_thread_fence(std::memory_order_acquire);
    return true;
  }

private:
  std::atomic<uint32_t> m_refCount = {0u};
};

} // namespace mullion