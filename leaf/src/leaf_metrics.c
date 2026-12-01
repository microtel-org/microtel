/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Metrics (docs/leaf-metrics-logs-design.md §2): the instrument table, the
 * series table, aggregation, the metric cursors the encoder backends read
 * (§1.4) and the metrics encode. Compiled when MICROTEL_LEAF_METRICS is 1.
 *
 * The series buffer
 * -----------------
 *
 * The caller's series buffer is an append-only region (leaf_region.c, §1.2):
 *
 *   [metrics_hdr][series][series]...
 *
 * The header is the signal's own state, kept here so the 256-byte leaf
 * state does not grow; the leaf state holds only a pointer to the buffer.
 * Each series is a series_hdr followed by its attributes, packed as
 * leaf_core.c packs every attribute, and for a histogram by its aggregate
 * (leaf_metrics_histogram.c). A series is never freed during a boot: values
 * are cumulative since the attach (§2.2 question 9).
 *
 * Every multi-byte field in the buffer is read and written through memcpy,
 * so the buffer needs no alignment (§1.2): Cortex-M0 and M0+ have no
 * unaligned word access.
 *
 * Series identity (§2.1)
 * ----------------------
 *
 * A series is (instrument, attribute set). A record call's attributes are
 * read in place, never copied to the stack: an attribute whose key appears
 * again later in the call is superseded (the last value wins) and is
 * skipped, so the call's set has no duplicate key, and neither has a stored
 * set. Matching is then exact: equal counts, and every remaining attribute of
 * the call found in the stored set with the same type and value.
 */

#include "leaf_core.h"

#if MICROTEL_LEAF_METRICS

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MICROTEL_LEAF_BACKEND_ENCODE
#error "MICROTEL_LEAF_BACKEND_ENCODE must name the backend entry point (leaf/CMakeLists.txt)"
#endif

/* The backend's metrics entry point: its trace entry point's name with
 * `_metrics` appended. */
#define METRICS_ENTRY_(base) base##_metrics
#define METRICS_ENTRY(base) METRICS_ENTRY_(base)
#define BACKEND_ENCODE_METRICS METRICS_ENTRY(MICROTEL_LEAF_BACKEND_ENCODE)

#define DEFAULT_MAX_ATTRS 4u
#define MAX_INSTRUMENTS 0xffffu
#define MAX_BUFFER 0xfffffff0u

static const char k_key_dropped_measurements[] = "microtel.leaf.dropped_measurements";

/* The kinds compiled in, by microtel_leaf_metric_kind_t value. Without the
 * histogram the table stops before it, and its kind is past the end. */
static const uint8_t k_kind_enabled[] = {
    MICROTEL_LEAF_METRIC_COUNTER,
    MICROTEL_LEAF_METRIC_UPDOWN_COUNTER,
    MICROTEL_LEAF_METRIC_GAUGE,
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    MICROTEL_LEAF_METRIC_HISTOGRAM,
#endif
};

/* The kinds whose measurements may not be negative (design §2.1, §2.2
 * question 2). */
#if MICROTEL_LEAF_METRIC_HISTOGRAM
#define NON_NEGATIVE(kind)                                                                         \
    ((kind) == MICROTEL_LEAF_METRIC_KIND_COUNTER || (kind) == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM)
#else
#define NON_NEGATIVE(kind) ((kind) == MICROTEL_LEAF_METRIC_KIND_COUNTER)
#endif

/* The signal's state, at the start of the series buffer. */
typedef struct metrics_hdr
{
    uint64_t attach_time; /* the leaf clock at the attach */
    const microtel_leaf_instrument_desc_t* instruments;
    microtel_leaf_internal_region region; /* the series, from sizeof(metrics_hdr) */
    uint32_t seq;                         /* successful encodes so far */
    uint16_t instrument_count;
    uint16_t max_attrs;
} metrics_hdr;

/* One series, followed by `attr_count` packed attributes and, for a
 * histogram, its aggregate. */
typedef struct series_hdr
{
    uint64_t value; /* a sum (a histogram's is a uint64) or gauge value, or a double gauge's bits */
    uint32_t size;  /* the whole record, this header included */
    uint16_t instrument;
    uint16_t attr_count;
} series_hdr;

/* The sizes leaf/README.md gives for sizing a series buffer. */
_Static_assert(sizeof(metrics_hdr) <= 32u, "metrics_hdr outgrew the documented 32 bytes");
_Static_assert(sizeof(series_hdr) == 16u, "series_hdr is not the documented 16 bytes");
/* A double gauge's value is kept as its 64-bit pattern (memcpy both ways). */
_Static_assert(sizeof(double) == sizeof(uint64_t), "a double gauge needs a 64-bit double");

/* What a record call does to a series' value. */
typedef struct measurement
{
    microtel_leaf_instrument_t inst;
    uint32_t kind;       /* the instrument kind the call is for */
    uint32_t value_type; /* MICROTEL_LEAF_VALUE_INT64 or _DOUBLE */
    uint64_t value;
} measurement;

static metrics_hdr get_hdr(const leaf_state* st)
{
    metrics_hdr h;
    memcpy(&h, st->metrics, sizeof(h));
    return h;
}

static void put_hdr(leaf_state* st, const metrics_hdr* h)
{
    memcpy(st->metrics, h, sizeof(*h));
}

static series_hdr get_series(const uint8_t* series, uint32_t off)
{
    series_hdr s;
    memcpy(&s, series + off, sizeof(s));
    return s;
}

/* ------------------------------------------------------------------------ */
/* Attach                                                                   */
/* ------------------------------------------------------------------------ */

static int desc_valid(const microtel_leaf_instrument_desc_t* d)
{
    if (d->name == NULL || d->name_len == 0u || (d->unit == NULL && d->unit_len > 0u))
    {
        return 0;
    }
    if ((uint32_t)d->kind >= sizeof(k_kind_enabled) || k_kind_enabled[d->kind] == 0u)
    {
        return 0;
    }
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (d->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM &&
        !microtel_leaf_internal_histogram_bounds_valid(d->bounds, d->bound_count))
    {
        return 0;
    }
#endif
    return d->value_type == MICROTEL_LEAF_VALUE_INT64 ||
           (d->value_type == MICROTEL_LEAF_VALUE_DOUBLE &&
            d->kind == MICROTEL_LEAF_METRIC_KIND_GAUGE);
}

static int metrics_config_valid(const microtel_leaf_metrics_config_t* c)
{
    size_t i;
    if (c->struct_size < sizeof(*c) || c->instruments == NULL || c->instrument_count == 0u ||
        c->instrument_count > MAX_INSTRUMENTS)
    {
        return 0;
    }
    for (i = 0; i < c->instrument_count; ++i)
    {
        if (!desc_valid(&c->instruments[i]))
        {
            return 0;
        }
    }
    return 1;
}

microtel_leaf_status_t microtel_leaf_metrics_attach(microtel_leaf_t* leaf,
                                                    const microtel_leaf_metrics_config_t* config,
                                                    void* series_buffer,
                                                    size_t series_buffer_size)
{
    metrics_hdr h;
    leaf_state* st;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK &&
        (config == NULL || series_buffer == NULL || !metrics_config_valid(config)))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK && state_of(leaf)->metrics != NULL)
    {
        status = MICROTEL_LEAF_ERR_STATE;
    }
    if (status == MICROTEL_LEAF_OK && series_buffer_size < sizeof(metrics_hdr))
    {
        status = MICROTEL_LEAF_ERR_NO_SPACE;
    }
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    memset(&h, 0, sizeof(h));
    h.attach_time = microtel_leaf_internal_read_clock(st);
    h.instruments = config->instruments;
    h.instrument_count = (uint16_t)config->instrument_count;
    h.max_attrs = config->max_attributes_per_point != 0u ? config->max_attributes_per_point
                                                         : (uint16_t)DEFAULT_MAX_ATTRS;
    h.region.size = series_buffer_size > MAX_BUFFER ? MAX_BUFFER : (uint32_t)series_buffer_size;
    h.region.used = (uint32_t)sizeof(metrics_hdr);
    st->metrics = (uint8_t*)series_buffer;
    put_hdr(st, &h);
    return MICROTEL_LEAF_OK;
}

/* ------------------------------------------------------------------------ */
/* Attributes                                                               */
/* ------------------------------------------------------------------------ */

static int same_key(const microtel_leaf_kv_t* a, const microtel_leaf_kv_t* b)
{
    return a->key_len == b->key_len && memcmp(a->key, b->key, a->key_len) == 0;
}

/* Same type and value; a bool compares as true or false, a double by bits. */
static int same_value(const microtel_leaf_kv_t* a, const microtel_leaf_kv_t* b)
{
    if (a->type != b->type)
    {
        return 0;
    }
    if (a->type != MICROTEL_LEAF_VALUE_STRING)
    {
        return microtel_leaf_internal_kv_scalar(a) == microtel_leaf_internal_kv_scalar(b);
    }
    return a->value.s.len == b->value.s.len &&
           (a->value.s.len == 0u || memcmp(a->value.s.ptr, b->value.s.ptr, a->value.s.len) == 0);
}

/* Whether attrs[i] is superseded: a later attribute of the call has its key. */
static int superseded(const microtel_leaf_kv_t* attrs, size_t count, size_t i)
{
    size_t j;
    for (j = i + 1u; j < count; ++j)
    {
        if (same_key(&attrs[i], &attrs[j]))
        {
            return 1;
        }
    }
    return 0;
}

/* Validates every attribute, then counts the distinct keys; 0 with *valid
 * cleared when one is invalid. Every attribute is validated before any is
 * compared: a duplicate check reads the keys of the ones after it. */
static size_t distinct_count(const microtel_leaf_kv_t* attrs, size_t count, int* valid)
{
    size_t n = 0;
    size_t i;
    *valid = 1;
    for (i = 0; i < count; ++i)
    {
        if (!microtel_leaf_internal_kv_valid(&attrs[i]))
        {
            *valid = 0;
            return 0;
        }
    }
    for (i = 0; i < count; ++i)
    {
        n += superseded(attrs, count, i) ? 0u : 1u;
    }
    return n;
}

/* Whether the `n` packed attributes at `p` hold `kv`'s key with its value. */
static int stored_has(const uint8_t* p, uint32_t n, const microtel_leaf_kv_t* kv)
{
    microtel_leaf_kv_t found;
    uint32_t i;
    for (i = 0; i < n; ++i)
    {
        p += microtel_leaf_internal_unpack_kv(p, &found);
        if (same_key(&found, kv))
        {
            return same_value(&found, kv);
        }
    }
    return 0;
}

/* Whether the series at `off` is `inst`'s with exactly the call's set, which
 * has `distinct` keys. */
static int series_matches(const uint8_t* series,
                          uint32_t off,
                          microtel_leaf_instrument_t inst,
                          const microtel_leaf_kv_t* attrs,
                          size_t count,
                          size_t distinct)
{
    const series_hdr s = get_series(series, off);
    size_t i;
    if (s.instrument != inst || s.attr_count != distinct)
    {
        return 0;
    }
    for (i = 0; i < count; ++i)
    {
        if (!superseded(attrs, count, i) &&
            !stored_has(series + off + sizeof(series_hdr), s.attr_count, &attrs[i]))
        {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Record calls                                                             */
/* ------------------------------------------------------------------------ */

/* The series of `m.inst` with the call's set, or NONE32. */
static uint32_t find_series(const leaf_state* st,
                            const metrics_hdr* h,
                            const measurement* m,
                            const microtel_leaf_kv_t* attrs,
                            size_t count,
                            size_t distinct)
{
    uint32_t off = (uint32_t)sizeof(metrics_hdr);
    while (off < h->region.used)
    {
        if (series_matches(st->metrics, off, m->inst, attrs, count, distinct))
        {
            return off;
        }
        off += get_series(st->metrics, off).size;
    }
    return NONE32;
}

/* Applies the measurement to the series at `off`: a sum (a histogram's
 * too) adds, wrapping, and a gauge keeps the last value. */
static void update_series(leaf_state* st, uint32_t off, const measurement* m)
{
    series_hdr s = get_series(st->metrics, off);
    s.value = m->kind == MICROTEL_LEAF_METRIC_KIND_GAUGE ? m->value : s.value + m->value;
    memcpy(st->metrics + off + offsetof(series_hdr, value), &s.value, sizeof(s.value));
}

#if MICROTEL_LEAF_METRIC_HISTOGRAM
/* A histogram measurement's aggregate: its bucket, min and max. The series'
 * sum has been added by update_series. */
static void update_histogram(leaf_state* st,
                             const metrics_hdr* h,
                             uint32_t off,
                             const measurement* m)
{
    const microtel_leaf_instrument_desc_t* d = &h->instruments[m->inst];
    const series_hdr s = get_series(st->metrics, off);
    microtel_leaf_internal_histogram_record(
        st->metrics + off + s.size - microtel_leaf_internal_histogram_size(d->bound_count),
        d->bounds,
        d->bound_count,
        (int64_t)m->value);
}
#endif

/* Appends a series for the call's set, holding the measurement. */
static microtel_leaf_status_t create_series(leaf_state* st,
                                            metrics_hdr* h,
                                            const measurement* m,
                                            const microtel_leaf_kv_t* attrs,
                                            size_t count,
                                            size_t distinct)
{
    uint64_t size = sizeof(series_hdr);
    series_hdr s;
    uint8_t* p;
    uint32_t off;
    size_t i;
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    const microtel_leaf_instrument_desc_t* d = &h->instruments[m->inst];
    if (m->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM)
    {
        size += microtel_leaf_internal_histogram_size(d->bound_count);
    }
#endif
    for (i = 0; i < count; ++i)
    {
        size += superseded(attrs, count, i) ? 0u : microtel_leaf_internal_kv_size(&attrs[i]);
    }
    off = microtel_leaf_internal_region_alloc(&h->region, size);
    if (off == NONE32)
    {
        ++st->counters.dropped_measurements;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    memset(&s, 0, sizeof(s));
    s.value = m->value;
    s.size = (uint32_t)size;
    s.instrument = m->inst;
    s.attr_count = (uint16_t)distinct;
    p = st->metrics + off;
    memcpy(p, &s, sizeof(s));
    p += sizeof(s);
    for (i = 0; i < count; ++i)
    {
        if (!superseded(attrs, count, i))
        {
            p += microtel_leaf_internal_pack_kv(p, &attrs[i]);
        }
    }
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (m->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM)
    {
        microtel_leaf_internal_histogram_init(p, d->bounds, d->bound_count, (int64_t)m->value);
    }
#endif
    put_hdr(st, h);
    return MICROTEL_LEAF_OK;
}

/* The checks every record call makes before it looks for a series:
 * arguments (not counted), then the measurement's own validity (counted). */
static microtel_leaf_status_t check_measurement(leaf_state* st,
                                                const metrics_hdr* h,
                                                const measurement* m,
                                                size_t distinct)
{
    const microtel_leaf_instrument_desc_t* d;
    if (m->inst >= h->instrument_count)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    d = &h->instruments[m->inst];
    if ((uint32_t)d->kind != m->kind || (uint32_t)d->value_type != m->value_type)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    if (NON_NEGATIVE(m->kind) && (int64_t)m->value < 0)
    {
        ++st->counters.dropped_measurements;
        return MICROTEL_LEAF_ERR_ARG;
    }
    if (distinct > h->max_attrs)
    {
        ++st->counters.dropped_measurements;
        return MICROTEL_LEAF_ERR_LIMIT;
    }
    return MICROTEL_LEAF_OK;
}

static microtel_leaf_status_t record(microtel_leaf_t* leaf,
                                     const measurement* m,
                                     const microtel_leaf_kv_t* attrs,
                                     size_t count)
{
    metrics_hdr h;
    leaf_state* st;
    size_t distinct = 0;
    uint32_t off;
    int valid = 1;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK && attrs == NULL && count > 0u)
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK)
    {
        distinct = distinct_count(attrs, count, &valid);
        status = valid ? MICROTEL_LEAF_OK : MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK && state_of(leaf)->metrics == NULL)
    {
        status = MICROTEL_LEAF_ERR_STATE;
    }
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    h = get_hdr(st);
    status = check_measurement(st, &h, m, distinct);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    off = find_series(st, &h, m, attrs, count, distinct);
    if (off == NONE32)
    {
        return create_series(st, &h, m, attrs, count, distinct);
    }
    update_series(st, off, m);
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (m->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM)
    {
        update_histogram(st, &h, off, m);
    }
#endif
    return MICROTEL_LEAF_OK;
}

static microtel_leaf_status_t record_int(microtel_leaf_t* leaf,
                                         microtel_leaf_instrument_t inst,
                                         uint32_t kind,
                                         int64_t value,
                                         const microtel_leaf_kv_t* attrs,
                                         size_t attr_count)
{
    measurement m;
    m.inst = inst;
    m.kind = kind;
    m.value_type = MICROTEL_LEAF_VALUE_INT64;
    m.value = (uint64_t)value;
    return record(leaf, &m, attrs, attr_count);
}

#if MICROTEL_LEAF_METRIC_COUNTER
microtel_leaf_status_t microtel_leaf_counter_add(microtel_leaf_t* leaf,
                                                 microtel_leaf_instrument_t inst,
                                                 int64_t increment,
                                                 const microtel_leaf_kv_t* attrs,
                                                 size_t attr_count)
{
    return record_int(leaf, inst, MICROTEL_LEAF_METRIC_KIND_COUNTER, increment, attrs, attr_count);
}
#endif

#if MICROTEL_LEAF_METRIC_UPDOWN_COUNTER
microtel_leaf_status_t microtel_leaf_updown_counter_add(microtel_leaf_t* leaf,
                                                        microtel_leaf_instrument_t inst,
                                                        int64_t delta,
                                                        const microtel_leaf_kv_t* attrs,
                                                        size_t attr_count)
{
    return record_int(
        leaf, inst, MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, delta, attrs, attr_count);
}
#endif

#if MICROTEL_LEAF_METRIC_GAUGE
microtel_leaf_status_t microtel_leaf_gauge_set_i64(microtel_leaf_t* leaf,
                                                   microtel_leaf_instrument_t inst,
                                                   int64_t value,
                                                   const microtel_leaf_kv_t* attrs,
                                                   size_t attr_count)
{
    return record_int(leaf, inst, MICROTEL_LEAF_METRIC_KIND_GAUGE, value, attrs, attr_count);
}

microtel_leaf_status_t microtel_leaf_gauge_set_f64(microtel_leaf_t* leaf,
                                                   microtel_leaf_instrument_t inst,
                                                   double value,
                                                   const microtel_leaf_kv_t* attrs,
                                                   size_t attr_count)
{
    measurement m;
    m.inst = inst;
    m.kind = MICROTEL_LEAF_METRIC_KIND_GAUGE;
    m.value_type = MICROTEL_LEAF_VALUE_DOUBLE;
    memcpy(&m.value, &value, sizeof(m.value));
    return record(leaf, &m, attrs, attr_count);
}
#endif

#if MICROTEL_LEAF_METRIC_HISTOGRAM
microtel_leaf_status_t microtel_leaf_histogram_record(microtel_leaf_t* leaf,
                                                      microtel_leaf_instrument_t inst,
                                                      int64_t value,
                                                      const microtel_leaf_kv_t* attrs,
                                                      size_t attr_count)
{
    return record_int(leaf, inst, MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, value, attrs, attr_count);
}
#endif

/* ------------------------------------------------------------------------ */
/* The batch view (§1.4)                                                    */
/* ------------------------------------------------------------------------ */

/* The cursors' private part of a metrics batch. */
static void set_series_view(const leaf_state* st,
                            const metrics_hdr* h,
                            microtel_leaf_internal_metrics_batch* b)
{
    b->core = st;
    b->instruments = h->instruments;
    b->instrument_count = h->instrument_count;
    b->series = st->metrics;
    b->series_end = h->region.used;
}

static int instrument_has_series(const microtel_leaf_internal_metrics_batch* b, uint32_t inst)
{
    uint32_t off = (uint32_t)sizeof(metrics_hdr);
    while (off < b->series_end)
    {
        const series_hdr s = get_series(b->series, off);
        if (s.instrument == inst)
        {
            return 1;
        }
        off += s.size;
    }
    return 0;
}

int microtel_leaf_internal_next_metric(const microtel_leaf_internal_metrics_batch* batch,
                                       microtel_leaf_internal_cursor* cursor,
                                       microtel_leaf_internal_metric* out)
{
    const microtel_leaf_instrument_desc_t* table =
        (const microtel_leaf_instrument_desc_t*)batch->instruments;
    uint32_t inst = cursor->index;
    while (inst < batch->instrument_count && !instrument_has_series(batch, inst))
    {
        ++inst;
    }
    if (inst >= batch->instrument_count)
    {
        cursor->index = inst;
        return 0;
    }
    memset(out, 0, sizeof(*out));
    out->name = table[inst].name;
    out->name_len = table[inst].name_len;
    out->unit = table[inst].unit;
    out->unit_len = table[inst].unit_len;
    out->kind = (uint32_t)table[inst].kind;
    out->instrument = inst;
    cursor->index = inst + 1u;
    return 1;
}

int microtel_leaf_internal_next_point(const microtel_leaf_internal_metrics_batch* batch,
                                      const microtel_leaf_internal_metric* metric,
                                      microtel_leaf_internal_cursor* cursor,
                                      microtel_leaf_internal_point* out)
{
    const microtel_leaf_instrument_desc_t* table =
        (const microtel_leaf_instrument_desc_t*)batch->instruments;
    uint32_t off = cursor->index == 0u ? (uint32_t)sizeof(metrics_hdr) : cursor->pos;
    while (off < batch->series_end)
    {
        const series_hdr s = get_series(batch->series, off);
        if (s.instrument == metric->instrument)
        {
            memset(out, 0, sizeof(*out));
            out->start_time_unix_nano = batch->start_time_unix_nano;
            out->time_unix_nano = batch->time_unix_nano;
            out->value = s.value;
            out->is_double = table[s.instrument].value_type == MICROTEL_LEAF_VALUE_DOUBLE;
            out->attr_count = s.attr_count;
            out->attrs = batch->series + off + sizeof(series_hdr);
            cursor->pos = off + s.size;
            ++cursor->index;
            return 1;
        }
        off += s.size;
    }
    cursor->pos = off;
    ++cursor->index;
    return 0;
}

#if MICROTEL_LEAF_METRIC_HISTOGRAM
void microtel_leaf_internal_point_histogram(const microtel_leaf_internal_metrics_batch* batch,
                                            const microtel_leaf_internal_metric* metric,
                                            const microtel_leaf_internal_point* point,
                                            microtel_leaf_internal_histogram* out)
{
    const microtel_leaf_instrument_desc_t* d =
        &((const microtel_leaf_instrument_desc_t*)batch->instruments)[metric->instrument];
    /* The point's attributes follow its series header (next_point), and
     * the aggregate ends the series. */
    const uint8_t* series = point->attrs - sizeof(series_hdr);
    out->bounds = d->bounds;
    out->bucket_count = d->bound_count + 1u;
    out->aggregate = series + get_series(series, 0u).size -
                     microtel_leaf_internal_histogram_size(d->bound_count);
}
#endif

int microtel_leaf_internal_next_point_attr(const microtel_leaf_internal_point* point,
                                           microtel_leaf_internal_cursor* cursor,
                                           microtel_leaf_kv_t* out)
{
    if (cursor->index >= point->attr_count)
    {
        return 0;
    }
    cursor->pos += microtel_leaf_internal_unpack_kv(point->attrs + cursor->pos, out);
    ++cursor->index;
    return 1;
}

/* The payload header (leaf_payload.c), the series, and the metrics drop
 * counter (§2.3). */
static void build_metrics_batch(const leaf_state* st,
                                const metrics_hdr* h,
                                microtel_leaf_internal_metrics_batch* b)
{
    microtel_leaf_internal_begin_metrics_batch(st, b, h->seq + 1u, h->attach_time);
    if (st->counters.dropped_measurements > 0u)
    {
        microtel_leaf_internal_put_reserved(b->reserved,
                                            &b->reserved_count,
                                            MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED,
                                            k_key_dropped_measurements,
                                            sizeof(k_key_dropped_measurements) - 1u,
                                            (int64_t)st->counters.dropped_measurements);
    }
    b->resource_count = st->resource_count + b->reserved_count;
    set_series_view(st, h, b);
}

/* ------------------------------------------------------------------------ */
/* Encoding                                                                 */
/* ------------------------------------------------------------------------ */

static microtel_leaf_status_t metrics_encode_with(leaf_state* st,
                                                  const microtel_leaf_internal_sink* sink,
                                                  size_t* written)
{
    microtel_leaf_internal_metrics_batch batch;
    metrics_hdr h;
    microtel_leaf_status_t status;
    if (st->metrics == NULL)
    {
        return MICROTEL_LEAF_ERR_STATE;
    }
    h = get_hdr(st);
    build_metrics_batch(st, &h, &batch);
    status = BACKEND_ENCODE_METRICS(&batch, sink, st->scratch, st->scratch_size, written);
    if (status == MICROTEL_LEAF_OK)
    {
        /* Series are kept: values are cumulative. Only this signal's
         * counter resets (§2.1). */
        ++h.seq;
        put_hdr(st, &h);
        st->counters.dropped_measurements = 0u;
    }
    return status;
}

microtel_leaf_status_t microtel_leaf_metrics_encode(microtel_leaf_t* leaf,
                                                    uint8_t* out,
                                                    size_t out_size,
                                                    size_t* written)
{
    microtel_leaf_internal_sink sink;
    const microtel_leaf_status_t status = buffer_sink(leaf, &sink, out, out_size, written);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    return metrics_encode_with(state_of(leaf), &sink, written);
}

microtel_leaf_status_t microtel_leaf_metrics_encode_to(microtel_leaf_t* leaf,
                                                       int (*write)(void* ctx,
                                                                    const uint8_t* bytes,
                                                                    size_t len),
                                                       void* write_ctx,
                                                       size_t* written)
{
    microtel_leaf_internal_sink sink;
    const microtel_leaf_status_t status = stream_sink(leaf, &sink, write, write_ctx, written);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    return metrics_encode_with(state_of(leaf), &sink, written);
}

/* ------------------------------------------------------------------------ */
/* Size bound                                                               */
/* ------------------------------------------------------------------------ */

/* A NumberDataPoint: two timestamps, the value and the attributes. */
static size_t bound_point(const microtel_leaf_internal_point* p)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    size_t n = (size_t)3u * (BOUND_TAG + BOUND_FIXED64);
    while (microtel_leaf_internal_next_point_attr(p, &c, &kv))
    {
        n += microtel_leaf_internal_bound_kv(&kv);
    }
    return microtel_leaf_internal_bound_field(n);
}

#if MICROTEL_LEAF_METRIC_HISTOGRAM
/* What a HistogramDataPoint adds to bound_point's: count, sum, min, max and
 * the two packed arrays. */
static size_t bound_histogram(const microtel_leaf_internal_metrics_batch* b,
                              const microtel_leaf_internal_metric* m)
{
    const size_t bounds =
        ((const microtel_leaf_instrument_desc_t*)b->instruments)[m->instrument].bound_count;
    return ((size_t)4u * (BOUND_TAG + BOUND_FIXED64)) +
           microtel_leaf_internal_bound_field(BOUND_FIXED64 * (bounds + 1u)) +
           microtel_leaf_internal_bound_field(BOUND_FIXED64 * bounds);
}
#endif

/* A Metric: name, unit, and its Sum, Gauge or Histogram with temporality and
 * monotonicity. */
static size_t bound_metric(const microtel_leaf_internal_metrics_batch* b,
                           const microtel_leaf_internal_metric* m)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_point p;
    size_t data = (size_t)2u * (BOUND_TAG + BOUND_VARINT);
    while (microtel_leaf_internal_next_point(b, m, &c, &p))
    {
        data += bound_point(&p);
#if MICROTEL_LEAF_METRIC_HISTOGRAM
        data += m->kind == MICROTEL_LEAF_METRIC_KIND_HISTOGRAM ? bound_histogram(b, m) : 0u;
#endif
    }
    return microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(m->name_len) +
                                              microtel_leaf_internal_bound_field(m->unit_len) +
                                              microtel_leaf_internal_bound_field(data));
}

size_t microtel_leaf_metrics_encoded_size(const microtel_leaf_t* leaf)
{
    microtel_leaf_internal_metrics_batch b;
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_cursor mc = {0u, 0u};
    microtel_leaf_internal_metric m;
    microtel_leaf_kv_t kv;
    metrics_hdr h;
    size_t resource = 0;
    size_t metrics = 0;
    size_t scope;
    const leaf_state* st;
    if (microtel_leaf_internal_check_leaf(leaf) != MICROTEL_LEAF_OK ||
        cstate_of(leaf)->metrics == NULL)
    {
        return 0u;
    }
    st = cstate_of(leaf);
    h = get_hdr(st);
    /* A bound, not the next payload: no clock read, every reserved attribute. */
    memset(&b, 0, sizeof(b));
    set_series_view(st, &h, &b);
    while (microtel_leaf_internal_next_metrics_resource_attr(&b, &c, &kv))
    {
        resource += microtel_leaf_internal_bound_kv(&kv);
    }
    memset(&kv, 0, sizeof(kv));
    kv.key_len = sizeof(k_key_dropped_measurements) - 1u; /* the longest reserved key */
    resource += MICROTEL_LEAF_INTERNAL_MAX_METRICS_RESERVED * microtel_leaf_internal_bound_kv(&kv);
    while (microtel_leaf_internal_next_metric(&b, &mc, &m))
    {
        metrics += bound_metric(&b, &m);
    }
    scope = microtel_leaf_internal_bound_field(
        microtel_leaf_internal_bound_field(st->scope_name_len) +
        microtel_leaf_internal_bound_field(st->scope_version_len));
    return microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(resource) +
                                              microtel_leaf_internal_bound_field(scope + metrics));
}

#endif /* MICROTEL_LEAF_METRICS */
