// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/otlp_metric_exporter.hpp"

#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/wire_result.hpp"

#include "common/deadline.hpp"
#include "exporter/retry_engine.hpp"
#include "wire/encoder/trace_request_concat.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace microtel::exporter
{

namespace
{

using SteadyClock = std::chrono::steady_clock;

// Named in the recorded error when a failed result carries no `Error`.
constexpr std::string_view kFailureStage = "metric export failed at wire codec";
constexpr std::string_view kNotSentStage =
    "metric export: not sent, the drain's deadline had passed or Shutdown had timed out";
// A request not sent: lost as one whose retries ran out is.
[[nodiscard]] internal::WireResult NotSent() noexcept
{
    internal::WireResult result;
    result.retryable = true;
    return result;
}

/// @brief The time left until @p deadline, never negative.
[[nodiscard]] std::chrono::milliseconds Remaining(SteadyClock::time_point deadline) noexcept
{
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now());
    return std::max(left, std::chrono::milliseconds{0});
}

/// @brief The points of @p data when it holds a @p Data; else 0. Unlike
///        `std::visit`, cannot throw.
template <typename Data>
[[nodiscard]] std::size_t PointsOf(const internal::MetricData& data) noexcept
{
    const auto* const held = std::get_if<Data>(&data);
    return held == nullptr ? 0 : held->points.size();
}

}  // namespace

OtlpMetricExporter::OtlpMetricExporter(internal::IMetricEncoder* encoder,
                                       internal::IWireCodec* codec,
                                       OtlpMetricExporterConfig config,
                                       internal::IDiagnosticsSink* diag,
                                       internal::ISteadyClock* clock) noexcept
    : Base(config.retry_policy, diag, clock),
      m_encoder(encoder),
      m_codec(codec),
      m_config(std::move(config))
{
    StartWorker();
}

OtlpMetricExporter::~OtlpMetricExporter() noexcept
{
    ShutdownAndJoinWorker();
}

std::size_t OtlpMetricExporter::PointCount(const internal::MetricBatchHandle& batch) noexcept
{
    std::size_t points = 0;
    for (const auto& metric : batch.Metrics())
    {
        points += PointsOf<internal::SumData>(metric.data) +
                  PointsOf<internal::GaugeData>(metric.data) +
                  PointsOf<internal::HistogramData>(metric.data) +
                  PointsOf<internal::ExponentialHistogramData>(metric.data);
    }
    return points;
}

std::vector<OtlpMetricExporter::RequestRange> OtlpMetricExporter::GroupIntoRequests(
    const std::vector<internal::MetricBatchHandle>& batches,
    const std::vector<internal::EncodedPayload>& parts) const
{
    std::vector<RequestRange> requests;
    std::size_t points_in_request = 0;
    std::size_t bytes_in_request = 0;
    for (std::size_t i = 0; i < batches.size(); ++i)
    {
        const std::size_t points = PointCount(batches[i]);
        const std::size_t bytes = parts.at(i).Size();
        const bool over_points = points_in_request + points > m_config.max_points_per_request;
        const bool over_bytes = m_config.max_request_bytes != 0 &&
                                bytes_in_request + bytes > m_config.max_request_bytes;
        if (requests.empty() || over_points || over_bytes)
        {
            requests.push_back(RequestRange{.first = i, .count = 0});
            points_in_request = 0;
            bytes_in_request = 0;
        }
        ++requests.back().count;
        points_in_request += points;
        bytes_in_request += bytes;
    }
    return requests;
}

internal::EncodedPayload OtlpMetricExporter::EncodeRequest(
    const std::vector<internal::MetricBatchHandle>& batches, const RequestRange& request)
{
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(request.count);
    for (std::size_t i = request.first; i < request.first + request.count; ++i)
    {
        parts.push_back(m_encoder->Encode(batches.at(i)));
    }
    return wire::ConcatenateMetricsRequests(parts);
}

void OtlpMetricExporter::ProcessBatches(std::vector<internal::MetricBatchHandle>& batches,
                                        std::vector<bool>& delivered)
{
    if (batches.empty())
    {
        return;
    }
    // Encode each batch once and split the drain into requests on those
    // encodings; a retry re-encodes its request (memory-model.md §3.1).
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(batches.size());
    for (const auto& batch : batches)
    {
        parts.push_back(m_encoder->Encode(batch));
    }
    const std::vector<RequestRange> requests = GroupIntoRequests(batches, parts);
    // One deadline for the drain: a collector that does not answer costs it
    // one export_deadline, not one per request.
    //
    // A delivered request restarts it: a collector that answers, if late (a
    // retry after a restart), gets the rest of the drain, and only one that
    // has gone quiet for a whole export_deadline costs it.
    auto deadline = common::DeadlineAfter<SteadyClock>(m_config.export_deadline);
    for (const RequestRange& request : requests)
    {
        const auto left = Remaining(deadline);
        if (ShutdownTimedOut() || left <= std::chrono::milliseconds::zero())
        {
            Retry().Abandon(NotSent(), kNotSentStage, request.count);
            delivered.insert(delivered.end(), request.count, false);
            continue;
        }
        const internal::WireResult first =
            m_codec->Send(wire::ConcatenateMetricsRequests(
                              std::span{parts}.subspan(request.first, request.count)),
                          left);
        // Resolved, retries included, before the next request is sent, so a
        // stream's points reach the collector in queue order.
        const bool sent = Retry().Settle(
            first,
            [this, &batches, &request]
            { return m_codec->Send(EncodeRequest(batches, request), m_config.export_deadline); },
            kFailureStage,
            request.count);
        delivered.insert(delivered.end(), request.count, sent);
        if (sent)
        {
            deadline = common::DeadlineAfter<SteadyClock>(m_config.export_deadline);
        }
    }
}

}  // namespace microtel::exporter
