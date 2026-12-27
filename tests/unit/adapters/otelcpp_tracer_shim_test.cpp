// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Covers TracerShim and TracerProviderShim (otel-cpp ABI v1): StartSpan
// option mapping (kind, parent in all three variant states, start time,
// initial attributes), link forwarding via AddLink, flush/close delegation,
// provider scope pass-through, current-span inheritance through
// trace::Scope, global registration via trace::Provider, and what an
// unsampled span passes on (over the real SdkTracer, ICP 0058).

#include "microtel/sampler.hpp"

#include "adapters/otelcpp/logger_shim.hpp"
#include "adapters/otelcpp/shim_diagnostics.hpp"
#include "adapters/otelcpp/shim_options.hpp"
#include "adapters/otelcpp/tracer_shim.hpp"
#include "fakes/fake_logger.hpp"
#include "fakes/fake_provider.hpp"
#include "fakes/fake_span_processor.hpp"
#include "sdk/sdk_tracer.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <variant>

#include <opentelemetry/context/context.h>
#include <opentelemetry/context/propagation/text_map_propagator.h>
#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/trace/context.h>
#include <opentelemetry/trace/noop.h>
#include <opentelemetry/trace/propagation/b3_propagator.h>
#include <opentelemetry/trace/propagation/http_trace_context.h>
#include <opentelemetry/trace/provider.h>
#include <opentelemetry/trace/scope.h>
#include <opentelemetry/trace/span_context.h>
#include <opentelemetry/trace/span_startoptions.h>
#include <opentelemetry/trace/trace_state.h>

// clang-tidy does not model gtest's ASSERT_* macros, which `return` on
// failure. Every optional access below is guarded by a preceding
// `ASSERT_TRUE(parent.has_value())`, so the access is checked in fact even
// though the checker cannot see it. Suppressed file-wide, following the
// precedent set when otelcpp_attribute_conversion_test.cpp carried optionals.
// NOLINTBEGIN(bugprone-unchecked-optional-access)

namespace
{

using microtel::adapters::otelcpp::GetShimDiagnostics;
using microtel::adapters::otelcpp::ShimOptions;
using microtel::adapters::otelcpp::TracerProviderShim;
using microtel::adapters::otelcpp::TracerShim;
namespace otel_trace = opentelemetry::trace;

struct ShimFixture
{
    std::shared_ptr<microtel::testing::FakeProvider> provider =
        std::make_shared<microtel::testing::FakeProvider>();
    TracerShim shim{provider->tracer, provider};
};

[[nodiscard]] otel_trace::SpanContext MakeOtelContext(std::uint8_t seed)
{
    std::array<std::uint8_t, otel_trace::TraceId::kSize> trace_bytes{};
    for (std::size_t i = 0; i < trace_bytes.size(); ++i)
    {
        trace_bytes.at(i) = static_cast<std::uint8_t>(seed + i);
    }
    std::array<std::uint8_t, otel_trace::SpanId::kSize> span_bytes{};
    for (std::size_t i = 0; i < span_bytes.size(); ++i)
    {
        span_bytes.at(i) = static_cast<std::uint8_t>(seed + 1U + i);
    }
    return otel_trace::SpanContext{
        otel_trace::TraceId{
            opentelemetry::nostd::span<const std::uint8_t, otel_trace::TraceId::kSize>{
                trace_bytes.data(), trace_bytes.size()}},
        otel_trace::SpanId{
            opentelemetry::nostd::span<const std::uint8_t, otel_trace::SpanId::kSize>{
                span_bytes.data(), span_bytes.size()}},
        otel_trace::TraceFlags{otel_trace::TraceFlags::kIsSampled},
        /*is_remote=*/false};
}

// ── StartSpan: name, kind, attributes ─────────────────────────────────────────

TEST(OtelCppTracerShim, StartSpanForwardsNameKindAndAttributes)
{
    ShimFixture f;

    otel_trace::StartSpanOptions options;
    options.kind = otel_trace::SpanKind::kServer;
    auto span = f.shim.StartSpan("request", {{"code", std::int64_t{7}}}, options);

    ASSERT_EQ(f.provider->tracer->starts.size(), 1U);
    const auto& start = f.provider->tracer->starts[0];
    EXPECT_EQ(start.name, "request");
    EXPECT_EQ(start.kind, microtel::SpanKind::Server);
    ASSERT_EQ(start.attributes.size(), 1U);
    EXPECT_EQ(start.attributes[0].key, "code");
    EXPECT_EQ(std::get<std::int64_t>(start.attributes[0].value), 7);
}

TEST(OtelCppTracerShim, StartSpanMapsEveryKind)
{
    ShimFixture f;

    const std::pair<otel_trace::SpanKind, microtel::SpanKind> kinds[] = {
        {otel_trace::SpanKind::kInternal, microtel::SpanKind::Internal},
        {otel_trace::SpanKind::kServer, microtel::SpanKind::Server},
        {otel_trace::SpanKind::kClient, microtel::SpanKind::Client},
        {otel_trace::SpanKind::kProducer, microtel::SpanKind::Producer},
        {otel_trace::SpanKind::kConsumer, microtel::SpanKind::Consumer},
    };
    for (const auto& [otel_kind, microtel_kind] : kinds)
    {
        otel_trace::StartSpanOptions options;
        options.kind = otel_kind;
        auto span = f.shim.StartSpan("s", options);
        EXPECT_EQ(f.provider->tracer->starts.back().kind, microtel_kind);
    }
}

// ── StartSpan: parent, all three variant states ───────────────────────────────

TEST(OtelCppTracerShim, DefaultParentLeavesMicrotelParentUnset)
{
    ShimFixture f;

    auto span = f.shim.StartSpan("s");

    ASSERT_EQ(f.provider->tracer->starts.size(), 1U);
    // otel's default parent is the invalid SpanContext, meaning "inherit the
    // current context" — exactly microtel's unset semantics.
    EXPECT_FALSE(f.provider->tracer->starts[0].parent.has_value());
}

TEST(OtelCppTracerShim, ValidSpanContextParentConverts)
{
    ShimFixture f;

    otel_trace::StartSpanOptions options;
    options.parent = MakeOtelContext(0x10);
    auto span = f.shim.StartSpan("s", options);

    const auto& parent = f.provider->tracer->starts[0].parent;
    ASSERT_TRUE(parent.has_value());
    EXPECT_TRUE(parent.value().IsValid());
    EXPECT_EQ(parent.value().trace_id.AsBytes().at(0), 0x10);
    EXPECT_TRUE(parent.value().trace_flags.IsSampled());
}

TEST(OtelCppTracerShim, RootContextForcesRootSpan)
{
    ShimFixture f;

    opentelemetry::context::Context root;
    root = root.SetValue(otel_trace::kIsRootSpanKey, true);
    otel_trace::StartSpanOptions options;
    options.parent = root;
    auto span = f.shim.StartSpan("s", options);

    const auto& parent = f.provider->tracer->starts[0].parent;
    // A set-but-invalid parent is microtel's explicit root request
    // (sdk_tracer.cpp: invalid parent → fresh TraceId).
    ASSERT_TRUE(parent.has_value());
    EXPECT_FALSE(parent.value().IsValid());
}

TEST(OtelCppTracerShim, ContextCarryingSpanParentsToThatSpan)
{
    ShimFixture f;

    // Build an otel span whose context is known, stuff it into a Context, and
    // hand that Context as the parent.
    auto parent_span = f.shim.StartSpan("parent");
    f.provider->tracer->spans[0]->context = microtel::SpanContext{
        .trace_id = microtel::TraceId{microtel::TraceId::Bytes{
            9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9}},
        .span_id = microtel::SpanId{microtel::SpanId::Bytes{1, 2, 3, 4, 5, 6, 7, 8}},
        .trace_flags = microtel::TraceFlags{microtel::TraceFlags::kSampled},
        .trace_state = {},
        .remote = false,
    };

    opentelemetry::context::Context context;
    context = otel_trace::SetSpan(context, parent_span);
    otel_trace::StartSpanOptions options;
    options.parent = context;
    auto child = f.shim.StartSpan("child", options);

    ASSERT_EQ(f.provider->tracer->starts.size(), 2U);
    const auto& parent = f.provider->tracer->starts[1].parent;
    ASSERT_TRUE(parent.has_value());
    EXPECT_EQ(parent.value().trace_id.AsBytes().at(0), 9);
    EXPECT_EQ(parent.value().span_id.AsBytes().at(0), 1);
}

TEST(OtelCppTracerShim, ContextWithoutSpanLeavesParentUnset)
{
    ShimFixture f;

    otel_trace::StartSpanOptions options;
    options.parent = opentelemetry::context::Context{};
    auto span = f.shim.StartSpan("s", options);

    EXPECT_FALSE(f.provider->tracer->starts[0].parent.has_value());
}

// ── StartSpan: time, links, returned span ─────────────────────────────────────

TEST(OtelCppTracerShim, StartSystemTimeForwards)
{
    ShimFixture f;

    const auto when = std::chrono::system_clock::time_point{std::chrono::seconds{1700000000}};
    otel_trace::StartSpanOptions options;
    options.start_system_time = opentelemetry::common::SystemTimestamp{when};
    auto span = f.shim.StartSpan("s", options);

    EXPECT_EQ(f.provider->tracer->starts[0].start_time, when);
}

// Fixed times, so that no test depends on the machine's uptime.
constexpr std::chrono::system_clock::time_point kSystemStart{std::chrono::seconds{1700000000}};
constexpr std::chrono::steady_clock::time_point kSteadyStart{std::chrono::seconds{100}};
constexpr std::chrono::seconds kDuration{5};

otel_trace::StartSpanOptions StartedAt(std::chrono::system_clock::time_point system,
                                       std::chrono::steady_clock::time_point steady)
{
    otel_trace::StartSpanOptions options;
    options.start_system_time = opentelemetry::common::SystemTimestamp{system};
    options.start_steady_time = opentelemetry::common::SteadyTimestamp{steady};
    return options;
}

otel_trace::EndSpanOptions EndedAt(std::chrono::steady_clock::time_point steady)
{
    return {.end_steady_time = opentelemetry::common::SteadyTimestamp{steady}};
}

TEST(OtelCppTracerShim, SteadyStartAndEndSetTheDuration)
{
    // A span recorded after the fact: both steady times lie in the past.
    ShimFixture f;

    auto span = f.shim.StartSpan("s", StartedAt(kSystemStart, kSteadyStart));
    span->End(EndedAt(kSteadyStart + kDuration));

    ASSERT_EQ(f.provider->tracer->spans[0]->end_calls.size(), 1U);
    EXPECT_EQ(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kDuration);
}

TEST(OtelCppTracerShim, SteadyStartWithoutASystemStartUsesNow)
{
    ShimFixture f;

    const auto before = std::chrono::system_clock::now();
    auto span = f.shim.StartSpan("s", StartedAt({}, kSteadyStart));
    const auto after = std::chrono::system_clock::now();
    span->End(EndedAt(kSteadyStart + kDuration));

    // The SDK must be told the start the end was measured from: left at zero,
    // it would pick its own, and the span would end in 1970.
    const auto start = f.provider->tracer->starts[0].start_time;
    EXPECT_GE(start, before);
    EXPECT_LE(start, after);
    ASSERT_EQ(f.provider->tracer->spans[0]->end_calls.size(), 1U);
    EXPECT_EQ(f.provider->tracer->spans[0]->end_calls[0], start + kDuration);
}

constexpr std::chrono::seconds kAlreadyRunning{3};
constexpr std::chrono::minutes kSlowTestMachine{1};

TEST(OtelCppTracerShim, SteadyStartMeasuresUpToAnEndWithoutOptions)
{
    ShimFixture f;

    auto span = f.shim.StartSpan(
        "s", StartedAt(kSystemStart, std::chrono::steady_clock::now() - kAlreadyRunning));
    span->End();

    ASSERT_EQ(f.provider->tracer->spans[0]->end_calls.size(), 1U);
    EXPECT_GE(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kAlreadyRunning);
    EXPECT_LE(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kSlowTestMachine);
}

TEST(OtelCppTracerShim, SteadyStartMeasuresUpToTheEndOfTheScope)
{
    ShimFixture f;
    {
        auto span = f.shim.StartSpan(
            "s", StartedAt(kSystemStart, std::chrono::steady_clock::now() - kAlreadyRunning));
    }

    ASSERT_EQ(f.provider->tracer->spans[0]->end_calls.size(), 1U);
    EXPECT_GE(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kAlreadyRunning);
    EXPECT_LE(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kSlowTestMachine);
}

TEST(OtelCppTracerShim, ASpanWithASteadyStartEndsOnce)
{
    ShimFixture f;
    {
        auto span = f.shim.StartSpan("s", StartedAt(kSystemStart, kSteadyStart));
        span->End(EndedAt(kSteadyStart + kDuration));
        span->End();
    }

    ASSERT_EQ(f.provider->tracer->spans[0]->end_calls.size(), 1U);
    EXPECT_EQ(f.provider->tracer->spans[0]->end_calls[0], kSystemStart + kDuration);
}

TEST(OtelCppTracerShim, AnOrdinarySpanStillEndsThroughItsHandle)
{
    // The handle ends the span itself; the shim adds no call of its own.
    ShimFixture f;
    {
        auto span = f.shim.StartSpan("s");
    }

    EXPECT_TRUE(f.provider->tracer->spans[0]->end_calls.empty());
}

TEST(OtelCppTracerShim, AnEndBeyondTheClocksRangeSaturates)
{
    using SystemTime = std::chrono::system_clock::time_point;
    using SteadyTime = std::chrono::steady_clock::time_point;
    ShimFixture f;

    f.shim.StartSpan("late", StartedAt(kSystemStart, kSteadyStart))
        ->End(EndedAt(SteadyTime::max()));
    f.shim.StartSpan("early", StartedAt(SystemTime::min() + kDuration, SteadyTime::max()))
        ->End(EndedAt(SteadyTime::min()));

    ASSERT_EQ(f.provider->tracer->spans.size(), 2U);
    EXPECT_EQ(f.provider->tracer->spans[0]->end_calls.at(0), SystemTime::max());
    EXPECT_EQ(f.provider->tracer->spans[1]->end_calls.at(0), SystemTime::min());
}

TEST(OtelCppTracerShim, AnEndAtTheEpochIsNotTakenForNow)
{
    ShimFixture f;
    constexpr std::chrono::system_clock::time_point kJustBeforeTheEpoch{-kDuration};

    f.shim.StartSpan("s", StartedAt(kJustBeforeTheEpoch, kSteadyStart))
        ->End(EndedAt(kSteadyStart + kDuration));

    // Zero is the SDK's "now".
    EXPECT_EQ(f.provider->tracer->spans[0]->end_calls.at(0),
              std::chrono::system_clock::time_point{std::chrono::system_clock::duration{1}});
}

TEST(OtelCppTracerShim, LinksForwardViaAddLinkWithConvertedAttributes)
{
    ShimFixture f;

    const auto linked = MakeOtelContext(0x40);
    auto span = f.shim.StartSpan(
        "s", {}, {{linked, {{"link.kind", "follows"}}}}, otel_trace::StartSpanOptions{});

    ASSERT_EQ(f.provider->tracer->spans.size(), 1U);
    const auto& fake_span = *f.provider->tracer->spans[0];
    ASSERT_EQ(fake_span.links.size(), 1U);
    EXPECT_EQ(fake_span.links[0].context.trace_id.AsBytes().at(0), 0x40);
    ASSERT_EQ(fake_span.links[0].attributes.size(), 1U);
    EXPECT_EQ(fake_span.links[0].attributes[0].key, "link.kind");
    EXPECT_EQ(std::get<std::string>(fake_span.links[0].attributes[0].value), "follows");
}

TEST(OtelCppTracerShim, ReturnedSpanForwardsOntoMicrotel)
{
    ShimFixture f;

    auto span = f.shim.StartSpan("s");
    span->SetAttribute("k", std::int64_t{1});

    ASSERT_EQ(f.provider->tracer->spans.size(), 1U);
    ASSERT_EQ(f.provider->tracer->spans[0]->attributes.size(), 1U);
    EXPECT_EQ(f.provider->tracer->spans[0]->attributes[0].key, "k");
}

// ── Flush / close delegation ──────────────────────────────────────────────────

TEST(OtelCppTracerShim, ForceFlushDelegatesToProviderInMilliseconds)
{
    ShimFixture f;

    constexpr std::uint64_t kTwoSecondsUs = 2000000U;
    f.shim.ForceFlushWithMicroseconds(kTwoSecondsUs);

    ASSERT_EQ(f.provider->force_flush_calls.size(), 1U);
    EXPECT_EQ(f.provider->force_flush_calls[0], std::chrono::milliseconds{2000});
}

TEST(OtelCppTracerShim, CloseDelegatesToProviderShutdown)
{
    ShimFixture f;

    constexpr std::uint64_t kHalfSecondUs = 500000U;
    f.shim.CloseWithMicroseconds(kHalfSecondUs);

    ASSERT_EQ(f.provider->shutdown_calls.size(), 1U);
    EXPECT_EQ(f.provider->shutdown_calls[0], std::chrono::milliseconds{500});
}

TEST(OtelCppTracerShim, TimeoutsRoundUpToAWholeMillisecond)
{
    // Rounding down would turn "a little time" into none at all.
    ShimFixture f;

    f.shim.ForceFlushWithMicroseconds(1U);
    f.shim.ForceFlushWithMicroseconds(1001U);
    f.shim.ForceFlushWithMicroseconds(0U);
    f.shim.CloseWithMicroseconds(1U);

    ASSERT_EQ(f.provider->force_flush_calls.size(), 3U);
    EXPECT_EQ(f.provider->force_flush_calls[0], std::chrono::milliseconds{1});
    EXPECT_EQ(f.provider->force_flush_calls[1], std::chrono::milliseconds{2});
    EXPECT_EQ(f.provider->force_flush_calls[2], std::chrono::milliseconds{0});
    ASSERT_EQ(f.provider->shutdown_calls.size(), 1U);
    EXPECT_EQ(f.provider->shutdown_calls[0], std::chrono::milliseconds{1});
}

TEST(OtelCppTracerShim, TheLargestTimeoutStaysALongOne)
{
    ShimFixture f;
    constexpr std::chrono::hours kLong{24 * 365};

    f.shim.ForceFlushWithMicroseconds(std::numeric_limits<std::uint64_t>::max());
    f.shim.CloseWithMicroseconds(std::numeric_limits<std::uint64_t>::max());

    ASSERT_EQ(f.provider->force_flush_calls.size(), 1U);
    EXPECT_GT(f.provider->force_flush_calls[0], kLong);
    ASSERT_EQ(f.provider->shutdown_calls.size(), 1U);
    EXPECT_GT(f.provider->shutdown_calls[0], kLong);
}

// ── Current-span inheritance (trace::Scope) ───────────────────────────────────

TEST(OtelCppTracerShim, ScopeMakesActiveSpanTheDefaultParent)
{
    ShimFixture f;

    auto parent_span = f.shim.StartSpan("parent");
    f.provider->tracer->spans[0]->context = microtel::SpanContext{
        .trace_id = microtel::TraceId{microtel::TraceId::Bytes{
            7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7}},
        .span_id = microtel::SpanId{microtel::SpanId::Bytes{6, 5, 4, 3, 2, 1, 9, 8}},
        .trace_flags = microtel::TraceFlags{microtel::TraceFlags::kSampled},
        .trace_state = {},
        .remote = false,
    };

    {
        const otel_trace::Scope scope{parent_span};
        auto child = f.shim.StartSpan("child");

        ASSERT_EQ(f.provider->tracer->starts.size(), 2U);
        const auto& parent = f.provider->tracer->starts[1].parent;
        ASSERT_TRUE(parent.has_value());
        EXPECT_EQ(parent.value().trace_id.AsBytes().at(0), 7);
        EXPECT_EQ(parent.value().span_id.AsBytes().at(0), 6);
    }

    // Scope has detached: back to no active span, so the default roots again.
    auto sibling = f.shim.StartSpan("sibling");
    EXPECT_FALSE(f.provider->tracer->starts[2].parent.has_value());
}

TEST(OtelCppTracerShim, RootContextOverridesActiveSpan)
{
    ShimFixture f;

    auto parent_span = f.shim.StartSpan("parent");
    const otel_trace::Scope scope{parent_span};

    opentelemetry::context::Context root;
    root = root.SetValue(otel_trace::kIsRootSpanKey, true);
    otel_trace::StartSpanOptions options;
    options.parent = root;
    auto span = f.shim.StartSpan("s", options);

    // is_root_span must beat the active span: set-but-invalid parent.
    const auto& parent = f.provider->tracer->starts[1].parent;
    ASSERT_TRUE(parent.has_value());
    EXPECT_FALSE(parent.value().IsValid());
}

// ── TracerProviderShim ────────────────────────────────────────────────────────

TEST(OtelCppTracerProviderShim, GetTracerForwardsNameAndVersion)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerProviderShim shim{provider};

    auto tracer = shim.GetTracer("my.lib", "1.2.3", "https://example.test/schema");

    ASSERT_NE(tracer, nullptr);
    ASSERT_EQ(provider->tracer_requests.size(), 1U);
    EXPECT_EQ(provider->tracer_requests[0].name, "my.lib");
    // schema_url has no microtel GetTracer surface and is dropped.
    EXPECT_EQ(provider->tracer_requests[0].version, "1.2.3");
}

TEST(OtelCppTracerProviderShim, GetTracerReturnsWorkingShim)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerProviderShim shim{provider};

    auto tracer = shim.GetTracer("my.lib");
    auto span = tracer->StartSpan("s");

    EXPECT_EQ(provider->tracer->starts.size(), 1U);
}

// ── ICP 0033: byte-span attribute value length limit ─────────────────────────

/// 4 hex characters: a 2-byte span fits, a 3-byte span does not.
constexpr ShimOptions kFourCharLimit{.attribute_value_length_limit = std::uint32_t{4}};
constexpr std::uint8_t kThreeBytes[] = {0x01, 0x02, 0x03};

[[nodiscard]] opentelemetry::common::AttributeValue ThreeByteSpan()
{
    return opentelemetry::nostd::span<const std::uint8_t>{kThreeBytes, 3};
}

TEST(OtelCppTracerShim, StartSpanLeavesAnOverLimitInitialByteAttributeOut)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerShim shim{provider->tracer, provider, kFourCharLimit};
    const auto before = GetShimDiagnostics();

    auto span = shim.StartSpan("s", {{"code", std::int64_t{7}}, {"blob", ThreeByteSpan()}});

    ASSERT_EQ(provider->tracer->starts.size(), 1U);
    const auto& attributes = provider->tracer->starts[0].attributes;
    ASSERT_EQ(attributes.size(), 1U);
    EXPECT_EQ(attributes[0].key, "code");
    EXPECT_EQ(GetShimDiagnostics().oversized_byte_attributes_omitted,
              before.oversized_byte_attributes_omitted + 1U);
}

TEST(OtelCppTracerShim, LinkKeepsItsContextButLosesAnOverLimitByteAttribute)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerShim shim{provider->tracer, provider, kFourCharLimit};
    const auto before = GetShimDiagnostics();

    const auto linked = MakeOtelContext(0x50);
    auto span = shim.StartSpan("s",
                               {},
                               {{linked, {{"link.kind", "follows"}, {"blob", ThreeByteSpan()}}}},
                               otel_trace::StartSpanOptions{});

    ASSERT_EQ(provider->tracer->spans.size(), 1U);
    const auto& fake_span = *provider->tracer->spans[0];
    ASSERT_EQ(fake_span.links.size(), 1U);
    EXPECT_EQ(fake_span.links[0].context.trace_id.AsBytes().at(0), 0x50);
    ASSERT_EQ(fake_span.links[0].attributes.size(), 1U);
    EXPECT_EQ(fake_span.links[0].attributes[0].key, "link.kind");
    EXPECT_EQ(GetShimDiagnostics().oversized_byte_attributes_omitted,
              before.oversized_byte_attributes_omitted + 1U);
}

TEST(OtelCppTracerShim, ReturnedSpanInheritsTheTracerOptions)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerShim shim{provider->tracer, provider, kFourCharLimit};

    auto span = shim.StartSpan("s");
    span->SetAttribute("blob", ThreeByteSpan());

    ASSERT_EQ(provider->tracer->spans.size(), 1U);
    EXPECT_TRUE(provider->tracer->spans[0]->attributes.empty());
}

TEST(OtelCppTracerProviderShim, TwoProvidersWithDifferentOptionsCoexist)
{
    // Options are per object (ICP 0033 §6): two provider shims over the same
    // microtel provider each apply their own limit.
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    TracerProviderShim strict{provider, kFourCharLimit};
    TracerProviderShim unlimited{provider,
                                 ShimOptions{.attribute_value_length_limit = std::nullopt}};

    auto strict_span = strict.GetTracer("strict")->StartSpan("s");
    strict_span->SetAttribute("blob", ThreeByteSpan());
    auto unlimited_span = unlimited.GetTracer("unlimited")->StartSpan("s");
    unlimited_span->SetAttribute("blob", ThreeByteSpan());

    ASSERT_EQ(provider->tracer->spans.size(), 2U);
    EXPECT_TRUE(provider->tracer->spans[0]->attributes.empty());
    ASSERT_EQ(provider->tracer->spans[1]->attributes.size(), 1U);
    EXPECT_EQ(std::get<std::string>(provider->tracer->spans[1]->attributes[0].value), "010203");
}

// ── Unsampled spans (#643, #644, ICP 0058) ────────────────────────────────────

/// The shim over the real tracer, so that the sampler and the unsampled span
/// are the ones an application gets.
struct SdkShimFixture
{
    microtel::SamplerHandle sampler;
    microtel::testing::FakeSpanProcessor processor;
    TracerShim shim;

    explicit SdkShimFixture(microtel::SamplerHandle handle)
        : sampler{std::move(handle)},
          shim{std::make_shared<microtel::sdk::SdkTracer>(
                   sampler.Get(),
                   &processor,
                   nullptr,
                   microtel::internal::InstrumentationScope{.name = "lib", .version = "1"},
                   microtel::SpanLimitOptions{}),
               std::make_shared<microtel::testing::FakeProvider>()}
    {
    }
};

class MapCarrier final : public opentelemetry::context::propagation::TextMapCarrier
{
public:
    std::map<std::string, std::string> headers;

    [[nodiscard]] opentelemetry::nostd::string_view Get(
        opentelemetry::nostd::string_view key) const noexcept override
    {
        const auto found = headers.find(std::string{key});
        return found == headers.end() ? opentelemetry::nostd::string_view{}
                                      : opentelemetry::nostd::string_view{found->second};
    }

    void Set(opentelemetry::nostd::string_view key,
             opentelemetry::nostd::string_view value) noexcept override
    {
        headers.insert_or_assign(std::string{key}, std::string{value});
    }
};

template <std::size_t N, typename Id>
[[nodiscard]] std::string Hex(const Id& id)
{
    std::array<char, N> hex{};
    id.ToLowerBase16(hex);
    return {hex.data(), hex.size()};
}

TEST(OtelCppTracerShim, AnUnsampledSpanInAScopeInjectsTraceparentAndB3)
{
    SdkShimFixture f{microtel::MakeAlwaysOffSampler()};
    const auto span = f.shim.StartSpan("op");
    const auto context = span->GetContext();
    ASSERT_TRUE(context.IsValid());
    EXPECT_FALSE(context.IsSampled());
    EXPECT_FALSE(span->IsRecording());
    const std::string trace = Hex<32>(context.trace_id());
    const std::string id = Hex<16>(context.span_id());

    const otel_trace::Scope scope{span};
    const auto current = opentelemetry::context::RuntimeContext::GetCurrent();
    MapCarrier w3c;
    otel_trace::propagation::HttpTraceContext{}.Inject(w3c, current);
    MapCarrier b3;
    otel_trace::propagation::B3PropagatorMultiHeader{}.Inject(b3, current);

    EXPECT_EQ(w3c.headers["traceparent"], "00-" + trace + "-" + id + "-00");
    EXPECT_EQ(b3.headers["X-B3-TraceId"], trace);
    EXPECT_EQ(b3.headers["X-B3-SpanId"], id);
    EXPECT_EQ(b3.headers["X-B3-Sampled"], "0");
}

TEST(OtelCppTracerShim, ALogInAnUnsampledScopeNamesTheSpan)
{
    SdkShimFixture f{microtel::MakeAlwaysOffSampler()};
    const auto span = f.shim.StartSpan("op");
    const auto logger = std::make_shared<microtel::testing::FakeLogger>();
    microtel::adapters::otelcpp::LoggerShim shim{"lib", logger};

    const otel_trace::Scope scope{span};
    shim.EmitLogRecord(shim.CreateLogRecord());

    ASSERT_EQ(logger->emitted.size(), 1U);
    EXPECT_EQ(logger->emitted[0].trace_id.ToHex(), Hex<32>(span->GetContext().trace_id()));
    EXPECT_EQ(logger->emitted[0].span_id.ToHex(), Hex<16>(span->GetContext().span_id()));
    EXPECT_FALSE(logger->emitted[0].trace_flags.IsSampled());
}

TEST(OtelCppTracerShim, AChildInAnUnsampledScopeIsUnsampledInTheSameTrace)
{
    // The root is left out by its own remote parent, so that an always-on root
    // sampler would sample the child if it were ever asked.
    SdkShimFixture f{microtel::MakeParentBasedSampler(microtel::MakeAlwaysOnSampler())};
    const auto sampled = MakeOtelContext(1);
    otel_trace::StartSpanOptions options;
    options.parent = otel_trace::SpanContext{
        sampled.trace_id(), sampled.span_id(), otel_trace::TraceFlags{}, /*is_remote=*/true};
    {
        const auto server = f.shim.StartSpan("server", options);
        const otel_trace::Scope scope{server};
        const auto child = f.shim.StartSpan("child");

        EXPECT_FALSE(server->GetContext().IsSampled());
        EXPECT_FALSE(child->GetContext().IsSampled());
        EXPECT_EQ(server->GetContext().trace_id(), sampled.trace_id());
        EXPECT_EQ(child->GetContext().trace_id(), sampled.trace_id());
        EXPECT_NE(child->GetContext().span_id(), server->GetContext().span_id());
    }
    EXPECT_TRUE(f.processor.received_spans.empty());

    f.shim.StartSpan("next root")->End();
    EXPECT_EQ(f.processor.received_spans.size(), 1U);
}

TEST(OtelCppTracerShim, AnUnsampledScopeCarriesTheCallersTraceState)
{
    SdkShimFixture f{microtel::MakeParentBasedSampler(microtel::MakeAlwaysOnSampler())};
    const auto caller = MakeOtelContext(1);
    otel_trace::StartSpanOptions options;
    options.parent =
        otel_trace::SpanContext{caller.trace_id(),
                                caller.span_id(),
                                otel_trace::TraceFlags{},
                                /*is_remote=*/true,
                                otel_trace::TraceState::FromHeader("vendor=value,other=1")};
    const auto server = f.shim.StartSpan("server", options);
    const otel_trace::Scope scope{server};
    const auto child = f.shim.StartSpan("child");

    MapCarrier carrier;
    otel_trace::propagation::HttpTraceContext{}.Inject(
        carrier, opentelemetry::context::RuntimeContext::GetCurrent());

    EXPECT_FALSE(child->GetContext().IsSampled());
    EXPECT_EQ(carrier.headers["tracestate"], "vendor=value,other=1");
    EXPECT_EQ(child->GetContext().trace_state()->ToHeader(), "vendor=value,other=1");
    // A span's context never changes, so its trace state is converted once.
    EXPECT_EQ(server->GetContext().trace_state().get(), server->GetContext().trace_state().get());
}

// ── Global registration ───────────────────────────────────────────────────────

TEST(OtelCppTracerProviderShim, GlobalRegistrationRoutesOtelApiCallsToMicrotel)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();

    otel_trace::Provider::SetTracerProvider(
        microtel::adapters::otelcpp::MakeTracerProvider(provider));

    // From here on this is exactly what already-instrumented application code
    // does — no microtel type appears.
    auto tracer = otel_trace::Provider::GetTracerProvider()->GetTracer("app.lib");
    auto span = tracer->StartSpan("op");
    span->End();

    ASSERT_EQ(provider->tracer_requests.size(), 1U);
    EXPECT_EQ(provider->tracer_requests[0].name, "app.lib");
    EXPECT_EQ(provider->tracer->starts.size(), 1U);

    // Restore the noop default so no other test observes this global.
    otel_trace::Provider::SetTracerProvider(
        opentelemetry::nostd::shared_ptr<otel_trace::TracerProvider>{
            std::make_shared<otel_trace::NoopTracerProvider>()});
}

}  // namespace

// NOLINTEND(bugprone-unchecked-optional-access)
