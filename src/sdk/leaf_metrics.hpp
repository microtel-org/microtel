// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/otlp_metrics_decoder.hpp"

#include "sdk/leaf_time.hpp"

#include <cstdint>
#include <optional>

/// @file
/// The pure parts of the leaf receiver's metrics ingest
/// (`docs/leaf-metrics-logs-design.md` §4.1, §4.3): validating a decoded
/// payload, counting its points, dropping the metrics left with none, the
/// leaf's time since attach, and its timestamps rewritten to Unix time with
/// the per-boot start.

namespace microtel::sdk
{

/// @brief Whether a leaf's payload passes §4.1: `Sum`, `Gauge` and
///        `Histogram` only (no `Summary`, no exponential histogram, every
///        histogram point with its `sum`),
///        cumulative, `start <= time` on every point, and every histogram
///        point with one bucket more than its bounds.
[[nodiscard]] bool LeafMetricsValid(const internal::DecodedResourceMetrics& rm) noexcept;

/// @brief Whether a full node's payload (ICP 0036) is one the metrics
///        pipeline can carry: any type the decoder produced, with every
///        histogram point's buckets either absent or one more than its bounds,
///        as OTLP requires.
[[nodiscard]] bool NodeMetricsValid(const internal::DecodedResourceMetrics& rm) noexcept;

/// @brief The data points the payload decoded to, `Summary` ones excluded.
[[nodiscard]] std::uint64_t DecodedPoints(const internal::DecodedResourceMetrics& rm);

/// @brief Remove every metric with no point, and every scope left with no
///        metric: a full node's histogram whose points all lacked a `sum` is
///        not forwarded as a metric that carries nothing (§4.1).
void DropEmptyMetrics(internal::DecodedResourceMetrics& rm);

/// @brief `Δ = E − A`, the leaf's time since its metrics attach: the first
///        point's `time` minus its `start`, which every point of a leaf
///        payload shares (design §2.3). nullopt for a payload with no point.
[[nodiscard]] std::optional<std::int64_t> TimeSinceAttach(
    const internal::DecodedResourceMetrics& rm);

/// @brief Rewrite every point's timestamps (§4.1 "time"): `time` by
///        @p correction, and `start` to @p start, the per-boot cached start,
///        or by @p correction too when there is none (a full node's). A start
///        that would fall after its point's time is pulled back to it, so a
///        payload that arrived faster than the one the start was taken from
///        still has `start <= time`.
void ApplyMetricTimes(internal::DecodedResourceMetrics& rm,
                      const TimeCorrection& correction,
                      std::optional<std::int64_t> start);

}  // namespace microtel::sdk
