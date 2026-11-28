// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// A steady-state synchronous measurement must not allocate: `Counter::Add`,
// `Gauge::Record` and `Histogram::Record` on a series that already exists find
// it with the borrowed attribute span and a precomputed hash, and build an
// owned `AttributeSet` only when the series is new (`SeriesTable::Update`,
// docs/metrics-design.md §9).
//
// So this counts. Global operator new is replaced with a counting one and the
// count is read either side of the calls under test; anything the record path
// allocated lands between the two reads.
//
// Replacing operator new is process-wide, hence a dedicated binary, and the
// target is skipped under sanitizers: asan and tsan install their own
// global new/delete. Same arrangement as sampler_chain_alloc_test.

#include "microtel/attribute.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/meter.hpp"
#include "microtel/resource.hpp"

#include "sdk/metric_attribute_set.hpp"
#include "sdk/metric_producer.hpp"
#include "sdk/sdk_meter.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace
{

// A replaced global operator new has nowhere else to keep its counter.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> g_allocation_count{0};

std::size_t AllocationCount() noexcept
{
    return g_allocation_count.load(std::memory_order_acquire);
}

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)
void* operator new(std::size_t size)
{
    g_allocation_count.fetch_add(1, std::memory_order_acq_rel);
    // The pointee cannot be const: this is an allocator handing back
    // writable storage.
    // NOLINTNEXTLINE(misc-const-correctness)
    if (void* const allocated = std::malloc(size); allocated != nullptr)
    {
        return allocated;
    }
    throw std::bad_alloc{};
}

void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept
{
    g_allocation_count.fetch_add(1, std::memory_order_acq_rel);
    return std::malloc(size);
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, tag);
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}

void operator delete(void* p, const std::nothrow_t& /*tag*/) noexcept
{
    std::free(p);
}

void operator delete[](void* p) noexcept
{
    std::free(p);
}

void operator delete[](void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}

void operator delete[](void* p, const std::nothrow_t& /*tag*/) noexcept
{
    std::free(p);
}
// NOLINTEND(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)

namespace
{

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mts = microtel::sdk;

/// Measurements made inside each counted window.
constexpr std::size_t kCalls = 100;

/// A string long enough to defeat the small-string optimisation, so a copy of
/// it would have to allocate.
constexpr std::string_view kLongRoute = "/api/v1/orders/{order_id}/line-items/{item_id}";

std::vector<mt::KeyValue> SeveralAttributes()
{
    return {
        mt::KeyValue{.key = "http.route", .value = mt::AttributeValue{std::string{kLongRoute}}},
        mt::KeyValue{.key = "http.status_code", .value = mt::AttributeValue{std::int64_t{200}}},
        mt::KeyValue{.key = "sample.ratio", .value = mt::AttributeValue{0.25}},
        mt::KeyValue{.key = "cache.hit", .value = mt::AttributeValue{true}},
    };
}

/// The same attributes as `SeveralAttributes`, in another order.
std::vector<mt::KeyValue> SeveralAttributesShuffled()
{
    auto attrs = SeveralAttributes();
    std::swap(attrs[0], attrs[3]);
    std::swap(attrs[1], attrs[2]);
    return attrs;
}

class MetricRecordAllocation : public ::testing::Test
{
protected:
    /// The data of the only metric the producer holds.
    [[nodiscard]] mti::MetricData CollectOnly() const
    {
        const auto handles = m_producer->Collect();
        EXPECT_EQ(handles.size(), 1U);
        EXPECT_EQ(handles[0].Metrics().size(), 1U);
        return handles[0].Metrics()[0].data;
    }

    [[nodiscard]] mts::SdkMeter& TestMeter() noexcept
    {
        return *m_meter;
    }

private:
    std::shared_ptr<mts::MetricProducer> m_producer =
        std::make_shared<mts::MetricProducer>(std::make_shared<const mt::Resource>());
    std::shared_ptr<mts::SdkMeter> m_meter = std::make_shared<mts::SdkMeter>(
        mti::InstrumentationScope{.name = "alloc.test", .version = "1.0"}, m_producer);
};

/// Runs @p measure once to create the series, then @p kCalls more times
/// alternating @p attrs and @p shuffled, and returns the allocations made by
/// those @p kCalls calls.
template <typename Measure>
std::size_t SteadyStateAllocations(const std::vector<mt::KeyValue>& attrs,
                                   const std::vector<mt::KeyValue>& shuffled,
                                   const Measure& measure)
{
    measure(mt::AttributeSpan{attrs});

    const std::size_t before = AllocationCount();
    for (std::size_t i = 0; i < kCalls; ++i)
    {
        measure(mt::AttributeSpan{(i % 2 == 0) ? attrs : shuffled});
    }
    return AllocationCount() - before;
}

// The counting allocator must itself be sound before anything is concluded
// from a zero.
TEST_F(MetricRecordAllocation, CounterObservesARealAllocation)
{
    const std::size_t before = AllocationCount();
    {
        const std::string forced(512, 'x');
        EXPECT_EQ(forced.size(), 512U);
    }
    EXPECT_GT(AllocationCount(), before);
}

TEST_F(MetricRecordAllocation, CounterAddOnAnExistingSeriesDoesNotAllocate)
{
    const auto counter = TestMeter().CreateCounter<std::int64_t>("requests");
    const auto attrs = SeveralAttributes();
    const auto shuffled = SeveralAttributesShuffled();

    const std::size_t allocations = SteadyStateAllocations(
        attrs, shuffled, [&counter](mt::AttributeSpan span) { counter->Add(1, span); });

    EXPECT_EQ(allocations, 0U) << "Counter::Add made " << static_cast<double>(allocations) / kCalls
                               << " allocations per call on an existing series";
    const auto data = CollectOnly();
    const auto& sum = std::get<mti::SumData>(data);
    ASSERT_EQ(sum.points.size(), 1U) << "both attribute orders are one series";
    EXPECT_EQ(std::get<std::int64_t>(sum.points[0].value), static_cast<std::int64_t>(kCalls + 1));
}

TEST_F(MetricRecordAllocation, GaugeRecordOnAnExistingSeriesDoesNotAllocate)
{
    const auto gauge = TestMeter().CreateGauge<double>("temperature");
    const auto attrs = SeveralAttributes();
    const auto shuffled = SeveralAttributesShuffled();

    const std::size_t allocations = SteadyStateAllocations(
        attrs, shuffled, [&gauge](mt::AttributeSpan span) { gauge->Record(21.5, span); });

    EXPECT_EQ(allocations, 0U) << "Gauge::Record made " << static_cast<double>(allocations) / kCalls
                               << " allocations per call on an existing series";
    const auto data = CollectOnly();
    const auto& gauge_data = std::get<mti::GaugeData>(data);
    ASSERT_EQ(gauge_data.points.size(), 1U) << "both attribute orders are one series";
    EXPECT_DOUBLE_EQ(std::get<double>(gauge_data.points[0].value), 21.5);
}

TEST_F(MetricRecordAllocation, HistogramRecordOnAnExistingSeriesDoesNotAllocate)
{
    const auto histogram = TestMeter().CreateHistogram<double>("latency");
    const auto attrs = SeveralAttributes();
    const auto shuffled = SeveralAttributesShuffled();

    const std::size_t allocations = SteadyStateAllocations(
        attrs, shuffled, [&histogram](mt::AttributeSpan span) { histogram->Record(3.0, span); });

    EXPECT_EQ(allocations, 0U) << "Histogram::Record made "
                               << static_cast<double>(allocations) / kCalls
                               << " allocations per call on an existing series";
    const auto data = CollectOnly();
    const auto& histogram_data = std::get<mti::HistogramData>(data);
    ASSERT_EQ(histogram_data.points.size(), 1U) << "both attribute orders are one series";
    EXPECT_EQ(histogram_data.points[0].count, kCalls + 1);
}

// The fourth storage on the same `SeriesTable`; one repeated value keeps its
// bucket range fixed, so a rescale cannot allocate either.
TEST_F(MetricRecordAllocation, ExponentialHistogramRecordOnAnExistingSeriesDoesNotAllocate)
{
    const auto histogram = TestMeter().CreateExponentialHistogram<double>("size");
    const auto attrs = SeveralAttributes();
    const auto shuffled = SeveralAttributesShuffled();

    const std::size_t allocations = SteadyStateAllocations(
        attrs, shuffled, [&histogram](mt::AttributeSpan span) { histogram->Record(3.0, span); });

    EXPECT_EQ(allocations, 0U) << "ExponentialHistogram::Record made "
                               << static_cast<double>(allocations) / kCalls
                               << " allocations per call on an existing series";
    const auto data = CollectOnly();
    const auto& histogram_data = std::get<mti::ExponentialHistogramData>(data);
    ASSERT_EQ(histogram_data.points.size(), 1U) << "both attribute orders are one series";
    EXPECT_EQ(histogram_data.points[0].count, kCalls + 1);
}

// The overflow series is reached by a lookup miss, which builds no key once
// the overflow series exists.
TEST_F(MetricRecordAllocation, CounterAddFoldedIntoTheOverflowSeriesDoesNotAllocate)
{
    const auto producer =
        std::make_shared<mts::MetricProducer>(std::make_shared<const mt::Resource>());
    const auto meter = std::make_shared<mts::SdkMeter>(
        mti::InstrumentationScope{.name = "alloc.test", .version = "1.0"}, producer, 1);
    const auto counter = meter->CreateCounter<std::int64_t>("requests");
    const std::vector<mt::KeyValue> first{
        mt::KeyValue{.key = "k", .value = mt::AttributeValue{std::int64_t{1}}}};
    counter->Add(1, mt::AttributeSpan{first});  // fills the table
    const auto attrs = SeveralAttributes();
    const auto shuffled = SeveralAttributesShuffled();

    const std::size_t allocations = SteadyStateAllocations(
        attrs, shuffled, [&counter](mt::AttributeSpan span) { counter->Add(1, span); });

    EXPECT_EQ(allocations, 0U) << "an overflowing Counter::Add made "
                               << static_cast<double>(allocations) / kCalls
                               << " allocations per call";
    const auto handles = producer->Collect();
    ASSERT_EQ(handles.size(), 1U);
    const auto& sum = std::get<mti::SumData>(handles[0].Metrics()[0].data);
    EXPECT_EQ(sum.points.size(), 2U) << "the first series and the overflow series";
}

}  // namespace
