/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The probe of ci/scripts/leaf-config-matrix.sh (docs/leaf-metrics-logs-
 * design.md §6, "A covering compile matrix"): built with the same switches as
 * the leaf it links, it calls every function those switches enable and
 * exits non-zero if one fails. The core is always called, with no random
 * source when traces are off; the trace API only with traces on; the metrics
 * API with metrics on, each record call with its kind on; the logs API with
 * logs on, and log_emit_in_span with traces too. With metrics on, the attach
 * must also refuse an instrument of each kind compiled out.
 *
 * LEAF_CONFIG_PROBE_CALL_TRACES, _METRICS, _COUNTER, _UPDOWN_COUNTER, _GAUGE,
 * _HISTOGRAM, _LOGS and _LOG_IN_SPAN call that API whatever the switches, for the negative tests
 * that a call to a disabled function does not compile.
 */

#include "microtel/leaf.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PROBE_RECORD_BYTES 1024u
#define PROBE_SERIES_BYTES 512u
#define PROBE_OUT_BYTES 1024u
#define PROBE_GAUGE_VALUE 2.5
#define PROBE_CLOCK_STEP 1000u
#define PROBE_RANDOM_BYTE 0x5au

#if MICROTEL_LEAF_TRACES || defined(LEAF_CONFIG_PROBE_CALL_TRACES)
#define PROBE_TRACES 1
#else
#define PROBE_TRACES 0
#endif
/* A call to a kind function reaches it through call_metrics, so asking for
 * one asks for the metrics calls too. */
#if MICROTEL_LEAF_METRICS || defined(LEAF_CONFIG_PROBE_CALL_METRICS) ||                            \
    defined(LEAF_CONFIG_PROBE_CALL_COUNTER) || defined(LEAF_CONFIG_PROBE_CALL_UPDOWN_COUNTER) ||   \
    defined(LEAF_CONFIG_PROBE_CALL_GAUGE) || defined(LEAF_CONFIG_PROBE_CALL_HISTOGRAM)
#define PROBE_METRICS 1
#else
#define PROBE_METRICS 0
#endif
#if MICROTEL_LEAF_METRIC_COUNTER || defined(LEAF_CONFIG_PROBE_CALL_COUNTER)
#define PROBE_COUNTER 1
#else
#define PROBE_COUNTER 0
#endif
#if MICROTEL_LEAF_METRIC_UPDOWN_COUNTER || defined(LEAF_CONFIG_PROBE_CALL_UPDOWN_COUNTER)
#define PROBE_UPDOWN_COUNTER 1
#else
#define PROBE_UPDOWN_COUNTER 0
#endif
#if MICROTEL_LEAF_METRIC_GAUGE || defined(LEAF_CONFIG_PROBE_CALL_GAUGE)
#define PROBE_GAUGE 1
#else
#define PROBE_GAUGE 0
#endif
#if MICROTEL_LEAF_METRIC_HISTOGRAM || defined(LEAF_CONFIG_PROBE_CALL_HISTOGRAM)
#define PROBE_HISTOGRAM 1
#else
#define PROBE_HISTOGRAM 0
#endif
#define PROBE_HISTOGRAM_VALUE 7
#if MICROTEL_LEAF_LOGS || defined(LEAF_CONFIG_PROBE_CALL_LOGS)
#define PROBE_LOGS 1
#else
#define PROBE_LOGS 0
#endif
#if (MICROTEL_LEAF_LOGS && MICROTEL_LEAF_TRACES) || defined(LEAF_CONFIG_PROBE_CALL_LOG_IN_SPAN)
#define PROBE_LOG_IN_SPAN 1
#else
#define PROBE_LOG_IN_SPAN 0
#endif
#define PROBE_LOG_BYTES 512u

static microtel_leaf_t g_leaf;
static uint8_t g_records[PROBE_RECORD_BYTES];
static int g_failures;

static void check(int ok, const char* what)
{
    if (!ok)
    {
        (void)fprintf(stderr, "leaf-config-probe: %s failed\n", what);
        ++g_failures;
    }
}

static uint64_t probe_now(void* ctx)
{
    uint64_t* t = (uint64_t*)ctx;
    *t += PROBE_CLOCK_STEP;
    return *t;
}

#if PROBE_TRACES || PROBE_METRICS || PROBE_LOGS
static int probe_write(void* ctx, const uint8_t* bytes, size_t len)
{
    (void)bytes;
    *(size_t*)ctx += len;
    return 0;
}
#endif

#if PROBE_TRACES
static void probe_random(void* ctx, uint8_t* out, size_t len)
{
    (void)ctx;
    memset(out, PROBE_RANDOM_BYTE, len);
}

/* Every trace function, once. */
static void call_traces(void)
{
    static const uint8_t trace_id[16] = {1u};
    static const uint8_t parent_id[8] = {2u};
    static uint8_t out[PROBE_OUT_BYTES];
    microtel_leaf_kv_t attr;
    microtel_leaf_span_t root = 0;
    microtel_leaf_span_t remote = 0;
    size_t written = 0;
    size_t streamed = 0;
    memset(&attr, 0, sizeof(attr));
    attr.key = "k";
    attr.key_len = 1u;
    attr.type = MICROTEL_LEAF_VALUE_INT64;
    attr.value.i = 1;
    check(microtel_leaf_span_start(
              &g_leaf, &root, "root", 4u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
              MICROTEL_LEAF_OK,
          "span_start");
    check(
        microtel_leaf_span_start_remote(
            &g_leaf, &remote, "remote", 6u, MICROTEL_LEAF_SPAN_KIND_SERVER, trace_id, parent_id) ==
            MICROTEL_LEAF_OK,
        "span_start_remote");
    check(microtel_leaf_span_set_attribute(&g_leaf, root, &attr) == MICROTEL_LEAF_OK,
          "span_set_attribute");
    check(microtel_leaf_span_add_event(&g_leaf, root, "ev", 2u, &attr, 1u) == MICROTEL_LEAF_OK,
          "span_add_event");
    check(microtel_leaf_span_set_status(&g_leaf, root, MICROTEL_LEAF_STATUS_ERROR, "e", 1u) ==
              MICROTEL_LEAF_OK,
          "span_set_status");
    check(microtel_leaf_span_end(&g_leaf, root) == MICROTEL_LEAF_OK, "span_end");
    check(microtel_leaf_encoded_size(&g_leaf) > 0u, "encoded_size");
    check(microtel_leaf_encode(&g_leaf, out, sizeof(out), &written) == MICROTEL_LEAF_OK &&
              written > 0u,
          "encode");
    check(microtel_leaf_span_end(&g_leaf, remote) == MICROTEL_LEAF_OK, "span_end remote");
    check(microtel_leaf_encode_to(&g_leaf, &probe_write, &streamed, &written) == MICROTEL_LEAF_OK &&
              streamed == written,
          "encode_to");
}
#endif

#if PROBE_METRICS
static microtel_leaf_instrument_desc_t make_desc(const char* name,
                                                 microtel_leaf_metric_kind_t kind,
                                                 microtel_leaf_value_type_t type)
{
    microtel_leaf_instrument_desc_t d;
    memset(&d, 0, sizeof(d));
    d.name = name;
    d.name_len = strlen(name);
    d.kind = kind;
    d.value_type = type;
    return d;
}

/* A histogram's bounds, for the instrument or for the attach that must
 * refuse it. */
static const int64_t k_bounds[] = {0, 10, 100};

/* The instruments of the kinds compiled in, borrowed until the leaf is freed;
 * returns how many. */
static size_t probe_instruments(microtel_leaf_instrument_desc_t* table)
{
    size_t n = 0;
#if PROBE_COUNTER
    table[n++] = make_desc("c", MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64);
#endif
#if PROBE_UPDOWN_COUNTER
    table[n++] =
        make_desc("u", MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, MICROTEL_LEAF_VALUE_INT64);
#endif
#if PROBE_GAUGE
    table[n++] = make_desc("g", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE);
    table[n++] = make_desc("gi", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64);
#endif
#if PROBE_HISTOGRAM
    table[n] = make_desc("h", MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, MICROTEL_LEAF_VALUE_INT64);
    table[n].bounds = k_bounds;
    table[n++].bound_count = sizeof(k_bounds) / sizeof(k_bounds[0]);
#endif
    return n;
}

/* The attach refuses an instrument of each kind compiled out, alone. */
static void check_disabled_kinds(microtel_leaf_metrics_config_t* config,
                                 uint8_t* series,
                                 size_t size)
{
    static microtel_leaf_instrument_desc_t off[4];
    size_t n = 0;
    size_t i;
#if !PROBE_COUNTER
    off[n++] = make_desc("c", MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64);
#endif
#if !PROBE_UPDOWN_COUNTER
    off[n++] = make_desc("u", MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, MICROTEL_LEAF_VALUE_INT64);
#endif
#if !PROBE_GAUGE
    off[n++] = make_desc("g", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64);
#endif
#if !PROBE_HISTOGRAM
    off[n] = make_desc("h", MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, MICROTEL_LEAF_VALUE_INT64);
    off[n].bounds = k_bounds;
    off[n++].bound_count = sizeof(k_bounds) / sizeof(k_bounds[0]);
#endif
    for (i = 0; i < n; ++i)
    {
        config->instruments = &off[i];
        config->instrument_count = 1u;
        check(microtel_leaf_metrics_attach(&g_leaf, config, series, size) == MICROTEL_LEAF_ERR_ARG,
              "metrics_attach refuses a kind compiled out");
    }
}

/* Every record call of the kinds compiled in, once, on the instruments of
 * probe_instruments. */
static void call_record(const microtel_leaf_kv_t* attr)
{
    microtel_leaf_instrument_t inst = 0;
    (void)attr;
    (void)inst;
#if PROBE_COUNTER
    check(microtel_leaf_counter_add(&g_leaf, inst++, 1, attr, 1u) == MICROTEL_LEAF_OK,
          "counter_add");
#endif
#if PROBE_UPDOWN_COUNTER
    check(microtel_leaf_updown_counter_add(&g_leaf, inst++, -1, attr, 1u) == MICROTEL_LEAF_OK,
          "updown_counter_add");
#endif
#if PROBE_GAUGE
    check(microtel_leaf_gauge_set_f64(&g_leaf, inst++, PROBE_GAUGE_VALUE, attr, 1u) ==
              MICROTEL_LEAF_OK,
          "gauge_set_f64");
    check(microtel_leaf_gauge_set_i64(&g_leaf, inst++, 1, attr, 1u) == MICROTEL_LEAF_OK,
          "gauge_set_i64");
#endif
#if PROBE_HISTOGRAM
    check(microtel_leaf_histogram_record(&g_leaf, inst++, PROBE_HISTOGRAM_VALUE, attr, 1u) ==
              MICROTEL_LEAF_OK,
          "histogram_record");
#endif
}

/* Every metrics function, once. */
static void call_metrics(void)
{
    static microtel_leaf_instrument_desc_t table[5];
    static uint8_t series[PROBE_SERIES_BYTES];
    static uint8_t out[PROBE_OUT_BYTES];
    microtel_leaf_metrics_config_t config;
    microtel_leaf_kv_t attr;
    size_t written = 0;
    size_t streamed = 0;
    memset(&config, 0, sizeof(config));
    config.struct_size = sizeof(config);
    memset(&attr, 0, sizeof(attr));
    attr.key = "k";
    attr.key_len = 1u;
    attr.type = MICROTEL_LEAF_VALUE_INT64;
    attr.value.i = 1;
    check_disabled_kinds(&config, series, sizeof(series));
    check(microtel_leaf_metrics_encode(&g_leaf, out, sizeof(out), &written) ==
              MICROTEL_LEAF_ERR_STATE,
          "metrics_encode before an attach");
    config.instruments = table;
    config.instrument_count = probe_instruments(table);
    check(microtel_leaf_metrics_attach(&g_leaf, &config, series, sizeof(series)) ==
              MICROTEL_LEAF_OK,
          "metrics_attach");
    call_record(&attr);
    check(microtel_leaf_metrics_encoded_size(&g_leaf) > 0u, "metrics_encoded_size");
    check(microtel_leaf_metrics_encode(&g_leaf, out, sizeof(out), &written) == MICROTEL_LEAF_OK &&
              written > 0u,
          "metrics_encode");
    check(microtel_leaf_metrics_encode_to(&g_leaf, &probe_write, &streamed, &written) ==
                  MICROTEL_LEAF_OK &&
              streamed == written,
          "metrics_encode_to");
}
#endif

#if PROBE_LOG_IN_SPAN
/* log_emit_in_span, on a span of its own and on a handle that is none. */
static void call_log_in_span(void)
{
    microtel_leaf_span_t span = 0;
#if MICROTEL_LEAF_TRACES
    check(microtel_leaf_span_start(
              &g_leaf, &span, "logged", 6u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
              MICROTEL_LEAF_OK,
          "span_start for a log");
#endif
    check(microtel_leaf_log_emit_in_span(
              &g_leaf, span, MICROTEL_LEAF_SEVERITY_WARN, "in", 2u, NULL, 0u) == MICROTEL_LEAF_OK,
          "log_emit_in_span");
    check(microtel_leaf_log_emit_in_span(
              &g_leaf, 0u, MICROTEL_LEAF_SEVERITY_WARN, "in", 2u, NULL, 0u) ==
              MICROTEL_LEAF_ERR_STATE,
          "log_emit_in_span refuses an invalid span");
}
#endif

#if PROBE_LOGS
/* Every logs function, once. */
static void call_logs(void)
{
    static uint8_t logs[PROBE_LOG_BYTES];
    static uint8_t out[PROBE_OUT_BYTES];
    microtel_leaf_logs_config_t config;
    microtel_leaf_kv_t attr;
    size_t written = 0;
    size_t streamed = 0;
    memset(&config, 0, sizeof(config));
    config.struct_size = sizeof(config);
    memset(&attr, 0, sizeof(attr));
    attr.key = "k";
    attr.key_len = 1u;
    attr.type = MICROTEL_LEAF_VALUE_INT64;
    attr.value.i = 1;
    check(microtel_leaf_logs_encode(&g_leaf, out, sizeof(out), &written) == MICROTEL_LEAF_ERR_STATE,
          "logs_encode before an attach");
    check(microtel_leaf_logs_attach(&g_leaf, &config, logs, sizeof(logs)) == MICROTEL_LEAF_OK,
          "logs_attach");
    check(microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "log", 3u, &attr, 1u) ==
              MICROTEL_LEAF_OK,
          "log_emit");
#if PROBE_LOG_IN_SPAN
    call_log_in_span();
#endif
    check(microtel_leaf_logs_encoded_size(&g_leaf) > 0u, "logs_encoded_size");
    check(microtel_leaf_logs_encode(&g_leaf, out, sizeof(out), &written) == MICROTEL_LEAF_OK &&
              written > 0u,
          "logs_encode");
    check(microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "log", 3u, NULL, 0u) ==
              MICROTEL_LEAF_OK,
          "log_emit again");
    check(microtel_leaf_logs_encode_to(&g_leaf, &probe_write, &streamed, &written) ==
                  MICROTEL_LEAF_OK &&
              streamed == written && written > 0u,
          "logs_encode_to");
}
#endif

int main(void)
{
    static const char scope[] = "leaf-config-probe";
    uint64_t clock = 0;
    microtel_leaf_config_t config;
    microtel_leaf_counters_t counters;
    microtel_leaf_kv_t resource;
    memset(&config, 0, sizeof(config));
    memset(&resource, 0, sizeof(resource));
    resource.key = "device.id";
    resource.key_len = 9u;
    resource.type = MICROTEL_LEAF_VALUE_STRING;
    resource.value.s.ptr = "probe-1";
    resource.value.s.len = 7u;
    config.struct_size = sizeof(config);
    config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
    config.now_ns = &probe_now;
    config.clock_ctx = &clock;
#if PROBE_TRACES
    config.random_bytes = &probe_random;
#endif
    config.resource = &resource;
    config.resource_count = 1u;
    config.scope_name = scope;
    config.scope_name_len = sizeof(scope) - 1u;

    check(microtel_leaf_features() == MICROTEL_LEAF_FEATURES, "features");
    check(microtel_leaf_version() == MICROTEL_LEAF_VERSION, "version");
    check(microtel_leaf_init(&g_leaf, sizeof(g_leaf), &config, g_records, sizeof(g_records)) ==
              MICROTEL_LEAF_OK,
          "init");
    check(microtel_leaf_clock_sync(&g_leaf, 1u, PROBE_CLOCK_STEP) == MICROTEL_LEAF_OK,
          "clock_sync");
#if PROBE_TRACES
    call_traces();
#endif
#if PROBE_METRICS
    call_metrics();
#endif
#if PROBE_LOGS
    call_logs();
#elif PROBE_LOG_IN_SPAN
    /* Asked for alone, by the negative test that names the logs switch. */
    call_log_in_span();
#endif
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_spans == 0u, "get_counters");
    microtel_leaf_free(&g_leaf);
    check(microtel_leaf_clock_sync(&g_leaf, 1u, PROBE_CLOCK_STEP) == MICROTEL_LEAF_ERR_STATE,
          "free");
    if (g_failures == 0)
    {
        (void)printf("leaf-config-probe: ok, features 0x%x\n", (unsigned)microtel_leaf_features());
    }
    return g_failures == 0 ? 0 : 1;
}
