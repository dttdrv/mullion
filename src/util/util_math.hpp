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

#include <cmath>

namespace mullion {

template <typename T> constexpr T clamp(T n, T lo, T hi) {
  if (n < lo)
    return lo;
  if (n > hi)
    return hi;
  return n;
}

template <typename T, typename U = T> constexpr T align(T what, U to) {
  const T mask = to - 1;
  return (what + mask) & ~mask;
}

template <typename T, typename U = T> constexpr T alignDown(T what, U to) {
  return (what / to) * to;
}

} // namespace mullion