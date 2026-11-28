// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <ratio>

namespace microtel::common
{

/// @brief The time point @p timeout after @p now, saturated to the clock's
///        range instead of overflowing it.
///
/// `now + timeout` is signed-overflow undefined behaviour once @p timeout
/// passes the clock's headroom, and in practice wraps to a time in the past:
/// a caller's `std::chrono::milliseconds::max()`, meaning "wait forever",
/// became a deadline that had already gone (issue #572). This returns
/// `TimePoint::max()` instead, which every caller treats as "no deadline".
///
/// A zero or negative @p timeout returns @p now: the deadline is already
/// due, as `now + timeout` made it, and `now >= deadline` holds at once. A
/// negative one is not added, because `now + milliseconds::min()` overflows
/// the other way.
///
/// The result is exact below the boundary: it equals `now + timeout` whenever
/// that sum is at or below `TimePoint::max()`.
///
/// @tparam TimePoint A `std::chrono::time_point`, such as
///         `std::chrono::steady_clock::time_point`.
/// @param now     The time the deadline is measured from. At or after the
///                clock's epoch, as every steady clock's `now()` is, so that
///                `TimePoint::max() - now` cannot overflow.
/// @param timeout How long after @p now. Its unit is no finer than the clock's
///                (milliseconds against a nanosecond clock, say), so the
///                headroom converts to it without overflow.
/// @return `now` for a timeout at or below zero, `TimePoint::max()` when the
///         sum would pass it, and `now + timeout` otherwise.
template <typename TimePoint, typename Rep, typename Period>
[[nodiscard]] constexpr TimePoint DeadlineAfter(TimePoint now,
                                                std::chrono::duration<Rep, Period> timeout) noexcept
{
    using Timeout = std::chrono::duration<Rep, Period>;
    static_assert(std::ratio_greater_equal_v<Period, typename TimePoint::period>,
                  "the timeout's unit must be no finer than the clock's");
    if (timeout <= Timeout::zero())
    {
        return now;
    }
    // Truncated toward zero, so a timeout at or under it still fits once
    // converted to the clock's unit and added.
    const auto headroom = std::chrono::duration_cast<Timeout>(TimePoint::max() - now);
    if (timeout > headroom)
    {
        return TimePoint::max();
    }
    return now + timeout;
}

/// @brief The time point @p timeout from `Clock::now()`, saturated: the
///        `DeadlineAfter(now, timeout)` overload with the clock read here.
///
/// @tparam Clock A clock such as `std::chrono::steady_clock`.
/// @param timeout How long from now; zero or negative means already due.
/// @return `Clock::now()` for a timeout at or below zero,
///         `Clock::time_point::max()` when the sum would pass it, and
///         `Clock::now() + timeout` otherwise.
template <typename Clock, typename Rep, typename Period>
[[nodiscard]] typename Clock::time_point DeadlineAfter(
    std::chrono::duration<Rep, Period> timeout) noexcept
{
    return DeadlineAfter(Clock::now(), timeout);
}

}  // namespace microtel::common
