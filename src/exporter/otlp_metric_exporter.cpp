// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/otlp_metric_exporter.hpp"

#include "microtel/internal/metric_batch.hpp"

#include "exporter/joined_requests.hpp"
#include "wire/encoder/trace_request_concat.hpp"

#include <cstddef>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace microtel::exporter
{

namespace
{

// Named in the recorded error when a failed result carries no `Error`.
constexpr std::string_view kFailureStage = "metric export failed at wire codec";
constexpr std::string_view kNotSentStage =
    "metric export: not sent, the drain's deadline had passed or Shutdown had timed out";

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

void OtlpMetricExporter::ProcessBatches(std::vector<internal::MetricBatchHandle>& batches,
                                        std::vector<bool>& delivered)
{
    std::vector<std::size_t> points;
    points.reserve(batches.size());
    for (const auto& batch : batches)
    {
        points.push_back(PointCount(batch));
    }
    SendJoined(*m_codec,
               Retry(),
               JoinedRequestPolicy{.max_items = m_config.max_points_per_request,
                                   .max_bytes = m_config.max_request_bytes,
                                   .export_deadline = m_config.export_deadline,
                                   .concatenate = &wire::ConcatenateMetricsRequests,
                                   .failure_stage = kFailureStage,
                                   .not_sent_stage = kNotSentStage},
               JoinedDrain{.items = std::move(points),
                           .encode = [this, &batches](std::size_t i)
                           { return m_encoder->Encode(batches.at(i)); },
                           .stopped = [this] { return ShutdownTimedOut(); }},
               delivered);
}

}  // namespace microtel::exporter
