// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Covers MeterShim / MeterProviderShim (otel-cpp ABI v1): every sync
// instrument's forwarding (all Add/Record overloads, the uint64 → int64
// omit-above-INT64_MAX rule), the observable
// callback-registry bridging, provider pass-through (schema_url included),
// and global registration via metrics::Provider.

#include "adapters/otelcpp/meter_shim.hpp"
#include "adapters/otelcpp/shim_diagnostics.hpp"
#include "adapters/otelcpp/shim_options.hpp"
#include "fakes/fake_provider.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>

#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/nostd/variant.h>

namespace
{

using microtel::adapters::otelcpp::MeterProviderShim;
using microtel::adapters::otelcpp::MeterShim;
using microtel::adapters::otelcpp::ShimOptions;
namespace otel_metrics = opentelemetry::metrics;

struct MeterFixture
{
    std::shared_ptr<microtel::testing::FakeMeter> fake =
        std::make_shared<microtel::testing::FakeMeter>();
    MeterShim shim{fake};
};

// ── Counters ──────────────────────────────────────────────────────────────────

TEST(OtelCppMeterShim, Uint64CounterForwardsAllAddOverloads)
{
    MeterFixture f;
    auto counter = f.shim.CreateUInt64Counter("requests", "desc", "1");

    ASSERT_EQ(f.fake->created.size(), 1U);
    EXPECT_EQ(f.fake->created[0].kind, "counter_i64");
    EXPECT_EQ(f.fake->created[0].name, "requests");
    EXPECT_EQ(f.fake->created[0].unit, "1");

    counter->Add(1U);
    counter->Add(2U, opentelemetry::context::Context{});
    counter->Add(3U, {{"route", "/api"}});
    counter->Add(4U, {{"route", "/api"}}, opentelemetry::context::Context{});

    ASSERT_EQ(f.fake->counters_i64.size(), 1U);
    const auto& calls = f.fake->counters_i64[0]->calls;
    ASSERT_EQ(calls.size(), 4U);
    EXPECT_EQ(calls[0].value, 1);
    EXPECT_TRUE(calls[0].attributes.empty());
    EXPECT_EQ(calls[2].value, 3);
    ASSERT_EQ(calls[2].attributes.size(), 1U);
    EXPECT_EQ(calls[2].attributes[0].key, "route");
    EXPECT_EQ(std::get<std::string>(calls[2].attributes[0].value), "/api");
    EXPECT_EQ(calls[3].value, 4);
}

TEST(OtelCppMeterShim, Uint64AboveInt64MaxIsOmittedNotWrapped)
{
    MeterFixture f;
    auto counter = f.shim.CreateUInt64Counter("c");
    const auto baseline =
        microtel::adapters::otelcpp::GetShimDiagnostics().unrepresentable_measurements_omitted;

    counter->Add(std::numeric_limits<std::uint64_t>::max());
    counter->Add(static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()));

    // The unrepresentable increment is omitted (never a wrapped negative);
    // the boundary value converts exactly.
    const auto& calls = f.fake->counters_i64[0]->calls;
    ASSERT_EQ(calls.size(), 1U);
    EXPECT_EQ(calls[0].value, std::numeric_limits<std::int64_t>::max());

    // The omission is counted (ICP 0016); the boundary value is not.
    EXPECT_EQ(
        microtel::adapters::otelcpp::GetShimDiagnostics().unrepresentable_measurements_omitted,
        baseline + 1U);
}

TEST(OtelCppMeterShim, DoubleCounterForwardsExactly)
{
    MeterFixture f;
    auto counter = f.shim.CreateDoubleCounter("c");
    counter->Add(2.5);

    ASSERT_EQ(f.fake->counters_double.size(), 1U);
    ASSERT_EQ(f.fake->counters_double[0]->calls.size(), 1U);
    EXPECT_DOUBLE_EQ(f.fake->counters_double[0]->calls[0].value, 2.5);
}


// ── UpDownCounter ─────────────────────────────────────────────────────────────

TEST(OtelCppMeterShim, Int64UpDownCounterAcceptsNegative)
{
    MeterFixture f;
    auto counter = f.shim.CreateInt64UpDownCounter("inflight");
    counter->Add(std::int64_t{3});
    counter->Add(std::int64_t{-2}, {{"pool", "db"}});

    EXPECT_EQ(f.fake->created[0].kind, "updown_i64");
    const auto& calls = f.fake->updowns_i64[0]->calls;
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls[1].value, -2);
    ASSERT_EQ(calls[1].attributes.size(), 1U);
    EXPECT_EQ(calls[1].attributes[0].key, "pool");
}

// ── Histograms ────────────────────────────────────────────────────────────────

TEST(OtelCppMeterShim, Uint64HistogramRecordsWithDefaultBoundaries)
{
    MeterFixture f;
    auto histogram = f.shim.CreateUInt64Histogram("latency", "d", "ms");

    histogram->Record(12U, opentelemetry::context::Context{});
    histogram->Record(34U, {{"phase", "tls"}}, opentelemetry::context::Context{});

    EXPECT_EQ(f.fake->created[0].kind, "histogram_i64");
    // MeterShim uses microtel's default-boundary CreateHistogram overload.
    EXPECT_EQ(f.fake->created[0].boundaries.size(), microtel::kDefaultHistogramBoundaries.size());
    const auto& calls = f.fake->histograms_i64[0]->calls;
    ASSERT_EQ(calls.size(), 2U);
    EXPECT_EQ(calls[0].value, 12);
    EXPECT_EQ(calls[1].value, 34);
    ASSERT_EQ(calls[1].attributes.size(), 1U);
    EXPECT_EQ(calls[1].attributes[0].key, "phase");
}


// ── Observables ───────────────────────────────────────────────────────────────

void RecordSeven(otel_metrics::ObserverResult result, void* /*state*/)
{
    if (auto* typed = opentelemetry::nostd::get_if<
            opentelemetry::nostd::shared_ptr<otel_metrics::ObserverResultT<std::int64_t>>>(&result))
    {
        (*typed)->Observe(std::int64_t{7}, {{"cpu", "0"}});
    }
}

TEST(OtelCppMeterShim, ObservableCounterBridgesCollectionCycle)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("cpu.time", "d", "s");

    ASSERT_EQ(f.fake->created.size(), 1U);
    EXPECT_EQ(f.fake->created[0].kind, "observable_counter_i64");
    ASSERT_EQ(f.fake->observable_callbacks_i64.size(), 1U);

    observable->AddCallback(&RecordSeven, nullptr);

    // Drive one microtel collection cycle.
    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);

    ASSERT_EQ(result.observations.size(), 1U);
    EXPECT_EQ(result.observations[0].value, 7);
    ASSERT_EQ(result.observations[0].attributes.size(), 1U);
    EXPECT_EQ(result.observations[0].attributes[0].key, "cpu");

    // After removal the same cycle observes nothing.
    observable->RemoveCallback(&RecordSeven, nullptr);
    microtel::testing::FakeObservableResult<std::int64_t> after;
    f.fake->observable_callbacks_i64[0](after);
    EXPECT_TRUE(after.observations.empty());
}

void ObserveState(otel_metrics::ObserverResult result, void* state)
{
    if (auto* typed = opentelemetry::nostd::get_if<
            opentelemetry::nostd::shared_ptr<otel_metrics::ObserverResultT<std::int64_t>>>(&result))
    {
        (*typed)->Observe(*static_cast<const std::int64_t*>(state));
    }
}

TEST(OtelCppMeterShim, RemoveCallbackMatchesTheCallbackStatePairNotTheFunction)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");

    // The same free function registered twice with different state pointers
    // is how one callback serves several objects; removal must take out only
    // the matching (callback, state) pair.
    std::int64_t first = 1;
    std::int64_t second = 2;
    observable->AddCallback(&ObserveState, &first);
    observable->AddCallback(&ObserveState, &second);

    observable->RemoveCallback(&ObserveState, &first);

    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);

    ASSERT_EQ(result.observations.size(), 1U);
    EXPECT_EQ(result.observations[0].value, 2);
}

struct SelfRemovingState
{
    otel_metrics::ObservableInstrument* instrument = nullptr;
    std::int64_t value = 0;
};

void ObserveOnceThenRemove(otel_metrics::ObserverResult result, void* state)
{
    auto* self = static_cast<SelfRemovingState*>(state);
    if (auto* typed = opentelemetry::nostd::get_if<
            opentelemetry::nostd::shared_ptr<otel_metrics::ObserverResultT<std::int64_t>>>(&result))
    {
        (*typed)->Observe(self->value);
    }
    // Removing yourself after a terminal observation is a normal pattern; it
    // must not self-deadlock on the registry lock.
    self->instrument->RemoveCallback(&ObserveOnceThenRemove, state);
}

TEST(OtelCppMeterShim, CallbackMayRemoveItselfDuringCollectionWithoutDeadlock)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");

    SelfRemovingState state{.instrument = observable.get(), .value = 42};
    observable->AddCallback(&ObserveOnceThenRemove, &state);

    microtel::testing::FakeObservableResult<std::int64_t> first_cycle;
    f.fake->observable_callbacks_i64[0](first_cycle);
    ASSERT_EQ(first_cycle.observations.size(), 1U);
    EXPECT_EQ(first_cycle.observations[0].value, 42);

    // Removal took effect for subsequent cycles.
    microtel::testing::FakeObservableResult<std::int64_t> second_cycle;
    f.fake->observable_callbacks_i64[0](second_cycle);
    EXPECT_TRUE(second_cycle.observations.empty());
}

TEST(OtelCppMeterShim, DestroyingTheInstrumentRemovesItsCallbacks)
{
    // As in the reference SDK. The callback's state often dies with the
    // instrument, so a later cycle must not touch it.
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    auto state = std::make_unique<std::int64_t>(1);
    observable->AddCallback(&ObserveState, state.get());

    observable = {};
    state.reset();

    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);
    EXPECT_TRUE(result.observations.empty());
}

struct SlowState
{
    std::promise<void> started;
    std::atomic<bool> finished{false};
};

// By value, as ObservableCallbackPtr has it.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
void ObserveSlowly(otel_metrics::ObserverResult /*result*/, void* state)
{
    constexpr std::chrono::milliseconds kLongEnoughToRace{100};
    auto* slow = static_cast<SlowState*>(state);
    slow->started.set_value();
    std::this_thread::sleep_for(kLongEnoughToRace);
    slow->finished = true;
}

/// Runs one collection cycle on another thread and returns once its callback
/// is inside `ObserveSlowly`.
std::jthread CollectOnAnotherThread(MeterFixture& f, SlowState& state)
{
    std::jthread collector{[&f]
                           {
                               microtel::testing::FakeObservableResult<std::int64_t> result;
                               f.fake->observable_callbacks_i64[0](result);
                           }};
    state.started.get_future().wait();
    return collector;
}

TEST(OtelCppMeterShim, DestroyingTheInstrumentWaitsForARunningCallback)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    SlowState state;
    observable->AddCallback(&ObserveSlowly, &state);
    const std::jthread collector = CollectOnAnotherThread(f, state);

    observable = {};

    // The caller may free the state now.
    EXPECT_TRUE(state.finished);
}

TEST(OtelCppMeterShim, RemoveCallbackWaitsForARunningCallback)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    SlowState state;
    observable->AddCallback(&ObserveSlowly, &state);
    const std::jthread collector = CollectOnAnotherThread(f, state);

    observable->RemoveCallback(&ObserveSlowly, &state);

    EXPECT_TRUE(state.finished);
}

struct RemovesAnotherState
{
    otel_metrics::ObservableInstrument* instrument = nullptr;
    std::unique_ptr<std::int64_t> other;
};

// By value, as ObservableCallbackPtr has it.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
void RemoveTheOther(otel_metrics::ObserverResult /*result*/, void* state)
{
    auto* self = static_cast<RemovesAnotherState*>(state);
    self->instrument->RemoveCallback(&ObserveState, self->other.get());
    self->other.reset();
}

TEST(OtelCppMeterShim, ACallbackRemovedByAnEarlierOneDoesNotRunInTheSameCycle)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    RemovesAnotherState state{.instrument = observable.get(),
                              .other = std::make_unique<std::int64_t>(1)};
    observable->AddCallback(&RemoveTheOther, &state);
    observable->AddCallback(&ObserveState, state.other.get());

    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);

    EXPECT_TRUE(result.observations.empty());
}

struct SelfDestroyingState
{
    opentelemetry::nostd::shared_ptr<otel_metrics::ObservableInstrument> instrument;
    int calls = 0;
};

// By value, as ObservableCallbackPtr has it.
// NOLINTNEXTLINE(performance-unnecessary-value-param)
void DestroyOwnInstrument(otel_metrics::ObserverResult /*result*/, void* state)
{
    auto* self = static_cast<SelfDestroyingState*>(state);
    self->instrument = {};
    ++self->calls;
}

TEST(OtelCppMeterShim, ACallbackMayDestroyItsOwnInstrument)
{
    MeterFixture f;
    SelfDestroyingState state{.instrument = f.shim.CreateInt64ObservableCounter("c")};
    state.instrument->AddCallback(&DestroyOwnInstrument, &state);

    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);
    f.fake->observable_callbacks_i64[0](result);

    EXPECT_EQ(state.calls, 1);
}

TEST(OtelCppMeterShim, ANullCallbackIsIgnored)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    std::int64_t value = 1;
    observable->AddCallback(nullptr, nullptr);
    observable->AddCallback(&ObserveState, &value);

    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);

    EXPECT_EQ(result.observations.size(), 1U);
}

void ObserveThenThrow(otel_metrics::ObserverResult result, void* /*state*/)
{
    if (auto* typed = opentelemetry::nostd::get_if<
            opentelemetry::nostd::shared_ptr<otel_metrics::ObserverResultT<std::int64_t>>>(&result))
    {
        (*typed)->Observe(std::int64_t{1});
    }
    throw std::runtime_error{"application callback failure"};
}

TEST(OtelCppMeterShim, ThrowingCallbackCostsNeitherTheProcessNorTheOtherCallbacks)
{
    MeterFixture f;
    auto observable = f.shim.CreateInt64ObservableCounter("c");
    const auto baseline =
        microtel::adapters::otelcpp::GetShimDiagnostics().observer_callback_failures;

    std::int64_t other = 9;
    observable->AddCallback(&ObserveThenThrow, nullptr);
    observable->AddCallback(&ObserveState, &other);

    // otel-cpp does not require observer callbacks to be noexcept. The
    // exception must stop at the shim boundary: observations made before the
    // throw survive, and later callbacks in the same cycle still run.
    microtel::testing::FakeObservableResult<std::int64_t> result;
    f.fake->observable_callbacks_i64[0](result);

    ASSERT_EQ(result.observations.size(), 2U);
    EXPECT_EQ(result.observations[0].value, 1);
    EXPECT_EQ(result.observations[1].value, 9);

    // The contained exception is counted (ICP 0016).
    EXPECT_EQ(microtel::adapters::otelcpp::GetShimDiagnostics().observer_callback_failures,
              baseline + 1U);
}

TEST(OtelCppMeterShim, ObservableKindsRouteToMatchingMicrotelCreates)
{
    MeterFixture f;
    auto a = f.shim.CreateDoubleObservableCounter("a");
    auto b = f.shim.CreateInt64ObservableUpDownCounter("b");
    auto c = f.shim.CreateDoubleObservableGauge("c");

    ASSERT_EQ(f.fake->created.size(), 3U);
    EXPECT_EQ(f.fake->created[0].kind, "observable_counter_double");
    EXPECT_EQ(f.fake->created[1].kind, "observable_updown_i64");
    EXPECT_EQ(f.fake->created[2].kind, "observable_gauge_double");
}

// ── MeterProviderShim + global registration ───────────────────────────────────

// ── ICP 0033: byte-span attribute value length limit ─────────────────────────

/// 4 hex characters: a 2-byte span fits, a 3-byte span does not.
constexpr ShimOptions kFourCharLimit{.attribute_value_length_limit = std::uint32_t{4}};
constexpr std::uint8_t kThreeBytes[] = {0x01, 0x02, 0x03};

[[nodiscard]] opentelemetry::common::AttributeValue ThreeByteSpan()
{
    return opentelemetry::nostd::span<const std::uint8_t>{kThreeBytes, 3};
}

TEST(OtelCppMeterShim, SyncInstrumentsLeaveAnOverLimitByteAttributeOut)
{
    // The measurement is kept and lands in the series without that key: the
    // documented metrics hazard (ICP 0033 §5), pinned here.
    auto fake = std::make_shared<microtel::testing::FakeMeter>();
    MeterShim shim{fake, kFourCharLimit};
    auto counter = shim.CreateUInt64Counter("c");
    auto updown = shim.CreateInt64UpDownCounter("u");
    auto histogram = shim.CreateDoubleHistogram("h");
    const auto before = microtel::adapters::otelcpp::GetShimDiagnostics();

    counter->Add(1U, {{"route", "/api"}, {"blob", ThreeByteSpan()}});
    updown->Add(-1, {{"blob", ThreeByteSpan()}});
    histogram->Record(2.5, {{"blob", ThreeByteSpan()}}, opentelemetry::context::Context{});

    ASSERT_EQ(fake->counters_i64.size(), 1U);
    ASSERT_EQ(fake->counters_i64[0]->calls.size(), 1U);
    ASSERT_EQ(fake->counters_i64[0]->calls[0].attributes.size(), 1U);
    EXPECT_EQ(fake->counters_i64[0]->calls[0].attributes[0].key, "route");
    ASSERT_EQ(fake->updowns_i64.size(), 1U);
    ASSERT_EQ(fake->updowns_i64[0]->calls.size(), 1U);
    EXPECT_TRUE(fake->updowns_i64[0]->calls[0].attributes.empty());
    ASSERT_EQ(fake->histograms_double.size(), 1U);
    ASSERT_EQ(fake->histograms_double[0]->calls.size(), 1U);
    EXPECT_TRUE(fake->histograms_double[0]->calls[0].attributes.empty());
    EXPECT_EQ(microtel::adapters::otelcpp::GetShimDiagnostics().oversized_byte_attributes_omitted,
              before.oversized_byte_attributes_omitted + 3U);
}

void ObserveWithBlob(otel_metrics::ObserverResult result, void* /*state*/)
{
    if (auto* typed = opentelemetry::nostd::get_if<
            opentelemetry::nostd::shared_ptr<otel_metrics::ObserverResultT<std::int64_t>>>(&result))
    {
        (*typed)->Observe(std::int64_t{9}, {{"cpu", "0"}, {"blob", ThreeByteSpan()}});
    }
}

TEST(OtelCppMeterShim, ObservableLeavesAnOverLimitByteAttributeOut)
{
    auto fake = std::make_shared<microtel::testing::FakeMeter>();
    MeterShim shim{fake, kFourCharLimit};
    auto observable = shim.CreateInt64ObservableGauge("g");
    observable->AddCallback(&ObserveWithBlob, nullptr);

    microtel::testing::FakeObservableResult<std::int64_t> result;
    ASSERT_EQ(fake->observable_callbacks_i64.size(), 1U);
    fake->observable_callbacks_i64[0](result);

    ASSERT_EQ(result.observations.size(), 1U);
    EXPECT_EQ(result.observations[0].value, 9);
    ASSERT_EQ(result.observations[0].attributes.size(), 1U);
    EXPECT_EQ(result.observations[0].attributes[0].key, "cpu");
}

TEST(OtelCppMeterProviderShim, MetersInheritTheProviderOptions)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    MeterProviderShim shim{provider, kFourCharLimit};

    auto counter = shim.GetMeter("m")->CreateDoubleCounter("c");
    counter->Add(1.0, {{"blob", ThreeByteSpan()}});

    ASSERT_EQ(provider->meter->counters_double.size(), 1U);
    ASSERT_EQ(provider->meter->counters_double[0]->calls.size(), 1U);
    EXPECT_TRUE(provider->meter->counters_double[0]->calls[0].attributes.empty());
}

TEST(OtelCppMeterProviderShim, GetMeterPassesSchemaUrlThrough)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    MeterProviderShim shim{provider};

    auto meter = shim.GetMeter("my.lib", "2.0", "https://example.test/schema");

    ASSERT_NE(meter, nullptr);
    ASSERT_EQ(provider->meter_requests.size(), 1U);
    EXPECT_EQ(provider->meter_requests[0].name, "my.lib");
    EXPECT_EQ(provider->meter_requests[0].version, "2.0");
    ASSERT_EQ(provider->meter_schema_urls.size(), 1U);
    EXPECT_EQ(provider->meter_schema_urls[0], "https://example.test/schema");
}

TEST(OtelCppMeterProviderShim, GlobalRegistrationRoutesOtelApiCallsToMicrotel)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();

    otel_metrics::Provider::SetMeterProvider(
        microtel::adapters::otelcpp::MakeMeterProvider(provider));

    // Pure otel-cpp application code from here on.
    auto meter = otel_metrics::Provider::GetMeterProvider()->GetMeter("app.metrics");
    auto counter = meter->CreateUInt64Counter("hits");
    counter->Add(1U);

    ASSERT_EQ(provider->meter_requests.size(), 1U);
    EXPECT_EQ(provider->meter_requests[0].name, "app.metrics");
    ASSERT_EQ(provider->meter->counters_i64.size(), 1U);
    EXPECT_EQ(provider->meter->counters_i64[0]->calls.size(), 1U);

    // Restore the noop default so no other test observes this global.
    otel_metrics::Provider::SetMeterProvider(
        opentelemetry::nostd::shared_ptr<otel_metrics::MeterProvider>{
            std::make_shared<otel_metrics::NoopMeterProvider>()});
}

}  // namespace
