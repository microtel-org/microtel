// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The histogram kind's internal helpers (leaf/src/leaf_metrics_histogram.c,
// docs/leaf-metrics-logs-design.md §2.2 question 2), through the core /
// backend contract: the integer-only int64 and uint64 to IEEE 754 binary64
// conversions, bit for bit against the C conversion, and the point's count,
// derived from its buckets in 64 bits.

#include "leaf_internal.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

#if !MICROTEL_LEAF_METRIC_HISTOGRAM
#error "leaf_histogram_internal_test.cpp needs the histogram kind"
#endif

namespace
{

constexpr std::int64_t kInt64Min = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kInt64Max = std::numeric_limits<std::int64_t>::max();
constexpr std::uint64_t kUint64Max = std::numeric_limits<std::uint64_t>::max();
constexpr unsigned kMantissaBits = 52;  // binary64's stored fraction
constexpr unsigned kWordBits = 64;
constexpr std::uint64_t kTwo53 = std::uint64_t{1} << (kMantissaBits + 1U);
// The first exponent at which an integer needs rounding, and the last an
// int64 (2^62) and a uint64 (2^63) reach.
constexpr unsigned kFirstRoundingExponent = kMantissaBits + 1U;
constexpr unsigned kLastInt64Exponent = kWordBits - 2U;
constexpr unsigned kLastUint64Exponent = kWordBits - 1U;
constexpr int kRandomValues = 1000000;
constexpr std::uint64_t kSplitMixGamma = 0x9E3779B97F4A7C15ULL;
constexpr std::uint64_t kSplitMixMul1 = 0xBF58476D1CE4E5B9ULL;
constexpr std::uint64_t kSplitMixMul2 = 0x94D049BB133111EBULL;
constexpr unsigned kSplitMixShift1 = 30;
constexpr unsigned kSplitMixShift2 = 27;
constexpr unsigned kSplitMixShift3 = 31;
constexpr std::uint64_t kShiftMask = kWordBits - 1U;

std::uint64_t CBits(std::int64_t v)
{
    return std::bit_cast<std::uint64_t>(static_cast<double>(v));
}

std::uint64_t CBits(std::uint64_t v)
{
    return std::bit_cast<std::uint64_t>(static_cast<double>(v));
}

// 2^e, e < 64.
constexpr std::uint64_t Pow2(unsigned e)
{
    return std::uint64_t{1} << e;
}

// Around every power of two 2^e: 2^e - 1, 2^e and 2^e + 1, and where e is a
// rounding exponent (2^e's ulp is u = 2^(e - 52) >= 2), the integers that
// round: on either side of each halfway point, the halfway point itself with
// the lower neighbour's fraction even (2^e + u/2, which stays at 2^e) and odd
// (2^e + 3u/2, which goes up to 2^e + 2u), and 2^e - u/4, which rounds up to
// 2^e: the fraction's carry into the exponent.
std::vector<std::uint64_t> Magnitudes(unsigned last_exponent)
{
    std::vector<std::uint64_t> out = {0, 1, 2, 3};
    for (unsigned e = 2; e <= last_exponent; ++e)
    {
        const std::uint64_t p = Pow2(e);
        out.insert(out.end(), {p - 1U, p, p + 1U});
        if (e < kFirstRoundingExponent)
        {
            continue;
        }
        const std::uint64_t ulp = Pow2(e - kMantissaBits);
        const std::uint64_t half = ulp / 2U;
        out.insert(out.end(),
                   {p + half - 1U,
                    p + half,
                    p + half + 1U,
                    p + ulp,
                    p + ulp + half - 1U,
                    p + ulp + half,
                    p + ulp + half + 1U,
                    p - (half / 2U),
                    p - ulp});
    }
    return out;
}

// SplitMix64: a value of random magnitude (a random 64-bit word shifted right
// by a random count), so every exponent is reached.
class Random
{
public:
    std::uint64_t Next()
    {
        m_state += kSplitMixGamma;
        std::uint64_t z = m_state;
        z = (z ^ (z >> kSplitMixShift1)) * kSplitMixMul1;
        z = (z ^ (z >> kSplitMixShift2)) * kSplitMixMul2;
        return z ^ (z >> kSplitMixShift3);
    }

    std::uint64_t Magnitude()
    {
        const std::uint64_t shift = Next() & kShiftMask;
        return Next() >> shift;
    }

private:
    std::uint64_t m_state = 0;
};

TEST(LeafDoubleBits, Signed_EdgeCases_MatchTheCConversion)
{
    std::vector<std::int64_t> values = {kInt64Min, kInt64Min + 1, kInt64Max};
    for (const std::uint64_t m : Magnitudes(kLastInt64Exponent))
    {
        // Negated in unsigned arithmetic: no int64 overflow.
        values.push_back(static_cast<std::int64_t>(m));
        values.push_back(static_cast<std::int64_t>(std::uint64_t{0} - m));
    }
    for (const std::int64_t v : values)
    {
        EXPECT_EQ(microtel_leaf_internal_double_bits(v), CBits(v)) << v;
    }
}

TEST(LeafDoubleBits, Unsigned_EdgeCases_MatchTheCConversion)
{
    std::vector<std::uint64_t> values = Magnitudes(kLastUint64Exponent);
    values.push_back(kUint64Max);
    values.push_back(kUint64Max - 1U);
    for (const std::uint64_t v : values)
    {
        EXPECT_EQ(microtel_leaf_internal_u64_double_bits(v), CBits(v)) << v;
    }
}

TEST(LeafDoubleBits, RandomValues_MatchTheCConversion)
{
    Random r;
    int mismatches = 0;
    for (int i = 0; i < kRandomValues; ++i)
    {
        const std::uint64_t m = r.Magnitude();
        const auto s = static_cast<std::int64_t>((r.Next() & 1U) != 0 ? std::uint64_t{0} - m : m);
        if (microtel_leaf_internal_double_bits(s) != CBits(s))
        {
            ADD_FAILURE() << "int64 " << s;
            ++mismatches;
        }
        if (microtel_leaf_internal_u64_double_bits(m) != CBits(m))
        {
            ADD_FAILURE() << "uint64 " << m;
            ++mismatches;
        }
        ASSERT_LT(mismatches, 10);
    }
}

// The same cases as constant bit patterns, so the expected values do not rest
// on the host's conversion alone.
TEST(LeafDoubleBits, KnownBitPatterns)
{
    struct Case
    {
        std::int64_t v;
        std::uint64_t bits;
    };
    const auto two53 = static_cast<std::int64_t>(kTwo53);
    const std::array<Case, 14> signed_cases = {{
        {.v = 0, .bits = 0},
        {.v = 1, .bits = 0x3FF0000000000000ULL},
        {.v = -1, .bits = 0xBFF0000000000000ULL},
        {.v = two53 - 1, .bits = 0x433FFFFFFFFFFFFFULL},
        {.v = -(two53 - 1), .bits = 0xC33FFFFFFFFFFFFFULL},
        {.v = two53, .bits = 0x4340000000000000ULL},
        // A tie with an even neighbour below: stays at 2^53.
        {.v = two53 + 1, .bits = 0x4340000000000000ULL},
        {.v = two53 + 2, .bits = 0x4340000000000001ULL},
        // A tie with an odd neighbour below: up to 2^53 + 4.
        {.v = two53 + 3, .bits = 0x4340000000000002ULL},
        {.v = -(two53 + 3), .bits = 0xC340000000000002ULL},
        // Rounds up into the next exponent.
        {.v = (two53 * 2) - 1, .bits = 0x4350000000000000ULL},
        {.v = kInt64Max, .bits = 0x43E0000000000000ULL},
        {.v = kInt64Min, .bits = 0xC3E0000000000000ULL},
        {.v = kInt64Min + 1, .bits = 0xC3E0000000000000ULL},
    }};
    for (const Case& c : signed_cases)
    {
        EXPECT_EQ(microtel_leaf_internal_double_bits(c.v), c.bits) << c.v;
    }
    // 2^63, whose ulp is 2^11: one ulp up, a tie with an even neighbour
    // below (stays), a tie with an odd one (goes up), and UINT64_MAX, which
    // rounds up to 2^64.
    const std::uint64_t two63 = Pow2(kLastUint64Exponent);
    const std::uint64_t ulp = Pow2(kLastUint64Exponent - kMantissaBits);
    const std::array<std::array<std::uint64_t, 2>, 6> unsigned_cases = {{
        {0, 0},
        {two63, 0x43E0000000000000ULL},
        {two63 + ulp, 0x43E0000000000001ULL},
        {two63 + (ulp / 2U), 0x43E0000000000000ULL},
        {two63 + ulp + (ulp / 2U), 0x43E0000000000002ULL},
        {kUint64Max, 0x43F0000000000000ULL},
    }};
    for (const auto& [v, bits] : unsigned_cases)
    {
        EXPECT_EQ(microtel_leaf_internal_u64_double_bits(v), bits) << v;
    }
}

// The count is the buckets' sum in 64 bits: buckets near 2^32 - 1 each sum
// past UINT32_MAX without truncating.
TEST(LeafHistogramCount, SumsTheBucketsIn64Bits)
{
    constexpr std::size_t kBuckets = 3;
    constexpr std::size_t kMinMaxBytes = 2 * sizeof(std::int64_t);
    // The aggregate's layout (leaf_core.h): min and max, then a uint32 count
    // per bucket.
    std::array<std::uint8_t, kMinMaxBytes + (kBuckets * sizeof(std::uint32_t))> aggregate{};
    const std::array<std::int64_t, kBuckets - 1> bounds = {0, 1};
    const std::uint32_t full = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t i = 0; i < kBuckets; ++i)
    {
        std::memcpy(aggregate.data() + kMinMaxBytes + (i * sizeof(full)), &full, sizeof(full));
    }
    const microtel_leaf_internal_histogram h = {
        .bounds = bounds.data(), .bucket_count = kBuckets, .aggregate = aggregate.data()};
    EXPECT_EQ(microtel_leaf_internal_histogram_bucket(&h, 0), full);
    EXPECT_EQ(microtel_leaf_internal_histogram_count(&h), std::uint64_t{full} * kBuckets);
}

}  // namespace
