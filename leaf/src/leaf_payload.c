/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What every payload shares (docs/leaf-concentrator-design.md §3.8, §1.8;
 * docs/leaf-metrics-logs-design.md §1.1, §1.4, §2.3): the payload header
 * (the Resource with its reserved attributes, and the scope) of the trace, the
 * metrics and the logs batch, the reserved-attribute writer, and the size
 * bounds of the header's parts. Compiled in every build.
 */

#include "leaf_core.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WIRE_PROTO_VERSION 1

static const char k_key_proto[] = "microtel.leaf.proto";
static const char k_key_time_mode[] = "microtel.leaf.time_mode";
static const char k_key_encode_time[] = "microtel.leaf.encode_time";
static const char k_key_sync_age[] = "microtel.leaf.sync_age";
static const char k_key_boot_id[] = "microtel.leaf.boot_id";

/* Whether the trace header shares the other signals' writer (put_header_keys). */
#define TRACE_HEADER_SHARED (MICROTEL_LEAF_TRACES && (MICROTEL_LEAF_METRICS || MICROTEL_LEAF_LOGS))

#define ADD_RESERVED(batch, key, value)                                                            \
    microtel_leaf_internal_add_reserved((batch), (key), sizeof(key) - 1u, (value))
#define PUT_RESERVED(list, count, capacity, key, value)                                            \
    microtel_leaf_internal_put_reserved(                                                           \
        (list), (count), (capacity), (key), sizeof(key) - 1u, (value))

/* ------------------------------------------------------------------------ */
/* The payload header                                                       */
/* ------------------------------------------------------------------------ */

#if !TRACE_HEADER_SHARED

void microtel_leaf_internal_add_reserved(microtel_leaf_internal_batch* b,
                                         const char* key,
                                         size_t key_len,
                                         int64_t v)
{
    microtel_leaf_kv_t* kv = &b->reserved[b->reserved_count++];
    memset(kv, 0, sizeof(*kv));
    kv->key = key;
    kv->key_len = key_len;
    kv->type = MICROTEL_LEAF_VALUE_INT64;
    kv->value.i = v;
}

/* The trace header writes its keys inline, as v1.4.0 did: sharing the writer
 * below would cost the trace-only leaf 82 bytes of flash and 8 of stack, and
 * ICP 0049 promises it no change. A leaf with another signal has that writer
 * anyway, and uses it for the trace header too, which saves flash there. */
void microtel_leaf_internal_begin_batch(const leaf_state* st, microtel_leaf_internal_batch* b)
{
    microtel_leaf_internal_payload_time t;
    microtel_leaf_internal_payload_time_of(st, &t);
    memset(b, 0, sizeof(*b));
    b->core = st;
    b->scope.name = (const char*)st->buf + st->scope_name_off;
    b->scope.name_len = st->scope_name_len;
    b->scope.version = (const char*)st->buf + st->scope_version_off;
    b->scope.version_len = st->scope_version_len;
    b->time_offset = t.offset;
    ADD_RESERVED(b, k_key_proto, WIRE_PROTO_VERSION);
    ADD_RESERVED(b, k_key_time_mode, (int64_t)t.mode);
    if (t.has_clock)
    {
        ADD_RESERVED(b, k_key_encode_time, (int64_t)(t.encode_time + t.offset));
    }
    if (t.mode == MICROTEL_LEAF_TIME_SYNC_RELATIVE)
    {
        ADD_RESERVED(b, k_key_sync_age, (int64_t)(t.encode_time - st->sync_leaf));
    }
    if (t.mode == MICROTEL_LEAF_TIME_BOOT_RELATIVE)
    {
        ADD_RESERVED(b, k_key_boot_id, (int64_t)st->boot_id);
    }
}

#endif /* !TRACE_HEADER_SHARED */

/* The Resource cursor every signal's batch shares: the configured attributes,
 * then `reserved`. */
static int resource_attr(const leaf_state* st,
                         const microtel_leaf_kv_t* reserved,
                         size_t reserved_count,
                         microtel_leaf_internal_cursor* cursor,
                         microtel_leaf_kv_t* out)
{
    if (cursor->index == 0u)
    {
        cursor->pos = st->resource_off;
    }
    if (cursor->index < st->resource_count)
    {
        cursor->pos += microtel_leaf_internal_unpack_kv(st->buf + cursor->pos, out);
        ++cursor->index;
        return 1;
    }
    if (cursor->index - st->resource_count < reserved_count)
    {
        *out = reserved[cursor->index - st->resource_count];
        ++cursor->index;
        return 1;
    }
    return 0;
}

int microtel_leaf_internal_next_resource_attr(const microtel_leaf_internal_batch* batch,
                                              microtel_leaf_internal_cursor* cursor,
                                              microtel_leaf_kv_t* out)
{
    return resource_attr(
        (const leaf_state*)batch->core, batch->reserved, batch->reserved_count, cursor, out);
}

#if MICROTEL_LEAF_METRICS || MICROTEL_LEAF_LOGS

/* Contract version 2 and the signal numbers (ICP 0050 Decision 4). */
#define WIRE_PROTO_VERSION_SIGNALS 2
#define SIGNAL_TRACES 0 /* not sent: a trace payload keeps version 1 and has no signal key */
#define SIGNAL_METRICS 1
#define SIGNAL_LOGS 2

static const char k_key_signal[] = "microtel.leaf.signal";
static const char k_key_seq[] = "microtel.leaf.seq";

void microtel_leaf_internal_put_reserved(microtel_leaf_kv_t* reserved,
                                         size_t* count,
                                         size_t capacity,
                                         const char* key,
                                         size_t key_len,
                                         int64_t v)
{
    microtel_leaf_kv_t* kv;
    if (*count >= capacity)
    {
        return;
    }
    kv = &reserved[(*count)++];
    memset(kv, 0, sizeof(*kv));
    kv->key = key;
    kv->key_len = key_len;
    kv->type = MICROTEL_LEAF_VALUE_INT64;
    kv->value.i = v;
}

/* A batch's list of reserved attributes. */
typedef struct reserved_list
{
    microtel_leaf_kv_t* items;
    size_t* count;
    size_t capacity;
} reserved_list;

/* The keys after the version, signal and sequence number: the time mode, the
 * encode time with a clock, the sync age when synced (§3.8, §5), then the
 * boot id whenever it is non-zero (ICP 0050 Decision 4), or on a trace
 * payload, in boot-relative mode. */
static void put_time_keys(const leaf_state* st,
                          const microtel_leaf_internal_payload_time* t,
                          microtel_leaf_kv_t* reserved,
                          size_t* count,
                          size_t capacity,
                          int signal)
{
    PUT_RESERVED(reserved, count, capacity, k_key_time_mode, (int64_t)t->mode);
    if (t->has_clock)
    {
        PUT_RESERVED(
            reserved, count, capacity, k_key_encode_time, (int64_t)(t->encode_time + t->offset));
    }
    if (t->mode == MICROTEL_LEAF_TIME_SYNC_RELATIVE)
    {
        PUT_RESERVED(
            reserved, count, capacity, k_key_sync_age, (int64_t)(t->encode_time - st->sync_leaf));
    }
    if (signal == SIGNAL_TRACES ? t->mode == MICROTEL_LEAF_TIME_BOOT_RELATIVE : st->boot_id != 0u)
    {
        PUT_RESERVED(reserved, count, capacity, k_key_boot_id, (int64_t)st->boot_id);
    }
}

static void set_scope(const leaf_state* st, microtel_leaf_internal_scope* scope)
{
    scope->name = (const char*)st->buf + st->scope_name_off;
    scope->name_len = st->scope_name_len;
    scope->version = (const char*)st->buf + st->scope_version_off;
    scope->version_len = st->scope_version_len;
}

/* The reserved keys up to the boot id, into an empty list. `seq` is unused for
 * traces, which have no sequence number. */
static void put_header_keys(const leaf_state* st,
                            const microtel_leaf_internal_payload_time* t,
                            const reserved_list* list,
                            int signal,
                            uint32_t seq)
{
    PUT_RESERVED(list->items,
                 list->count,
                 list->capacity,
                 k_key_proto,
                 signal == SIGNAL_TRACES ? WIRE_PROTO_VERSION : WIRE_PROTO_VERSION_SIGNALS);
    if (signal != SIGNAL_TRACES)
    {
        PUT_RESERVED(list->items, list->count, list->capacity, k_key_signal, signal);
        PUT_RESERVED(list->items, list->count, list->capacity, k_key_seq, (int64_t)seq);
    }
    put_time_keys(st, t, list->items, list->count, list->capacity, signal);
}

#if TRACE_HEADER_SHARED

void microtel_leaf_internal_add_reserved(microtel_leaf_internal_batch* b,
                                         const char* key,
                                         size_t key_len,
                                         int64_t v)
{
    microtel_leaf_internal_put_reserved(
        b->reserved, &b->reserved_count, MICROTEL_LEAF_INTERNAL_MAX_RESERVED, key, key_len, v);
}

void microtel_leaf_internal_begin_batch(const leaf_state* st, microtel_leaf_internal_batch* b)
{
    microtel_leaf_internal_payload_time t;
    const reserved_list keys = {.items = b->reserved,
                                .count = &b->reserved_count,
                                .capacity = MICROTEL_LEAF_INTERNAL_MAX_RESERVED};
    microtel_leaf_internal_payload_time_of(st, &t);
    memset(b, 0, sizeof(*b));
    b->core = st;
    set_scope(st, &b->scope);
    b->time_offset = t.offset;
    put_header_keys(st, &t, &keys, SIGNAL_TRACES, 0u);
}

#endif /* TRACE_HEADER_SHARED */

#endif /* MICROTEL_LEAF_METRICS || MICROTEL_LEAF_LOGS */

#if MICROTEL_LEAF_METRICS

void microtel_leaf_internal_begin_metrics_batch(const leaf_state* st,
                                                microtel_leaf_internal_metrics_batch* b,
                                                uint32_t seq,
                                                uint64_t attach_time)
{
    microtel_leaf_internal_payload_time t;
    const reserved_list keys = {.items = b->reserved,
                                .count = &b->reserved_count,
                                .capacity = MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED};
    microtel_leaf_internal_payload_time_of(st, &t);
    memset(b, 0, sizeof(*b));
    b->core = st;
    set_scope(st, &b->scope);
    b->start_time_unix_nano = attach_time + t.offset;
    b->time_unix_nano = t.encode_time + t.offset;
    put_header_keys(st, &t, &keys, SIGNAL_METRICS, seq);
}

int microtel_leaf_internal_next_metrics_resource_attr(
    const microtel_leaf_internal_metrics_batch* batch,
    microtel_leaf_internal_cursor* cursor,
    microtel_leaf_kv_t* out)
{
    return resource_attr(
        (const leaf_state*)batch->core, batch->reserved, batch->reserved_count, cursor, out);
}

#endif /* MICROTEL_LEAF_METRICS */

#if MICROTEL_LEAF_LOGS

void microtel_leaf_internal_begin_logs_batch(const leaf_state* st,
                                             microtel_leaf_internal_logs_batch* b,
                                             uint32_t seq)
{
    microtel_leaf_internal_payload_time t;
    const reserved_list keys = {.items = b->reserved,
                                .count = &b->reserved_count,
                                .capacity = MICROTEL_LEAF_INTERNAL_MAX_LOGS_RESERVED};
    microtel_leaf_internal_payload_time_of(st, &t);
    memset(b, 0, sizeof(*b));
    b->core = st;
    set_scope(st, &b->scope);
    b->time_offset = t.offset;
    put_header_keys(st, &t, &keys, SIGNAL_LOGS, seq);
}

int microtel_leaf_internal_next_logs_resource_attr(const microtel_leaf_internal_logs_batch* batch,
                                                   microtel_leaf_internal_cursor* cursor,
                                                   microtel_leaf_kv_t* out)
{
    return resource_attr(
        (const leaf_state*)batch->core, batch->reserved, batch->reserved_count, cursor, out);
}

#endif /* MICROTEL_LEAF_LOGS */

/* ------------------------------------------------------------------------ */
/* Size bounds (§1.8)                                                       */
/* ------------------------------------------------------------------------ */

size_t microtel_leaf_internal_bound_kv(const microtel_leaf_kv_t* kv)
{
    size_t value = BOUND_TAG + BOUND_VARINT;
    if (kv->type == MICROTEL_LEAF_VALUE_STRING)
    {
        value = microtel_leaf_internal_bound_field(kv->value.s.len);
    }
    return microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(kv->key_len) +
                                              microtel_leaf_internal_bound_field(value));
}
