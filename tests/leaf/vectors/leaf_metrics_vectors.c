/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "leaf_metrics_vectors.h"

#if MICROTEL_LEAF_METRICS && MICROTEL_LEAF_METRIC_COUNTER &&                                       \
    MICROTEL_LEAF_METRIC_UPDOWN_COUNTER && MICROTEL_LEAF_METRIC_GAUGE

#include <string.h>

/* The record buffer holds only the Resource and scope; the series buffer the
 * largest vector's series. Both small enough for the Cortex-M0 runner. */
enum
{
    RECORD_BUFFER_SIZE = 512,
    SERIES_BUFFER_SIZE = 768,
    MAX_INSTRUMENTS = 3
};

#define CLOCK_START 1000000000ULL
#define CLOCK_STEP 1000ULL
#define SYNC_UNIX_NS 1700000000000000000ULL
#define VECTOR_BOOT_ID 77u

static uint64_t g_clock_now;

static uint64_t read_clock(void* ctx)
{
    const uint64_t t = g_clock_now;
    (void)ctx;
    g_clock_now += CLOCK_STEP;
    return t;
}

/* Traces may be compiled in beside metrics: give them a random source. */
static void fill_zero(void* ctx, uint8_t* out, size_t len)
{
    (void)ctx;
    memset(out, 0, len);
}

static microtel_leaf_kv_t str_kv(const char* key, const char* value)
{
    microtel_leaf_kv_t kv;
    memset(&kv, 0, sizeof(kv));
    kv.key = key;
    kv.key_len = strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_STRING;
    kv.value.s.ptr = value;
    kv.value.s.len = strlen(value);
    return kv;
}

static microtel_leaf_kv_t int_kv(const char* key, int64_t value)
{
    microtel_leaf_kv_t kv;
    memset(&kv, 0, sizeof(kv));
    kv.key = key;
    kv.key_len = strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_INT64;
    kv.value.i = value;
    return kv;
}

static const microtel_leaf_instrument_desc_t k_counter[] = {{"http.requests",
                                                             13u,
                                                             "{request}",
                                                             9u,
                                                             MICROTEL_LEAF_METRIC_KIND_COUNTER,
                                                             MICROTEL_LEAF_VALUE_INT64,
                                                             NULL,
                                                             0u}};

static const microtel_leaf_instrument_desc_t k_updown[] = {
    {"queue.depth",
     11u,
     NULL,
     0u,
     MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER,
     MICROTEL_LEAF_VALUE_INT64,
     NULL,
     0u}};

static const microtel_leaf_instrument_desc_t k_gauges[] = {
    {"temp", 4u, "Cel", 3u, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE, NULL, 0u},
    {"rssi", 4u, "dBm", 3u, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64, NULL, 0u}};

static const microtel_leaf_instrument_desc_t k_events[] = {{"events",
                                                            6u,
                                                            NULL,
                                                            0u,
                                                            MICROTEL_LEAF_METRIC_KIND_COUNTER,
                                                            MICROTEL_LEAF_VALUE_INT64,
                                                            NULL,
                                                            0u}};

static const microtel_leaf_instrument_desc_t k_all[] = {
    {"c", 1u, NULL, 0u, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64, NULL, 0u},
    {"u",
     1u,
     NULL,
     0u,
     MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER,
     MICROTEL_LEAF_VALUE_INT64,
     NULL,
     0u},
    {"g", 1u, NULL, 0u, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE, NULL, 0u}};

/* Two series, one of them reached with its attributes reordered, and a
 * duplicate key whose last value wins. */
static microtel_leaf_status_t build_counter(microtel_leaf_t* leaf)
{
    microtel_leaf_kv_t kvs[2];
    microtel_leaf_status_t st;
    kvs[0] = str_kv("method", "GET");
    kvs[1] = int_kv("code", 200);
    st = microtel_leaf_counter_add(leaf, 0u, 2, kvs, 2u);
    kvs[0] = int_kv("code", 200);
    kvs[1] = str_kv("method", "GET");
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_counter_add(leaf, 0u, 3, kvs, 2u);
    }
    kvs[0] = str_kv("method", "GET");
    kvs[1] = str_kv("method", "POST");
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_counter_add(leaf, 0u, 1, kvs, 2u);
    }
    return st;
}

/* A negative cumulative value with no attributes, and a series at zero. */
static microtel_leaf_status_t build_updown(microtel_leaf_t* leaf)
{
    const microtel_leaf_kv_t q = str_kv("q", "a");
    microtel_leaf_status_t st = microtel_leaf_updown_counter_add(leaf, 0u, 2, NULL, 0u);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_updown_counter_add(leaf, 0u, -5, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_updown_counter_add(leaf, 0u, 0, &q, 1u);
    }
    return st;
}

/* A double gauge set twice (the last value wins) and at -0.0, and an int one. */
static microtel_leaf_status_t build_gauges(microtel_leaf_t* leaf)
{
    microtel_leaf_kv_t room = str_kv("room", "kitchen");
    microtel_leaf_status_t st = microtel_leaf_gauge_set_f64(leaf, 0u, 20.0, &room, 1u);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(leaf, 0u, 21.25, &room, 1u);
    }
    room = str_kv("room", "attic");
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(leaf, 0u, -0.0, &room, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_i64(leaf, 1u, -71, NULL, 0u);
    }
    return st;
}

/* Every reserved key a metrics payload can carry, on its second payload:
 * synced, with a boot id, and two measurements dropped since the first. */
static microtel_leaf_status_t build_reserved(microtel_leaf_t* leaf, uint8_t* out, size_t out_size)
{
    size_t written = 0;
    microtel_leaf_status_t st = microtel_leaf_clock_sync(leaf, SYNC_UNIX_NS, CLOCK_START);
    if (st == MICROTEL_LEAF_OK &&
        microtel_leaf_counter_add(leaf, 0u, -1, NULL, 0u) != MICROTEL_LEAF_ERR_ARG)
    {
        st = MICROTEL_LEAF_ERR_STATE;
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_counter_add(leaf, 0u, 5, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_encode(leaf, out, out_size, &written);
    }
    if (st == MICROTEL_LEAF_OK &&
        (microtel_leaf_counter_add(leaf, 0u, -1, NULL, 0u) != MICROTEL_LEAF_ERR_ARG ||
         microtel_leaf_counter_add(leaf, 0u, -2, NULL, 0u) != MICROTEL_LEAF_ERR_ARG))
    {
        st = MICROTEL_LEAF_ERR_STATE;
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_counter_add(leaf, 0u, 7, NULL, 0u);
    }
    return st;
}

#if MICROTEL_LEAF_METRIC_HISTOGRAM
/* 2^53 + 1: its double rounds to 2^53. */
#define TWO_53_PLUS_1 9007199254740993LL

static const int64_t k_duration_bounds[] = {0, 5, 10, 25, 50};
static const int64_t k_size_bounds[] = {0, TWO_53_PLUS_1, INT64_MAX};

static const microtel_leaf_instrument_desc_t k_histograms[] = {
    {"http.duration",
     13u,
     "ms",
     2u,
     MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
     MICROTEL_LEAF_VALUE_INT64,
     k_duration_bounds,
     sizeof(k_duration_bounds) / sizeof(k_duration_bounds[0])},
    {"payload.size",
     12u,
     "By",
     2u,
     MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
     MICROTEL_LEAF_VALUE_INT64,
     k_size_bounds,
     sizeof(k_size_bounds) / sizeof(k_size_bounds[0])}};

/* A duration series reached with its attributes reordered and a key given
 * twice, with values on a bound, above it and past the last; a second series
 * at 0; a negative value, dropped and counted; and sizes whose bounds, sum,
 * min and max round as doubles, the sum past INT64_MAX (it converts as a
 * uint64). */
static microtel_leaf_status_t build_histograms(microtel_leaf_t* leaf)
{
    static const int64_t k_durations[] = {3, 5, 51, 10};
    microtel_leaf_kv_t kvs[3];
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t i;
    for (i = 0; st == MICROTEL_LEAF_OK && i < sizeof(k_durations) / sizeof(k_durations[0]); ++i)
    {
        kvs[i % 2u] = str_kv("method", "GET");
        kvs[(i + 1u) % 2u] = int_kv("code", 200);
        kvs[2] = str_kv("method", "GET");
        st = microtel_leaf_histogram_record(leaf, 0u, k_durations[i], kvs, (i == 3u) ? 3u : 2u);
    }
    kvs[0] = str_kv("method", "POST");
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(leaf, 0u, 0, kvs, 1u);
    }
    if (st == MICROTEL_LEAF_OK &&
        microtel_leaf_histogram_record(leaf, 0u, -1, kvs, 1u) != MICROTEL_LEAF_ERR_ARG)
    {
        st = MICROTEL_LEAF_ERR_STATE;
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(leaf, 1u, TWO_53_PLUS_1, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(leaf, 1u, INT64_MAX, NULL, 0u);
    }
    return st;
}
#endif /* MICROTEL_LEAF_METRIC_HISTOGRAM */

/* One series of each kind, with no clock. */
static microtel_leaf_status_t build_no_clock(microtel_leaf_t* leaf)
{
    microtel_leaf_status_t st = microtel_leaf_counter_add(leaf, 0u, 1, NULL, 0u);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_updown_counter_add(leaf, 1u, -1, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(leaf, 2u, 0.5, NULL, 0u);
    }
    return st;
}

typedef struct metrics_vector
{
    const char* name;
    microtel_leaf_time_mode_t time_mode;
    int has_clock;
    const microtel_leaf_instrument_desc_t* instruments;
    size_t instrument_count;
    microtel_leaf_status_t (*build)(microtel_leaf_t* leaf);
    /* For a scenario that encodes before its golden payload. */
    microtel_leaf_status_t (*build_with_out)(microtel_leaf_t* leaf, uint8_t* out, size_t out_size);
} metrics_vector;

static const metrics_vector k_vectors[] = {
    {"metrics_counter",
     MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
     1,
     k_counter,
     1u,
     build_counter,
     NULL},
    {"metrics_updown_counter",
     MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
     1,
     k_updown,
     1u,
     build_updown,
     NULL},
    {"metrics_gauge", MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 1, k_gauges, 2u, build_gauges, NULL},
    {"metrics_reserved", MICROTEL_LEAF_TIME_SYNC_RELATIVE, 1, k_events, 1u, NULL, build_reserved},
    {"metrics_no_clock",
     MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
     0,
     k_all,
     MAX_INSTRUMENTS,
     build_no_clock,
     NULL},
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    {"metrics_histogram",
     MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
     1,
     k_histograms,
     sizeof(k_histograms) / sizeof(k_histograms[0]),
     build_histograms,
     NULL},
#endif
};

enum
{
    VECTOR_COUNT = sizeof(k_vectors) / sizeof(k_vectors[0])
};

size_t microtel_leaf_test_metrics_vector_count(void)
{
    return VECTOR_COUNT;
}

const char* microtel_leaf_test_metrics_vector_name(size_t index)
{
    return index < VECTOR_COUNT ? k_vectors[index].name : NULL;
}

static uint64_t g_record[RECORD_BUFFER_SIZE / sizeof(uint64_t)];
static uint64_t g_series[SERIES_BUFFER_SIZE / sizeof(uint64_t)];

static void make_config(const metrics_vector* v,
                        microtel_leaf_config_t* config,
                        microtel_leaf_kv_t* res)
{
    memset(config, 0, sizeof(*config));
    res[0] = str_kv("device.id", "leaf-0042");
    res[1] = str_kv("service.name", "thermostat");
    config->struct_size = (uint32_t)sizeof(*config);
    config->time_mode = v->time_mode;
    config->now_ns = v->has_clock != 0 ? read_clock : NULL;
    config->random_bytes = fill_zero;
    config->resource = res;
    config->resource_count = 2;
    config->scope_name = "firmware";
    config->scope_name_len = 8;
    config->scope_version = "2.3.1";
    config->scope_version_len = 5;
    config->boot_id = VECTOR_BOOT_ID;
}

microtel_leaf_status_t microtel_leaf_test_metrics_vector_encode(size_t index,
                                                                uint8_t* out,
                                                                size_t out_size,
                                                                size_t* written)
{
    const metrics_vector* v;
    microtel_leaf_config_t config;
    microtel_leaf_metrics_config_t metrics;
    microtel_leaf_kv_t resource[2];
    microtel_leaf_t leaf;
    microtel_leaf_status_t st;
    if (index >= VECTOR_COUNT)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    v = &k_vectors[index];
    g_clock_now = CLOCK_START;
    make_config(v, &config, resource);
    memset(&metrics, 0, sizeof(metrics));
    metrics.struct_size = (uint32_t)sizeof(metrics);
    metrics.instruments = v->instruments;
    metrics.instrument_count = v->instrument_count;
    st = microtel_leaf_init(&leaf, sizeof(leaf), &config, g_record, sizeof(g_record));
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_attach(&leaf, &metrics, g_series, sizeof(g_series));
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = v->build != NULL ? v->build(&leaf) : v->build_with_out(&leaf, out, out_size);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_encode(&leaf, out, out_size, written);
    }
    microtel_leaf_free(&leaf);
    return st;
}

#endif /* MICROTEL_LEAF_METRICS && the three kinds */
