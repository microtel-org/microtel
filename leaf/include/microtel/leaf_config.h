/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf_config.h
 * @brief Which signals, and which metric instrument kinds, the leaf is built
 *        with (docs/leaf-metrics-logs-design.md §1.3, ICP 0049 Decision 3).
 *
 * `leaf.h` includes this header first. Every switch is a plain C define, `0`
 * or `1`, set with `-D` or in a header of your own named by
 * `MICROTEL_LEAF_CONFIG_FILE` (`-DMICROTEL_LEAF_CONFIG_FILE='"my_leaf_config.h"'`).
 * The library and every file that includes `leaf.h` must see the same values;
 * `microtel_leaf_features()` returns the library's, to compare with
 * `MICROTEL_LEAF_FEATURES` at boot.
 *
 * | Switch                               | Default                  |
 * |--------------------------------------|--------------------------|
 * | `MICROTEL_LEAF_TRACES`               | `1`                      |
 * | `MICROTEL_LEAF_METRICS`              | `0` (experimental)       |
 * | `MICROTEL_LEAF_LOGS`                 | `0` (experimental)       |
 * | `MICROTEL_LEAF_METRIC_COUNTER`       | `1` when metrics are on  |
 * | `MICROTEL_LEAF_METRIC_UPDOWN_COUNTER`| `1` when metrics are on  |
 * | `MICROTEL_LEAF_METRIC_GAUGE`         | `1` when metrics are on  |
 * | `MICROTEL_LEAF_METRIC_HISTOGRAM`     | `0`                      |
 *
 * A disabled signal or kind has no API: its functions are not declared, and a
 * call to one fails to compile with an error naming the switch to set.
 */

#ifndef MICROTEL_LEAF_CONFIG_H
#define MICROTEL_LEAF_CONFIG_H

#ifdef MICROTEL_LEAF_CONFIG_FILE
#include MICROTEL_LEAF_CONFIG_FILE
#endif

/* A switch is valid only as the single token 0 or 1. The value is pasted on
 * both sides, so one other token (2, ON) or none gives an undefined
 * MICROTEL_LEAF_IS_BIT_x_END, which #if reads as 0, and more than one (1+0)
 * leaves a malformed #if expression, which is a hard error too. */
#define MICROTEL_LEAF_IS_BIT_0_END 1
#define MICROTEL_LEAF_IS_BIT_1_END 1
#define MICROTEL_LEAF_IS_BIT_(value) MICROTEL_LEAF_IS_BIT_##value##_END
#define MICROTEL_LEAF_IS_BIT(value) MICROTEL_LEAF_IS_BIT_(value)

/* Signals. */
#ifndef MICROTEL_LEAF_TRACES
#define MICROTEL_LEAF_TRACES 1
#endif
#ifndef MICROTEL_LEAF_METRICS
#define MICROTEL_LEAF_METRICS 0
#endif
#ifndef MICROTEL_LEAF_LOGS
#define MICROTEL_LEAF_LOGS 0
#endif

#if !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_TRACES)
#error "microtel-leaf: MICROTEL_LEAF_TRACES must be 0 or 1"
#endif
#if !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_METRICS)
#error "microtel-leaf: MICROTEL_LEAF_METRICS must be 0 or 1"
#endif
#if !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_LOGS)
#error "microtel-leaf: MICROTEL_LEAF_LOGS must be 0 or 1"
#endif

/* Kind switches the user set, validated before the checks below read them;
 * the defaults that follow are 0 or 1 already. */
#if defined(MICROTEL_LEAF_METRIC_COUNTER) && !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_METRIC_COUNTER)
#error "microtel-leaf: MICROTEL_LEAF_METRIC_COUNTER must be 0 or 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_UPDOWN_COUNTER) &&                                                \
    !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_METRIC_UPDOWN_COUNTER)
#error "microtel-leaf: MICROTEL_LEAF_METRIC_UPDOWN_COUNTER must be 0 or 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_GAUGE) && !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_METRIC_GAUGE)
#error "microtel-leaf: MICROTEL_LEAF_METRIC_GAUGE must be 0 or 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_HISTOGRAM) && !MICROTEL_LEAF_IS_BIT(MICROTEL_LEAF_METRIC_HISTOGRAM)
#error "microtel-leaf: MICROTEL_LEAF_METRIC_HISTOGRAM must be 0 or 1"
#endif

/* A kind switched on while metrics are off, checked before the defaults. */
#if !MICROTEL_LEAF_METRICS
#if defined(MICROTEL_LEAF_METRIC_COUNTER) && MICROTEL_LEAF_METRIC_COUNTER == 1
#error                                                                                             \
    "microtel-leaf: MICROTEL_LEAF_METRIC_COUNTER is 1 but MICROTEL_LEAF_METRICS is 0: set MICROTEL_LEAF_METRICS to 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_UPDOWN_COUNTER) && MICROTEL_LEAF_METRIC_UPDOWN_COUNTER == 1
#error                                                                                             \
    "microtel-leaf: MICROTEL_LEAF_METRIC_UPDOWN_COUNTER is 1 but MICROTEL_LEAF_METRICS is 0: set MICROTEL_LEAF_METRICS to 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_GAUGE) && MICROTEL_LEAF_METRIC_GAUGE == 1
#error                                                                                             \
    "microtel-leaf: MICROTEL_LEAF_METRIC_GAUGE is 1 but MICROTEL_LEAF_METRICS is 0: set MICROTEL_LEAF_METRICS to 1"
#endif
#if defined(MICROTEL_LEAF_METRIC_HISTOGRAM) && MICROTEL_LEAF_METRIC_HISTOGRAM == 1
#error                                                                                             \
    "microtel-leaf: MICROTEL_LEAF_METRIC_HISTOGRAM is 1 but MICROTEL_LEAF_METRICS is 0: set MICROTEL_LEAF_METRICS to 1"
#endif
#endif

/* Metric instrument kinds: counter, up-down counter and gauge on with metrics,
 * histogram (the costliest) off. With metrics off every kind is off. */
#ifndef MICROTEL_LEAF_METRIC_COUNTER
#define MICROTEL_LEAF_METRIC_COUNTER MICROTEL_LEAF_METRICS
#endif
#ifndef MICROTEL_LEAF_METRIC_UPDOWN_COUNTER
#define MICROTEL_LEAF_METRIC_UPDOWN_COUNTER MICROTEL_LEAF_METRICS
#endif
#ifndef MICROTEL_LEAF_METRIC_GAUGE
#define MICROTEL_LEAF_METRIC_GAUGE MICROTEL_LEAF_METRICS
#endif
#ifndef MICROTEL_LEAF_METRIC_HISTOGRAM
#define MICROTEL_LEAF_METRIC_HISTOGRAM 0
#endif

#if !MICROTEL_LEAF_TRACES && !MICROTEL_LEAF_METRICS && !MICROTEL_LEAF_LOGS
#error                                                                                             \
    "microtel-leaf: no signal selected: set MICROTEL_LEAF_TRACES, MICROTEL_LEAF_METRICS or MICROTEL_LEAF_LOGS to 1"
#endif

#if MICROTEL_LEAF_METRICS && !MICROTEL_LEAF_METRIC_COUNTER &&                                      \
    !MICROTEL_LEAF_METRIC_UPDOWN_COUNTER && !MICROTEL_LEAF_METRIC_GAUGE &&                         \
    !MICROTEL_LEAF_METRIC_HISTOGRAM
#error                                                                                             \
    "microtel-leaf: MICROTEL_LEAF_METRICS is 1 but every metric kind is 0: set MICROTEL_LEAF_METRIC_COUNTER, MICROTEL_LEAF_METRIC_UPDOWN_COUNTER, MICROTEL_LEAF_METRIC_GAUGE or MICROTEL_LEAF_METRIC_HISTOGRAM to 1"
#endif

/** @name Feature bits
 *  `MICROTEL_LEAF_FEATURES` is the bit mask of what this header selected;
 *  `microtel_leaf_features()` returns the mask the library was built with.
 *  @{ */
#define MICROTEL_LEAF_FEATURE_TRACES 0x1u
#define MICROTEL_LEAF_FEATURE_METRICS 0x2u
#define MICROTEL_LEAF_FEATURE_LOGS 0x4u
#define MICROTEL_LEAF_FEATURE_METRIC_COUNTER 0x100u
#define MICROTEL_LEAF_FEATURE_METRIC_UPDOWN_COUNTER 0x200u
#define MICROTEL_LEAF_FEATURE_METRIC_GAUGE 0x400u
#define MICROTEL_LEAF_FEATURE_METRIC_HISTOGRAM 0x800u

#define MICROTEL_LEAF_FEATURES                                                                     \
    (((MICROTEL_LEAF_TRACES) * MICROTEL_LEAF_FEATURE_TRACES) |                                     \
     ((MICROTEL_LEAF_METRICS) * MICROTEL_LEAF_FEATURE_METRICS) |                                   \
     ((MICROTEL_LEAF_LOGS) * MICROTEL_LEAF_FEATURE_LOGS) |                                         \
     ((MICROTEL_LEAF_METRIC_COUNTER) * MICROTEL_LEAF_FEATURE_METRIC_COUNTER) |                     \
     ((MICROTEL_LEAF_METRIC_UPDOWN_COUNTER) * MICROTEL_LEAF_FEATURE_METRIC_UPDOWN_COUNTER) |       \
     ((MICROTEL_LEAF_METRIC_GAUGE) * MICROTEL_LEAF_FEATURE_METRIC_GAUGE) |                         \
     ((MICROTEL_LEAF_METRIC_HISTOGRAM) * MICROTEL_LEAF_FEATURE_METRIC_HISTOGRAM))
/** @} */

#endif /* MICROTEL_LEAF_CONFIG_H */
