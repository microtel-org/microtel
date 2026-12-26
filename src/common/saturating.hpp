// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <concepts>
#include <limits>

namespace microtel::common
{

/// @brief @p a + @p b, or the type's maximum when the sum would wrap.
///
/// For sums of configured bounds, whose operands may each be valid while
/// their sum is not: a `uint32` option added to a `size_t` queue bound wraps
/// where `size_t` is 32 bits.
template <std::unsigned_integral T>
[[nodiscard]] constexpr T SaturatingAdd(T a, T b) noexcept
{
    return a > std::numeric_limits<T>::max() - b ? std::numeric_limits<T>::max() : a + b;
}

/// @brief @p a × @p b, or the type's maximum when the product would wrap.
template <std::unsigned_integral T>
[[nodiscard]] constexpr T SaturatingMultiply(T a, T b) noexcept
{
    return a != 0 && b > std::numeric_limits<T>::max() / a ? std::numeric_limits<T>::max() : a * b;
}

}  // namespace microtel::common
