// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Decodes a leaf logs payload (an ExportLogsServiceRequest) with upb into plain
// structs, so tests assert on fields rather than bytes, as leaf_decode.hpp does
// for traces. The upb include needs the rename header, which
// tests/unit/leaf/CMakeLists.txt forces in.

#pragma once

#include "leaf_decode.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"
#pragma GCC diagnostic pop

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace microtel::leaf_test
{

/// One LogRecord. `has_body` says the message was present, `has_string_body`
/// that its string member was set, even to the empty string.
struct DecodedLog
{
    std::uint64_t time = 0;
    std::uint64_t observed_time = 0;
    std::int32_t severity = 0;
    std::string severity_text;
    bool has_body = false;
    bool has_string_body = false;
    std::string body;
    std::vector<DecodedKv> attrs;
    std::uint32_t dropped_attributes = 0;
    std::uint32_t flags = 0;
    std::string trace_id;
    std::string span_id;
    std::string event_name;
};

/// A decoded logs payload: the Resource, the scope and the records.
struct DecodedLogsPayload
{
    std::size_t resource_logs_count = 0;
    std::size_t scope_logs_count = 0;
    bool has_resource = false;
    bool has_scope = false;
    std::vector<DecodedKv> resource;
    std::string scope_name;
    std::string scope_version;
    std::vector<DecodedLog> logs;

    /// The integer value of the resource attribute named `key`, if present.
    [[nodiscard]] std::optional<std::int64_t> ResourceInt(const std::string& key) const
    {
        for (const auto& kv : resource)
        {
            if (kv.key == key)
            {
                return kv.i;
            }
        }
        return std::nullopt;
    }
};

inline DecodedLog DecodeLog(const opentelemetry_proto_logs_v1_LogRecord* r)
{
    DecodedLog out;
    out.time = opentelemetry_proto_logs_v1_LogRecord_time_unix_nano(r);
    out.observed_time = opentelemetry_proto_logs_v1_LogRecord_observed_time_unix_nano(r);
    out.severity = opentelemetry_proto_logs_v1_LogRecord_severity_number(r);
    out.severity_text = ToString(opentelemetry_proto_logs_v1_LogRecord_severity_text(r));
    out.has_body = opentelemetry_proto_logs_v1_LogRecord_has_body(r);
    if (out.has_body)
    {
        const auto* body = opentelemetry_proto_logs_v1_LogRecord_body(r);
        out.has_string_body = opentelemetry_proto_common_v1_AnyValue_has_string_value(body);
        out.body = ToString(opentelemetry_proto_common_v1_AnyValue_string_value(body));
    }
    // The call that sets `n` first: argument evaluation order is unspecified.
    std::size_t n = 0;
    const auto* attrs = opentelemetry_proto_logs_v1_LogRecord_attributes(r, &n);
    out.attrs = DecodeKvs(attrs, n);
    out.dropped_attributes = opentelemetry_proto_logs_v1_LogRecord_dropped_attributes_count(r);
    out.flags = opentelemetry_proto_logs_v1_LogRecord_flags(r);
    out.trace_id = ToString(opentelemetry_proto_logs_v1_LogRecord_trace_id(r));
    out.span_id = ToString(opentelemetry_proto_logs_v1_LogRecord_span_id(r));
    out.event_name = ToString(opentelemetry_proto_logs_v1_LogRecord_event_name(r));
    return out;
}

inline void DecodeScopeLogs(const opentelemetry_proto_logs_v1_ScopeLogs* sl,
                            DecodedLogsPayload& out)
{
    out.has_scope = opentelemetry_proto_logs_v1_ScopeLogs_has_scope(sl);
    if (out.has_scope)
    {
        const auto* sc = opentelemetry_proto_logs_v1_ScopeLogs_scope(sl);
        out.scope_name = ToString(opentelemetry_proto_common_v1_InstrumentationScope_name(sc));
        out.scope_version =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_version(sc));
    }
    std::size_t n = 0;
    const auto* records = opentelemetry_proto_logs_v1_ScopeLogs_log_records(sl, &n);
    for (std::size_t i = 0; i < n; ++i)
    {
        out.logs.push_back(DecodeLog(records[i]));
    }
}

/// Decodes `bytes`. Returns nullopt if upb rejects them.
inline std::optional<DecodedLogsPayload> DecodeLogs(const std::uint8_t* bytes, std::size_t len)
{
    upb_Arena* arena = upb_Arena_New();
    const auto* req = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_parse(
        reinterpret_cast<const char*>(bytes), len, arena);
    if (req == nullptr)
    {
        upb_Arena_Free(arena);
        return std::nullopt;
    }
    DecodedLogsPayload out;
    std::size_t n = 0;
    const auto* rls =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_resource_logs(req, &n);
    out.resource_logs_count = n;
    if (n > 0)
    {
        const auto* rl = rls[0];
        out.has_resource = opentelemetry_proto_logs_v1_ResourceLogs_has_resource(rl);
        if (out.has_resource)
        {
            std::size_t rn = 0;
            const auto* res = opentelemetry_proto_logs_v1_ResourceLogs_resource(rl);
            const auto* kvs = opentelemetry_proto_resource_v1_Resource_attributes(res, &rn);
            out.resource = DecodeKvs(kvs, rn);
        }
        std::size_t sn = 0;
        const auto* sls = opentelemetry_proto_logs_v1_ResourceLogs_scope_logs(rl, &sn);
        out.scope_logs_count = sn;
        if (sn > 0)
        {
            DecodeScopeLogs(sls[0], out);
        }
    }
    upb_Arena_Free(arena);
    return out;
}

/// Decodes `bytes`, recording a test failure (and returning an empty payload)
/// if upb rejects them.
inline DecodedLogsPayload DecodeLogsOrFail(const std::uint8_t* bytes, std::size_t len)
{
    auto decoded = DecodeLogs(bytes, len);
    if (!decoded.has_value())
    {
        ADD_FAILURE() << "upb rejected the logs payload";
        return {};
    }
    return *decoded;
}

}  // namespace microtel::leaf_test
