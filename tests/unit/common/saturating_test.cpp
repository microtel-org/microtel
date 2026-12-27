// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// SaturatingAdd and SaturatingMultiply: sums and products of configured bounds that must not wrap,
// such as the metric exporter's queue plus `max_queued_leaf_metric_points` (a uint32) on a target
// whose size_t is 32 bits (#568).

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

TEST(SaturatingMultiplyTest, MultipliesBelowTheLimit)
{
    EXPECT_EQ(mtc::SaturatingMultiply(std::uint32_t{256}, std::uint32_t{512}), 131072U);
    EXPECT_EQ(mtc::SaturatingMultiply(std::uint32_t{0}, std::uint32_t{512}), 0U);
    EXPECT_EQ(mtc::SaturatingMultiply(std::uint32_t{512}, std::uint32_t{0}), 0U);
    static_assert(mtc::SaturatingMultiply(std::size_t{2}, std::size_t{3}) == 6U);
}

TEST(SaturatingMultiplyTest, AProductThatWouldWrapStopsAtTheMaximum)
{
    constexpr auto kMax = std::numeric_limits<std::uint32_t>::max();
    // 256 x 2^24 is 2^32: it would wrap to 0.
    EXPECT_EQ(mtc::SaturatingMultiply(std::uint32_t{256}, std::uint32_t{1} << 24U), kMax);
    EXPECT_EQ(mtc::SaturatingMultiply(std::uint32_t{256}, (std::uint32_t{1} << 24U) - 1U),
              kMax - 255U);
    EXPECT_EQ(mtc::SaturatingMultiply(kMax, kMax), kMax);
}
