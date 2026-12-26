/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The wire encoder backend (docs/leaf-concentrator-design.md §2.2, ICP 0051),
 * the part every signal's request shares: protobuf field sizing and writing,
 * and the KeyValue and AnyValue messages of every attribute list, the
 * Resource's and each enabled signal's (the request around a signal's items
 * is in backend_wire.h). No generated descriptors, no encoder runtime, no
 * third-party header; the only libc call is memcpy. Each signal's items are
 * in its own file (backend_wire_trace.c, backend_wire_metrics.c,
 * backend_wire_logs.c). Compiled in every build.
 *
 * The leaf emits fixed message shapes, so the encoder is two flat families of
 * functions, one per message: `*_size` computes a message's body length
 * arithmetically from the batch, and `emit_*` writes its tag, that length and
 * its fields. Nothing recurses.
 *
 * Byte identity with the upb backend (§2.3): fields in ascending field-number
 * order; proto3 strings, enums and fixed64 timestamps omitted when 0 or empty;
 * the AnyValue member always written, being a oneof.
 *
 * Streaming mode hands each field to the sink as it is produced, a header
 * (tag and varint, or tag and fixed64) or a string per write, and stops at the
 * first write the sink refuses. Multi-byte values are assembled a byte at a
 * time in a local array, so no access is unaligned whatever the alignment of
 * the record buffer or the output.
 */

#include "backend_wire.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Each attribute list's repeated KeyValue field: Resource, Span, Span.Event,
 * NumberDataPoint, HistogramDataPoint. */
#define TAG_RESOURCE_ATTRIBUTES TAG(1u, WT_LEN)
#define TAG_SPAN_ATTRIBUTES TAG(9u, WT_LEN)
#define TAG_EVENT_ATTRIBUTES TAG(3u, WT_LEN)
#define TAG_POINT_ATTRIBUTES TAG(7u, WT_LEN)
#define TAG_HISTOGRAM_POINT_ATTRIBUTES TAG(9u, WT_LEN)
#define TAG_LOG_ATTRIBUTES TAG(6u, WT_LEN)
/* KeyValue, AnyValue */
#define TAG_KV_KEY TAG(1u, WT_LEN)
#define TAG_KV_VALUE TAG(2u, WT_LEN)
#define TAG_ANY_STRING TAG(1u, WT_LEN)
#define TAG_ANY_BOOL TAG(2u, WT_VARINT)
#define TAG_ANY_INT TAG(3u, WT_VARINT)
#define TAG_ANY_DOUBLE TAG(4u, WT_I64)

#define BOOL_BYTES 1u
#define VARINT_MAX_BYTES 10u
#define VARINT_MORE 0x80u
#define BYTE_SHIFT 8u
#define BYTE_MASK 0xffu

/* A walk over one list of attributes: where it is, and the attribute read. */
typedef struct attr_walk
{
    microtel_leaf_internal_cursor cursor;
    microtel_leaf_kv_t kv;
} attr_walk;

/* The next attribute of a list: the trace batch's Resource, or the
 * attributes of `owner`, a span or an event; or `owner` itself, a metrics
 * or logs batch's Resource or a point's or record's attributes. Four
 * arguments, so all pass in registers on a 32-bit Arm and no frame on the
 * encode path holds a list descriptor. A signal's lists are read only when
 * that signal is compiled in, so a trace-only build compiles the trace lists
 * alone. */
static int next_attr(attr_kind kind,
                     const microtel_leaf_internal_batch* b,
                     const void* owner,
                     attr_walk* w)
{
#if MICROTEL_LEAF_METRICS
    if (kind == ATTRS_METRICS_RESOURCE)
    {
        return microtel_leaf_internal_next_metrics_resource_attr(
            (const microtel_leaf_internal_metrics_batch*)owner, &w->cursor, &w->kv);
    }
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (kind == ATTRS_POINT || kind == ATTRS_HISTOGRAM_POINT)
#else
    if (kind == ATTRS_POINT)
#endif
    {
        return microtel_leaf_internal_next_point_attr(
            (const microtel_leaf_internal_point*)owner, &w->cursor, &w->kv);
    }
#endif
#if MICROTEL_LEAF_LOGS
    if (kind == ATTRS_LOGS_RESOURCE)
    {
        return microtel_leaf_internal_next_logs_resource_attr(
            (const microtel_leaf_internal_logs_batch*)owner, &w->cursor, &w->kv);
    }
    if (kind == ATTRS_LOG)
    {
        return microtel_leaf_internal_next_log_attr(
            (const microtel_leaf_internal_log*)owner, &w->cursor, &w->kv);
    }
#endif
#if MICROTEL_LEAF_TRACES
    switch (kind)
    {
        case ATTRS_RESOURCE:
            return microtel_leaf_internal_next_resource_attr(b, &w->cursor, &w->kv);
        case ATTRS_SPAN:
            return microtel_leaf_internal_next_attr(
                b, (const microtel_leaf_internal_span*)owner, &w->cursor, &w->kv);
        default:
            return microtel_leaf_internal_next_event_attr(
                (const microtel_leaf_internal_event*)owner, &w->cursor, &w->kv);
    }
#else
    (void)kind;
    (void)b;
    (void)owner;
    (void)w;
    return 0;
#endif
}

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

size_t microtel_leaf_internal_wire_len_field(size_t len)
{
    return TAG_BYTES + varint_size(len) + len;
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
            return microtel_leaf_internal_wire_len_field(kv->value.s.len);
    }
}

/* The KeyValue body. The key is never empty: the core rejects one. */
static size_t kv_size(const microtel_leaf_kv_t* kv)
{
    return microtel_leaf_internal_wire_len_field(kv->key_len) +
           microtel_leaf_internal_wire_len_field(any_value_size(kv));
}

size_t microtel_leaf_internal_wire_attrs_size(attr_kind kind,
                                              const microtel_leaf_internal_batch* b,
                                              const void* owner)
{
    attr_walk w;
    size_t n = 0u;
    w.cursor.pos = 0u;
    w.cursor.index = 0u;
    while (next_attr(kind, b, owner, &w))
    {
        n += microtel_leaf_internal_wire_len_field(kv_size(&w.kv));
    }
    return n;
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

void microtel_leaf_internal_wire_put_varint_field(wire_out* out, uint8_t tag, uint64_t v)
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

void microtel_leaf_internal_wire_put_fixed64_field(wire_out* out, uint8_t tag, uint64_t v)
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

#if MICROTEL_LEAF_METRIC_HISTOGRAM
void microtel_leaf_internal_wire_put_fixed64(wire_out* out, uint64_t v)
{
    uint8_t b[FIXED64_BYTES];
    size_t i;
    for (i = 0u; i < sizeof(b); ++i)
    {
        b[i] = (uint8_t)(v & BYTE_MASK);
        v >>= BYTE_SHIFT;
    }
    wire_put(out, b, sizeof(b));
}
#endif

void microtel_leaf_internal_wire_put_len_field(wire_out* out,
                                               uint8_t tag,
                                               const void* bytes,
                                               size_t len)
{
    microtel_leaf_internal_wire_put_varint_field(out, tag, len);
    wire_put(out, bytes, len);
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
            microtel_leaf_internal_wire_put_varint_field(
                out, TAG_ANY_BOOL, kv->value.b != 0 ? 1u : 0u);
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            /* int64, not sint64: a negative value is a ten-byte varint. */
            microtel_leaf_internal_wire_put_varint_field(out, TAG_ANY_INT, (uint64_t)kv->value.i);
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
            /* The bit pattern, so -0.0 and NaN payloads survive. */
            memcpy(&bits, &kv->value.d, sizeof(bits));
            microtel_leaf_internal_wire_put_fixed64_field(out, TAG_ANY_DOUBLE, bits);
            break;
        default:
            microtel_leaf_internal_wire_put_len_field(
                out, TAG_ANY_STRING, kv->value.s.ptr, kv->value.s.len);
            break;
    }
}

/* One KeyValue as field `tag` of the enclosing message. */
static void emit_kv(wire_out* out, uint8_t tag, const microtel_leaf_kv_t* kv)
{
    microtel_leaf_internal_wire_put_varint_field(out, tag, kv_size(kv));
    microtel_leaf_internal_wire_put_len_field(out, TAG_KV_KEY, kv->key, kv->key_len);
    microtel_leaf_internal_wire_put_varint_field(out, TAG_KV_VALUE, any_value_size(kv));
    emit_any_value(out, kv);
}

void microtel_leaf_internal_wire_emit_attrs(wire_out* out,
                                            attr_kind kind,
                                            const microtel_leaf_internal_batch* b,
                                            const void* owner)
{
    /* Each list's repeated KeyValue field, by attr_kind. */
    static const uint8_t tags[] = {
        [ATTRS_RESOURCE] = TAG_RESOURCE_ATTRIBUTES,
        [ATTRS_SPAN] = TAG_SPAN_ATTRIBUTES,
        [ATTRS_EVENT] = TAG_EVENT_ATTRIBUTES,
#if MICROTEL_LEAF_METRICS
        [ATTRS_METRICS_RESOURCE] = TAG_RESOURCE_ATTRIBUTES,
        [ATTRS_POINT] = TAG_POINT_ATTRIBUTES,
#endif
#if MICROTEL_LEAF_METRIC_HISTOGRAM
        [ATTRS_HISTOGRAM_POINT] = TAG_HISTOGRAM_POINT_ATTRIBUTES,
#endif
#if MICROTEL_LEAF_LOGS
        [ATTRS_LOGS_RESOURCE] = TAG_RESOURCE_ATTRIBUTES,
        [ATTRS_LOG] = TAG_LOG_ATTRIBUTES,
#endif
    };
    attr_walk w;
    w.cursor.pos = 0u;
    w.cursor.index = 0u;
    while (!out->failed && next_attr(kind, b, owner, &w))
    {
        emit_kv(out, tags[kind], &w.kv);
    }
}

#if MICROTEL_LEAF_TRACES + MICROTEL_LEAF_METRICS + MICROTEL_LEAF_LOGS > 1
/* The one copy of the request writer a leaf with several signals shares. */
microtel_leaf_status_t microtel_leaf_internal_wire_request(
    const wire_signal* signal,
    const void* batch,
    const microtel_leaf_internal_scope* scope,
    const microtel_leaf_internal_sink* sink,
    size_t* written)
{
    /* The trace lists read `b`, the others `owner`. */
    WIRE_REQUEST_BODY(signal->resource,
                      (const microtel_leaf_internal_batch*)batch,
                      batch,
                      signal->items_size,
                      signal->emit_items,
                      batch,
                      *scope,
                      sink,
                      written);
}
#endif
