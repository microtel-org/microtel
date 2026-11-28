// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/. This file and its
// sibling upb_arena.hpp are the only two that #include them; no upb type
// appears in any header outside this directory, which is the invariant the
// rule protects (CLAUDE.md rule 13, docs/interfaces.md §4.2,
// docs/memory-model.md §3.1). The wrapper cannot live in src/common/raii/
// precisely because including it would mean including upb.
//
// The wording changed from "the only file" when upb_arena.hpp was added; the
// containment guarantee did not.

#include "otlp_encoder.hpp"

#include "upb_arena.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
// Suppress the pedantic warning for this include block only.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/collector/metrics/v1/metrics_service.upb.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.upb.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"
#include "opentelemetry/proto/metrics/v1/metrics.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "opentelemetry/proto/trace/v1/trace.upb.h"
#include "upb/mem/alloc.h"
#include "upb/mem/arena.h"
#pragma GCC diagnostic pop

// microtel public + internal headers
#include "microtel/attribute.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"
#include "microtel/trace.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace microtel::wire
{

namespace
{

// ---------------------------------------------------------------------------
// Type aliases — shorten the upb generated names inside this TU only.
// ---------------------------------------------------------------------------

using UpbKV = opentelemetry_proto_common_v1_KeyValue;
using UpbAnyValue = opentelemetry_proto_common_v1_AnyValue;
using UpbArrayVal = opentelemetry_proto_common_v1_ArrayValue;
using UpbScope = opentelemetry_proto_common_v1_InstrumentationScope;
using UpbResource = opentelemetry_proto_resource_v1_Resource;
using UpbResSp = opentelemetry_proto_trace_v1_ResourceSpans;
using UpbScopeSp = opentelemetry_proto_trace_v1_ScopeSpans;
using UpbSpan = opentelemetry_proto_trace_v1_Span;
using UpbEvent = opentelemetry_proto_trace_v1_Span_Event;
using UpbLink = opentelemetry_proto_trace_v1_Span_Link;
using UpbStatus = opentelemetry_proto_trace_v1_Status;
using UpbRequest = opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest;

// ---------------------------------------------------------------------------
// The per-call arena
// ---------------------------------------------------------------------------

/// The arena's first block, on the encoding thread's stack. A typical batch
/// encodes without asking the heap for anything else.
constexpr std::size_t kInitialBlockBytes = std::size_t{16} * 1024U;

/// A `upb_alloc` that forwards to upb's global allocator and remembers whether
/// any allocation failed. The `upb_alloc` must be the first member: upb hands
/// the function back a pointer to it, and the function reaches the flag
/// through that pointer.
struct FailureRecordingAlloc
{
    upb_alloc base;
    bool failed = false;
};

void* RecordingAllocFunc(upb_alloc* alloc, void* ptr, std::size_t oldsize, std::size_t size)
{
    void* const result = upb_alloc_global.func(&upb_alloc_global, ptr, oldsize, size);
    if (size != 0 && result == nullptr)
    {
        // Pointer-interconvertible: `base` is the first member of a
        // standard-layout struct.
        reinterpret_cast<FailureRecordingAlloc*>(alloc)->failed = true;
    }
    return result;
}

/// One `Encode` call's arena: a stack initial block, then heap blocks through
/// an allocator that records failure.
///
/// The record is what makes a failed allocation safe. upb's generated
/// `*_add_<submessage>` grows its array before it allocates the submessage,
/// so when that allocation fails the array keeps an uninitialised slot and
/// serializing the request would follow it. A failure anywhere means `Encode`
/// returns an empty payload without serializing (`docs/error-model.md` §7.3).
///
/// Neither movable nor copyable: upb keeps its state inside the block and
/// holds the allocator's address for the arena's life.
class EncodeArena
{
public:
    // m_block is left uninitialised on purpose; see its declaration.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,hicpp-member-init)
    EncodeArena() noexcept : m_arena(std::span{m_block}, &m_alloc.base) {}

    ~EncodeArena() noexcept = default;

    EncodeArena(const EncodeArena&) = delete;
    EncodeArena& operator=(const EncodeArena&) = delete;
    EncodeArena(EncodeArena&&) = delete;
    EncodeArena& operator=(EncodeArena&&) = delete;

    /// Borrowed; null only if upb could not start the arena.
    [[nodiscard]] upb_Arena* Get() const noexcept
    {
        return m_arena.Get();
    }

    /// True once any allocation for this arena has failed.
    [[nodiscard]] bool AllocationFailed() const noexcept
    {
        return m_alloc.failed;
    }

private:
    // Left uninitialised: upb writes every byte it hands out before reading
    // it, and zeroing 16 KiB on every call would cost what the block saves.
    alignas(std::max_align_t) std::array<std::byte, kInitialBlockBytes> m_block;
    FailureRecordingAlloc m_alloc{.base = {.func = &RecordingAllocFunc}, .failed = false};
    // Declared last, so destroyed first: freeing the arena needs the
    // allocator and the block.
    UpbArena m_arena;
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

upb_StringView Sv(const std::string& s) noexcept
{
    return upb_StringView_FromDataAndSize(s.data(), s.size());
}

// Takes const void* so callers pass uint8_t* implicitly; static_cast to char*
// is valid from void* (avoids reinterpret_cast of unrelated pointer types).
upb_StringView SvBytes(const void* data, std::size_t size) noexcept
{
    return upb_StringView_FromDataAndSize(static_cast<const char*>(data), size);
}

// A view of a copy of @p s in @p arena, for strings that do not outlive the
// call, such as `TraceState::ToHeader()`. Empty if the arena is exhausted.
upb_StringView ArenaSv(const std::string& s, upb_Arena* arena) noexcept
{
    char* const buf = static_cast<char*>(upb_Arena_Malloc(arena, s.size()));
    if (buf == nullptr)
    {
        return upb_StringView_FromDataAndSize(nullptr, 0);
    }
    std::copy_n(s.data(), s.size(), buf);
    return upb_StringView_FromDataAndSize(buf, s.size());
}

// OTLP `Span.flags` / `Span.Link.flags`: the W3C trace flags in bits 0-7, and
// whether the parent (for a span) or the linked context (for a link) is remote,
// which microtel always knows.
std::uint32_t SpanFlags(microtel::TraceFlags flags, bool remote) noexcept
{
    std::uint32_t bits = static_cast<std::uint32_t>(flags.AsByte()) |
                         static_cast<std::uint32_t>(
                             opentelemetry_proto_trace_v1_SPAN_FLAGS_CONTEXT_HAS_IS_REMOTE_MASK);
    if (remote)
    {
        bits |= static_cast<std::uint32_t>(
            opentelemetry_proto_trace_v1_SPAN_FLAGS_CONTEXT_IS_REMOTE_MASK);
    }
    return bits;
}

std::uint64_t ToNanos(std::chrono::system_clock::time_point tp) noexcept
{
    return static_cast<std::uint64_t>(
        std::chrono::time_point_cast<std::chrono::nanoseconds>(tp).time_since_epoch().count());
}

// SpanKind: microtel values are Internal=0..Consumer=4; OTLP proto is
// UNSPECIFIED=0, INTERNAL=1 .. CONSUMER=5 — add 1 to remap.
int32_t MapKind(microtel::SpanKind kind) noexcept
{
    return static_cast<int32_t>(kind) + 1;
}

// StatusCode: both enums use 0=Unset, 1=Ok, 2=Error — direct cast is safe.
int32_t MapStatusCode(microtel::StatusCode code) noexcept
{
    return static_cast<int32_t>(code);
}

// ---------------------------------------------------------------------------
// Attribute encoding
// ---------------------------------------------------------------------------

void SetScalar(UpbAnyValue* av, bool v)
{
    opentelemetry_proto_common_v1_AnyValue_set_bool_value(av, v);
}

void SetScalar(UpbAnyValue* av, std::int64_t v)
{
    opentelemetry_proto_common_v1_AnyValue_set_int_value(av, v);
}

void SetScalar(UpbAnyValue* av, double v)
{
    opentelemetry_proto_common_v1_AnyValue_set_double_value(av, v);
}

void SetScalar(UpbAnyValue* av, const std::string& s)
{
    opentelemetry_proto_common_v1_AnyValue_set_string_value(av, Sv(s));
}

template <typename T>
constexpr bool kIsVector = false;

template <typename T>
constexpr bool kIsVector<std::vector<T>> = true;

// An ArrayValue with one element per entry of @p vec, each set as a scalar.
template <typename T>
void EncodeArray(UpbAnyValue* av, const std::vector<T>& vec, upb_Arena* arena)
{
    UpbArrayVal* arr = opentelemetry_proto_common_v1_AnyValue_mutable_array_value(av, arena);
    if (arr == nullptr)
    {
        return;
    }
    for (const auto& elem : vec)
    {
        UpbAnyValue* item = opentelemetry_proto_common_v1_ArrayValue_add_values(arr, arena);
        if (item != nullptr)
        {
            SetScalar(item, elem);
        }
    }
}

void EncodeAttrValue(UpbAnyValue* av, const microtel::AttributeValue& val, upb_Arena* arena)
{
    std::visit(
        [av, arena](const auto& v)
        {
            if constexpr (kIsVector<std::decay_t<decltype(v)>>)
            {
                EncodeArray(av, v, arena);
            }
            else
            {
                SetScalar(av, v);
            }
        },
        val);
}

// AddFn: callable as UpbKV*(upb_Arena*) — e.g. a capturing lambda that
// closes over the parent message pointer and forwards to the concrete upb
// add_attributes function. Avoids reinterpret_cast of function pointers.
template <typename AddFn>
void EncodeAttributes(const std::vector<microtel::KeyValue>& attrs, upb_Arena* arena, AddFn add_kv)
{
    for (const auto& kv : attrs)
    {
        UpbKV* ukv = add_kv(arena);
        if (ukv == nullptr)
        {
            continue;
        }
        opentelemetry_proto_common_v1_KeyValue_set_key(ukv, Sv(kv.key));
        UpbAnyValue* av = opentelemetry_proto_common_v1_KeyValue_mutable_value(ukv, arena);
        if (av != nullptr)
        {
            EncodeAttrValue(av, kv.value, arena);
        }
    }
}

// ---------------------------------------------------------------------------
// Event / Link encoding
// ---------------------------------------------------------------------------

void EncodeEvent(const internal::SpanEvent& ev, UpbSpan* span, upb_Arena* arena)
{
    UpbEvent* uev = opentelemetry_proto_trace_v1_Span_add_events(span, arena);
    if (uev == nullptr)
    {
        return;
    }
    opentelemetry_proto_trace_v1_Span_Event_set_name(uev, Sv(ev.name));
    opentelemetry_proto_trace_v1_Span_Event_set_time_unix_nano(uev, ToNanos(ev.timestamp));

    EncodeAttributes(ev.attributes,
                     arena,
                     [uev](upb_Arena* a)
                     { return opentelemetry_proto_trace_v1_Span_Event_add_attributes(uev, a); });
}

void EncodeLink(const internal::SpanLink& lnk, UpbSpan* span, upb_Arena* arena)
{
    UpbLink* ulnk = opentelemetry_proto_trace_v1_Span_add_links(span, arena);
    if (ulnk == nullptr)
    {
        return;
    }
    const auto& tc = lnk.linked_context;
    opentelemetry_proto_trace_v1_Span_Link_set_trace_id(
        ulnk, SvBytes(tc.trace_id.AsBytes().data(), tc.trace_id.AsBytes().size()));
    opentelemetry_proto_trace_v1_Span_Link_set_span_id(
        ulnk, SvBytes(tc.span_id.AsBytes().data(), tc.span_id.AsBytes().size()));
    if (!tc.trace_state.Empty())
    {
        opentelemetry_proto_trace_v1_Span_Link_set_trace_state(
            ulnk, ArenaSv(tc.trace_state.ToHeader(), arena));
    }
    opentelemetry_proto_trace_v1_Span_Link_set_flags(ulnk, SpanFlags(tc.trace_flags, tc.remote));

    EncodeAttributes(lnk.attributes,
                     arena,
                     [ulnk](upb_Arena* a)
                     { return opentelemetry_proto_trace_v1_Span_Link_add_attributes(ulnk, a); });
}

// ---------------------------------------------------------------------------
// Status encoding
// ---------------------------------------------------------------------------

void EncodeStatus(const internal::SpanRecord& rec, UpbSpan* span, upb_Arena* arena)
{
    if (rec.status_code == microtel::StatusCode::Unset)
    {
        return;
    }
    UpbStatus* st = opentelemetry_proto_trace_v1_Span_mutable_status(span, arena);
    if (st == nullptr)
    {
        return;
    }
    opentelemetry_proto_trace_v1_Status_set_code(st, MapStatusCode(rec.status_code));
    if (!rec.status_description.empty())
    {
        opentelemetry_proto_trace_v1_Status_set_message(st, Sv(rec.status_description));
    }
}

// ---------------------------------------------------------------------------
// Span encoding
// ---------------------------------------------------------------------------

void EncodeSpan(const internal::SpanRecord& rec, UpbScopeSp* ss, upb_Arena* arena)
{
    UpbSpan* span = opentelemetry_proto_trace_v1_ScopeSpans_add_spans(ss, arena);
    if (span == nullptr)
    {
        return;
    }

    const auto& ctx = rec.context;
    opentelemetry_proto_trace_v1_Span_set_trace_id(
        span, SvBytes(ctx.trace_id.AsBytes().data(), ctx.trace_id.AsBytes().size()));
    opentelemetry_proto_trace_v1_Span_set_span_id(
        span, SvBytes(ctx.span_id.AsBytes().data(), ctx.span_id.AsBytes().size()));
    opentelemetry_proto_trace_v1_Span_set_name(span, Sv(rec.name));
    opentelemetry_proto_trace_v1_Span_set_kind(span, MapKind(rec.kind));
    opentelemetry_proto_trace_v1_Span_set_start_time_unix_nano(span, ToNanos(rec.start_time));
    opentelemetry_proto_trace_v1_Span_set_end_time_unix_nano(span, ToNanos(rec.end_time));

    if (rec.parent_context.IsValid())
    {
        const auto& pc = rec.parent_context;
        opentelemetry_proto_trace_v1_Span_set_parent_span_id(
            span, SvBytes(pc.span_id.AsBytes().data(), pc.span_id.AsBytes().size()));
    }
    if (!ctx.trace_state.Empty())
    {
        opentelemetry_proto_trace_v1_Span_set_trace_state(
            span, ArenaSv(ctx.trace_state.ToHeader(), arena));
    }
    const bool remote_parent = rec.parent_context.IsValid() && rec.parent_context.remote;
    opentelemetry_proto_trace_v1_Span_set_flags(span, SpanFlags(ctx.trace_flags, remote_parent));

    EncodeAttributes(rec.attributes,
                     arena,
                     [span](upb_Arena* a)
                     { return opentelemetry_proto_trace_v1_Span_add_attributes(span, a); });

    for (const auto& ev : rec.events)
    {
        EncodeEvent(ev, span, arena);
    }
    for (const auto& lnk : rec.links)
    {
        EncodeLink(lnk, span, arena);
    }

    EncodeStatus(rec, span, arena);
}

// ---------------------------------------------------------------------------
// Resource and scope encoding, shared by the three signals
// ---------------------------------------------------------------------------

// @p ures is the signal's `mutable_resource` result: null if the arena ran out.
void FillResource(const microtel::Resource& res, UpbResource* ures, upb_Arena* arena)
{
    if (ures == nullptr)
    {
        return;
    }
    EncodeAttributes(res.Attributes(),
                     arena,
                     [ures](upb_Arena* a)
                     { return opentelemetry_proto_resource_v1_Resource_add_attributes(ures, a); });
}

// @p usc is the signal's `mutable_scope` result: null if the arena ran out.
void FillScope(const internal::InstrumentationScope& scope, UpbScope* usc)
{
    if (usc == nullptr)
    {
        return;
    }
    opentelemetry_proto_common_v1_InstrumentationScope_set_name(usc, Sv(scope.name));
    opentelemetry_proto_common_v1_InstrumentationScope_set_version(usc, Sv(scope.version));
}

// The serialized request lives in the arena, which dies with the call, so the
// payload gets its own copy. Empty if serialization failed or wrote nothing.
internal::EncodedPayload CopyToPayload(const char* buf, std::size_t len)
{
    if (buf == nullptr || len == 0)
    {
        return {};
    }
    // Every byte is overwritten by the copy below, so skip zeroing it first.
    auto bytes = std::make_unique_for_overwrite<std::byte[]>(len);
    std::memcpy(bytes.get(), buf, len);
    return internal::EncodedPayload{std::move(bytes), len};
}

// The request's bytes, or empty if @p req is null or any allocation in
// @p arena failed: then the message may hold an uninitialised array slot,
// which @p serialize must never walk.
template <typename Request, typename SerializeFn>
internal::EncodedPayload Serialize(const EncodeArena& arena,
                                   const Request* req,
                                   SerializeFn serialize)
{
    if (req == nullptr || arena.AllocationFailed())
    {
        return {};
    }
    std::size_t len = 0;
    const char* const buf = serialize(req, arena.Get(), &len);
    return CopyToPayload(buf, len);
}

// Set a packed repeated scalar field to @p values with one resize and one
// copy; `*_resize_<field>` leaves the new elements uninitialised. Empty
// values leave the field unset, as appending one at a time did. A failed
// resize leaves it unset too, and the arena records the failure.
template <typename T, typename ResizeFn>
void SetPacked(const std::vector<T>& values, ResizeFn resize)
{
    if (values.empty())
    {
        return;
    }
    T* const out = resize(values.size());
    if (out != nullptr)
    {
        std::memcpy(out, values.data(), values.size() * sizeof(T));
    }
}

// ---------------------------------------------------------------------------
// Metrics type aliases
// ---------------------------------------------------------------------------

using UpbResMet = opentelemetry_proto_metrics_v1_ResourceMetrics;
using UpbScoMet = opentelemetry_proto_metrics_v1_ScopeMetrics;
using UpbMetric = opentelemetry_proto_metrics_v1_Metric;
using UpbNDP = opentelemetry_proto_metrics_v1_NumberDataPoint;
using UpbHDP = opentelemetry_proto_metrics_v1_HistogramDataPoint;
using UpbEHDP = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint;
using UpbEHBuckets = opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets;
using UpbMetReq = opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest;

// ---------------------------------------------------------------------------
// Metrics temporality mapping
// ---------------------------------------------------------------------------

int32_t MapTemporality(internal::AggregationTemporality t) noexcept
{
    using T = internal::AggregationTemporality;
    return t == T::Delta ? opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_DELTA
                         : opentelemetry_proto_metrics_v1_AGGREGATION_TEMPORALITY_CUMULATIVE;
}

// ---------------------------------------------------------------------------
// NumberDataPoint encoding
// ---------------------------------------------------------------------------

void EncodeNumberPoint(const internal::NumberPoint& pt, UpbNDP* dp, upb_Arena* arena)
{
    opentelemetry_proto_metrics_v1_NumberDataPoint_set_start_time_unix_nano(dp,
                                                                            ToNanos(pt.start_time));
    opentelemetry_proto_metrics_v1_NumberDataPoint_set_time_unix_nano(dp, ToNanos(pt.time));
    std::visit(
        [dp](const auto& v)
        {
            if constexpr (std::is_same_v<std::decay_t<decltype(v)>, std::int64_t>)
            {
                opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_int(dp, v);
            }
            else
            {
                opentelemetry_proto_metrics_v1_NumberDataPoint_set_as_double(dp, v);
            }
        },
        pt.value);
    EncodeAttributes(
        pt.attributes,
        arena,
        [dp](upb_Arena* a)
        { return opentelemetry_proto_metrics_v1_NumberDataPoint_add_attributes(dp, a); });
}

// ---------------------------------------------------------------------------
// Gauge encoding
// ---------------------------------------------------------------------------

void EncodeGauge(const internal::GaugeData& data, UpbMetric* m, upb_Arena* arena)
{
    auto* g = opentelemetry_proto_metrics_v1_Metric_mutable_gauge(m, arena);
    if (g == nullptr)
    {
        return;
    }
    for (const auto& pt : data.points)
    {
        UpbNDP* dp = opentelemetry_proto_metrics_v1_Gauge_add_data_points(g, arena);
        if (dp != nullptr)
        {
            EncodeNumberPoint(pt, dp, arena);
        }
    }
}

// ---------------------------------------------------------------------------
// Sum encoding
// ---------------------------------------------------------------------------

void EncodeSum(const internal::SumData& data, UpbMetric* m, upb_Arena* arena)
{
    auto* s = opentelemetry_proto_metrics_v1_Metric_mutable_sum(m, arena);
    if (s == nullptr)
    {
        return;
    }
    opentelemetry_proto_metrics_v1_Sum_set_aggregation_temporality(
        s, MapTemporality(data.temporality));
    opentelemetry_proto_metrics_v1_Sum_set_is_monotonic(s, data.is_monotonic);
    for (const auto& pt : data.points)
    {
        UpbNDP* dp = opentelemetry_proto_metrics_v1_Sum_add_data_points(s, arena);
        if (dp != nullptr)
        {
            EncodeNumberPoint(pt, dp, arena);
        }
    }
}

// ---------------------------------------------------------------------------
// HistogramDataPoint encoding
// ---------------------------------------------------------------------------

void EncodeHistogramPoint(const internal::HistogramPoint& pt, UpbHDP* dp, upb_Arena* arena)
{
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_start_time_unix_nano(
        dp, ToNanos(pt.start_time));
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_time_unix_nano(dp, ToNanos(pt.time));
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_count(dp, pt.count);
    opentelemetry_proto_metrics_v1_HistogramDataPoint_set_sum(dp, pt.sum);
    if (pt.min.has_value())
    {
        opentelemetry_proto_metrics_v1_HistogramDataPoint_set_min(dp, *pt.min);
    }
    if (pt.max.has_value())
    {
        opentelemetry_proto_metrics_v1_HistogramDataPoint_set_max(dp, *pt.max);
    }
    SetPacked(pt.bucket_counts,
              [dp, arena](std::size_t n) {
                  return opentelemetry_proto_metrics_v1_HistogramDataPoint_resize_bucket_counts(
                      dp, n, arena);
              });
    SetPacked(pt.explicit_bounds,
              [dp, arena](std::size_t n) {
                  return opentelemetry_proto_metrics_v1_HistogramDataPoint_resize_explicit_bounds(
                      dp, n, arena);
              });
    EncodeAttributes(
        pt.attributes,
        arena,
        [dp](upb_Arena* a)
        { return opentelemetry_proto_metrics_v1_HistogramDataPoint_add_attributes(dp, a); });
}

// ---------------------------------------------------------------------------
// Histogram encoding
// ---------------------------------------------------------------------------

void EncodeHistogram(const internal::HistogramData& data, UpbMetric* m, upb_Arena* arena)
{
    auto* h = opentelemetry_proto_metrics_v1_Metric_mutable_histogram(m, arena);
    if (h == nullptr)
    {
        return;
    }
    opentelemetry_proto_metrics_v1_Histogram_set_aggregation_temporality(
        h, MapTemporality(data.temporality));
    for (const auto& pt : data.points)
    {
        UpbHDP* dp = opentelemetry_proto_metrics_v1_Histogram_add_data_points(h, arena);
        if (dp != nullptr)
        {
            EncodeHistogramPoint(pt, dp, arena);
        }
    }
}

// ---------------------------------------------------------------------------
// ExponentialHistogramDataPoint encoding
// ---------------------------------------------------------------------------

void EncodeExpHistogramBuckets(const internal::ExponentialHistogramBuckets& buckets,
                               UpbEHBuckets* out,
                               upb_Arena* arena)
{
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets_set_offset(out,
                                                                                    buckets.offset);
    SetPacked(
        buckets.bucket_counts,
        [out, arena](std::size_t n)
        {
            return opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_Buckets_resize_bucket_counts(
                out, n, arena);
        });
}

void EncodeExpHistogramPoint(const internal::ExponentialHistogramPoint& pt,
                             UpbEHDP* dp,
                             upb_Arena* arena)
{
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_start_time_unix_nano(
        dp, ToNanos(pt.start_time));
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_time_unix_nano(
        dp, ToNanos(pt.time));
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_count(dp, pt.count);
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_sum(dp, pt.sum);
    if (pt.min.has_value())
    {
        opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_min(dp, *pt.min);
    }
    if (pt.max.has_value())
    {
        opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_max(dp, *pt.max);
    }
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_scale(dp, pt.scale);
    opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_set_zero_count(dp, pt.zero_count);
    // A side with no buckets is left unset rather than written empty.
    if (!pt.positive.bucket_counts.empty())
    {
        UpbEHBuckets* pos =
            opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_mutable_positive(dp,
                                                                                          arena);
        if (pos != nullptr)
        {
            EncodeExpHistogramBuckets(pt.positive, pos, arena);
        }
    }
    if (!pt.negative.bucket_counts.empty())
    {
        UpbEHBuckets* neg =
            opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_mutable_negative(dp,
                                                                                          arena);
        if (neg != nullptr)
        {
            EncodeExpHistogramBuckets(pt.negative, neg, arena);
        }
    }
    EncodeAttributes(
        pt.attributes,
        arena,
        [dp](upb_Arena* a) {
            return opentelemetry_proto_metrics_v1_ExponentialHistogramDataPoint_add_attributes(dp,
                                                                                               a);
        });
}

// ---------------------------------------------------------------------------
// ExponentialHistogram encoding
// ---------------------------------------------------------------------------

void EncodeExpHistogram(const internal::ExponentialHistogramData& data,
                        UpbMetric* m,
                        upb_Arena* arena)
{
    auto* h = opentelemetry_proto_metrics_v1_Metric_mutable_exponential_histogram(m, arena);
    if (h == nullptr)
    {
        return;
    }
    opentelemetry_proto_metrics_v1_ExponentialHistogram_set_aggregation_temporality(
        h, MapTemporality(data.temporality));
    for (const auto& pt : data.points)
    {
        UpbEHDP* dp = opentelemetry_proto_metrics_v1_ExponentialHistogram_add_data_points(h, arena);
        if (dp != nullptr)
        {
            EncodeExpHistogramPoint(pt, dp, arena);
        }
    }
}

// ---------------------------------------------------------------------------
// Metric record encoding (variant dispatch)
// ---------------------------------------------------------------------------

void EncodeMetricRecord(const internal::MetricRecord& rec, UpbScoMet* sm, upb_Arena* arena)
{
    UpbMetric* m = opentelemetry_proto_metrics_v1_ScopeMetrics_add_metrics(sm, arena);
    if (m == nullptr)
    {
        return;
    }
    opentelemetry_proto_metrics_v1_Metric_set_name(m, Sv(rec.name));
    opentelemetry_proto_metrics_v1_Metric_set_description(m, Sv(rec.description));
    opentelemetry_proto_metrics_v1_Metric_set_unit(m, Sv(rec.unit));
    std::visit(
        [m, arena](const auto& data)
        {
            using T = std::decay_t<decltype(data)>;
            if constexpr (std::is_same_v<T, internal::SumData>)
            {
                EncodeSum(data, m, arena);
            }
            else if constexpr (std::is_same_v<T, internal::GaugeData>)
            {
                EncodeGauge(data, m, arena);
            }
            else if constexpr (std::is_same_v<T, internal::HistogramData>)
            {
                EncodeHistogram(data, m, arena);
            }
            else if constexpr (std::is_same_v<T, internal::ExponentialHistogramData>)
            {
                EncodeExpHistogram(data, m, arena);
            }
        },
        rec.data);
}

}  // anonymous namespace

// ---------------------------------------------------------------------------
// OtlpEncoder::Encode (traces)
// ---------------------------------------------------------------------------

namespace
{

// The request's one ResourceSpans and ScopeSpans, with the resource and scope
// filled in. Null if @p req is null or the arena ran out.
UpbScopeSp* AddScopeSpans(UpbRequest* req, const internal::BatchHandle& batch, upb_Arena* arena)
{
    UpbResSp* const rs =
        req == nullptr
            ? nullptr
            : opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_add_resource_spans(
                  req, arena);
    if (rs == nullptr)
    {
        return nullptr;
    }
    FillResource(batch.ResourceRef(),
                 opentelemetry_proto_trace_v1_ResourceSpans_mutable_resource(rs, arena),
                 arena);
    UpbScopeSp* const ss = opentelemetry_proto_trace_v1_ResourceSpans_add_scope_spans(rs, arena);
    if (ss != nullptr)
    {
        FillScope(batch.Scope(), opentelemetry_proto_trace_v1_ScopeSpans_mutable_scope(ss, arena));
    }
    return ss;
}

}  // namespace

internal::EncodedPayload OtlpEncoder::Encode(const internal::BatchHandle& batch)
{
    if (batch.Spans().empty())
    {
        return {};
    }

    const EncodeArena arena_owner;
    upb_Arena* const arena = arena_owner.Get();
    UpbRequest* const req =
        arena == nullptr
            ? nullptr
            : opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_new(arena);
    UpbScopeSp* const ss = AddScopeSpans(req, batch, arena);
    if (ss == nullptr)
    {
        return {};
    }

    for (const auto& rec : batch.Spans())
    {
        EncodeSpan(rec, ss, arena);
    }

    return Serialize(arena_owner,
                     req,
                     &opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_serialize);
}

// ---------------------------------------------------------------------------
// OtlpEncoder::Encode (metrics)
// ---------------------------------------------------------------------------

namespace
{

// The request's one ResourceMetrics and ScopeMetrics, with the resource and
// scope filled in. Null if @p req is null or the arena ran out.
UpbScoMet* AddScopeMetrics(UpbMetReq* req,
                           const internal::MetricBatchHandle& batch,
                           upb_Arena* arena)
{
    UpbResMet* const rm =
        req == nullptr
            ? nullptr
            : opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_add_resource_metrics(
                  req, arena);
    if (rm == nullptr)
    {
        return nullptr;
    }
    FillResource(batch.ResourceRef(),
                 opentelemetry_proto_metrics_v1_ResourceMetrics_mutable_resource(rm, arena),
                 arena);
    UpbScoMet* const sm =
        opentelemetry_proto_metrics_v1_ResourceMetrics_add_scope_metrics(rm, arena);
    if (sm == nullptr)
    {
        return nullptr;
    }
    UpbScope* const usc = opentelemetry_proto_metrics_v1_ScopeMetrics_mutable_scope(sm, arena);
    FillScope(batch.Scope(), usc);
    if (usc != nullptr)
    {
        opentelemetry_proto_metrics_v1_ScopeMetrics_set_schema_url(sm,
                                                                   Sv(batch.Scope().schema_url));
    }
    return sm;
}

}  // namespace

internal::EncodedPayload OtlpEncoder::Encode(const internal::MetricBatchHandle& batch)
{
    if (batch.Metrics().empty())
    {
        return {};
    }

    const EncodeArena arena_owner;
    upb_Arena* const arena = arena_owner.Get();
    UpbMetReq* const req =
        arena == nullptr
            ? nullptr
            : opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_new(arena);
    UpbScoMet* const sm = AddScopeMetrics(req, batch, arena);
    if (sm == nullptr)
    {
        return {};
    }

    for (const auto& rec : batch.Metrics())
    {
        EncodeMetricRecord(rec, sm, arena);
    }

    return Serialize(
        arena_owner,
        req,
        &opentelemetry_proto_collector_metrics_v1_ExportMetricsServiceRequest_serialize);
}

// ---------------------------------------------------------------------------
// OtlpEncoder::Encode (logs)
// ---------------------------------------------------------------------------

namespace
{

// Logs type aliases — shorten upb generated names inside this TU only.
using UpbResLog = opentelemetry_proto_logs_v1_ResourceLogs;
using UpbScoLog = opentelemetry_proto_logs_v1_ScopeLogs;
using UpbLogRec = opentelemetry_proto_logs_v1_LogRecord;
using UpbLogReq = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest;

void EncodeLogRecord(const microtel::LogRecord& rec, UpbScoLog* sl, upb_Arena* arena)
{
    UpbLogRec* lr = opentelemetry_proto_logs_v1_ScopeLogs_add_log_records(sl, arena);
    if (lr == nullptr)
    {
        return;
    }

    // time / observed_time — zero-valued time_point encodes as 0 nanoseconds,
    // which the OTLP spec treats as "not set".
    opentelemetry_proto_logs_v1_LogRecord_set_time_unix_nano(lr, ToNanos(rec.time));
    opentelemetry_proto_logs_v1_LogRecord_set_observed_time_unix_nano(lr,
                                                                      ToNanos(rec.observed_time));

    // severity
    opentelemetry_proto_logs_v1_LogRecord_set_severity_number(
        lr, static_cast<int32_t>(rec.severity_number));
    if (!rec.severity_text.empty())
    {
        opentelemetry_proto_logs_v1_LogRecord_set_severity_text(lr, Sv(rec.severity_text));
    }

    // body — skip if the variant holds the default bool{false} sentinel,
    // which means "body not provided". Every other alternative (including
    // bool{true}) is a meaningful body value and is encoded.
    if (!std::holds_alternative<bool>(rec.body) || std::get<bool>(rec.body))
    {
        UpbAnyValue* av = opentelemetry_proto_logs_v1_LogRecord_mutable_body(lr, arena);
        if (av != nullptr)
        {
            EncodeAttrValue(av, rec.body, arena);
        }
    }

    // attributes
    EncodeAttributes(rec.attributes,
                     arena,
                     [lr](upb_Arena* a)
                     { return opentelemetry_proto_logs_v1_LogRecord_add_attributes(lr, a); });

    if (rec.dropped_attributes_count > 0)
    {
        opentelemetry_proto_logs_v1_LogRecord_set_dropped_attributes_count(
            lr, rec.dropped_attributes_count);
    }

    // trace correlation — only write if trace_id is valid; flags always written
    // alongside a valid trace_id
    if (rec.trace_id.IsValid())
    {
        opentelemetry_proto_logs_v1_LogRecord_set_trace_id(
            lr, SvBytes(rec.trace_id.AsBytes().data(), rec.trace_id.AsBytes().size()));
        opentelemetry_proto_logs_v1_LogRecord_set_span_id(
            lr, SvBytes(rec.span_id.AsBytes().data(), rec.span_id.AsBytes().size()));
        opentelemetry_proto_logs_v1_LogRecord_set_flags(
            lr, static_cast<uint32_t>(rec.trace_flags.AsByte()));
    }

    if (!rec.event_name.empty())
    {
        opentelemetry_proto_logs_v1_LogRecord_set_event_name(lr, Sv(rec.event_name));
    }
}

// The request's one ResourceLogs and ScopeLogs, with the resource and scope
// filled in. Null if @p req is null or the arena ran out.
UpbScoLog* AddScopeLogs(UpbLogReq* req, const internal::LogBatchHandle& batch, upb_Arena* arena)
{
    UpbResLog* const rl =
        req == nullptr
            ? nullptr
            : opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_add_resource_logs(
                  req, arena);
    if (rl == nullptr)
    {
        return nullptr;
    }
    FillResource(batch.ResourceRef(),
                 opentelemetry_proto_logs_v1_ResourceLogs_mutable_resource(rl, arena),
                 arena);
    UpbScoLog* const sl = opentelemetry_proto_logs_v1_ResourceLogs_add_scope_logs(rl, arena);
    if (sl != nullptr)
    {
        FillScope(batch.Scope(), opentelemetry_proto_logs_v1_ScopeLogs_mutable_scope(sl, arena));
    }
    return sl;
}

}  // namespace

internal::EncodedPayload OtlpEncoder::Encode(const internal::LogBatchHandle& batch)
{
    if (batch.Records().empty())
    {
        return {};
    }

    const EncodeArena arena_owner;
    upb_Arena* const arena = arena_owner.Get();
    UpbLogReq* const req =
        arena == nullptr
            ? nullptr
            : opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_new(arena);
    UpbScoLog* const sl = AddScopeLogs(req, batch, arena);
    if (sl == nullptr)
    {
        return {};
    }

    for (const auto& rec : batch.Records())
    {
        EncodeLogRecord(rec, sl, arena);
    }

    return Serialize(arena_owner,
                     req,
                     &opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_serialize);
}

}  // namespace microtel::wire
