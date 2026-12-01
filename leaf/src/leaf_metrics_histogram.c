/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Histogram buckets (docs/leaf-metrics-logs-design.md §2.2 question 2):
 * bounds validation, the integer bucket search, and a histogram series'
 * aggregate. Compiled when MICROTEL_LEAF_METRIC_HISTOGRAM is 1; leaf_metrics.c
 * owns the series themselves.
 *
 * Integers only: values and bounds are int64 and at least 0, the search is
 * a linear comparison, min and max are int64 and each bucket a uint32. A
 * payload's doubles (the sum, min, max and bounds) are made as a backend
 * writes them, one at a time, by microtel_leaf_internal_double_bits and
 * _u64_double_bits, which build the IEEE 754 bit pattern in integer
 * arithmetic: the leaf does no floating point at all, so a core with no FPU
 * links no soft-float routine (Cortex-M0+: no __aeabi_l2d and the
 * double-precision add and multiply it calls, about 3.5 KB).
 *
 * The aggregate follows a series' packed attributes:
 *
 *   [min int64][max int64][count uint32] x (bounds + 1)
 *
 * read and written through memcpy, so it needs no alignment (§1.2). The sum
 * is the series header's 8-byte value, which adds as a counter's does, in
 * uint64 arithmetic: the values are not negative, so it is their sum modulo
 * 2^64, and is converted as unsigned. The count is the sum of the buckets,
 * in 64 bits, so it is never stored and always agrees with them. A bucket
 * wraps at 2^32.
 */

#include "leaf_core.h"

#if MICROTEL_LEAF_METRIC_HISTOGRAM

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MIN_OFFSET 0u
#define MAX_OFFSET 8u
#define BUCKETS_OFFSET 16u

/* IEEE 754 binary64: a sign bit, an 11-bit exponent biased by 1023 and a
 * 52-bit fraction below an implicit leading 1. */
#define DOUBLE_FRACTION_BITS 52u
#define DOUBLE_EXPONENT_BIAS 1023u
#define DOUBLE_SIGN ((uint64_t)1u << 63u)
/* A uint64's top bit, and the bits below a double's 53 that a magnitude
 * normalised to it has: they are rounded off. */
#define U64_TOP_BIT 63u
#define U64_TOP ((uint64_t)1u << U64_TOP_BIT)
#define ROUNDED_BITS (U64_TOP_BIT - DOUBLE_FRACTION_BITS)
#define ROUNDED_MASK (((uint64_t)1u << ROUNDED_BITS) - 1u)
#define ROUNDED_HALF ((uint64_t)1u << (ROUNDED_BITS - 1u))

/* 1 to 15 bounds, strictly ascending, from 0 up: a negative value is
 * dropped, so a bound below 0 would bound only empty buckets. Strictly
 * ascending as the doubles they are sent as too, as OTLP's explicit_bounds
 * must be: above 2^53 distinct int64s can round to one double (2^53 and
 * 2^53 + 1). The bounds are not negative, so their doubles' bit patterns
 * order as the doubles do. */
int microtel_leaf_internal_histogram_bounds_valid(const int64_t* bounds, size_t bound_count)
{
    size_t i;
    if (bounds == NULL || bound_count == 0u || bound_count > MICROTEL_LEAF_INTERNAL_MAX_BOUNDS ||
        bounds[0] < 0)
    {
        return 0;
    }
    for (i = 1u; i < bound_count; ++i)
    {
        if (bounds[i - 1u] >= bounds[i] || microtel_leaf_internal_double_bits(bounds[i - 1u]) >=
                                               microtel_leaf_internal_double_bits(bounds[i]))
        {
            return 0;
        }
    }
    return 1;
}

/* The bucket of `value`: the first i with value <= bounds[i], else the last
 * (upper-inclusive bounds, as the OTel SDK). */
static size_t bucket_of(const int64_t* bounds, size_t bound_count, int64_t value)
{
    size_t i = 0u;
    while (i < bound_count && value > bounds[i])
    {
        ++i;
    }
    return i;
}

void microtel_leaf_internal_histogram_record(uint8_t* aggregate,
                                             const int64_t* bounds,
                                             size_t bound_count,
                                             int64_t value)
{
    uint8_t* bucket =
        aggregate + BUCKETS_OFFSET + (sizeof(uint32_t) * bucket_of(bounds, bound_count, value));
    int64_t limit;
    uint32_t count;
    memcpy(&limit, aggregate + MIN_OFFSET, sizeof(limit));
    if (value < limit)
    {
        memcpy(aggregate + MIN_OFFSET, &value, sizeof(value));
    }
    memcpy(&limit, aggregate + MAX_OFFSET, sizeof(limit));
    if (value > limit)
    {
        memcpy(aggregate + MAX_OFFSET, &value, sizeof(value));
    }
    memcpy(&count, bucket, sizeof(count));
    ++count;
    memcpy(bucket, &count, sizeof(count));
}

void microtel_leaf_internal_histogram_init(uint8_t* aggregate,
                                           const int64_t* bounds,
                                           size_t bound_count,
                                           int64_t value)
{
    memcpy(aggregate + MIN_OFFSET, &value, sizeof(value));
    memcpy(aggregate + MAX_OFFSET, &value, sizeof(value));
    memset(aggregate + BUCKETS_OFFSET, 0, sizeof(uint32_t) * (bound_count + 1u));
    microtel_leaf_internal_histogram_record(aggregate, bounds, bound_count, value);
}

uint64_t microtel_leaf_internal_histogram_bucket(const microtel_leaf_internal_histogram* h,
                                                 size_t i)
{
    uint32_t count;
    memcpy(&count, h->aggregate + BUCKETS_OFFSET + (sizeof(uint32_t) * i), sizeof(count));
    return count;
}

uint64_t microtel_leaf_internal_histogram_count(const microtel_leaf_internal_histogram* h)
{
    uint64_t count = 0u;
    size_t i;
    for (i = 0u; i < h->bucket_count; ++i)
    {
        count += microtel_leaf_internal_histogram_bucket(h, i);
    }
    return count;
}

int64_t microtel_leaf_internal_histogram_min(const microtel_leaf_internal_histogram* h)
{
    int64_t v;
    memcpy(&v, h->aggregate + MIN_OFFSET, sizeof(v));
    return v;
}

int64_t microtel_leaf_internal_histogram_max(const microtel_leaf_internal_histogram* h)
{
    int64_t v;
    memcpy(&v, h->aggregate + MAX_OFFSET, sizeof(v));
    return v;
}

/* The bits of the double nearest the non-zero `m`, ties to even, as
 * `(double)m` rounds: `m` is shifted up until its top bit is set, so its
 * leading 1 is bit 63 and the 11 bits below the double's 53 are the ones
 * rounded off. One bit at a time, so ARMv6-M needs no 64-bit shift routine.
 * The 53-bit significand keeps its leading 1, which is added into the
 * exponent field one below the exponent: a significand that rounds up to
 * 2^53 then carries into the next exponent with a zero fraction, as it
 * should. */
static uint64_t magnitude_bits(uint64_t m)
{
    uint64_t exponent = U64_TOP_BIT + DOUBLE_EXPONENT_BIAS;
    uint64_t significand;
    uint64_t rest;
    while ((m & U64_TOP) == 0u)
    {
        m <<= 1u;
        --exponent;
    }
    significand = m >> ROUNDED_BITS;
    rest = m & ROUNDED_MASK;
    if (rest > ROUNDED_HALF || (rest == ROUNDED_HALF && (significand & 1u) != 0u))
    {
        ++significand;
    }
    return ((exponent - 1u) << DOUBLE_FRACTION_BITS) + significand;
}

uint64_t microtel_leaf_internal_u64_double_bits(uint64_t v)
{
    return v == 0u ? 0u : magnitude_bits(v);
}

uint64_t microtel_leaf_internal_double_bits(int64_t v)
{
    /* Negated in uint64 arithmetic: INT64_MIN's magnitude, 2^63, is a
     * uint64 and no int64 overflows. */
    const uint64_t u = (uint64_t)v;
    return v < 0 ? DOUBLE_SIGN | magnitude_bits(0u - u) : microtel_leaf_internal_u64_double_bits(u);
}

#endif /* MICROTEL_LEAF_METRIC_HISTOGRAM */
