// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/attribute.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"  // DecodeFailure (reused)

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace microtel::internal
{

/// @brief Bounds one `IOtlpMetricsDecoder::Decode` call enforces
///        (`docs/leaf-metrics-logs-design.md` §4.1; the trace decoder's
///        `DecodeLimits`, with points in place of spans).
struct MetricsDecodeLimits
{
    /// Most data points the whole request may carry, across every metric of
    /// every ResourceMetrics, `Summary` points included. Also the most
    /// ResourceMetrics it may hold, with points or without.
    std::uint32_t max_points = 0;
    /// Most nested submessages the wire decoder follows. 0 means the wire
    /// decoder's own default, which is far deeper than any legal OTLP path.
    std::uint16_t max_depth = 0;
    /// Most bytes the per-call decode arena may request from the allocator.
    std::size_t max_arena_bytes = 0;
};

/// @brief One decoded ScopeMetrics. Plain C++ values; nothing upb-derived
///        survives the call.
struct DecodedScopeMetrics
{
    InstrumentationScope scope;
    /// Every metric but the `Summary` ones and those with no point, in payload
    /// order.
    std::vector<MetricRecord> metrics;
};

/// @brief One decoded ResourceMetrics.
struct DecodedResourceMetrics
{
    /// The Resource attributes exactly as the payload carried them, reserved
    /// `microtel.leaf.*` keys included.
    std::vector<KeyValue> resource;
    /// The scopes with at least one metric to hold.
    std::vector<DecodedScopeMetrics> scopes;
    /// `Summary` metrics, which `MetricData` has no alternative for: they are
    /// not decoded, only counted, so the caller can refuse them from a leaf
    /// and count their points as dropped from a full node (design §4.1).
    std::uint64_t summary_metrics = 0;
    /// The data points of those `Summary` metrics.
    std::uint64_t summary_points = 0;
    /// `Histogram` and `ExponentialHistogram` points with no `sum`, which
    /// `HistogramPoint` cannot hold: skipped and counted, so the caller can
    /// refuse them from a leaf and count them as dropped from a full node
    /// (design §4.1). Their metrics keep the points that have one.
    std::uint64_t points_without_sum = 0;
    /// Resource attributes lost because `AttributeValue` cannot hold them
    /// (`kvlist_value`, nested or mixed-type arrays), as for traces.
    std::uint64_t dropped_resource_attributes = 0;
};

/// @brief Decodes an OTLP `ExportMetricsServiceRequest` into plain C++
///        values: `MetricRecord`s, the same values the SDK's own metric
///        producer hands its exporter.
///
/// The one production implementation, `wire::OtlpMetricsDecoder`, uses upb
/// and lives in `src/wire/encoder/` with the encoder and the trace decoder
/// (ICP 0031 Decision 5, ICP 0050). It follows the encoder's arena rule
/// (`docs/memory-model.md` §3.1): one arena per `Decode` call, destroyed
/// before the call returns.
///
/// Beyond parsing, the decoder rejects as `Malformed` anything a
/// `MetricRecord` cannot represent:
/// - a metric with no data, so not a valid metric of any type;
/// - a `Sum`, `Histogram` or `ExponentialHistogram` whose temporality is
///   neither delta nor cumulative;
/// - a number point with no value;
/// - a timestamp past the range of `system_clock`;
/// - a point attribute `AttributeValue` cannot hold: dropping it would merge
///   two series into one, so the payload is refused instead.
///
/// `Summary` metrics and histogram points with no `sum` are counted and
/// skipped, exemplars are not decoded, and
/// Resource attributes `AttributeValue` cannot hold are dropped and counted.
/// Semantic checks (temporality, `start <= time`, histogram bucket counts, the
/// reserved leaf attributes) belong to the caller.
///
/// Stateless across calls.
///
/// @threadsafety Thread-safe: `Decode` is `const` and keeps all state local.
/// @see docs/interfaces.md §4.15
class IOtlpMetricsDecoder
{
public:
    IOtlpMetricsDecoder() noexcept = default;
    virtual ~IOtlpMetricsDecoder() noexcept = default;

    IOtlpMetricsDecoder(const IOtlpMetricsDecoder&) = delete;
    IOtlpMetricsDecoder& operator=(const IOtlpMetricsDecoder&) = delete;
    IOtlpMetricsDecoder(IOtlpMetricsDecoder&&) = delete;
    IOtlpMetricsDecoder& operator=(IOtlpMetricsDecoder&&) = delete;

    /// @brief Decode @p payload, enforcing @p limits.
    ///
    /// @param payload the request bytes. Borrowed for the call only.
    /// @param limits  the bounds that turn a hostile payload into `TooLarge`.
    /// @return the decoded ResourceMetrics in payload order, or why there are
    ///         none.
    /// @throws std::bad_alloc if building the C++ values fails. The arena's
    ///         own exhaustion is `TooLarge`, not an exception.
    [[nodiscard]] virtual Expected<std::vector<DecodedResourceMetrics>, DecodeFailure> Decode(
        std::span<const std::byte> payload, const MetricsDecodeLimits& limits) const = 0;
};

}  // namespace microtel::internal
