// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// OtlpLogsDecoder (docs/leaf-metrics-logs-design.md §4.1; ICP 0050): the upb
// decoder behind the leaf receiver's logs ingest. Well-formed payloads come
// from the real OtlpEncoder, so a round trip checks the two agree, and from
// the leaf's own golden vectors; shapes the encoder cannot produce (structured
// bodies, bad ids and severities, an empty body) are built with upb directly,
// which tests may include.

#include "wire/encoder/otlp_logs_decoder.hpp"

#include "sdk/leaf_logs.hpp"
#include "wire/encoder/otlp_encoder.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "upb/mem/arena.h"
#pragma GCC diagnostic pop

#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"
#include "microtel/trace.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mts = microtel::sdk;
namespace mtw = microtel::wire;

namespace
{

#if defined(__SANITIZE_ADDRESS__)
constexpr bool kAddressSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
constexpr bool kAddressSanitizer = true;
#else
constexpr bool kAddressSanitizer = false;
#endif
#else
constexpr bool kAddressSanitizer = false;
#endif

constexpr mti::LogsDecodeLimits kGenerous{
    .max_records = 100000, .max_depth = 16, .max_arena_bytes = std::size_t{1} << 24U};

std::chrono::system_clock::time_point Ns(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{std::chrono::nanoseconds{ns}};
}

std::vector<std::byte> Encode(std::vector<mt::LogRecord> records,
                              std::vector<mt::KeyValue> resource = {})
{
    const mti::LogBatchHandle batch{
        std::move(records),
        std::make_shared<const mt::Resource>(std::move(resource)),
        mti::InstrumentationScope{.name = "leaf-lib", .version = "0.1"}};
    mtw::OtlpEncoder encoder;
    const auto payload = encoder.Encode(batch);
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

mt::LogRecord Record(mt::AttributeValue body, std::vector<mt::KeyValue> attrs = {})
{
    mt::LogRecord rec;
    rec.time = Ns(100);
    rec.observed_time = Ns(200);
    rec.severity_number = mt::SeverityNumber::Info;
    rec.body = std::move(body);
    rec.attributes = std::move(attrs);
    return rec;
}

using Decoded = mt::Expected<std::vector<mti::DecodedResourceLogs>, mti::DecodeFailure>;

Decoded Decode(const std::vector<std::byte>& bytes, const mti::LogsDecodeLimits& limits = kGenerous)
{
    const mtw::OtlpLogsDecoder decoder;
    return decoder.Decode(bytes, limits);
}

mti::DecodeFailure FailureOf(const std::vector<std::byte>& bytes,
                             const mti::LogsDecodeLimits& limits = kGenerous)
{
    const auto r = Decode(bytes, limits);
    EXPECT_FALSE(r.has_value());
    return r.has_value() ? mti::DecodeFailure::Malformed : r.error();
}

// ---------------------------------------------------------------------------
// upb builders for shapes the encoder never emits
// ---------------------------------------------------------------------------

using UpbLogRec = opentelemetry_proto_logs_v1_LogRecord;
using UpbResource = opentelemetry_proto_resource_v1_Resource;
using UpbAnyValue = opentelemetry_proto_common_v1_AnyValue;

upb_StringView View(const char* s)
{
    return upb_StringView_FromString(s);
}

std::vector<std::byte> ToBytes(const char* buf, std::size_t len)
{
    std::vector<std::byte> out(len);
    for (std::size_t i = 0; i < len; ++i)
    {
        out[i] = static_cast<std::byte>(buf[i]);
    }
    return out;
}

/// Builds a one-record request with upb, its observed time set, and hands the
/// record and Resource to @p mutate before serialising.
std::vector<std::byte> Build(
    const std::function<void(UpbLogRec*, UpbResource*, upb_Arena*)>& mutate)
{
    upb_Arena* const arena = upb_Arena_New();
    auto* const req = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_new(arena);
    auto* const rl =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_add_resource_logs(req,
                                                                                         arena);
    auto* const res = opentelemetry_proto_logs_v1_ResourceLogs_mutable_resource(rl, arena);
    auto* const sl = opentelemetry_proto_logs_v1_ResourceLogs_add_scope_logs(rl, arena);
    auto* const rec = opentelemetry_proto_logs_v1_ScopeLogs_add_log_records(sl, arena);
    opentelemetry_proto_logs_v1_LogRecord_set_observed_time_unix_nano(rec, 200);
    mutate(rec, res, arena);
    std::size_t len = 0;
    const char* const buf =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_serialize(req, arena, &len);
    auto out = ToBytes(buf, len);
    upb_Arena_Free(arena);
    return out;
}

UpbAnyValue* Body(UpbLogRec* rec, upb_Arena* arena)
{
    return opentelemetry_proto_logs_v1_LogRecord_mutable_body(rec, arena);
}

void SetKvlistBody(UpbLogRec* rec, upb_Arena* arena)
{
    (void)opentelemetry_proto_common_v1_AnyValue_mutable_kvlist_value(Body(rec, arena), arena);
}

void AddKvlist(opentelemetry_proto_common_v1_KeyValue* kv, upb_Arena* arena)
{
    opentelemetry_proto_common_v1_KeyValue_set_key(kv, View("nested"));
    auto* const v = opentelemetry_proto_common_v1_KeyValue_mutable_value(kv, arena);
    (void)opentelemetry_proto_common_v1_AnyValue_mutable_kvlist_value(v, arena);
}

/// The one ResourceLogs @p mutate's record decodes to.
mti::DecodedResourceLogs DecodeOne(
    const std::function<void(UpbLogRec*, UpbResource*, upb_Arena*)>& mutate)
{
    auto r = Decode(Build(mutate));
    EXPECT_TRUE(r.has_value());
    if (!r.has_value() || r->size() != 1)
    {
        return {};
    }
    return std::move(r->front());
}

std::vector<std::byte> ReadFile(const std::filesystem::path& path)
{
    const std::ifstream in{path, std::ios::binary};
    const std::vector<char> chars{std::istreambuf_iterator<char>{in.rdbuf()},
                                  std::istreambuf_iterator<char>{}};
    return ToBytes(chars.data(), chars.size());
}

// ---------------------------------------------------------------------------
// Round trips
// ---------------------------------------------------------------------------

TEST(OtlpLogsDecoderTest, ARecordRoundTripsThroughTheEncoder)
{
    mt::TraceId::Bytes t{};
    t.fill(0x11);
    mt::SpanId::Bytes s{};
    s.fill(0x22);
    auto rec = Record(std::string{"door open"}, {{.key = "zone", .value = std::int64_t{4}}});
    rec.severity_number = mt::SeverityNumber::Fatal4;
    rec.severity_text = "PANIC";
    rec.event_name = "door";
    rec.dropped_attributes_count = 3;
    rec.trace_id = mt::TraceId{t};
    rec.span_id = mt::SpanId{s};
    rec.trace_flags = mt::TraceFlags{mt::TraceFlags::kSampled};
    const auto r = Decode(Encode({rec},
                                 {{.key = "service.name", .value = "leaf"},
                                  {.key = "microtel.leaf.proto", .value = std::int64_t{2}}}));
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->size(), 1U);
    const auto& rl = r->front();
    ASSERT_EQ(rl.resource.size(), 2U);
    EXPECT_EQ(rl.resource[1].key, "microtel.leaf.proto");
    ASSERT_EQ(rl.scopes.size(), 1U);
    EXPECT_EQ(rl.scopes[0].scope.name, "leaf-lib");
    EXPECT_EQ(rl.scopes[0].scope.version, "0.1");
    ASSERT_EQ(rl.scopes[0].records.size(), 1U);
    const auto& got = rl.scopes[0].records[0];
    EXPECT_EQ(got.time, Ns(100));
    EXPECT_EQ(got.observed_time, Ns(200));
    EXPECT_EQ(got.severity_number, mt::SeverityNumber::Fatal4);
    EXPECT_EQ(got.severity_text, "PANIC");
    EXPECT_EQ(got.event_name, "door");
    EXPECT_EQ(got.body, mt::AttributeValue{std::string{"door open"}});
    ASSERT_EQ(got.attributes.size(), 1U);
    EXPECT_EQ(got.attributes[0].key, "zone");
    EXPECT_EQ(got.dropped_attributes_count, 3U);
    EXPECT_EQ(got.trace_id.AsBytes(), t);
    EXPECT_EQ(got.span_id.AsBytes(), s);
    EXPECT_EQ(got.trace_flags.AsByte(), mt::TraceFlags::kSampled);
    EXPECT_EQ(rl.non_string_bodies, 0U);
    EXPECT_EQ(rl.timeless_records, 0U);
    EXPECT_EQ(rl.dropped_log_attributes, 0U);
}

TEST(OtlpLogsDecoderTest, ScalarAndArrayBodiesRoundTripAndAreNotStrings)
{
    const std::vector<mt::AttributeValue> bodies{std::int64_t{-7},
                                                 2.5,
                                                 true,
                                                 std::vector<std::string>{"a", "b"},
                                                 std::vector<double>{1.0, 2.0}};
    std::vector<mt::LogRecord> records;
    records.reserve(bodies.size());
    for (const auto& body : bodies)
    {
        records.push_back(Record(body));
    }
    const auto r = Decode(Encode(records));
    ASSERT_TRUE(r.has_value());
    const auto& got = r->front().scopes.front().records;
    ASSERT_EQ(got.size(), bodies.size());
    for (std::size_t i = 0; i < bodies.size(); ++i)
    {
        EXPECT_EQ(got[i].body, bodies[i]) << i;
    }
    EXPECT_EQ(r->front().non_string_bodies, bodies.size());
    EXPECT_EQ(r->front().unrepresentable_bodies, 0U);
}

TEST(OtlpLogsDecoderTest, TheScopesSchemaUrlIsKept)
{
    upb_Arena* const arena = upb_Arena_New();
    auto* const req = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_new(arena);
    auto* const rl =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_add_resource_logs(req,
                                                                                         arena);
    auto* const sl = opentelemetry_proto_logs_v1_ResourceLogs_add_scope_logs(rl, arena);
    opentelemetry_proto_logs_v1_ScopeLogs_set_schema_url(sl, View("s://x"));
    (void)opentelemetry_proto_logs_v1_ScopeLogs_add_log_records(sl, arena);
    std::size_t len = 0;
    const char* const buf =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_serialize(req, arena, &len);
    const auto bytes = ToBytes(buf, len);
    upb_Arena_Free(arena);
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->front().scopes.at(0).scope.schema_url, "s://x");
}

// ---------------------------------------------------------------------------
// Bodies LogRecord cannot hold, or that hold nothing
// ---------------------------------------------------------------------------

TEST(OtlpLogsDecoderTest, AStructuredBodyIsSkippedAndCounted)
{
    const auto rl = DecodeOne([](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
                              { SetKvlistBody(rec, arena); });
    EXPECT_TRUE(rl.scopes.empty()) << "a scope left with no record is not stored";
    EXPECT_EQ(rl.unrepresentable_bodies, 1U);
    EXPECT_EQ(rl.non_string_bodies, 1U);
    EXPECT_EQ(rl.timeless_records, 0U);
}

TEST(OtlpLogsDecoderTest, AnArrayOfBytesBodyIsSkippedAndCounted)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        {
            auto* const arr =
                opentelemetry_proto_common_v1_AnyValue_mutable_array_value(Body(rec, arena), arena);
            opentelemetry_proto_common_v1_AnyValue_set_bytes_value(
                opentelemetry_proto_common_v1_ArrayValue_add_values(arr, arena), View("b"));
        });
    EXPECT_TRUE(rl.scopes.empty()) << "a scope left with no record is not stored";
    EXPECT_EQ(rl.unrepresentable_bodies, 1U);
}

TEST(OtlpLogsDecoderTest, ABytesBodyBecomesHexAndIsNotCountedAsAString)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena) {
            opentelemetry_proto_common_v1_AnyValue_set_bytes_value(Body(rec, arena), View("\xff"));
        });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_EQ(rl.scopes[0].records[0].body, mt::AttributeValue{std::string{"ff"}});
    EXPECT_EQ(rl.non_string_bodies, 1U);
    EXPECT_EQ(rl.unrepresentable_bodies, 0U);
}

// OTLP: an AnyValue with no value is "empty", and string_value_strindex is to
// be treated as absent outside profiles. Both are the record with no body.
TEST(OtlpLogsDecoderTest, AnAbsentAndAnEmptyBodyAreBothNoBody)
{
    const std::vector<std::function<void(UpbLogRec*, UpbResource*, upb_Arena*)>> shapes{
        [](UpbLogRec*, UpbResource*, upb_Arena*) {},
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena) { (void)Body(rec, arena); },
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        { opentelemetry_proto_common_v1_AnyValue_set_string_value_strindex(Body(rec, arena), 1); },
    };
    for (const auto& shape : shapes)
    {
        const auto rl = DecodeOne(shape);
        ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
        EXPECT_EQ(rl.scopes[0].records[0].body, mt::LogRecord{}.body);
        EXPECT_EQ(rl.non_string_bodies, 1U);
        EXPECT_EQ(rl.unrepresentable_bodies, 0U);
    }
}

TEST(OtlpLogsDecoderTest, AnEmptyStringBodyIsAString)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        { opentelemetry_proto_common_v1_AnyValue_set_string_value(Body(rec, arena), View("")); });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_EQ(rl.scopes[0].records[0].body, mt::AttributeValue{std::string{}});
    EXPECT_EQ(rl.non_string_bodies, 0U);
}

// ---------------------------------------------------------------------------
// Times, severity and ids: checked on every record, whatever its body
// ---------------------------------------------------------------------------

TEST(OtlpLogsDecoderTest, ARecordWithABadHeaderIsMalformedWhateverItsBody)
{
    using Set = void (*)(UpbLogRec*);
    constexpr auto kPastRange = std::numeric_limits<std::uint64_t>::max();
    const std::vector<std::pair<const char*, Set>> bad{
        {"severity 25",
         [](UpbLogRec* r) { opentelemetry_proto_logs_v1_LogRecord_set_severity_number(r, 25); }},
        {"severity -1",
         [](UpbLogRec* r) { opentelemetry_proto_logs_v1_LogRecord_set_severity_number(r, -1); }},
        {"trace id of 3 bytes",
         [](UpbLogRec* r) { opentelemetry_proto_logs_v1_LogRecord_set_trace_id(r, View("abc")); }},
        {"span id of 3 bytes",
         [](UpbLogRec* r) { opentelemetry_proto_logs_v1_LogRecord_set_span_id(r, View("abc")); }},
        {"time",
         [](UpbLogRec* r)
         { opentelemetry_proto_logs_v1_LogRecord_set_time_unix_nano(r, kPastRange); }},
        {"observed time",
         [](UpbLogRec* r)
         { opentelemetry_proto_logs_v1_LogRecord_set_observed_time_unix_nano(r, kPastRange); }},
    };
    for (const auto& [what, set] : bad)
    {
        const auto plain = Build([set](UpbLogRec* rec, UpbResource*, upb_Arena*) { set(rec); });
        EXPECT_EQ(FailureOf(plain), mti::DecodeFailure::Malformed) << what;
        const auto structured = Build(
            [set](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
            {
                set(rec);
                SetKvlistBody(rec, arena);
            });
        EXPECT_EQ(FailureOf(structured), mti::DecodeFailure::Malformed)
            << what << ", structured body";
    }
}

TEST(OtlpLogsDecoderTest, AnAllZeroIdIsAbsent)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena*)
        {
            static constexpr char kZeros[16] = {};
            opentelemetry_proto_logs_v1_LogRecord_set_trace_id(
                rec, upb_StringView_FromDataAndSize(kZeros, 16));
            opentelemetry_proto_logs_v1_LogRecord_set_span_id(
                rec, upb_StringView_FromDataAndSize(kZeros, 8));
        });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_FALSE(rl.scopes[0].records[0].trace_id.IsValid());
    EXPECT_FALSE(rl.scopes[0].records[0].span_id.IsValid());
}

TEST(OtlpLogsDecoderTest, OnlyTheLowEightFlagBitsAreKept)
{
    const auto rl = DecodeOne([](UpbLogRec* rec, UpbResource*, upb_Arena*)
                              { opentelemetry_proto_logs_v1_LogRecord_set_flags(rec, 0x301); });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_EQ(rl.scopes[0].records[0].trace_flags.AsByte(), 0x01);
}

TEST(OtlpLogsDecoderTest, ATimelessRecordIsCountedEvenWhenItsBodySkipsIt)
{
    const auto unset = [](UpbLogRec* rec)
    { opentelemetry_proto_logs_v1_LogRecord_set_observed_time_unix_nano(rec, 0); };
    const auto plain = DecodeOne([unset](UpbLogRec* rec, UpbResource*, upb_Arena*) { unset(rec); });
    EXPECT_EQ(plain.timeless_records, 1U);
    const auto structured = DecodeOne(
        [unset](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        {
            unset(rec);
            SetKvlistBody(rec, arena);
        });
    EXPECT_EQ(structured.timeless_records, 1U);
    EXPECT_EQ(DecodeOne(
                  [unset](UpbLogRec* rec, UpbResource*, upb_Arena*)
                  {
                      unset(rec);
                      opentelemetry_proto_logs_v1_LogRecord_set_time_unix_nano(rec, 1);
                  })
                  .timeless_records,
              0U);
}

// The three OTLP requests share field numbers. A metric can fill neither of a
// log record's time fields, so every "record" it decodes to is timeless.
TEST(OtlpLogsDecoderTest, AMetricsRequestDecodesToTimelessRecordsOnly)
{
    upb_Arena* const arena = upb_Arena_New();
    auto* const req =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_new(arena);
    auto* const rm =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_add_resource_metrics(
            req, arena);
    auto* const sm = opentelemetry_proto_metrics_v1_ResourceMetrics_add_scope_metrics(rm, arena);
    auto* const gauge = opentelemetry_proto_metrics_v1_ScopeMetrics_add_metrics(sm, arena);
    opentelemetry_proto_metrics_v1_Metric_set_name(gauge, View("temp"));
    (void)opentelemetry_proto_metrics_v1_Metric_mutable_gauge(gauge, arena);
    auto* const sum = opentelemetry_proto_metrics_v1_ScopeMetrics_add_metrics(sm, arena);
    (void)opentelemetry_proto_metrics_v1_Metric_mutable_sum(sum, arena);
    std::size_t len = 0;
    const char* const buf =
        opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_serialize(
            req, arena, &len);
    const auto bytes = ToBytes(buf, len);
    upb_Arena_Free(arena);
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->front().timeless_records, 2U);
}

// ---------------------------------------------------------------------------
// Attributes
// ---------------------------------------------------------------------------

TEST(OtlpLogsDecoderTest, AnUnrepresentableAttributeIsDroppedAndAddedToTheRecordsCount)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource* res, upb_Arena* arena)
        {
            opentelemetry_proto_logs_v1_LogRecord_set_dropped_attributes_count(rec, 2);
            AddKvlist(opentelemetry_proto_logs_v1_LogRecord_add_attributes(rec, arena), arena);
            AddKvlist(opentelemetry_proto_resource_v1_Resource_add_attributes(res, arena), arena);
        });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_TRUE(rl.scopes[0].records[0].attributes.empty());
    EXPECT_EQ(rl.scopes[0].records[0].dropped_attributes_count, 3U);
    EXPECT_EQ(rl.dropped_log_attributes, 1U);
    EXPECT_EQ(rl.dropped_resource_attributes, 1U);
}

TEST(OtlpLogsDecoderTest, TheDroppedAttributesCountSaturates)
{
    constexpr auto kMax = std::numeric_limits<std::uint32_t>::max();
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        {
            opentelemetry_proto_logs_v1_LogRecord_set_dropped_attributes_count(rec, kMax);
            AddKvlist(opentelemetry_proto_logs_v1_LogRecord_add_attributes(rec, arena), arena);
        });
    ASSERT_EQ(rl.scopes.at(0).records.size(), 1U);
    EXPECT_EQ(rl.scopes[0].records[0].dropped_attributes_count, kMax);
}

TEST(OtlpLogsDecoderTest, ASkippedRecordsAttributesAreNotCounted)
{
    const auto rl = DecodeOne(
        [](UpbLogRec* rec, UpbResource*, upb_Arena* arena)
        {
            SetKvlistBody(rec, arena);
            AddKvlist(opentelemetry_proto_logs_v1_LogRecord_add_attributes(rec, arena), arena);
        });
    EXPECT_EQ(rl.unrepresentable_bodies, 1U);
    EXPECT_EQ(rl.dropped_log_attributes, 0U);
}

// ---------------------------------------------------------------------------
// Limits and garbage
// ---------------------------------------------------------------------------

TEST(OtlpLogsDecoderTest, GarbageAndInvalidUtf8AreMalformed)
{
    EXPECT_EQ(FailureOf({std::byte{0xFF}, std::byte{0xFF}, std::byte{0x01}}),
              mti::DecodeFailure::Malformed);
    const auto bytes = Encode({Record(std::string{"\xff"})});
    EXPECT_EQ(FailureOf(bytes), mti::DecodeFailure::Malformed);
}

TEST(OtlpLogsDecoderTest, RecordsBeyondTheLimitAreTooLargeSkippedOnesIncluded)
{
    const auto two = Encode({Record(std::string{"a"}), Record(std::string{"b"})});
    EXPECT_TRUE(
        Decode(two, {.max_records = 2, .max_depth = 16, .max_arena_bytes = 1U << 20U}).has_value());
    EXPECT_EQ(FailureOf(two, {.max_records = 1, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
    const auto skipped =
        Build([](UpbLogRec* rec, UpbResource*, upb_Arena* arena) { SetKvlistBody(rec, arena); });
    EXPECT_EQ(FailureOf(skipped, {.max_records = 0, .max_depth = 16, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
}

/// @p n empty submessages of field @p field, two bytes each.
std::vector<std::byte> EmptySubmessages(std::size_t n, std::uint8_t field)
{
    constexpr std::uint8_t kLengthDelimited = 2;
    std::vector<std::byte> out;
    out.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i)
    {
        out.push_back(static_cast<std::byte>((field << 3U) | kLengthDelimited));
        out.push_back(std::byte{0});
    }
    return out;
}

// An empty ResourceLogs is two bytes on the wire and far more decoded.
TEST(OtlpLogsDecoderTest, ResourceLogsBeyondTheRecordLimitAreTooLarge)
{
    constexpr mti::LogsDecodeLimits kFour{
        .max_records = 4, .max_depth = 16, .max_arena_bytes = 1U << 24U};
    const auto four = Decode(EmptySubmessages(4, 1), kFour);
    ASSERT_TRUE(four.has_value());
    EXPECT_EQ(four->size(), 4U);
    EXPECT_EQ(FailureOf(EmptySubmessages(5, 1), kFour), mti::DecodeFailure::TooLarge);
    EXPECT_EQ(FailureOf(EmptySubmessages(13000, 1), kFour), mti::DecodeFailure::TooLarge);
}

TEST(OtlpLogsDecoderTest, EmptyScopeLogsAreNotStored)
{
    // One ResourceLogs of 60 of them: a length that fits one byte.
    std::vector<std::byte> bytes{std::byte{0x0A}, std::byte{120}};
    const auto scopes = EmptySubmessages(60, 2);
    bytes.insert(bytes.end(), scopes.begin(), scopes.end());
    const auto r = Decode(bytes);
    ASSERT_TRUE(r.has_value());
    ASSERT_EQ(r->size(), 1U);
    EXPECT_TRUE(r->front().scopes.empty());
    EXPECT_EQ(r->front().scopes.capacity(), 0U);
}

TEST(OtlpLogsDecoderTest, TheDepthAndTheArenaCapAreTooLarge)
{
    const auto bytes = Encode({Record(std::string{"a"})});
    EXPECT_EQ(FailureOf(bytes, {.max_records = 10, .max_depth = 2, .max_arena_bytes = 1U << 20U}),
              mti::DecodeFailure::TooLarge);
    EXPECT_EQ(FailureOf(bytes, {.max_records = 10, .max_depth = 16, .max_arena_bytes = 64}),
              mti::DecodeFailure::TooLarge);
}

// ---------------------------------------------------------------------------
// The arena
// ---------------------------------------------------------------------------

/// The arena a decode of @p bytes takes, measured with a generous cap.
std::size_t ArenaUse(const std::vector<std::byte>& bytes)
{
    mtw::OtlpLogsDecoder::ArenaStats stats;
    const mtw::OtlpLogsDecoder decoder{&stats};
    EXPECT_TRUE(decoder.Decode(bytes, kGenerous).has_value());
    return stats.used;
}

/// @p n records as a leaf with no clock sends its smallest: no time, no
/// severity, an empty string body. Six bytes each on the wire.
std::vector<std::byte> MinimalLeafRecords(int n)
{
    auto rec = Record(std::string{});
    rec.time = {};
    rec.observed_time = {};
    rec.severity_number = mt::SeverityNumber::Unspecified;
    return Encode(std::vector<mt::LogRecord>(static_cast<std::size_t>(n), rec));
}

std::vector<std::byte> AttributedRecords(int n, std::size_t attrs_per_record)
{
    std::vector<mt::KeyValue> attrs;
    attrs.reserve(attrs_per_record);
    for (std::size_t a = 0; a < attrs_per_record; ++a)
    {
        attrs.push_back({.key = std::string(1, static_cast<char>('a' + a)), .value = true});
    }
    return Encode(std::vector<mt::LogRecord>(static_cast<std::size_t>(n),
                                             Record(std::string{"ok"}, std::move(attrs))));
}

std::vector<std::byte> ArrayRecords(int n)
{
    return Encode(std::vector<mt::LogRecord>(
        static_cast<std::size_t>(n), Record(std::vector<std::int64_t>{1, 2, 3, 4, 5, 6, 7, 8})));
}

/// The cap of a receiver whose `max_payload_bytes` is exactly @p bytes' size,
/// the tightest one that lets the payload in, with the default record limit.
void ExpectWithinTheReceiversCap(const std::vector<std::byte>& bytes, const std::string& what)
{
    const std::size_t cap = mts::LogsArenaCap(static_cast<std::uint32_t>(bytes.size()), 512);
    const std::size_t used = ArenaUse(bytes);
    EXPECT_LE(used, cap) << what << ": " << bytes.size() << " bytes used " << used << " of arena";
    const mtw::OtlpLogsDecoder decoder;
    EXPECT_TRUE(
        decoder.Decode(bytes, {.max_records = 100000, .max_depth = 16, .max_arena_bytes = cap})
            .has_value())
        << what;
}

TEST(OtlpLogsDecoderTest, TheLeafsGoldenVectorsDecodeWithinTheReceiversArenaCap)
{
    int seen = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator{std::filesystem::path{MICROTEL_LEAF_VECTORS_DIR}})
    {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("logs_") || entry.path().extension() != ".bin")
        {
            continue;
        }
        ++seen;
        const auto bytes = ReadFile(entry.path());
        const auto r = Decode(bytes);
        ASSERT_TRUE(r.has_value()) << name;
        ASSERT_EQ(r->size(), 1U) << name;
        EXPECT_EQ(r->front().non_string_bodies, 0U) << name;
        if (!kAddressSanitizer)
        {
            // upb pads every arena allocation with an ASan guard, so the
            // measured ratio does not hold in an ASan build.
            ExpectWithinTheReceiversCap(bytes, name);
        }
    }
    EXPECT_EQ(seen, 7);
}

TEST(OtlpLogsDecoderTest, TheReceiversArenaCapFitsTheDensestRecords)
{
    if (kAddressSanitizer)
    {
        GTEST_SKIP() << "upb pads every arena allocation with an ASan guard, so the "
                        "measured ratio does not hold in an ASan build";
    }
    for (int n = 1; n <= 512; n += 7)
    {
        const std::string count = std::to_string(n);
        ExpectWithinTheReceiversCap(MinimalLeafRecords(n), count + " minimal leaf records");
        ExpectWithinTheReceiversCap(AttributedRecords(n, 0), count + " records");
        ExpectWithinTheReceiversCap(AttributedRecords(n, 2), count + " records, 2 attributes");
        ExpectWithinTheReceiversCap(AttributedRecords(n, 8), count + " records, 8 attributes");
        ExpectWithinTheReceiversCap(ArrayRecords(n), count + " integer-array bodies");
    }
    // A raised record limit raises the cap with it.
    constexpr std::uint32_t kMany = 10000;
    const auto many = MinimalLeafRecords(kMany);
    EXPECT_LE(ArenaUse(many), mts::LogsArenaCap(static_cast<std::uint32_t>(many.size()), kMany));
}

}  // namespace
