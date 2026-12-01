/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file backend_wire.h
 * @brief What the wire backend's files share (ICP 0051; docs/leaf-metrics-
 *        logs-design.md §1.4): protobuf field sizing and writing, the
 *        KeyValue lists of every signal's messages (backend_wire.c), and the
 *        InstrumentationScope. Each signal's request is in its own file
 *        (backend_wire_trace.c, backend_wire_metrics.c). Not installed.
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
 * HistogramDataPoint's (the same list in another field). */
typedef enum attr_kind
{
    ATTRS_RESOURCE,
    ATTRS_SPAN,
    ATTRS_EVENT,
    ATTRS_METRICS_RESOURCE,
    ATTRS_POINT,
    ATTRS_HISTOGRAM_POINT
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
 *  the attributes of `owner`, a span or an event. */
size_t microtel_leaf_internal_wire_attrs_size(attr_kind kind,
                                              const microtel_leaf_internal_batch* b,
                                              const void* owner);

/* The InstrumentationScope body: name and version, each absent when empty. */
static inline size_t scope_size(const microtel_leaf_internal_batch* b)
{
    return opt_len_field(b->scope_name_len) + opt_len_field(b->scope_version_len);
}

/* The same, for a metrics batch. */
static inline size_t metrics_scope_size(const microtel_leaf_internal_metrics_batch* b)
{
    return opt_len_field(b->scope_name_len) + opt_len_field(b->scope_version_len);
}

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

/* The InstrumentationScope body, as sized by scope_size. */
static inline void emit_scope(wire_out* out, const microtel_leaf_internal_batch* b)
{
    put_opt_len_field(out, TAG_SCOPE_NAME, b->scope_name, b->scope_name_len);
    put_opt_len_field(out, TAG_SCOPE_VERSION, b->scope_version, b->scope_version_len);
}

/* The same, for a metrics batch, as sized by metrics_scope_size. */
static inline void emit_metrics_scope(wire_out* out, const microtel_leaf_internal_metrics_batch* b)
{
    put_opt_len_field(out, TAG_SCOPE_NAME, b->scope_name, b->scope_name_len);
    put_opt_len_field(out, TAG_SCOPE_VERSION, b->scope_version, b->scope_version_len);
}

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_BACKEND_WIRE_H */
