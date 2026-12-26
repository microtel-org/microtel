/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file backend_wire.h
 * @brief What the wire backend's files share (ICP 0051; docs/leaf-metrics-
 *        logs-design.md §1.4): protobuf field sizing and writing, the
 *        KeyValue lists of every signal's messages (backend_wire.c), and what
 *        a request holds around its items: the Resource and the
 *        InstrumentationScope. Each signal's items are in its own file
 *        (backend_wire_trace.c, backend_wire_metrics.c, backend_wire_logs.c).
 *        Not installed.
 *
 * Every field number here is at most 15, so every tag is one byte.
 */

#ifndef MICROTEL_LEAF_BACKEND_WIRE_H
#define MICROTEL_LEAF_BACKEND_WIRE_H

#include "leaf_internal.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* Wire types and the one-byte tag of field `n` (n <= 15). */
#define WT_VARINT 0u
#define WT_I64 1u
#define WT_LEN 2u
#define TAG_SHIFT 3u
#define TAG(n, wt) ((uint8_t)(((n) << TAG_SHIFT) | (wt)))

/* InstrumentationScope */
#define TAG_SCOPE_NAME TAG(1u, WT_LEN)
#define TAG_SCOPE_VERSION TAG(2u, WT_LEN)

#define TAG_BYTES 1u
#define FIXED64_BYTES 8u
#define VARINT_SHIFT 7u
#define VARINT_LOW 0x7fu

/* Which list of attributes an attribute walk reads: a batch's Resource, or
 * the attributes of a signal's item. Every value exists in every build; a
 * list whose signal or kind is compiled out is never walked. The trace lists
 * read the trace batch; the metrics lists read only their `owner`, the
 * metrics batch (its Resource) or a point, a NumberDataPoint's or a
 * HistogramDataPoint's (the same list in another field); the logs lists
 * likewise, the logs batch or a record. */
typedef enum attr_kind
{
    ATTRS_RESOURCE,
    ATTRS_SPAN,
    ATTRS_EVENT,
    ATTRS_METRICS_RESOURCE,
    ATTRS_POINT,
    ATTRS_HISTOGRAM_POINT,
    ATTRS_LOGS_RESOURCE,
    ATTRS_LOG
} attr_kind;

/* Where the bytes go. Buffer mode has been sized to fit before the first
 * write, so it only advances `next`; streaming mode latches `failed`. */
typedef struct wire_out
{
    uint8_t* next;
    const microtel_leaf_internal_sink* sink;
    int failed;
} wire_out;

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

static inline size_t varint_size(uint64_t v)
{
    size_t n = 1u;
    while (v > VARINT_LOW)
    {
        v >>= VARINT_SHIFT;
        ++n;
    }
    return n;
}

/** A length-delimited field: tag, length, body. */
size_t microtel_leaf_internal_wire_len_field(size_t len);

/* A proto3 string or bytes field, absent when empty. */
static inline size_t opt_len_field(size_t len)
{
    return len == 0u ? 0u : microtel_leaf_internal_wire_len_field(len);
}

/* A proto3 varint (enum) field, absent when 0. */
static inline size_t opt_varint_field(uint64_t v)
{
    return v == 0u ? 0u : TAG_BYTES + varint_size(v);
}

/* A proto3 fixed64 field, absent when 0. */
static inline size_t opt_fixed64_field(uint64_t v)
{
    return v == 0u ? 0u : TAG_BYTES + FIXED64_BYTES;
}

/** A list of attributes as repeated KeyValue fields: the batch's Resource, or
 *  the attributes of `owner`, a signal's item (attr_kind). */
size_t microtel_leaf_internal_wire_attrs_size(attr_kind kind,
                                              const microtel_leaf_internal_batch* b,
                                              const void* owner);

/* ------------------------------------------------------------------------ */
/* Writing                                                                  */
/* ------------------------------------------------------------------------ */

/** A tag and a varint: a varint field, or a length-delimited field's header. */
void microtel_leaf_internal_wire_put_varint_field(wire_out* out, uint8_t tag, uint64_t v);

/** A tag and a little-endian fixed64. */
void microtel_leaf_internal_wire_put_fixed64_field(wire_out* out, uint8_t tag, uint64_t v);

/** A little-endian fixed64 with no tag: one element of a packed repeated
 *  field. Defined with the histogram kind, its one user. */
void microtel_leaf_internal_wire_put_fixed64(wire_out* out, uint64_t v);

/** A tag, a length and `len` bytes. */
void microtel_leaf_internal_wire_put_len_field(wire_out* out,
                                               uint8_t tag,
                                               const void* bytes,
                                               size_t len);

static inline void put_opt_len_field(wire_out* out, uint8_t tag, const void* bytes, size_t len)
{
    if (len != 0u)
    {
        microtel_leaf_internal_wire_put_len_field(out, tag, bytes, len);
    }
}

static inline void put_opt_varint_field(wire_out* out, uint8_t tag, uint64_t v)
{
    if (v != 0u)
    {
        microtel_leaf_internal_wire_put_varint_field(out, tag, v);
    }
}

static inline void put_opt_fixed64_field(wire_out* out, uint8_t tag, uint64_t v)
{
    if (v != 0u)
    {
        microtel_leaf_internal_wire_put_fixed64_field(out, tag, v);
    }
}

/** A list of attributes, as sized by microtel_leaf_internal_wire_attrs_size,
 *  each as the list's repeated KeyValue field. */
void microtel_leaf_internal_wire_emit_attrs(wire_out* out,
                                            attr_kind kind,
                                            const microtel_leaf_internal_batch* b,
                                            const void* owner);

/* ------------------------------------------------------------------------ */
/* The request                                                              */
/* ------------------------------------------------------------------------ */

/* Every signal's request has one shape, with the same field numbers:
 * Request { Resource<Signal>s { Resource, Scope<Signal>s {
 * InstrumentationScope, items } } }. */
#define TAG_REQUEST_RESOURCE_ITEMS TAG(1u, WT_LEN)
#define TAG_RI_RESOURCE TAG(1u, WT_LEN)
#define TAG_RI_SCOPE_ITEMS TAG(2u, WT_LEN)
#define TAG_SI_SCOPE TAG(1u, WT_LEN)

/* The body of a function that writes a request and returns its status, with
 * the backend entry points' contract (leaf_internal.h). It sizes the whole
 * request first, so a buffer that it does not fit is left as it is (ICP 0051
 * Decision 4). `resource`, `b` and `owner` name the Resource's attribute list
 * (microtel_leaf_internal_wire_attrs_size), `scope` is a
 * microtel_leaf_internal_scope, not a pointer to one, and `items_size` and
 * `emit_items` size and write the signal's items, as repeated fields.
 *
 * A macro, not a function, for the leaf with one signal: its entry point then
 * calls its own functions directly and is as small as if written out. A leaf
 * with several signals expands it once, in backend_wire.c
 * (microtel_leaf_internal_wire_request), which costs an indirect call and
 * saves a copy per signal. */
#define WIRE_REQUEST_BODY(resource, b, owner, items_size, emit_items, batch, scope, sink, written) \
    const size_t resource_len = microtel_leaf_internal_wire_attrs_size((resource), (b), (owner));  \
    const size_t scope_len = opt_len_field((scope).name_len) + opt_len_field((scope).version_len); \
    const size_t scope_items_len =                                                                 \
        microtel_leaf_internal_wire_len_field(scope_len) + (items_size)(batch);                    \
    const size_t resource_items_len = microtel_leaf_internal_wire_len_field(resource_len) +        \
                                      microtel_leaf_internal_wire_len_field(scope_items_len);      \
    const size_t total = microtel_leaf_internal_wire_len_field(resource_items_len);                \
    wire_out out;                                                                                  \
    *(written) = 0u;                                                                               \
    if ((sink)->write == NULL && total > (sink)->cap)                                              \
    {                                                                                              \
        *(written) = total;                                                                        \
        return MICROTEL_LEAF_ERR_BUFFER_SMALL;                                                     \
    }                                                                                              \
    out.next = (sink)->buf;                                                                        \
    out.sink = (sink);                                                                             \
    out.failed = 0;                                                                                \
    microtel_leaf_internal_wire_put_varint_field(                                                  \
        &out, TAG_REQUEST_RESOURCE_ITEMS, resource_items_len);                                     \
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RI_RESOURCE, resource_len);             \
    microtel_leaf_internal_wire_emit_attrs(&out, (resource), (b), (owner));                        \
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_RI_SCOPE_ITEMS, scope_items_len);       \
    microtel_leaf_internal_wire_put_varint_field(&out, TAG_SI_SCOPE, scope_len);                   \
    put_opt_len_field(&out, TAG_SCOPE_NAME, (scope).name, (scope).name_len);                       \
    put_opt_len_field(&out, TAG_SCOPE_VERSION, (scope).version, (scope).version_len);              \
    (emit_items)(&out, (batch));                                                                   \
    if (out.failed)                                                                                \
    {                                                                                              \
        return MICROTEL_LEAF_ERR_ENCODE;                                                           \
    }                                                                                              \
    *(written) = total;                                                                            \
    return MICROTEL_LEAF_OK

#if MICROTEL_LEAF_TRACES + MICROTEL_LEAF_METRICS + MICROTEL_LEAF_LOGS > 1

/* What differs between the signals' requests; `batch` is the signal's own
 * batch type. */
typedef struct wire_signal
{
    attr_kind resource;
    size_t (*items_size)(const void* batch);
    void (*emit_items)(wire_out* out, const void* batch);
} wire_signal;

microtel_leaf_status_t microtel_leaf_internal_wire_request(
    const wire_signal* signal,
    const void* batch,
    const microtel_leaf_internal_scope* scope,
    const microtel_leaf_internal_sink* sink,
    size_t* written);

#define WIRE_REQUEST(kind, b, owner, size_fn, emit_fn, batch, sink, written)                       \
    static const wire_signal signal = {                                                            \
        .resource = (kind), .items_size = (size_fn), .emit_items = (emit_fn)};                     \
    return microtel_leaf_internal_wire_request(&signal, (batch), &(batch)->scope, (sink), (written))

#else

#define WIRE_REQUEST(kind, b, owner, size_fn, emit_fn, batch, sink, written)                       \
    WIRE_REQUEST_BODY(kind, b, owner, size_fn, emit_fn, batch, (batch)->scope, sink, written)

#endif

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_BACKEND_WIRE_H */
