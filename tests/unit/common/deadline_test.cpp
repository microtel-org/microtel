// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// common::DeadlineAfter: `now + timeout`, saturated at the clock's maximum
// instead of overflowing it (issue #572).

#include "common/deadline.hpp"

#include <gtest/gtest.h>

#include <chrono>

namespace mtc = microtel::common;

using namespace std::chrono_literals;

namespace
{

using SteadyClock = std::chrono::steady_clock;
using TimePoint = SteadyClock::time_point;

/// An arbitrary "now", well after the epoch, as a steady clock's is.
constexpr TimePoint kNow{std::chrono::hours{24}};

/// The largest whole-millisecond timeout that still fits after kNow.
constexpr auto kHeadroomMs =
    std::chrono::duration_cast<std::chrono::milliseconds>(TimePoint::max() - kNow);

}  // namespace

TEST(DeadlineAfterTest, OrdinaryTimeoutIsAddedToNow)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, 500ms), kNow + 500ms);
}

TEST(DeadlineAfterTest, MaxTimeoutSaturatesToTheClocksMax)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, std::chrono::milliseconds::max()), TimePoint::max());
}

TEST(DeadlineAfterTest, TimeoutJustUnderTheBoundaryIsExact)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, kHeadroomMs), kNow + kHeadroomMs);
    EXPECT_EQ(mtc::DeadlineAfter(kNow, kHeadroomMs - 1ms), kNow + kHeadroomMs - 1ms);
}

TEST(DeadlineAfterTest, TimeoutJustOverTheBoundarySaturates)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, kHeadroomMs + 1ms), TimePoint::max());
}

TEST(DeadlineAfterTest, TimeoutThatLandsExactlyOnMaxIsMax)
{
    // A "now" whose headroom is a whole number of milliseconds.
    constexpr TimePoint kNearMax = TimePoint::max() - 7ms;
    EXPECT_EQ(mtc::DeadlineAfter(kNearMax, 7ms), TimePoint::max());
    EXPECT_EQ(mtc::DeadlineAfter(kNearMax, 6ms), TimePoint::max() - 1ms);
    EXPECT_EQ(mtc::DeadlineAfter(kNearMax, 8ms), TimePoint::max());
}

TEST(DeadlineAfterTest, ZeroTimeoutIsAlreadyDue)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, 0ms), kNow);
}

TEST(DeadlineAfterTest, NegativeTimeoutIsAlreadyDueWithoutUnderflow)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, -5ms), kNow);
    EXPECT_EQ(mtc::DeadlineAfter(kNow, std::chrono::milliseconds::min()), kNow);
}

TEST(DeadlineAfterTest, CoarserUnitsSaturateToo)
{
    EXPECT_EQ(mtc::DeadlineAfter(kNow, std::chrono::seconds::max()), TimePoint::max());
    EXPECT_EQ(mtc::DeadlineAfter(kNow, std::chrono::hours::max()), TimePoint::max());
    EXPECT_EQ(mtc::DeadlineAfter(kNow, 2s), kNow + 2s);
}

TEST(DeadlineAfterTest, IsUsableInConstantExpressions)
{
    static_assert(mtc::DeadlineAfter(kNow, std::chrono::milliseconds::max()) == TimePoint::max());
    static_assert(mtc::DeadlineAfter(kNow, 1ms) == kNow + 1ms);
    SUCCEED();
}

TEST(DeadlineAfterTest, ClockOverloadReadsTheClock)
{
    const auto before = SteadyClock::now();
    const auto deadline = mtc::DeadlineAfter<SteadyClock>(1h);
    const auto after = SteadyClock::now();
    EXPECT_GE(deadline, before + 1h);
    EXPECT_LE(deadline, after + 1h);
    EXPECT_EQ(mtc::DeadlineAfter<SteadyClock>(std::chrono::milliseconds::max()), TimePoint::max());
}
