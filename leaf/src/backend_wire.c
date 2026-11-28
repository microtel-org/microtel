/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The wire encoder backend (docs/leaf-concentrator-design.md §2.2, ICP 0051).
 * Writes the ExportTraceServiceRequest straight to protobuf wire bytes: no
 * generated descriptors, no encoder runtime, no third-party header. The only
 * libc call is memcpy.
 *
 * The leaf emits one fixed message shape, so the encoder is two flat families
 * of functions, one per message: `*_size` computes a message's body length
 * arithmetically from the batch, and `emit_*` writes its tag, that length and
 * its fields. Nothing recurses: the call graph follows the nesting Request >
 * ResourceSpans > ScopeSpans > Span > Event > KeyValue > AnyValue one level per
 * function. The request's own lengths are sized once, before the first byte
 * is written; each span and event is sized again when it is emitted, because
 * the backend keeps no state between messages.
 *
 * Byte identity with the nanopb and upb backends (§2.3): fields in ascending
 * field-number order; proto3 strings, enums and fixed64 timestamps omitted
 * when 0 or empty; the AnyValue member always written, being a oneof; Resource
 * and InstrumentationScope always present, Status only with `has_status`.
 * Every field number here is at most 15, so every tag is one byte.
 *
 * Buffer mode sizes the whole request first. When it does not fit, nothing
 * is written to the buffer and MICROTEL_LEAF_ERR_BUFFER_SMALL reports the
 * size (ICP 0051 Decision 4). Streaming mode hands each field to the sink as
 * it is produced, a header (tag and varint, or tag and fixed64) or a string
 * per write, and stops at the first write the sink refuses. Multi-byte values
 * are assembled a byte at a time in a local array, so no access is unaligned
 * whatever the alignment of the record buffer or the output.
 */

#include "leaf_internal.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Wire types and the one-byte tag of field `n` (n <= 15). */
#define WT_VARINT 0u
#define WT_I64 1u
#define WT_LEN 2u
#define TAG_SHIFT 3u
#define TAG(n, wt) ((uint8_t)(((n) << TAG_SHIFT) | (wt)))

/* ExportTraceServiceRequest, ResourceSpans, Resource */
#define TAG_REQUEST_RESOURCE_SPANS TAG(1u, WT_LEN)
#define TAG_RS_RESOURCE TAG(1u, WT_LEN)
#define TAG_RS_SCOPE_SPANS TAG(2u, WT_LEN)
#define TAG_RESOURCE_ATTRIBUTES TAG(1u, WT_LEN)
/* ScopeSpans, InstrumentationScope */
#define TAG_SS_SCOPE TAG(1u, WT_LEN)
#define TAG_SS_SPANS TAG(2u, WT_LEN)
#define TAG_SCOPE_NAME TAG(1u, WT_LEN)
#define TAG_SCOPE_VERSION TAG(2u, WT_LEN)
/* Span */
#define TAG_SPAN_TRACE_ID TAG(1u, WT_LEN)
#define TAG_SPAN_SPAN_ID TAG(2u, WT_LEN)
#define TAG_SPAN_PARENT_SPAN_ID TAG(4u, WT_LEN)
#define TAG_SPAN_NAME TAG(5u, WT_LEN)
#define TAG_SPAN_KIND TAG(6u, WT_VARINT)
#define TAG_SPAN_START TAG(7u, WT_I64)
#define TAG_SPAN_END TAG(8u, WT_I64)
#define TAG_SPAN_ATTRIBUTES TAG(9u, WT_LEN)
#define TAG_SPAN_EVENTS TAG(11u, WT_LEN)
#define TAG_SPAN_STATUS TAG(15u, WT_LEN)
/* Span.Event, Status (field 1 is reserved) */
#define TAG_EVENT_TIME TAG(1u, WT_I64)
#define TAG_EVENT_NAME TAG(2u, WT_LEN)
#define TAG_EVENT_ATTRIBUTES TAG(3u, WT_LEN)
#define TAG_STATUS_MESSAGE TAG(2u, WT_LEN)
#define TAG_STATUS_CODE TAG(3u, WT_VARINT)
/* KeyValue, AnyValue */
#define TAG_KV_KEY TAG(1u, WT_LEN)
#define TAG_KV_VALUE TAG(2u, WT_LEN)
#define TAG_ANY_STRING TAG(1u, WT_LEN)
#define TAG_ANY_BOOL TAG(2u, WT_VARINT)
#define TAG_ANY_INT TAG(3u, WT_VARINT)
#define TAG_ANY_DOUBLE TAG(4u, WT_I64)

#define TRACE_ID_BYTES 16u
#define SPAN_ID_BYTES 8u
#define TAG_BYTES 1u
#define FIXED64_BYTES 8u
#define BOOL_BYTES 1u
#define VARINT_MAX_BYTES 10u
#define VARINT_SHIFT 7u
#define VARINT_LOW 0x7fu
#define VARINT_MORE 0x80u
#define BYTE_SHIFT 8u
#define BYTE_MASK 0xffu

typedef microtel_leaf_internal_batch batch_t;
typedef microtel_leaf_internal_span span_t;
typedef microtel_leaf_internal_event event_t;
typedef microtel_leaf_internal_cursor cursor_t;

/* Which list of attributes an attribute walk reads. */
typedef enum attr_kind
{
    ATTRS_RESOURCE,
    ATTRS_SPAN,
    ATTRS_EVENT
} attr_kind;

/* Where the bytes go. Buffer mode has been sized to fit before the first
 * write, so it only advances `next`; streaming mode latches `failed`. */
typedef struct wire_out
{
    uint8_t* next;
    const microtel_leaf_internal_sink* sink;
    int failed;
} wire_out;

/* A walk over one list of attributes: where it is, and the attribute read. */
typedef struct attr_walk
{
    cursor_t cursor;
    microtel_leaf_kv_t kv;
} attr_walk;

/* The next attribute of a list: the batch's Resource, or the attributes of
 * `owner`, a span or an event. Four arguments, so all pass in registers on a
 * 32-bit Arm and no frame on the encode path holds a list descriptor. */
static int next_attr(attr_kind kind, const batch_t* b, const void* owner, attr_walk* w)
{
    switch (kind)
    {
        case ATTRS_RESOURCE:
            return microtel_leaf_internal_next_resource_attr(b, &w->cursor, &w->kv);
        case ATTRS_SPAN:
            return microtel_leaf_internal_next_attr(b, (const span_t*)owner, &w->cursor, &w->kv);
        default:
            return microtel_leaf_internal_next_event_attr(
                (const event_t*)owner, &w->cursor, &w->kv);
    }
}

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

static size_t varint_size(uint64_t v)
{
    size_t n = 1u;
    while (v > VARINT_LOW)
    {
        v >>= VARINT_SHIFT;
        ++n;
    }
    return n;
}

/* A length-delimited field: tag, length, body. */
static size_t len_field(size_t len)
{
    return TAG_BYTES + varint_size(len) + len;
}

/* A proto3 string or bytes field, absent when empty. */
static size_t opt_len_field(size_t len)
{
    return len == 0u ? 0u : len_field(len);
}

/* A proto3 varint (enum) field, absent when 0. */
static size_t opt_varint_field(uint64_t v)
{
    return v == 0u ? 0u : TAG_BYTES + varint_size(v);
}

/* A proto3 fixed64 field, absent when 0. */
static size_t opt_fixed64_field(uint64_t v)
{
    return v == 0u ? 0u : TAG_BYTES + FIXED64_BYTES;
}

/* The AnyValue body: its one oneof member, always present. */
static size_t any_value_size(const microtel_leaf_kv_t* kv)
{
    switch (kv->type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            return TAG_BYTES + BOOL_BYTES;
        case MICROTEL_LEAF_VALUE_INT64:
            return TAG_BYTES + varint_size((uint64_t)kv->value.i);
        case MICROTEL_LEAF_VALUE_DOUBLE:
            return TAG_BYTES + FIXED64_BYTES;
        default:
            return len_field(kv->value.s.len);
    }
}

/* The KeyValue body. The key is never empty: the core rejects one. */
static size_t kv_size(const microtel_leaf_kv_t* kv)
{
    return len_field(kv->key_len) + len_field(any_value_size(kv));
}

/* A list of attributes as repeated KeyValue fields. */
static size_t attrs_size(attr_kind kind, const batch_t* b, const void* owner)
{
    attr_walk w;
    size_t n = 0u;
    w.cursor.pos = 0u;
    w.cursor.index = 0u;
    while (next_attr(kind, b, owner, &w))
    {
        n += len_field(kv_size(&w.kv));
    }
    return n;
}

static size_t event_size(const event_t* ev)
{
    return opt_fixed64_field(ev->time_unix_nano) + opt_len_field(ev->name_len) +
           attrs_size(ATTRS_EVENT, NULL, ev);
}

static size_t status_size(const span_t* s)
{
    return opt_len_field(s->status_message_len) + opt_varint_field(s->status_code);
}

/* Span fields 1 to 8: the ids, name, kind and timestamps. */
static size_t span_scalars_size(const span_t* s)
{
    return len_field(TRACE_ID_BYTES) + len_field(SPAN_ID_BYTES) +
           (s->parent_span_id != NULL ? len_field(SPAN_ID_BYTES) : 0u) +
           opt_len_field(s->name_len) + opt_varint_field(s->kind) +
           opt_fixed64_field(s->start_time_unix_nano) + opt_fixed64_field(s->end_time_unix_nano);
}

static size_t span_size(const batch_t* b, const span_t* s)
{
    cursor_t c = {0u, 0u};
    event_t ev;
    size_t n = span_scalars_size(s) + attrs_size(ATTRS_SPAN, b, s);
    while (microtel_leaf_internal_next_event(b, s, &c, &ev))
    {
        n += len_field(event_size(&ev));
    }
    if (s->has_status)
    {
        n += len_field(status_size(s));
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
        n += len_field(span_size(b, &s));
    }
    return n;
}

static size_t scope_size(const batch_t* b)
{
    return opt_len_field(b->scope_name_len) + opt_len_field(b->scope_version_len);
}

/* ------------------------------------------------------------------------ */
/* Writing                                                                  */
/* ------------------------------------------------------------------------ */

static void wire_put(wire_out* out, const void* bytes, size_t len)
{
    if (out->failed || len == 0u)
    {
        return;
    }
    if (out->sink->write != NULL)
    {
        out->failed = out->sink->write(out->sink->write_ctx, (const uint8_t*)bytes, len) != 0;
        return;
    }
    memcpy(out->next, bytes, len);
    out->next += len;
}

/* A tag and a varint: a varint field, or a length-delimited field's header. */
static void put_varint_field(wire_out* out, uint8_t tag, uint64_t v)
{
    uint8_t b[TAG_BYTES + VARINT_MAX_BYTES];
    size_t n = TAG_BYTES;
    b[0] = tag;
    while (v > VARINT_LOW)
    {
        b[n++] = (uint8_t)((v & VARINT_LOW) | VARINT_MORE);
        v >>= VARINT_SHIFT;
    }
    b[n++] = (uint8_t)v;
    wire_put(out, b, n);
}

/* A tag and a little-endian fixed64. */
static void put_fixed64_field(wire_out* out, uint8_t tag, uint64_t v)
{
    uint8_t b[TAG_BYTES + FIXED64_BYTES];
    size_t i;
    b[0] = tag;
    for (i = TAG_BYTES; i < sizeof(b); ++i)
    {
        b[i] = (uint8_t)(v & BYTE_MASK);
        v >>= BYTE_SHIFT;
    }
    wire_put(out, b, sizeof(b));
}

static void put_len_field(wire_out* out, uint8_t tag, const void* bytes, size_t len)
{
    put_varint_field(out, tag, len);
    wire_put(out, bytes, len);
}

static void put_opt_len_field(wire_out* out, uint8_t tag, const void* bytes, size_t len)
{
    if (len != 0u)
    {
        put_len_field(out, tag, bytes, len);
    }
}

static void put_opt_varint_field(wire_out* out, uint8_t tag, uint64_t v)
{
    if (v != 0u)
    {
        put_varint_field(out, tag, v);
    }
}

static void put_opt_fixed64_field(wire_out* out, uint8_t tag, uint64_t v)
{
    if (v != 0u)
    {
        put_fixed64_field(out, tag, v);
    }
}

/* ------------------------------------------------------------------------ */
/* Emitting                                                                 */
/* ------------------------------------------------------------------------ */

static void emit_any_value(wire_out* out, const microtel_leaf_kv_t* kv)
{
    uint64_t bits;
    switch (kv->type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            put_varint_field(out, TAG_ANY_BOOL, kv->value.b != 0 ? 1u : 0u);
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            /* int64, not sint64: a negative value is a ten-byte varint. */
            put_varint_field(out, TAG_ANY_INT, (uint64_t)kv->value.i);
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
            /* The bit pattern, so -0.0 and NaN payloads survive. */
            memcpy(&bits, &kv->value.d, sizeof(bits));
            put_fixed64_field(out, TAG_ANY_DOUBLE, bits);
            break;
        default:
            put_len_field(out, TAG_ANY_STRING, kv->value.s.ptr, kv->value.s.len);
            break;
    }
}

/* One KeyValue as field `tag` of the enclosing message. */
static void emit_kv(wire_out* out, uint8_t tag, const microtel_leaf_kv_t* kv)
{
    put_varint_field(out, tag, kv_size(kv));
    put_len_field(out, TAG_KV_KEY, kv->key, kv->key_len);
    put_varint_field(out, TAG_KV_VALUE, any_value_size(kv));
    emit_any_value(out, kv);
}

static void emit_attrs(wire_out* out, attr_kind kind, const batch_t* b, const void* owner)
{
    /* Each list's repeated KeyValue field, by attr_kind. */
    static const uint8_t tags[] = {
        TAG_RESOURCE_ATTRIBUTES, TAG_SPAN_ATTRIBUTES, TAG_EVENT_ATTRIBUTES};
    attr_walk w;
    w.cursor.pos = 0u;
    w.cursor.index = 0u;
    while (!out->failed && next_attr(kind, b, owner, &w))
    {
        emit_kv(out, tags[kind], &w.kv);
    }
}

static void emit_event(wire_out* out, const event_t* ev)
{
    put_varint_field(out, TAG_SPAN_EVENTS, event_size(ev));
    put_opt_fixed64_field(out, TAG_EVENT_TIME, ev->time_unix_nano);
    put_opt_len_field(out, TAG_EVENT_NAME, ev->name, ev->name_len);
    emit_attrs(out, ATTRS_EVENT, NULL, ev);
}

static void emit_span_scalars(wire_out* out, const span_t* s)
{
    put_len_field(out, TAG_SPAN_TRACE_ID, s->trace_id, TRACE_ID_BYTES);
    put_len_field(out, TAG_SPAN_SPAN_ID, s->span_id, SPAN_ID_BYTES);
    if (s->parent_span_id != NULL)
    {
        put_len_field(out, TAG_SPAN_PARENT_SPAN_ID, s->parent_span_id, SPAN_ID_BYTES);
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
    put_varint_field(out, TAG_SS_SPANS, span_size(b, s));
    emit_span_scalars(out, s);
    emit_attrs(out, ATTRS_SPAN, b, s);
    while (!out->failed && microtel_leaf_internal_next_event(b, s, &c, &ev))
    {
        emit_event(out, &ev);
    }
    if (s->has_status)
    {
        put_varint_field(out, TAG_SPAN_STATUS, status_size(s));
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
    const size_t resource_len = attrs_size(ATTRS_RESOURCE, batch, NULL);
    const size_t scope_len = scope_size(batch);
    const size_t scope_spans_len = len_field(scope_len) + spans_size(batch);
    const size_t resource_spans_len = len_field(resource_len) + len_field(scope_spans_len);
    const size_t total = len_field(resource_spans_len);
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
    put_varint_field(&out, TAG_REQUEST_RESOURCE_SPANS, resource_spans_len);
    put_varint_field(&out, TAG_RS_RESOURCE, resource_len);
    emit_attrs(&out, ATTRS_RESOURCE, batch, NULL);
    put_varint_field(&out, TAG_RS_SCOPE_SPANS, scope_spans_len);
    put_varint_field(&out, TAG_SS_SCOPE, scope_len);
    put_opt_len_field(&out, TAG_SCOPE_NAME, batch->scope_name, batch->scope_name_len);
    put_opt_len_field(&out, TAG_SCOPE_VERSION, batch->scope_version, batch->scope_version_len);
    emit_spans(&out, batch);
    if (out.failed)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *written = total;
    return MICROTEL_LEAF_OK;
}
