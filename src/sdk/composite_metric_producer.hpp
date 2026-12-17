// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/metric_producer.hpp"

#include "sdk/leaf_metrics_queue.hpp"

#include <vector>

namespace microtel::sdk
{

/// @brief The SDK's metric producer and the leaf metrics queue as one
///        (`docs/leaf-metrics-logs-design.md` §4.2; ICP 0050 Decision 6): what
///        a concentrator's reader collects from, since a reader takes exactly
///        one producer.
///
/// Every collection — the periodic tick, and those `ForceFlush` and `Shutdown`
/// run — drains the whole queue. `CollectRequest::selector` and
/// `callback_deadline` are the SDK producer's alone: leaf points keep the
/// temporality they arrived with.
///
/// @threadsafety As `IMetricProducer`: one caller at a time. `Ingest` may fill
///               the queue meanwhile.
class CompositeMetricProducer final : public internal::IMetricProducer
{
public:
    /// @param sdk    borrowed; must outlive this.
    /// @param leaves borrowed; must outlive this.
    CompositeMetricProducer(internal::IMetricProducer& sdk, LeafMetricsQueue& leaves) noexcept
        : m_sdk(sdk), m_leaves(leaves)
    {
    }

    /// @brief The SDK producer's batches, then the leaf queue's.
    ///
    /// The SDK producer isolates callback exceptions before the leaf drain.
    /// If the SDK snapshot itself fails, leaf points stay queued.
    [[nodiscard]] std::vector<internal::MetricBatchHandle> Collect(
        const internal::CollectRequest& request = {}) override;

private:
    internal::IMetricProducer& m_sdk;
    LeafMetricsQueue& m_leaves;
};

}  // namespace microtel::sdk
