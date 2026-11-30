/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The upb encoder backend's trace request (docs/leaf-concentrator-design.md
 * §2.2): builds the ExportTraceServiceRequest with the generated accessors
 * under gen/ and the shared builders of backend_upb.c, and serialises it.
 * Compiled when traces are on, so a build without traces includes no trace
 * accessor and references no trace mini-table.
 */

#include "leaf_internal.h"

#if MICROTEL_LEAF_TRACES

#include "backend_upb.h"
#include "opentelemetry/proto/collector/trace/v1/trace_service.upb.h"
#include "opentelemetry/proto/trace/v1/trace.upb.h"

#include <stddef.h>
#include <stdint.h>

#define TRACE_ID_BYTES 16u
#define SPAN_ID_BYTES 8u

typedef opentelemetry_proto_trace_v1_Span span_msg;

static upb_StringView bytes_view(const uint8_t* data, size_t len)
{
    return upb_StringView_FromDataAndSize((const char*)data, len);
}

static int build_event(const microtel_leaf_internal_event* ev, span_msg* span, upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    opentelemetry_proto_trace_v1_Span_Event* msg =
        opentelemetry_proto_trace_v1_Span_add_events(span, arena);
    int ok = msg != NULL;
    if (ok)
    {
        opentelemetry_proto_trace_v1_Span_Event_set_time_unix_nano(msg, ev->time_unix_nano);
        opentelemetry_proto_trace_v1_Span_Event_set_name(msg, view(ev->name, ev->name_len));
    }
    while (ok && microtel_leaf_internal_next_event_attr(ev, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_trace_v1_Span_Event_add_attributes(msg, arena), &kv, arena);
    }
    return ok;
}

static int build_status(const microtel_leaf_internal_span* s, span_msg* span, upb_Arena* arena)
{
    opentelemetry_proto_trace_v1_Status* status;
    if (!s->has_status)
    {
        return 1;
    }
    status = opentelemetry_proto_trace_v1_Span_mutable_status(span, arena);
    if (status == NULL)
    {
        return 0;
    }
    opentelemetry_proto_trace_v1_Status_set_message(status,
                                                    view(s->status_message, s->status_message_len));
    opentelemetry_proto_trace_v1_Status_set_code(status, (int32_t)s->status_code);
    return 1;
}

static void set_span_scalars(const microtel_leaf_internal_span* s, span_msg* span)
{
    opentelemetry_proto_trace_v1_Span_set_trace_id(span, bytes_view(s->trace_id, TRACE_ID_BYTES));
    opentelemetry_proto_trace_v1_Span_set_span_id(span, bytes_view(s->span_id, SPAN_ID_BYTES));
    if (s->parent_span_id != NULL)
    {
        opentelemetry_proto_trace_v1_Span_set_parent_span_id(
            span, bytes_view(s->parent_span_id, SPAN_ID_BYTES));
    }
    opentelemetry_proto_trace_v1_Span_set_name(span, view(s->name, s->name_len));
    opentelemetry_proto_trace_v1_Span_set_kind(span, (int32_t)s->kind);
    opentelemetry_proto_trace_v1_Span_set_start_time_unix_nano(span, s->start_time_unix_nano);
    opentelemetry_proto_trace_v1_Span_set_end_time_unix_nano(span, s->end_time_unix_nano);
}

static int build_span(const microtel_leaf_internal_batch* batch,
                      const microtel_leaf_internal_span* s,
                      opentelemetry_proto_trace_v1_ScopeSpans* ss,
                      upb_Arena* arena)
{
    microtel_leaf_internal_cursor ac = {0u, 0u};
    microtel_leaf_internal_cursor ec = {0u, 0u};
    microtel_leaf_kv_t kv;
    microtel_leaf_internal_event ev;
    span_msg* span = opentelemetry_proto_trace_v1_ScopeSpans_add_spans(ss, arena);
    int ok = span != NULL;
    if (ok)
    {
        set_span_scalars(s, span);
    }
    while (ok && microtel_leaf_internal_next_attr(batch, s, &ac, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_trace_v1_Span_add_attributes(span, arena), &kv, arena);
    }
    while (ok && microtel_leaf_internal_next_event(batch, s, &ec, &ev))
    {
        ok = build_event(&ev, span, arena);
    }
    return ok && build_status(s, span, arena);
}

static int build_scope_spans(const microtel_leaf_internal_batch* batch,
                             opentelemetry_proto_trace_v1_ResourceSpans* rs,
                             upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_span s;
    opentelemetry_proto_common_v1_InstrumentationScope* scope = NULL;
    opentelemetry_proto_trace_v1_ScopeSpans* ss =
        opentelemetry_proto_trace_v1_ResourceSpans_add_scope_spans(rs, arena);
    int ok;
    if (ss != NULL)
    {
        scope = opentelemetry_proto_trace_v1_ScopeSpans_mutable_scope(ss, arena);
    }
    ok = scope != NULL;
    if (ok)
    {
        microtel_leaf_internal_upb_set_scope(batch, scope);
    }
    while (ok && microtel_leaf_internal_next_span(batch, &c, &s))
    {
        ok = build_span(batch, &s, ss, arena);
    }
    return ok;
}

/* Builds the request and encodes it into the arena. */
static microtel_leaf_status_t encode_request(const microtel_leaf_internal_batch* batch,
                                             upb_Arena* arena,
                                             char** bytes,
                                             size_t* size)
{
    opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest* req =
        opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_new(arena);
    opentelemetry_proto_trace_v1_ResourceSpans* rs = NULL;
    if (req != NULL)
    {
        rs = opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_add_resource_spans(
            req, arena);
    }
    if (rs == NULL ||
        !microtel_leaf_internal_upb_set_resource(
            batch, opentelemetry_proto_trace_v1_ResourceSpans_mutable_resource(rs, arena), arena) ||
        !build_scope_spans(batch, rs, arena))
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *bytes = opentelemetry_proto_collector_trace_v1_ExportTraceServiceRequest_serialize(
        req, arena, size);
    return *bytes != NULL ? MICROTEL_LEAF_OK : MICROTEL_LEAF_ERR_ENCODE;
}

microtel_leaf_status_t microtel_leaf_internal_encode_upb(const microtel_leaf_internal_batch* batch,
                                                         const microtel_leaf_internal_sink* sink,
                                                         void* scratch,
                                                         size_t scratch_size,
                                                         size_t* written)
{
    char* bytes = NULL;
    size_t size = 0;
    microtel_leaf_status_t status;
    upb_Arena* arena = microtel_leaf_internal_upb_arena(scratch, scratch_size);
    *written = 0;
    if (arena == NULL)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    status = encode_request(batch, arena, &bytes, &size);
    if (status == MICROTEL_LEAF_OK)
    {
        status = microtel_leaf_internal_upb_deliver(sink, bytes, size);
    }
    if (status == MICROTEL_LEAF_OK || status == MICROTEL_LEAF_ERR_BUFFER_SMALL)
    {
        *written = size;
    }
    upb_Arena_Free(arena);
    return status;
}

#endif /* MICROTEL_LEAF_TRACES */
