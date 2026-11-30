/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The leaf core (docs/leaf-concentrator-design.md §1, docs/leaf-metrics-logs-
 * design.md §1.1): the state's size guards, the version and feature mask,
 * config validation, init and free, the persistent Resource and scope, and
 * attribute validation and packing. Compiled in every build; the signals'
 * files are listed in leaf_core.h. Includes no encoder header.
 *
 * Where the Resource and scope live
 * ---------------------------------
 *
 * They are written once at init, into the record buffer, and never move:
 *
 *   - traces on: at the top of the buffer, above the chunk arena that holds
 *     the spans (leaf_arena.c);
 *   - traces off: at the start of the buffer, as the first allocation of the
 *     append-only region (leaf_region.c). The arena is then not linked.
 *
 * All access to records in the caller's buffer goes through memcpy, so the
 * buffer needs no particular alignment and no object is accessed through an
 * incompatible type.
 */

#include "leaf_core.h"

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LEAF_MAGIC 0x4c454146u /* "LEAF" */
#define MAX_BUFFER 0xfffffff0u

static const char k_reserved_prefix[] = "microtel.leaf.";

/* §1.4: the real state fits the caller's opaque storage, with its alignment. */
_Static_assert(sizeof(leaf_state) <= sizeof(microtel_leaf_t),
               "leaf_state outgrew MICROTEL_LEAF_STATE_WORDS");
_Static_assert(alignof(leaf_state) <= alignof(microtel_leaf_t),
               "leaf_state needs more alignment than microtel_leaf_t");
/* §1.4: the attribute layout is frozen for 1.x; its union holds a 64-bit
 * scalar or a pointer-and-length pair. */
_Static_assert(sizeof(((microtel_leaf_kv_t*)0)->value) >= sizeof(int64_t),
               "microtel_leaf_kv_t value union shrank");

microtel_leaf_status_t microtel_leaf_internal_check_leaf(const microtel_leaf_t* leaf)
{
    if (leaf == NULL)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    if (cstate_of(leaf)->magic != LEAF_MAGIC)
    {
        return MICROTEL_LEAF_ERR_STATE;
    }
    return MICROTEL_LEAF_OK;
}

/* ------------------------------------------------------------------------ */
/* Attributes: validation and packing                                       */
/* ------------------------------------------------------------------------ */

/* A packed attribute: this header, the key bytes, then the string bytes. */
typedef struct kv_hdr
{
    uint64_t scalar; /* int64, double bits, or bool */
    uint32_t key_len;
    uint32_t str_len;
    uint32_t type;
    uint32_t pad;
} kv_hdr;

int microtel_leaf_internal_kv_valid(const microtel_leaf_kv_t* kv)
{
    if (kv->key == NULL || kv->key_len == 0u || kv->type > MICROTEL_LEAF_VALUE_STRING)
    {
        return 0;
    }
    return kv->type != MICROTEL_LEAF_VALUE_STRING || kv->value.s.ptr != NULL ||
           kv->value.s.len == 0u;
}

static size_t kv_str_len(const microtel_leaf_kv_t* kv)
{
    return kv->type == MICROTEL_LEAF_VALUE_STRING ? kv->value.s.len : 0u;
}

uint64_t microtel_leaf_internal_kv_size(const microtel_leaf_kv_t* kv)
{
    return (uint64_t)sizeof(kv_hdr) + (uint64_t)kv->key_len + (uint64_t)kv_str_len(kv);
}

uint64_t microtel_leaf_internal_kv_scalar(const microtel_leaf_kv_t* kv)
{
    uint64_t bits = 0;
    switch (kv->type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            bits = kv->value.b != 0 ? 1u : 0u;
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            bits = (uint64_t)kv->value.i;
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
            memcpy(&bits, &kv->value.d, sizeof(bits));
            break;
        default:
            break;
    }
    return bits;
}

uint32_t microtel_leaf_internal_pack_kv(uint8_t* dst, const microtel_leaf_kv_t* kv)
{
    kv_hdr hdr;
    const size_t str_len = kv_str_len(kv);
    memset(&hdr, 0, sizeof(hdr));
    hdr.scalar = microtel_leaf_internal_kv_scalar(kv);
    hdr.key_len = (uint32_t)kv->key_len;
    hdr.str_len = (uint32_t)str_len;
    hdr.type = (uint32_t)kv->type;
    memcpy(dst, &hdr, sizeof(hdr));
    memcpy(dst + sizeof(hdr), kv->key, kv->key_len);
    if (str_len > 0u)
    {
        memcpy(dst + sizeof(hdr) + kv->key_len, kv->value.s.ptr, str_len);
    }
    return (uint32_t)microtel_leaf_internal_kv_size(kv);
}

uint32_t microtel_leaf_internal_unpack_kv(const uint8_t* src, microtel_leaf_kv_t* out)
{
    kv_hdr hdr;
    memcpy(&hdr, src, sizeof(hdr));
    memset(out, 0, sizeof(*out));
    out->key = (const char*)(src + sizeof(hdr));
    out->key_len = hdr.key_len;
    out->type = (microtel_leaf_value_type_t)hdr.type;
    switch (out->type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            out->value.b = hdr.scalar != 0u ? 1 : 0;
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            out->value.i = (int64_t)hdr.scalar;
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
            memcpy(&out->value.d, &hdr.scalar, sizeof(out->value.d));
            break;
        default:
            out->value.s.ptr = out->key + hdr.key_len;
            out->value.s.len = hdr.str_len;
            break;
    }
    return (uint32_t)sizeof(hdr) + hdr.key_len + hdr.str_len;
}

static int has_reserved_prefix(const microtel_leaf_kv_t* kv)
{
    const size_t n = sizeof(k_reserved_prefix) - 1u;
    return kv->key_len >= n && memcmp(kv->key, k_reserved_prefix, n) == 0;
}

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                */
/* ------------------------------------------------------------------------ */

uint32_t microtel_leaf_version(void)
{
    return MICROTEL_LEAF_VERSION;
}

uint32_t microtel_leaf_features(void)
{
    return MICROTEL_LEAF_FEATURES;
}

/* Ids are trace-only (§1.1): without traces the random source may be NULL. */
static int config_scalars_valid(const microtel_leaf_config_t* c)
{
    if ((MICROTEL_LEAF_TRACES && c->random_bytes == NULL) ||
        c->time_mode > MICROTEL_LEAF_TIME_BOOT_RELATIVE)
    {
        return 0;
    }
    if (c->now_ns == NULL && c->time_mode != MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED)
    {
        return 0;
    }
    return (c->scratch == NULL) == (c->scratch_size == 0u);
}

static int config_valid(const microtel_leaf_config_t* c)
{
    size_t i;
    if (!config_scalars_valid(c) || (c->resource == NULL && c->resource_count > 0u))
    {
        return 0;
    }
    if ((c->scope_name == NULL && c->scope_name_len > 0u) ||
        (c->scope_version == NULL && c->scope_version_len > 0u))
    {
        return 0;
    }
    for (i = 0; i < c->resource_count; ++i)
    {
        if (!microtel_leaf_internal_kv_valid(&c->resource[i]) ||
            has_reserved_prefix(&c->resource[i]))
        {
            return 0;
        }
    }
    return 1;
}

static uint64_t persistent_size(const microtel_leaf_config_t* c)
{
    uint64_t total = (uint64_t)c->scope_name_len + (uint64_t)c->scope_version_len;
    size_t i;
    for (i = 0; i < c->resource_count; ++i)
    {
        total += microtel_leaf_internal_kv_size(&c->resource[i]);
    }
    return total;
}

#if MICROTEL_LEAF_TRACES
/* The offset of the Resource and scope, or NONE32 when they do not fit: the
 * top of the buffer, above the chunk arena. */
static uint32_t persistent_offset(uint32_t usable, uint64_t persistent)
{
    return persistent > usable ? NONE32 : usable - (uint32_t)persistent;
}
#else
/* The offset of the Resource and scope, or NONE32 when they do not fit: the
 * first allocation of the append-only region over the buffer. */
static uint32_t persistent_offset(uint32_t usable, uint64_t persistent)
{
    microtel_leaf_internal_region region = {.size = usable, .used = 0u};
    return microtel_leaf_internal_region_alloc(&region, persistent);
}
#endif

/* Writes the Resource and scope at `off`. With traces on, the chunk arena
 * grows down from there. */
static void write_persistent(leaf_state* st, const microtel_leaf_config_t* c, uint32_t off)
{
    size_t i;
    st->persist_off = off;
    st->data_low = off;
    st->resource_off = off;
    st->resource_count = (uint32_t)c->resource_count;
    for (i = 0; i < c->resource_count; ++i)
    {
        off += microtel_leaf_internal_pack_kv(st->buf + off, &c->resource[i]);
    }
    st->scope_name_off = off;
    st->scope_name_len = (uint32_t)c->scope_name_len;
    if (c->scope_name_len > 0u)
    {
        memcpy(st->buf + off, c->scope_name, c->scope_name_len);
    }
    off += st->scope_name_len;
    st->scope_version_off = off;
    st->scope_version_len = (uint32_t)c->scope_version_len;
    if (c->scope_version_len > 0u)
    {
        memcpy(st->buf + off, c->scope_version, c->scope_version_len);
    }
}

static void init_state(leaf_state* st, const microtel_leaf_config_t* c, void* buf, uint32_t size)
{
    memset(st, 0, sizeof(*st));
    st->time_mode = (uint32_t)c->time_mode;
    st->now_ns = c->now_ns;
    st->clock_ctx = c->clock_ctx;
    st->random_bytes = c->random_bytes;
    st->random_ctx = c->random_ctx;
    st->scratch = c->scratch;
    st->scratch_size = c->scratch_size;
    st->buf = (uint8_t*)buf;
    st->buf_size = size;
    st->boot_id = c->boot_id;
#if MICROTEL_LEAF_TRACES
    microtel_leaf_internal_trace_init(st, c);
#endif
}

microtel_leaf_status_t microtel_leaf_init(microtel_leaf_t* leaf,
                                          size_t leaf_size,
                                          const microtel_leaf_config_t* config,
                                          void* record_buffer,
                                          size_t record_buffer_size)
{
    microtel_leaf_config_t c;
    uint32_t usable;
    uint32_t off;
    if (leaf == NULL || leaf_size < sizeof(microtel_leaf_t) || config == NULL ||
        record_buffer == NULL || config->struct_size < sizeof(microtel_leaf_config_t))
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    memcpy(&c, config, sizeof(c));
    if (!config_valid(&c))
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    usable = record_buffer_size > MAX_BUFFER ? MAX_BUFFER : (uint32_t)record_buffer_size;
    off = persistent_offset(usable, persistent_size(&c));
    if (off == NONE32)
    {
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    init_state(state_of(leaf), &c, record_buffer, usable);
    write_persistent(state_of(leaf), &c, off);
    state_of(leaf)->magic = LEAF_MAGIC;
    return MICROTEL_LEAF_OK;
}

void microtel_leaf_free(microtel_leaf_t* leaf)
{
    if (leaf != NULL)
    {
        memset(leaf, 0, sizeof(*leaf));
    }
}

void microtel_leaf_get_counters(const microtel_leaf_t* leaf,
                                microtel_leaf_counters_t* out,
                                size_t out_size)
{
    microtel_leaf_counters_t c;
    const size_t n = out_size < sizeof(c) ? out_size : sizeof(c);
    if (leaf == NULL || out == NULL)
    {
        return;
    }
    memset(&c, 0, sizeof(c));
    if (microtel_leaf_internal_check_leaf(leaf) == MICROTEL_LEAF_OK)
    {
        c = cstate_of(leaf)->counters;
    }
    memcpy(out, &c, n);
}
