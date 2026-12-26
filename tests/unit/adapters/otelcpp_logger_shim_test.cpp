// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Covers LoggerShim (GetName, CreateLogRecord/EmitLogRecord round trip) and
// LoggerProviderShim (name-defaults-to-logger_name per the reference SDK,
// schema_url/attributes dropped, global registration end-to-end).

#include "microtel/provider.hpp"

#include "adapters/otelcpp/logger_shim.hpp"
#include "adapters/otelcpp/shim_options.hpp"
#include "fakes/fake_provider.hpp"
#include "helpers/log_bridge_harness.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <variant>

#include <opentelemetry/logs/event_id.h>
#include <opentelemetry/logs/provider.h>
#include <opentelemetry/logs/severity.h>
#include <opentelemetry/trace/default_span.h>
#include <opentelemetry/trace/scope.h>
#include <opentelemetry/trace/span_context.h>

namespace
{

using microtel::adapters::otelcpp::LoggerProviderShim;
using microtel::adapters::otelcpp::LoggerShim;
namespace otel_logs = opentelemetry::logs;
namespace otel_trace = opentelemetry::trace;

/// An otel-cpp span context with every id byte set to @p id_byte.
otel_trace::SpanContext MakeContext(std::uint8_t id_byte)
{
    std::array<std::uint8_t, otel_trace::TraceId::kSize> trace_id{};
    std::array<std::uint8_t, otel_trace::SpanId::kSize> span_id{};
    trace_id.fill(id_byte);
    span_id.fill(id_byte);
    return {otel_trace::TraceId{trace_id},
            otel_trace::SpanId{span_id},
            otel_trace::TraceFlags{otel_trace::TraceFlags::kIsSampled},
            false};
}

TEST(OtelCppLoggerShim, GetNameReturnsTheResolvedScopeName)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};

    EXPECT_EQ(shim.GetName(), "my.scope");
}

TEST(OtelCppLoggerShim, CreateThenEmitForwardsIntoMicrotelLogger)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};

    auto record = shim.CreateLogRecord();
    record->SetSeverity(otel_logs::Severity::kError);
    record->SetBody(opentelemetry::common::AttributeValue{"disk full"});
    shim.EmitLogRecord(std::move(record));

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_EQ(fake->emitted[0].severity_number, microtel::SeverityNumber::Error);
    EXPECT_EQ(std::get<std::string>(fake->emitted[0].body), "disk full");
}

TEST(OtelCppLoggerShim, EmitNullLogRecordIsANoOp)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};

    shim.EmitLogRecord(opentelemetry::nostd::unique_ptr<otel_logs::LogRecord>{});

    EXPECT_TRUE(fake->emitted.empty());
}

TEST(OtelCppLoggerShim, CreatedRecordsInheritTheLoggerOptions)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{
        "my.scope",
        fake,
        microtel::adapters::otelcpp::ShimOptions{.attribute_value_length_limit = std::uint32_t{4}}};
    const std::uint8_t over[] = {0xab, 0xcd, 0xef};

    auto record = shim.CreateLogRecord();
    record->SetAttribute("blob",
                         opentelemetry::common::AttributeValue{
                             opentelemetry::nostd::span<const std::uint8_t>{over, 3}});
    record->SetAttribute("host", opentelemetry::common::AttributeValue{"db"});
    shim.EmitLogRecord(std::move(record));

    ASSERT_EQ(fake->emitted.size(), 1U);
    ASSERT_EQ(fake->emitted[0].attributes.size(), 1U);
    EXPECT_EQ(fake->emitted[0].attributes[0].key, "host");
}

// ── Enabled ───────────────────────────────────────────────────────────────────

TEST(OtelCppLoggerShim, EveryLevelIsEnabledThroughTheApi)
{
    // The API's default is "nothing enabled"; the reference SDK's is
    // "everything". Asked through the API type, as an application does.
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    LoggerProviderShim shim{provider};
    const opentelemetry::nostd::shared_ptr<otel_logs::Logger> logger = shim.GetLogger("my.lib");
    constexpr std::int64_t kEventId = 7;

    for (auto level = static_cast<std::uint8_t>(otel_logs::Severity::kInvalid);
         level <= static_cast<std::uint8_t>(otel_logs::Severity::kFatal4);
         ++level)
    {
        const auto severity = static_cast<otel_logs::Severity>(level);
        EXPECT_TRUE(logger->Enabled(severity)) << static_cast<int>(level);
        EXPECT_TRUE(logger->Enabled(severity, kEventId)) << static_cast<int>(level);
        EXPECT_TRUE(logger->Enabled(severity, otel_logs::EventId{kEventId, "event"}))
            << static_cast<int>(level);
    }
}

// ── Observed time ─────────────────────────────────────────────────────────────

TEST(OtelCppLoggerShim, ObservedTimeIsStampedWhenTheRecordIsCreated)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};

    const auto before = std::chrono::system_clock::now();
    auto record = shim.CreateLogRecord();
    const auto after = std::chrono::system_clock::now();
    shim.EmitLogRecord(std::move(record));

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_GE(fake->emitted[0].observed_time, before);
    EXPECT_LE(fake->emitted[0].observed_time, after);
}

// ── Trace correlation ─────────────────────────────────────────────────────────

TEST(OtelCppLoggerShim, RecordCreatedInsideAScopeCarriesTheActiveSpan)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};
    const otel_trace::Scope scope{opentelemetry::nostd::shared_ptr<otel_trace::Span>{
        std::make_shared<otel_trace::DefaultSpan>(MakeContext(0xab))}};

    shim.EmitLogRecord(shim.CreateLogRecord());

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_EQ(fake->emitted[0].trace_id.ToHex(), "abababababababababababababababab");
    EXPECT_EQ(fake->emitted[0].span_id.ToHex(), "abababababababab");
    EXPECT_TRUE(fake->emitted[0].trace_flags.IsSampled());
}

TEST(OtelCppLoggerShim, ExplicitIdsOverrideTheActiveSpan)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};
    const otel_trace::Scope scope{opentelemetry::nostd::shared_ptr<otel_trace::Span>{
        std::make_shared<otel_trace::DefaultSpan>(MakeContext(0xab))}};
    const auto explicit_context = MakeContext(0xcd);

    auto record = shim.CreateLogRecord();
    record->SetTraceId(explicit_context.trace_id());
    record->SetSpanId(explicit_context.span_id());
    shim.EmitLogRecord(std::move(record));

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_EQ(fake->emitted[0].trace_id.ToHex(), "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd");
    EXPECT_EQ(fake->emitted[0].span_id.ToHex(), "cdcdcdcdcdcdcdcd");
}

TEST(OtelCppLoggerShim, ANullSpanInTheContextIsNoTraceContext)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};
    const otel_trace::Scope scope{opentelemetry::nostd::shared_ptr<otel_trace::Span>{}};

    shim.EmitLogRecord(shim.CreateLogRecord());

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_FALSE(fake->emitted[0].trace_id.IsValid());
}

TEST(OtelCppLoggerShim, RecordCreatedOutsideAnyScopeHasNoTraceContext)
{
    auto fake = std::make_shared<microtel::testing::FakeLogger>();
    LoggerShim shim{"my.scope", fake};

    shim.EmitLogRecord(shim.CreateLogRecord());

    ASSERT_EQ(fake->emitted.size(), 1U);
    EXPECT_FALSE(fake->emitted[0].trace_id.IsValid());
    EXPECT_FALSE(fake->emitted[0].span_id.IsValid());
}

// ── LoggerProviderShim ────────────────────────────────────────────────────────

TEST(OtelCppLoggerProviderShim, NameDefaultsToLoggerNameWhenUnset)
{
    // Matches the reference SDK (logger_provider.cc): `if (name.empty())
    // name = logger_name;` — the common single-argument call site
    // `GetLogger("my.lib")` must produce a logger scoped "my.lib", not "".
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    LoggerProviderShim shim{provider};

    auto logger = shim.GetLogger("my.lib");

    ASSERT_EQ(provider->logger_requests.size(), 1U);
    EXPECT_EQ(provider->logger_requests[0].name, "my.lib");
    EXPECT_EQ(logger->GetName(), "my.lib");
}

TEST(OtelCppLoggerProviderShim, ExplicitNameOverridesLoggerName)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();
    LoggerProviderShim shim{provider};

    auto logger = shim.GetLogger("legacy-id", "my.lib", "2.0");

    ASSERT_EQ(provider->logger_requests.size(), 1U);
    EXPECT_EQ(provider->logger_requests[0].name, "my.lib");
    EXPECT_EQ(provider->logger_requests[0].version, "2.0");
}

TEST(OtelCppLoggerProviderShim, GlobalRegistrationRoutesOtelApiCallsToMicrotel)
{
    auto provider = std::make_shared<microtel::testing::FakeProvider>();

    otel_logs::Provider::SetLoggerProvider(
        microtel::adapters::otelcpp::MakeLoggerProvider(provider));

    // Pure otel-cpp application code from here on.
    auto logger = otel_logs::Provider::GetLoggerProvider()->GetLogger("app.logs");
    auto record = logger->CreateLogRecord();
    record->SetBody(opentelemetry::common::AttributeValue{"started"});
    logger->EmitLogRecord(std::move(record));

    ASSERT_EQ(provider->logger_requests.size(), 1U);
    EXPECT_EQ(provider->logger_requests[0].name, "app.logs");
    ASSERT_EQ(provider->logger->emitted.size(), 1U);
    EXPECT_EQ(std::get<std::string>(provider->logger->emitted[0].body), "started");

    // Restore the noop default so no other test observes this global.
    otel_logs::Provider::SetLoggerProvider(
        opentelemetry::nostd::shared_ptr<otel_logs::LoggerProvider>{
            std::make_shared<otel_logs::NoopLoggerProvider>()});
}

TEST(OtelCppLoggerProviderShim, LoggerOutlivesProviderAndShim_RecordIsDroppedAndCounted)
{
    microtel::testing::LogBridgeHarness h;
    std::shared_ptr<microtel::Provider> provider = std::move(h.provider);
    auto shim = std::make_unique<LoggerProviderShim>(provider);
    auto logger = shim->GetLogger("app.logs");
    const auto drops_before = h.PostShutdownDrops();

    // issue #417: the otel-cpp Logger is all that is left holding the pipeline.
    shim.reset();
    provider.reset();
    auto record = logger->CreateLogRecord();
    record->SetBody(opentelemetry::common::AttributeValue{"after the provider"});
    logger->EmitLogRecord(std::move(record));

    EXPECT_EQ(h.PostShutdownDrops(), drops_before + 1);
}

}  // namespace
