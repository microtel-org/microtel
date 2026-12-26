/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf_core.h
 * @brief What the leaf core's own files share (docs/leaf-metrics-logs-design.md
 *        §1.1): the state kept in the caller's `microtel_leaf_t` and the
 *        cross-file helpers. Not installed, and never included by a backend,
 *        which sees only the batch view of leaf_internal.h.
 *
 * The files, and when each is compiled:
 *
 *  - leaf_core.c, always: state, config, init and free, attribute packing;
 *  - leaf_time.c, always: the clock, clock_sync, a payload's time mode;
 *  - leaf_payload.c, always: the payload header (reserved attributes, the
 *    Resource cursor) and size bounds; the sinks are inline below;
 *  - leaf_region.c, with metrics or logs: the append-only region (and, with
 *    both, the one copy of leaf_attr_set.h);
 *  - leaf_arena.c, with traces: the span table and chunk arena;
 *  - leaf_trace.c, with traces: spans, ids, trace cursors, the trace encode;
 *  - leaf_metrics.c, with metrics: the instrument and series tables, metric
 *    cursors, the metrics encode;
 *  - leaf_metrics_histogram.c, with the histogram kind: bounds, buckets and a
 *    histogram series' aggregate;
 *  - leaf_logs.c, with logs: the log buffer, log cursors, the logs encode.
 */

#ifndef MICROTEL_LEAF_CORE_H
#define MICROTEL_LEAF_CORE_H

#include "leaf_internal.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define NONE32 0xffffffffu
#define NONE16 0xffffu

/* Upper-bound sizes for the encoded-size bounds (leaf-concentrator-design.md §1.8). */
#define BOUND_TAG 2u     /* every field number here is < 2048 */
#define BOUND_LEN 5u     /* a length below 2^32 */
#define BOUND_VARINT 10u /* the longest varint */
#define BOUND_FIXED64 8u

/* ------------------------------------------------------------------------ */
/* The leaf state, in the caller's microtel_leaf_t                          */
/* ------------------------------------------------------------------------ */

/* Every field exists in every build (§1.1): a switch changes what is used,
 * never the layout. */
typedef struct leaf_state
{
    uint32_t magic;
    uint32_t time_mode;
    uint64_t (*now_ns)(void* ctx);
    void* clock_ctx;
    void (*random_bytes)(void* ctx, uint8_t* out, size_t len);
    void* random_ctx;
    void* scratch;
    size_t scratch_size;
    uint8_t* buf;
    uint32_t buf_size;
    uint32_t persist_off;
    uint32_t data_low;
    uint32_t resource_off;
    uint32_t resource_count;
    uint32_t scope_name_off;
    uint32_t scope_name_len;
    uint32_t scope_version_off;
    uint32_t scope_version_len;
    uint32_t boot_id;
    uint16_t slot_count;
    uint16_t next_gen;
    uint16_t ended_head;
    uint16_t ended_tail;
    uint32_t ended_count;
    uint16_t max_attrs;
    uint16_t max_events;
    uint16_t max_event_attrs;
    uint16_t synced;
    uint64_t device_key;
    uint64_t id_counter;
    uint64_t sync_unix;
    uint64_t sync_leaf;
    microtel_leaf_counters_t counters;
    uint8_t* metrics; /* the series buffer (leaf_metrics.c), or NULL before the attach */
    uint8_t* logs;    /* the log buffer (leaf_logs.c), or NULL before the attach */
} leaf_state;

static inline leaf_state* state_of(microtel_leaf_t* leaf)
{
    return (leaf_state*)leaf->microtel_private;
}

static inline const leaf_state* cstate_of(const microtel_leaf_t* leaf)
{
    return (const leaf_state*)leaf->microtel_private;
}

/* ------------------------------------------------------------------------ */
/* leaf_core.c                                                              */
/* ------------------------------------------------------------------------ */

/** NULL leaf: ERR_ARG. Not initialised or freed: ERR_STATE. */
microtel_leaf_status_t microtel_leaf_internal_check_leaf(const microtel_leaf_t* leaf);

/** A key, a known type, and a string value with a pointer when it has bytes. */
int microtel_leaf_internal_kv_valid(const microtel_leaf_kv_t* kv);

/** Packed size, in 64 bits so that on a 32-bit target no length can overflow
 *  it. On a 64-bit target a length near SIZE_MAX, which no object has, wraps. */
uint64_t microtel_leaf_internal_kv_size(const microtel_leaf_kv_t* kv);

/** The value of a non-string attribute as 64 bits: int64, double bits, or bool. */
uint64_t microtel_leaf_internal_kv_scalar(const microtel_leaf_kv_t* kv);

/** Writes a packed attribute at `dst`; returns the bytes written. */
uint32_t microtel_leaf_internal_pack_kv(uint8_t* dst, const microtel_leaf_kv_t* kv);

/** Reads a packed attribute at `src` into a view; returns its size. */
uint32_t microtel_leaf_internal_unpack_kv(const uint8_t* src, microtel_leaf_kv_t* out);

/* ------------------------------------------------------------------------ */
/* leaf_time.c                                                              */
/* ------------------------------------------------------------------------ */

/** The leaf clock, or 0 without one. */
uint64_t microtel_leaf_internal_read_clock(const leaf_state* st);

/** A payload's time (§5): its mode, and the encode time E as the leaf read it. */
typedef struct microtel_leaf_internal_payload_time
{
    uint64_t encode_time; /**< E, on the leaf clock */
    uint64_t offset;      /**< added to every leaf-clock timestamp */
    uint32_t mode;        /**< the configured mode, or stamped while unsynced */
    int has_clock;
} microtel_leaf_internal_payload_time;

/** Decides a payload's time mode and conversion; reads the clock once. */
void microtel_leaf_internal_payload_time_of(const leaf_state* st,
                                            microtel_leaf_internal_payload_time* out);

/* ------------------------------------------------------------------------ */
/* leaf_payload.c                                                           */
/* ------------------------------------------------------------------------ */

/** Starts a payload's batch: the scope, the time mode and conversion, and the
 *  reserved attributes every signal carries (§3.8, §5). Reads the clock
 *  once, for the encode time. */
void microtel_leaf_internal_begin_batch(const leaf_state* st, microtel_leaf_internal_batch* b);

/** Appends an int64 reserved Resource attribute to `b`. */
void microtel_leaf_internal_add_reserved(microtel_leaf_internal_batch* b,
                                         const char* key,
                                         size_t key_len,
                                         int64_t v);

/** The reserved-attribute writer every signal's batch shares: appends an
 *  int64 attribute to `reserved`, which has room for `capacity`; a full list
 *  is left as it is. */
void microtel_leaf_internal_put_reserved(microtel_leaf_kv_t* reserved,
                                         size_t* count,
                                         size_t capacity,
                                         const char* key,
                                         size_t key_len,
                                         int64_t v);

/** Starts a metrics payload's batch (docs/leaf-metrics-logs-design.md §2.3):
 *  the scope, the reserved attributes up to the boot id (proto 2, signal 1,
 *  `seq`, the time keys, `boot_id` when non-zero), and both point times, the
 *  attach time and the encode time in the payload's frame. Reads the clock
 *  once. */
void microtel_leaf_internal_begin_metrics_batch(const leaf_state* st,
                                                microtel_leaf_internal_metrics_batch* b,
                                                uint32_t seq,
                                                uint64_t attach_time);

/** Starts a logs payload's batch: as for metrics, with signal 2, and the
 *  offset that converts each record's time. Reads the clock once. */
void microtel_leaf_internal_begin_logs_batch(const leaf_state* st,
                                             microtel_leaf_internal_logs_batch* b,
                                             uint32_t seq);

/* The sinks an encode writes to (§1.8), after checking the leaf and the
 * arguments. Inline: each has one caller per signal's encode, and a call
 * costs flash. */
static inline microtel_leaf_status_t buffer_sink(const microtel_leaf_t* leaf,
                                                 microtel_leaf_internal_sink* sink,
                                                 uint8_t* out,
                                                 size_t out_size,
                                                 const size_t* written)
{
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK && (written == NULL || (out == NULL && out_size > 0u)))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    memset(sink, 0, sizeof(*sink));
    sink->buf = out;
    sink->cap = out_size;
    return status;
}

static inline microtel_leaf_status_t stream_sink(const microtel_leaf_t* leaf,
                                                 microtel_leaf_internal_sink* sink,
                                                 int (*write)(void* ctx,
                                                              const uint8_t* bytes,
                                                              size_t len),
                                                 void* write_ctx,
                                                 const size_t* written)
{
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK && (write == NULL || written == NULL))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    memset(sink, 0, sizeof(*sink));
    sink->write = write;
    sink->write_ctx = write_ctx;
    return status;
}

/** Upper bound on a length-delimited field of `len` bytes. */
static inline size_t microtel_leaf_internal_bound_field(size_t len)
{
    return BOUND_TAG + BOUND_LEN + len;
}

/** Upper bound on one attribute as a KeyValue field. */
size_t microtel_leaf_internal_bound_kv(const microtel_leaf_kv_t* kv);

/* ------------------------------------------------------------------------ */
/* leaf_region.c: the append-only region (§1.2)                             */
/* ------------------------------------------------------------------------ */

/** A bump allocator over `size` bytes, of which the first `used` are taken. */
typedef struct microtel_leaf_internal_region
{
    uint32_t size;
    uint32_t used;
} microtel_leaf_internal_region;

/** Takes the next `size` bytes. Returns their offset, or NONE32 when they do
 *  not fit; the region is then unchanged. */
uint32_t microtel_leaf_internal_region_alloc(microtel_leaf_internal_region* region, uint64_t size);

/* ------------------------------------------------------------------------ */
/* leaf_metrics_histogram.c: a histogram series' aggregate                  */
/* ------------------------------------------------------------------------ */

/** The most explicit bounds an instrument has (design §2.2 question 2). */
#define MICROTEL_LEAF_INTERNAL_MAX_BOUNDS 15u

/** Bytes of a histogram series' aggregate with `bound_count` bounds: min and
 *  max (int64), then a uint32 count per bucket. The sum is the series
 *  header's value, and the count the buckets' sum, so neither is here. */
static inline uint32_t microtel_leaf_internal_histogram_size(size_t bound_count)
{
    return (uint32_t)((2u * sizeof(int64_t)) + (sizeof(uint32_t) * (bound_count + 1u)));
}

/** 1 to MICROTEL_LEAF_INTERNAL_MAX_BOUNDS bounds, strictly ascending as
 *  int64s and as doubles, none negative. */
int microtel_leaf_internal_histogram_bounds_valid(const int64_t* bounds, size_t bound_count);

/** Writes a new series' aggregate at `aggregate`, holding `value`. */
void microtel_leaf_internal_histogram_init(uint8_t* aggregate,
                                           const int64_t* bounds,
                                           size_t bound_count,
                                           int64_t value);

/** Adds `value` to the aggregate at `aggregate`: its bucket, min and max. */
void microtel_leaf_internal_histogram_record(uint8_t* aggregate,
                                             const int64_t* bounds,
                                             size_t bound_count,
                                             int64_t value);

/* ------------------------------------------------------------------------ */
/* leaf_trace.c                                                             */
/* ------------------------------------------------------------------------ */

/** The trace part of init: span table, caps and the device key (§1.6.1). */
void microtel_leaf_internal_trace_init(leaf_state* st, const microtel_leaf_config_t* c);

/** The trace id and then the span id of an open or ended span, in the record
 *  buffer until the leaf's next trace call; NULL for a stale handle. Defined
 *  with logs, its one user. */
const uint8_t* microtel_leaf_internal_span_ids(const leaf_state* st, microtel_leaf_span_t span);

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_CORE_H */
