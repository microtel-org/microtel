/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What every payload shares (docs/leaf-concentrator-design.md §3.8, §1.8;
 * docs/leaf-metrics-logs-design.md §1.1): the payload header (the Resource
 * with its reserved attributes, and the scope), the sinks an encode writes
 * to, and the size bounds of the header's parts. Compiled in every build.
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

#define ADD_RESERVED(batch, key, value)                                                            \
    microtel_leaf_internal_add_reserved((batch), (key), sizeof(key) - 1u, (value))

/* ------------------------------------------------------------------------ */
/* The payload header                                                       */
/* ------------------------------------------------------------------------ */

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

void microtel_leaf_internal_begin_batch(const leaf_state* st, microtel_leaf_internal_batch* b)
{
    microtel_leaf_internal_payload_time t;
    microtel_leaf_internal_payload_time_of(st, &t);
    memset(b, 0, sizeof(*b));
    b->core = st;
    b->scope_name = (const char*)st->buf + st->scope_name_off;
    b->scope_name_len = st->scope_name_len;
    b->scope_version = (const char*)st->buf + st->scope_version_off;
    b->scope_version_len = st->scope_version_len;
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

int microtel_leaf_internal_next_resource_attr(const microtel_leaf_internal_batch* batch,
                                              microtel_leaf_internal_cursor* cursor,
                                              microtel_leaf_kv_t* out)
{
    const leaf_state* st = (const leaf_state*)batch->core;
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
    if (cursor->index - st->resource_count < batch->reserved_count)
    {
        *out = batch->reserved[cursor->index - st->resource_count];
        ++cursor->index;
        return 1;
    }
    return 0;
}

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
