// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/ (CLAUDE.md rule 13,
// docs/memory-model.md §3.1). This is the decoding half of that directory
// (ICP 0031 Decision 5): nothing upb-typed leaves this file.

#include "otlp_trace_decoder.hpp"

#include "wire/encoder/upb_decode.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/collector/trace/v1/trace_service.upb.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.upb_minitable.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "opentelemetry/proto/trace/v1/trace.upb.h"
#include "upb/base/upcast.h"
#include "upb/mem/arena.h"
#include "upb/wire/decode.h"
#pragma GCC diagnostic pop

#include "microtel/attribute.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"
#include "microtel/trace.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace microtel::wire
{
namespace
{

using upb_decode::ConvertAttributes;
using upb_decode::CountingArena;
using upb_decode::FailureFor;
using upb_decode::ToString;
using upb_decode::ToTime;
using upb_decode::UpbKV;
using UpbResSp = opentelemetry_proto_trace_v1_ResourceSpans;
using UpbScopeSp = opentelemetry_proto_trace_v1_ScopeSpans;
using UpbSpan = opentelemetry_proto_trace_v1_Span;
using UpbEvent = opentelemetry_proto_trace_v1_Span_Event;
using UpbLink = opentelemetry_proto_trace_v1_Span_Link;
using UpbRequest = opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest;

// OTLP SpanKind is UNSPECIFIED = 0 .. CONSUMER = 5; microtel's is Internal = 0
// .. Consumer = 4 (the encoder adds 1). UNSPECIFIED maps to Internal.
constexpr std::int32_t kMaxOtlpKind = 5;
// OTLP StatusCode is UNSET = 0, OK = 1, ERROR = 2, as microtel's is.
constexpr std::int32_t kMaxOtlpStatus = 2;

template <typename Id>
std::optional<Id> ToId(upb_StringView v) noexcept
{
    typename Id::Bytes bytes{};
    if (v.size != bytes.size())
    {
        return std::nullopt;
    }
    std::memcpy(bytes.data(), v.data, bytes.size());
    return Id{bytes};
}

// ---------------------------------------------------------------------------
// Spans. Each returns false for what a SpanRecord cannot represent.
// ---------------------------------------------------------------------------

bool ConvertEvents(const UpbSpan* span, internal::SpanRecord& rec, std::uint64_t& dropped)
{
    std::size_t n = 0;
    const UpbEvent* const* events = opentelemetry_proto_trace_v1_Span_events(span, &n);
    rec.events.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto when = ToTime(opentelemetry_proto_trace_v1_Span_Event_time_unix_nano(events[i]));
        if (!when.has_value())
        {
            return false;
        }
        internal::SpanEvent ev;
        ev.name = ToString(opentelemetry_proto_trace_v1_Span_Event_name(events[i]));
        ev.timestamp = *when;
        std::size_t n_attrs = 0;
        const UpbKV* const* attrs =
            opentelemetry_proto_trace_v1_Span_Event_attributes(events[i], &n_attrs);
        dropped += ConvertAttributes(attrs, n_attrs, ev.attributes);
        rec.events.push_back(std::move(ev));
    }
    return true;
}

bool ConvertLinks(const UpbSpan* span, internal::SpanRecord& rec, std::uint64_t& dropped)
{
    std::size_t n = 0;
    const UpbLink* const* links = opentelemetry_proto_trace_v1_Span_links(span, &n);
    rec.links.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        const auto trace_id =
            ToId<TraceId>(opentelemetry_proto_trace_v1_Span_Link_trace_id(links[i]));
        const auto span_id = ToId<SpanId>(opentelemetry_proto_trace_v1_Span_Link_span_id(links[i]));
        if (!trace_id.has_value() || !span_id.has_value())
        {
            return false;
        }
        internal::SpanLink link;
        link.linked_context.trace_id = *trace_id;
        link.linked_context.span_id = *span_id;
        std::size_t n_attrs = 0;
        const UpbKV* const* attrs =
            opentelemetry_proto_trace_v1_Span_Link_attributes(links[i], &n_attrs);
        dropped += ConvertAttributes(attrs, n_attrs, link.attributes);
        rec.links.push_back(std::move(link));
    }
    return true;
}

/// Ids, parent, kind, status and times: everything but the repeated fields.
bool ConvertHeader(const UpbSpan* span, internal::SpanRecord& rec)
{
    const auto trace_id = ToId<TraceId>(opentelemetry_proto_trace_v1_Span_trace_id(span));
    const auto span_id = ToId<SpanId>(opentelemetry_proto_trace_v1_Span_span_id(span));
    const upb_StringView parent = opentelemetry_proto_trace_v1_Span_parent_span_id(span);
    const auto parent_id = ToId<SpanId>(parent);
    const std::int32_t kind = opentelemetry_proto_trace_v1_Span_kind(span);
    const auto start = ToTime(opentelemetry_proto_trace_v1_Span_start_time_unix_nano(span));
    const auto end = ToTime(opentelemetry_proto_trace_v1_Span_end_time_unix_nano(span));
    if (!trace_id || !span_id || (parent.size != 0 && !parent_id) || kind < 0 ||
        kind > kMaxOtlpKind || !start || !end)
    {
        return false;
    }
    rec.context.trace_id = *trace_id;
    rec.context.span_id = *span_id;
    if (parent_id.has_value())
    {
        rec.parent_context.trace_id = *trace_id;
        rec.parent_context.span_id = *parent_id;
    }
    rec.kind = kind == 0 ? SpanKind::Internal : static_cast<SpanKind>(kind - 1);
    rec.start_time = *start;
    rec.end_time = *end;
    rec.name = ToString(opentelemetry_proto_trace_v1_Span_name(span));
    const auto* const status = opentelemetry_proto_trace_v1_Span_status(span);
    if (status == nullptr)
    {
        return true;
    }
    const std::int32_t code = opentelemetry_proto_trace_v1_Status_code(status);
    if (code < 0 || code > kMaxOtlpStatus)
    {
        return false;
    }
    rec.status_code = static_cast<StatusCode>(code);
    rec.status_description = ToString(opentelemetry_proto_trace_v1_Status_message(status));
    return true;
}

bool ConvertSpan(const UpbSpan* span, internal::SpanRecord& rec, std::uint64_t& dropped)
{
    if (!ConvertHeader(span, rec))
    {
        return false;
    }
    std::size_t n_attrs = 0;
    const UpbKV* const* attrs = opentelemetry_proto_trace_v1_Span_attributes(span, &n_attrs);
    dropped += ConvertAttributes(attrs, n_attrs, rec.attributes);
    return ConvertEvents(span, rec, dropped) && ConvertLinks(span, rec, dropped);
}

bool ConvertScopeSpans(const UpbScopeSp* ss, internal::DecodedResourceSpans& out)
{
    internal::DecodedScopeSpans scope_spans;
    if (const auto* const scope = opentelemetry_proto_trace_v1_ScopeSpans_scope(ss);
        scope != nullptr)
    {
        scope_spans.scope.name =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_name(scope));
        scope_spans.scope.version =
            ToString(opentelemetry_proto_common_v1_InstrumentationScope_version(scope));
    }
    std::size_t n = 0;
    const UpbSpan* const* spans = opentelemetry_proto_trace_v1_ScopeSpans_spans(ss, &n);
    scope_spans.spans.resize(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!ConvertSpan(spans[i], scope_spans.spans[i], out.dropped_span_attributes))
        {
            return false;
        }
    }
    out.scopes.push_back(std::move(scope_spans));
    return true;
}

bool ConvertResourceSpans(const UpbResSp* rs, internal::DecodedResourceSpans& out)
{
    if (const auto* const res = opentelemetry_proto_trace_v1_ResourceSpans_resource(rs);
        res != nullptr)
    {
        std::size_t n_attrs = 0;
        const UpbKV* const* attrs =
            opentelemetry_proto_resource_v1_Resource_attributes(res, &n_attrs);
        out.dropped_resource_attributes += ConvertAttributes(attrs, n_attrs, out.resource);
    }
    std::size_t n = 0;
    const UpbScopeSp* const* scopes =
        opentelemetry_proto_trace_v1_ResourceSpans_scope_spans(rs, &n);
    out.scopes.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (!ConvertScopeSpans(scopes[i], out))
        {
            return false;
        }
    }
    return true;
}

/// Spans across the whole request, counted before anything is copied out.
std::size_t CountSpans(const UpbResSp* const* rss, std::size_t n_rs) noexcept
{
    std::size_t total = 0;
    for (std::size_t i = 0; i < n_rs; ++i)
    {
        std::size_t n_ss = 0;
        const UpbScopeSp* const* scopes =
            opentelemetry_proto_trace_v1_ResourceSpans_scope_spans(rss[i], &n_ss);
        for (std::size_t j = 0; j < n_ss; ++j)
        {
            std::size_t n_spans = 0;
            (void)opentelemetry_proto_trace_v1_ScopeSpans_spans(scopes[j], &n_spans);
            total += n_spans;
        }
    }
    return total;
}

/// The body of `Decode`, in an arena the caller owns and can inspect after.
Expected<std::vector<internal::DecodedResourceSpans>, internal::DecodeFailure> DecodeInArena(
    const CountingArena& arena,
    std::span<const std::byte> payload,
    const internal::DecodeLimits& limits)
{
    UpbRequest* const req =
        arena.Get() == nullptr
            ? nullptr
            : opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_new(arena.Get());
    if (req == nullptr)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    const upb_DecodeStatus status =
        upb_Decode(reinterpret_cast<const char*>(payload.data()),
                   payload.size(),
                   UPB_UPCAST(req),
                   &opentelemetry__proto__collector__trace__v1__ExportTraceServiceRequest_msg_init,
                   nullptr,
                   static_cast<int>(upb_DecodeOptions_MaxDepth(limits.max_depth)),
                   arena.Get());
    if (status != kUpb_DecodeStatus_Ok)
    {
        return make_unexpected(FailureFor(status));
    }

    std::size_t n_rs = 0;
    const UpbResSp* const* rss =
        opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_resource_spans(req, &n_rs);
    if (CountSpans(rss, n_rs) > limits.max_spans)
    {
        return make_unexpected(internal::DecodeFailure::TooLarge);
    }
    std::vector<internal::DecodedResourceSpans> out(n_rs);
    for (std::size_t i = 0; i < n_rs; ++i)
    {
        if (!ConvertResourceSpans(rss[i], out[i]))
        {
            return make_unexpected(internal::DecodeFailure::Malformed);
        }
    }
    return out;
}

}  // namespace

OtlpTraceDecoder::OtlpTraceDecoder(ArenaStats* observe) noexcept : m_observe(observe) {}

Expected<std::vector<internal::DecodedResourceSpans>, internal::DecodeFailure>
OtlpTraceDecoder::Decode(std::span<const std::byte> payload,
                         const internal::DecodeLimits& limits) const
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
