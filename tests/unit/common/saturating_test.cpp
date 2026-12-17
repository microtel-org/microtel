// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// SaturatingAdd: sums of configured bounds that must not wrap, such as the
// metric exporter's queue plus `max_queued_leaf_metric_points` (a uint32) on
// a target whose size_t is 32 bits (#568).

#include "common/saturating.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>

namespace mtc = microtel::common;

TEST(SaturatingAddTest, AddsBelowTheLimit)
{
    EXPECT_EQ(mtc::SaturatingAdd(std::uint32_t{256}, std::uint32_t{8192}), 8448U);
    static_assert(mtc::SaturatingAdd(std::size_t{1}, std::size_t{2}) == 3U);
}

TEST(SaturatingAddTest, AThirtyTwoBitSumThatWouldWrapStopsAtTheMaximum)
{
    constexpr auto kMax = std::numeric_limits<std::uint32_t>::max();
    EXPECT_EQ(mtc::SaturatingAdd(std::uint32_t{256}, kMax), kMax);
    EXPECT_EQ(mtc::SaturatingAdd(kMax, kMax), kMax);
    EXPECT_EQ(mtc::SaturatingAdd(kMax - 1, std::uint32_t{1}), kMax);
}

TEST(SaturatingAddTest, ASizeTSumThatWouldWrapStopsAtTheMaximum)
{
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(mtc::SaturatingAdd(kMax - 5, std::size_t{6}), kMax);
}
