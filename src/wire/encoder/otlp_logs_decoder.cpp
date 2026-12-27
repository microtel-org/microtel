// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/ (CLAUDE.md rule 13,
// docs/memory-model.md §3.1). The logs half of the leaf receiver's decoding
// (ICP 0050): nothing upb-typed leaves this file.

#include "otlp_logs_decoder.hpp"

#include "common/saturating.hpp"
#include "wire/encoder/upb_decode.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb_minitable.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "upb/base/upcast.h"
#include "upb/mem/arena.h"
#include "upb/wire/decode.h"
#pragma GCC diagnostic pop

#include "microtel/expected.hpp"
#include "microtel/internal/otlp_logs_decoder.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/log_record.hpp"
#include "microtel/trace.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace microtel::wire
{
namespace
{

using upb_decode::ConvertAttributes;
using upb_decode::ConvertValue;
using upb_decode::CountingArena;
using upb_decode::FailureFor;
using upb_decode::ToId;
using upb_decode::ToString;
using upb_decode::ToTime;
using upb_decode::UpbAnyValue;
using upb_decode::UpbKV;
using UpbResLog = opentelemetry_proto_logs_v1_ResourceLogs;
using UpbScopeLog = opentelemetry_proto_logs_v1_ScopeLogs;
using UpbLogRec = opentelemetry_proto_logs_v1_LogRecord;
using UpbRequest = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest;

constexpr auto kMaxSeverity = static_cast<std::int32_t>(SeverityNumber::Fatal4);
constexpr std::uint32_t kTraceFlagsMask = 0xFFU;

/// Times, severity, ids and flags. False for what no `LogRecord` can hold,
/// which refuses the payload whatever the record's body is.
bool ConvertHeader(const UpbLogRec* lr, LogRecord& rec) noexcept
{
    const auto time = ToTime(opentelemetry_proto_logs_v1_LogRecord_time_unix_nano(lr));
    const auto observed = ToTime(opentelemetry_proto_logs_v1_LogRecord_observed_time_unix_nano(lr));
    const std::int32_t severity = opentelemetry_proto_logs_v1_LogRecord_severity_number(lr);
    const upb_StringView trace = opentelemetry_proto_logs_v1_LogRecord_trace_id(lr);
    const upb_StringView span = opentelemetry_proto_logs_v1_LogRecord_span_id(lr);
    const auto trace_id = ToId<TraceId>(trace);
    const auto span_id = ToId<SpanId>(span);
    if (!time || !observed || severity < 0 || severity > kMaxSeverity ||
        (trace.size != 0 && !trace_id) || (span.size != 0 && !span_id))
    {
        return false;
    }
    rec.time = *time;
    rec.observed_time = *observed;
    rec.severity_number = static_cast<SeverityNumber>(severity);
    rec.trace_id = trace_id.value_or(TraceId{});
    rec.span_id = span_id.value_or(SpanId{});
    rec.trace_flags = TraceFlags{static_cast<std::uint8_t>(
        opentelemetry_proto_logs_v1_LogRecord_flags(lr) & kTraceFlagsMask)};
    return true;
}

/// Whether @p body carries a value. OTLP's empty AnyValue does not, nor does
/// `string_value_strindex`, which its schema says to treat as absent outside
/// profiles.
bool HasValue(const UpbAnyValue* body) noexcept
{
    if (body == nullptr)
    {
        return false;
    }
    const auto kind = opentelemetry_proto_common_v1_AnyValue_value_case(body);
    return kind != opentelemetry_proto_common_v1_AnyValue_value_NOT_SET &&
           kind != opentelemetry_proto_common_v1_AnyValue_value_string_value_strindex;
}

/// The record's body, counted in @p out when it is not a string.
/// @return false, counted too, when `LogRecord` cannot hold it.
bool ConvertBody(const UpbLogRec* lr, LogRecord& rec, internal::DecodedResourceLogs& out)
{
    const UpbAnyValue* const body = opentelemetry_proto_logs_v1_LogRecord_body(lr);
    if (!HasValue(body))
    {
        ++out.non_string_bodies;
        return true;
    }
    if (opentelemetry_proto_common_v1_AnyValue_value_case(body) !=
        opentelemetry_proto_common_v1_AnyValue_value_string_value)
    {
        ++out.non_string_bodies;
    }
    auto value = ConvertValue(body);
    if (!value.has_value())
    {
        ++out.unrepresentable_bodies;
        return false;
    }
    rec.body = std::move(*value);
    return true;
}

/// What only a kept record needs: its strings and attributes.
void ConvertRest(const UpbLogRec* lr, LogRecord& rec, internal::DecodedResourceLogs& out)
{
    rec.severity_text = ToString(opentelemetry_proto_logs_v1_LogRecord_severity_text(lr));
    rec.event_name = ToString(opentelemetry_proto_logs_v1_LogRecord_event_name(lr));
    std::size_t n = 0;
    const UpbKV* const* attrs = opentelemetry_proto_logs_v1_LogRecord_attributes(lr, &n);
    const std::uint64_t dropped = ConvertAttributes(attrs, n, rec.attributes);
    out.dropped_log_attributes += dropped;
    constexpr std::uint64_t kMaxCount = std::numeric_limits<std::uint32_t>::max();
    rec.dropped_attributes_count =
        common::SaturatingAdd(opentelemetry_proto_logs_v1_LogRecord_dropped_attributes_count(lr),
                              static_cast<std::uint32_t>(std::min(dropped, kMaxCount)));
}

bool ConvertScopeLogs(const UpbScopeLog* sl, internal::DecodedResourceLogs& out)
{
    internal::DecodedScopeLogs scope_logs;
    if (const auto* const scope = opentelemetry_proto_logs_v1_ScopeLogs_scope(sl); scope != nullptr)
    {
        scope_logs.scope.name =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_name(scope));
        scope_logs.scope.version =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_version(scope));
    }
    scope_logs.scope.schema_url = ToString(opentelemetry_proto_logs_v1_ScopeLogs_schema_url(sl));
    std::size_t n = 0;
    const UpbLogRec* const* records = opentelemetry_proto_logs_v1_ScopeLogs_log_records(sl, &n);
    scope_logs.records.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        LogRecord rec;
        if (!ConvertHeader(records[i], rec))
        {
            return false;
        }
        constexpr std::chrono::system_clock::time_point kUnset{};
        if (rec.time == kUnset && rec.observed_time == kUnset)
        {
            ++out.timeless_records;
        }
        if (!ConvertBody(records[i], rec, out))
        {
            continue;
        }
        ConvertRest(records[i], rec, out);
        scope_logs.records.push_back(std::move(rec));
    }
    if (!scope_logs.records.empty())
    {
        out.scopes.push_back(std::move(scope_logs));
    }
    return true;
}

bool ConvertResourceLogs(const UpbResLog* rl, internal::DecodedResourceLogs& out)
{
    if (const auto* const res = opentelemetry_proto_logs_v1_ResourceLogs_resource(rl);
        res != nullptr)
    {
        std::size_t n_attrs = 0;
        const UpbKV* const* attrs =
            opentelemetry_proto_resource_v1_Resource_attributes(res, &n_attrs);
        out.dropped_resource_attributes += ConvertAttributes(attrs, n_attrs, out.resource);
    }
    std::size_t n = 0;
    const UpbScopeLog* const* scopes = opentelemetry_proto_logs_v1_ResourceLogs_scope_logs(rl, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!ConvertScopeLogs(scopes[i], out))
        {
            return false;
        }
    }
    return true;
}

/// Log records across the whole request, counted before anything is copied
/// out.
std::size_t CountRecords(const UpbResLog* const* rls, std::size_t n_rl) noexcept
{
    std::size_t total = 0;
    for (std::size_t i = 0; i < n_rl; ++i)
    {
        std::size_t n_sl = 0;
        const UpbScopeLog* const* scopes =
            opentelemetry_proto_logs_v1_ResourceLogs_scope_logs(rls[i], &n_sl);
        for (std::size_t j = 0; j < n_sl; ++j)
        {
            std::size_t n = 0;
            (void)opentelemetry_proto_logs_v1_ScopeLogs_log_records(scopes[j], &n);
            total += n;
        }
    }
    return total;
}

/// The body of `Decode`, in an arena the caller owns and can inspect after.
Expected<std::vector<internal::DecodedResourceLogs>, internal::DecodeFailure> DecodeInArena(
    const CountingArena& arena,
    std::span<const std::byte> payload,
    const internal::LogsDecodeLimits& limits)
{
    UpbRequest* const req =
        arena.Get() == nullptr
            ? nullptr
            : opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_new(arena.Get());
    if (req == nullptr)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    const upb_DecodeStatus status =
        upb_Decode(reinterpret_cast<const char*>(payload.data()),
                   payload.size(),
                   UPB_UPCAST(req),
                   &opentelemetry__proto__collector__logs__v1__ExportLogsServiceRequest_msg_init,
                   nullptr,
                   static_cast<int>(upb_DecodeOptions_MaxDepth(limits.max_depth)),
                   arena.Get());
    if (status != kUpb_DecodeStatus_Ok)
    {
        return make_unexpected(FailureFor(status));
    }

    std::size_t n_rl = 0;
    const UpbResLog* const* rls =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_resource_logs(req, &n_rl);
    // Each ResourceLogs is stored, records or not, so their number is bounded
    // too: an empty one is two bytes on the wire. A scope with no record is not
    // stored, so the record limit bounds those.
    if (n_rl > limits.max_records || CountRecords(rls, n_rl) > limits.max_records)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    std::vector<internal::DecodedResourceLogs> out(n_rl);
    for (std::size_t i = 0; i < n_rl; ++i)
    {
        if (!ConvertResourceLogs(rls[i], out[i]))
        {
            return make_unexpected(internal::DecodeFailure::Malformed);
        }
    }
    return out;
}

}  // namespace

OtlpLogsDecoder::OtlpLogsDecoder(ArenaStats* observe) noexcept : m_observe(observe) {}

Expected<std::vector<internal::DecodedResourceLogs>, internal::DecodeFailure>
OtlpLogsDecoder::Decode(std::span<const std::byte> payload,
                        const internal::LogsDecodeLimits& limits) const
{
    const CountingArena arena{limits.max_arena_bytes};
    auto result = DecodeInArena(arena, payload, limits);
    if (m_observe != nullptr)
    {
        *m_observe = ArenaStats{.used = arena.Used(), .cap = limits.max_arena_bytes};
    }
    return result;
}

}  // namespace microtel::wire
