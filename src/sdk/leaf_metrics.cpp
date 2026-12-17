// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/leaf_metrics.hpp"

#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"

#include "sdk/leaf_time.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <variant>
#include <vector>

namespace microtel::sdk
{
namespace
{

[[nodiscard]] std::int64_t ToNs(std::chrono::system_clock::time_point tp) noexcept
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

[[nodiscard]] std::chrono::system_clock::time_point FromNs(std::int64_t ns) noexcept
{
    return std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds{ns})};
}

/// @p f on every metric of @p rm; false as soon as one answers false.
template <typename Rm, typename F>
bool AllMetrics(Rm& rm, F f)
{
    return std::ranges::all_of(rm.scopes,
                               [&f](auto& scope) { return std::ranges::all_of(scope.metrics, f); });
}

template <typename Point>
bool StartsInOrder(const std::vector<Point>& points) noexcept
{
    return std::ranges::all_of(points, [](const Point& p) { return p.start_time <= p.time; });
}

[[nodiscard]] bool BucketsFit(const internal::HistogramPoint& p, bool may_be_empty) noexcept
{
    return (may_be_empty && p.bucket_counts.empty()) ||
           p.bucket_counts.size() == p.explicit_bounds.size() + 1;
}

/// One metric of a leaf's payload (§4.1).
[[nodiscard]] bool LeafMetricValid(const internal::MetricRecord& m) noexcept
{
    constexpr auto kCumulative = internal::AggregationTemporality::Cumulative;
    if (const auto* const sum = std::get_if<internal::SumData>(&m.data); sum != nullptr)
    {
        return sum->temporality == kCumulative && StartsInOrder(sum->points);
    }
    if (const auto* const gauge = std::get_if<internal::GaugeData>(&m.data); gauge != nullptr)
    {
        return StartsInOrder(gauge->points);
    }
    if (const auto* const h = std::get_if<internal::HistogramData>(&m.data); h != nullptr)
    {
        return h->temporality == kCumulative && StartsInOrder(h->points) &&
               std::ranges::all_of(h->points, [](const auto& p) { return BucketsFit(p, false); });
    }
    return false;
}

[[nodiscard]] bool NodeMetricValid(const internal::MetricRecord& m) noexcept
{
    const auto* const h = std::get_if<internal::HistogramData>(&m.data);
    return h == nullptr ||
           std::ranges::all_of(h->points, [](const auto& p) { return BucketsFit(p, true); });
}

/// `time - start` of the first point of @p data, if it has one.
template <typename Data>
[[nodiscard]] std::optional<std::int64_t> FirstDelta(const Data& data) noexcept
{
    if (data.points.empty())
    {
        return std::nullopt;
    }
    const auto& p = data.points.front();
    return SaturatingSub(ToNs(p.time), ToNs(p.start_time));
}

}  // namespace

bool LeafMetricsValid(const internal::DecodedResourceMetrics& rm) noexcept
{
    return rm.summary_metrics == 0 && rm.points_without_sum == 0 && AllMetrics(rm, LeafMetricValid);
}

bool NodeMetricsValid(const internal::DecodedResourceMetrics& rm) noexcept
{
    return AllMetrics(rm, NodeMetricValid);
}

void DropEmptyMetrics(internal::DecodedResourceMetrics& rm)
{
    const auto empty = [](const internal::MetricRecord& m)
    { return std::visit([](const auto& data) { return data.points.empty(); }, m.data); };
    for (auto& scope : rm.scopes)
    {
        std::erase_if(scope.metrics, empty);
    }
    std::erase_if(rm.scopes, [](const auto& scope) { return scope.metrics.empty(); });
}

std::uint64_t DecodedPoints(const internal::DecodedResourceMetrics& rm)
{
    std::uint64_t n = 0;
    (void)AllMetrics(rm,
                     [&n](const internal::MetricRecord& m)
                     {
                         n += std::visit([](const auto& data) { return data.points.size(); },
                                         m.data);
                         return true;
                     });
    return n;
}

std::optional<std::int64_t> TimeSinceAttach(const internal::DecodedResourceMetrics& rm)
{
    std::optional<std::int64_t> delta;
    (void)AllMetrics(rm,
                     [&delta](const internal::MetricRecord& m)
                     {
                         delta =
                             std::visit([](const auto& data) { return FirstDelta(data); }, m.data);
                         return !delta.has_value();
                     });
    return delta;
}

void ApplyMetricTimes(internal::DecodedResourceMetrics& rm,
                      const TimeCorrection& correction,
                      std::optional<std::int64_t> start)
{
    const auto apply = [&correction, start](auto& p)
    {
        const std::int64_t time = CorrectedTime(ToNs(p.time), correction);
        const std::int64_t first =
            start.has_value() ? *start : CorrectedTime(ToNs(p.start_time), correction);
        p.time = FromNs(time);
        p.start_time = FromNs(std::min(first, time));
    };
    (void)AllMetrics(
        rm,
        [&apply](internal::MetricRecord& m)
        {
            std::visit([&apply](auto& data) { std::ranges::for_each(data.points, apply); }, m.data);
            return true;
        });
}

}  // namespace microtel::sdk
