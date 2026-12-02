// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// CompositeMetricProducer (docs/leaf-metrics-logs-design.md §4.2): the SDK
// producer's batches, then the leaf metrics queue's, on every collection, with
// the selector the SDK producer's alone.

#include "sdk/composite_metric_producer.hpp"

#include "microtel/internal/batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/metric_producer.hpp"
#include "microtel/internal/otlp_metrics_decoder.hpp"
#include "microtel/resource.hpp"

#include "sdk/leaf_metrics_queue.hpp"
#include "sdk/leaf_metrics_sink.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mti = microtel::internal;
namespace mts = microtel::sdk;

namespace
{

mti::MetricRecord CumulativeSum(std::string name)
{
    return mti::MetricRecord{.name = std::move(name),
                             .description = "",
                             .unit = "",
                             .data = mti::SumData{
                                 .temporality = mti::AggregationTemporality::Cumulative,
                                 .is_monotonic = true,
                                 .points = {mti::NumberPoint{}},
                             }};
}

/// Dumb: one batch named "sdk" per collection, or a throw; records the request.
class MockProducer final : public mti::IMetricProducer
{
public:
    bool throws = false;
    std::optional<mti::CollectRequest> last_request;

    [[nodiscard]] std::vector<mti::MetricBatchHandle> Collect(
        const mti::CollectRequest& request = {}) override
    {
        last_request = request;
        if (throws)
        {
            throw std::runtime_error("callback");
        }
        std::vector<mti::MetricBatchHandle> out;
        out.emplace_back(std::vector<mti::MetricRecord>{CumulativeSum("sdk")},
                         std::make_shared<const microtel::Resource>(),
                         mti::InstrumentationScope{.name = "sdk"});
        return out;
    }
};

class CompositeMetricProducerTest : public ::testing::Test
{
public:
    MockProducer sdk;
    mts::LeafMetricsQueue queue{mts::LeafMetricsQueueLimits{.max_points = 16, .max_leaves = 4},
                                nullptr};
    mts::CompositeMetricProducer composite{sdk, queue};

    void OfferLeaf()
    {
        mts::LeafMetricsBatch batch;
        batch.leaf_id = "a";
        batch.seq = ++m_seq;
        batch.resource = std::make_shared<const microtel::Resource>();
        batch.scopes.push_back(
            mti::DecodedScopeMetrics{.scope = mti::InstrumentationScope{.name = "leaf"},
                                     .metrics = {CumulativeSum("leaf")}});
        batch.points = 1;
        ASSERT_TRUE(queue.Offer(std::move(batch)));
    }

private:
    std::uint64_t m_seq = 0;
};

TEST_F(CompositeMetricProducerTest, EachCollectionIsTheSdksBatchesThenTheLeafs)
{
    OfferLeaf();
    const auto first = composite.Collect();
    ASSERT_EQ(first.size(), 2U);
    EXPECT_EQ(first[0].Scope().name, "sdk");
    EXPECT_EQ(first[1].Scope().name, "leaf");

    const auto second = composite.Collect();
    ASSERT_EQ(second.size(), 1U) << "the queue was drained";
    EXPECT_EQ(second[0].Scope().name, "sdk");
}

TEST_F(CompositeMetricProducerTest, TheRequestIsTheSdkProducersAndLeafPointsKeepTheirTemporality)
{
    OfferLeaf();
    const mti::CollectRequest request{
        .selector = mti::TemporalitySelector{mti::AggregationTemporality::Delta},
        .callback_deadline = std::chrono::steady_clock::time_point{std::chrono::seconds{5}}};
    const auto handles = composite.Collect(request);
    ASSERT_TRUE(sdk.last_request.has_value());
    EXPECT_EQ(sdk.last_request->selector, request.selector);
    EXPECT_EQ(sdk.last_request->callback_deadline, request.callback_deadline);
    ASSERT_EQ(handles.size(), 2U);
    const std::span<const mti::MetricRecord> metrics = handles[1].Metrics();
    EXPECT_EQ(std::get<mti::SumData>(metrics.front().data).temporality,
              mti::AggregationTemporality::Cumulative);
}

TEST_F(CompositeMetricProducerTest, AThrowingSdkCollectionLeavesTheLeafPointsQueued)
{
    OfferLeaf();
    sdk.throws = true;
    EXPECT_THROW((void)composite.Collect(), std::runtime_error);
    EXPECT_EQ(queue.Points(), 1U);
    sdk.throws = false;
    EXPECT_EQ(composite.Collect().size(), 2U);
}

}  // namespace
