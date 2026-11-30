/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The wire encoder backend's trace request (docs/leaf-concentrator-design.md
 * §2.2, ICP 0051): ExportTraceServiceRequest, ResourceSpans, ScopeSpans, Span,
 * Span.Event and Status, written with the shared writers of backend_wire.c.
 * Compiled when traces are on.
 *
 * The call graph follows the nesting Request > ResourceSpans > ScopeSpans >
 * Span > Event > KeyValue > AnyValue one level per function. The request's
 * own lengths are sized once, before the first byte is written; each span and
 * event is sized again when it is emitted, because the backend keeps no state
 * between messages.
 *
 * Byte identity with the upb backend (§2.3): Resource and InstrumentationScope
 * always present, Status only with `has_status`.
 *
 * Buffer mode sizes the whole request first. When it does not fit, nothing
 * is written to the buffer and MICROTEL_LEAF_ERR_BUFFER_SMALL reports the
 * size (ICP 0051 Decision 4).
 */

#include "backend_wire.h"

#if MICROTEL_LEAF_TRACES

#include <stddef.h>
#include <stdint.h>

/* ExportTraceServiceRequest, ResourceSpans */
#define TAG_REQUEST_RESOURCE_SPANS TAG(1u, WT_LEN)
#define TAG_RS_RESOURCE TAG(1u, WT_LEN)
#define TAG_RS_SCOPE_SPANS TAG(2u, WT_LEN)
/* ScopeSpans */
#define TAG_SS_SCOPE TAG(1u, WT_LEN)
#define TAG_SS_SPANS TAG(2u, WT_LEN)
/* Span */
#define TAG_SPAN_TRACE_ID TAG(1u, WT_LEN)
#define TAG_SPAN_SPAN_ID TAG(2u, WT_LEN)
#define TAG_SPAN_PARENT_SPAN_ID TAG(4u, WT_LEN)
#define TAG_SPAN_NAME TAG(5u, WT_LEN)
#define TAG_SPAN_KIND TAG(6u, WT_VARINT)
#define TAG_SPAN_START TAG(7u, WT_I64)
#define TAG_SPAN_END TAG(8u, WT_I64)
#define TAG_SPAN_EVENTS TAG(11u, WT_LEN)
#define TAG_SPAN_STATUS TAG(15u, WT_LEN)
/* Span.Event, Status (field 1 is reserved) */
#define TAG_EVENT_TIME TAG(1u, WT_I64)
#define TAG_EVENT_NAME TAG(2u, WT_LEN)
#define TAG_STATUS_MESSAGE TAG(2u, WT_LEN)
#define TAG_STATUS_CODE TAG(3u, WT_VARINT)

#define TRACE_ID_BYTES 16u
#define SPAN_ID_BYTES 8u

typedef microtel_leaf_internal_batch batch_t;
typedef microtel_leaf_internal_span span_t;
typedef microtel_leaf_internal_event event_t;
typedef microtel_leaf_internal_cursor cursor_t;

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

static size_t event_size(const event_t* ev)
{
    return opt_fixed64_field(ev->time_unix_nano) + opt_len_field(ev->name_len) +
           microtel_leaf_internal_wire_attrs_size(ATTRS_EVENT, NULL, ev);
}

static size_t status_size(const span_t* s)
{
    return opt_len_field(s->status_message_len) + opt_varint_field(s->status_code);
}

/* Span fields 1 to 8: the ids, name, kind and timestamps. */
static size_t span_scalars_size(const span_t* s)
{
    return microtel_leaf_internal_wire_len_field(TRACE_ID_BYTES) +
           microtel_leaf_internal_wire_len_field(SPAN_ID_BYTES) +
           (s->parent_span_id != NULL ? microtel_leaf_internal_wire_len_field(SPAN_ID_BYTES) : 0u) +
           opt_len_field(s->name_len) + opt_varint_field(s->kind) +
           opt_fixed64_field(s->start_time_unix_nano) + opt_fixed64_field(s->end_time_unix_nano);
}

static size_t span_size(const batch_t* b, const span_t* s)
{
    cursor_t c = {0u, 0u};
    event_t ev;
    size_t n = span_scalars_size(s) + microtel_leaf_internal_wire_attrs_size(ATTRS_SPAN, b, s);
    while (microtel_leaf_internal_next_event(b, s, &c, &ev))
    {
        n += microtel_leaf_internal_wire_len_field(event_size(&ev));
    }
    if (s->has_status)
    {
        n += microtel_leaf_internal_wire_len_field(status_size(s));
    }
    return n;
}

/* Every span as repeated Span fields. */
static size_t spans_size(const batch_t* b)
{
    cursor_t c = {0u, 0u};
    span_t s;
    size_t n = 0u;
    while (microtel_leaf_internal_next_span(b, &c, &s))
    {
        n += microtel_leaf_internal_wire_len_field(span_size(b, &s));
    }
    return n;
}

/* ------------------------------------------------------------------------ */
/* Emitting                                                                 */
/* ------------------------------------------------------------------------ */

static void emit_event(wire_out* out, const event_t* ev)
{
    microtel_leaf_internal_wire_put_varint_field(out, TAG_SPAN_EVENTS, event_size(ev));
    put_opt_fixed64_field(out, TAG_EVENT_TIME, ev->time_unix_nano);
    put_opt_len_field(out, TAG_EVENT_NAME, ev->name, ev->name_len);
    microtel_leaf_internal_wire_emit_attrs(out, ATTRS_EVENT, NULL, ev);
}

static void emit_span_scalars(wire_out* out, const span_t* s)
{
    microtel_leaf_internal_wire_put_len_field(out, TAG_SPAN_TRACE_ID, s->trace_id, TRACE_ID_BYTES);
    microtel_leaf_internal_wire_put_len_field(out, TAG_SPAN_SPAN_ID, s->span_id, SPAN_ID_BYTES);
    if (s->parent_span_id != NULL)
    {
        microtel_leaf_internal_wire_put_len_field(
            out, TAG_SPAN_PARENT_SPAN_ID, s->parent_span_id, SPAN_ID_BYTES);
    }
    put_opt_len_field(out, TAG_SPAN_NAME, s->name, s->name_len);
    put_opt_varint_field(out, TAG_SPAN_KIND, s->kind);
    put_opt_fixed64_field(out, TAG_SPAN_START, s->start_time_unix_nano);
    put_opt_fixed64_field(out, TAG_SPAN_END, s->end_time_unix_nano);
}

static void emit_span(wire_out* out, const batch_t* b, const span_t* s)
{
    cursor_t c = {0u, 0u};
    event_t ev;
    microtel_leaf_internal_wire_put_varint_field(out, TAG_SS_SPANS, span_size(b, s));
    emit_span_scalars(out, s);
    microtel_leaf_internal_wire_emit_attrs(out, ATTRS_SPAN, b, s);
    while (!out->failed && microtel_leaf_internal_next_event(b, s, &c, &ev))
    {
        emit_event(out, &ev);
    }
    if (s->has_status)
    {
        microtel_leaf_internal_wire_put_varint_field(out, TAG_SPAN_STATUS, status_size(s));
        put_opt_len_field(out, TAG_STATUS_MESSAGE, s->status_message, s->status_message_len);
        put_opt_varint_field(out, TAG_STATUS_CODE, s->status_code);
    }
}

static void emit_spans(wire_out* out, const batch_t* b)
{
    cursor_t c = {0u, 0u};
    span_t s;
    while (!out->failed && microtel_leaf_internal_next_span(b, &c, &s))
    {
        emit_span(out, b, &s);
    }
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                              */
/* ------------------------------------------------------------------------ */

microtel_leaf_status_t microtel_leaf_internal_encode_wire(const microtel_leaf_internal_batch* batch,
                                                          const microtel_leaf_internal_sink* sink,
                                                          void* scratch,
                                                          size_t scratch_size,
                                                          size_t* written)
{
    const size_t resource_len = microtel_leaf_internal_wire_attrs_size(ATTRS_RESOURCE, batch, NULL);
    const size_t scope_len = scope_size(batch);
    const size_t scope_spans_len =
        microtel_leaf_internal_wire_len_field(scope_len) + spans_size(batch);
    const size_t resource_spans_len = microtel_leaf_internal_wire_len_field(resource_len) +
                                      microtel_leaf_internal_wire_len_field(scope_spans_len);
    const size_t total = microtel_leaf_internal_wire_len_field(resource_spans_len);
    wire_out out;
    (void)scratch;
    (void)scratch_size;
    *written = 0u;
    if (sink->write == NULL && total > sink->cap)
    {
        *written = total;
        return MICROTEL_LEAF_ERR_BUFFER_SMALL;
    }
    out.next = sink->buf;
    out.sink = sink;
    out.failed = 0;
    microtel_leaf_internal_wire_put_varint_field(
        &out, TAG_REQUEST_RESOURCE_SPANS, resource_spans_len);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RS_RESOURCE, resource_len);
    microtel_leaf_internal_wire_emit_attrs(&out, ATTRS_RESOURCE, batch, NULL);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RS_SCOPE_SPANS, scope_spans_len);
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_SS_SCOPE, scope_len);
    emit_scope(&out, batch);
    emit_spans(&out, batch);
    if (out.failed)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *written = total;
    return MICROTEL_LEAF_OK;
}

#endif /* MICROTEL_LEAF_TRACES */
