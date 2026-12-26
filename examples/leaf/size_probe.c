/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * size_probe.c: the smallest useful leaf firmware, for footprint measurement
 * (docs/leaf-concentrator-design.md §7.6, ICP 0031 gate 4).
 *
 * It initialises a leaf in static memory and, per signal it is built with
 * (docs/leaf-metrics-logs-design.md §5, "Each profile's probe"):
 *
 *   - traces: builds one span with one attribute and streams the payload;
 *   - metrics: attaches three instruments (a counter, an up-down counter and
 *     a gauge), and with the histogram kind a fourth (a histogram with four
 *     bounds), records one series each with one attribute, and streams the
 *     payload;
 *   - logs: emits two records with 32-byte bodies, the first with one
 *     attribute, and with traces the second in a span, and streams the payload.
 *
 * The CI job `leaf-footprint` links it with each backend for Cortex-M0+,
 * Cortex-M4 and aarch64 Linux with --gc-sections, so only the code such a
 * firmware needs is counted.
 *
 * It is not a program anyone runs: the "clock", the "random source" and the
 * "link" are stand-ins that keep the compiler from discarding the work. The
 * sink writes to a volatile byte, as a UART data register would be written.
 */

#include "microtel/leaf.h"

#include <stddef.h>
#include <stdint.h>

/* The record buffer: with traces, the Resource, the scope and one span with
 * one attribute take a little over 192 bytes; without, it holds the Resource
 * and scope alone. */
#if MICROTEL_LEAF_TRACES
#define PROBE_RECORD_BUFFER_BYTES 256u
#else
#define PROBE_RECORD_BUFFER_BYTES 48u
#endif

/* The series buffer the three series need: a header of at most 32 bytes and,
 * per series, 16 bytes and the packed attribute (24 plus its key): at most
 * 188 bytes. A histogram series with four bounds adds its min and max (16)
 * and five bucket counts (20): 88 bytes, at most 276 in all. */
#if MICROTEL_LEAF_METRIC_HISTOGRAM
#define PROBE_SERIES_BUFFER_BYTES 288u
#else
#define PROBE_SERIES_BUFFER_BYTES 208u
#endif

/* The log buffer: the least the attach takes with the default 128-byte bodies
 * (leaf.h) is 172 bytes, or 196 with traces for a record's ids; the two
 * records need 20 + 2 * (24 + 32) and one packed attribute (24 plus its key):
 * 168 bytes, or 192 with one record's ids. */
#if MICROTEL_LEAF_TRACES
#define PROBE_LOG_BUFFER_BYTES 200u
#else
#define PROBE_LOG_BUFFER_BYTES 176u
#endif

/* upb only (build with -DPROBE_WITH_SCRATCH): the encode arena for the same
 * payload, which needs a little over 1.25 KiB on a 64-bit target. wire
 * ignores `scratch` and allocates nothing, so its probe has none. */
#define PROBE_SCRATCH_BYTES 2048u

/* A free-running tick counter's step, in nanoseconds. */
#define PROBE_TICK_NS 1000u

/* xorshift32 constants: not cryptographic, and ids need not be (leaf.h). */
#define PROBE_XS_A 13u
#define PROBE_XS_B 17u
#define PROBE_XS_C 5u
#define PROBE_SEED 0x9e3779b9u

static microtel_leaf_t g_leaf;
static uint8_t g_records[PROBE_RECORD_BUFFER_BYTES];
#if MICROTEL_LEAF_METRICS
static uint8_t g_series[PROBE_SERIES_BUFFER_BYTES];
#endif
#if MICROTEL_LEAF_LOGS
static uint8_t g_logs[PROBE_LOG_BUFFER_BYTES];
#endif
#ifdef PROBE_WITH_SCRATCH
static uint64_t g_scratch[PROBE_SCRATCH_BYTES / sizeof(uint64_t)];
#endif
static uint64_t g_ticks;
#if MICROTEL_LEAF_TRACES
static uint32_t g_rng = PROBE_SEED;
#endif

/* Stands in for a peripheral data register. */
volatile uint8_t g_link_register;

#if defined(PROBE_WITH_SCRATCH) && defined(__ARM_ARCH_6M__)
/* upb on ARMv6-M (Cortex-M0 / M0+): the core has no exclusive load / store,
 * so GCC compiles upb's C11 atomics (its arena's reference count) to calls
 * into libatomic, which newlib does not provide, and the link fails with an
 * undefined __atomic_compare_exchange_4. Firmware supplies it, usually with
 * interrupts masked; this single-threaded probe needs only the plain
 * compare-and-swap. */
_Bool __atomic_compare_exchange_4(
    volatile void* ptr, void* expected, unsigned int desired, _Bool weak, int success, int failure);

_Bool __atomic_compare_exchange_4(
    volatile void* ptr, void* expected, unsigned int desired, _Bool weak, int success, int failure)
{
    volatile unsigned int* word = (volatile unsigned int*)ptr;
    unsigned int* want = (unsigned int*)expected;
    (void)weak;
    (void)success;
    (void)failure;
    if (*word == *want)
    {
        *word = desired;
        return 1;
    }
    *want = *word;
    return 0;
}
#endif

static uint64_t probe_now_ns(void* ctx)
{
    (void)ctx;
    g_ticks += PROBE_TICK_NS;
    return g_ticks;
}

#if MICROTEL_LEAF_TRACES
static void probe_random(void* ctx, uint8_t* out, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; ++i)
    {
        g_rng ^= g_rng << PROBE_XS_A;
        g_rng ^= g_rng >> PROBE_XS_B;
        g_rng ^= g_rng << PROBE_XS_C;
        out[i] = (uint8_t)g_rng;
    }
}
#endif

static int probe_write(void* ctx, const uint8_t* bytes, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; ++i)
    {
        g_link_register = bytes[i];
    }
    return 0;
}

static const char kKey[] = "sensor.value";

#if MICROTEL_LEAF_TRACES
/* One span with one attribute, streamed. */
static microtel_leaf_status_t probe_traces(const microtel_leaf_kv_t* attr)
{
    static const char kSpan[] = "sample";
    microtel_leaf_span_t span = 0;
    size_t written = 0;
    microtel_leaf_status_t st = microtel_leaf_span_start(
        &g_leaf, &span, kSpan, sizeof(kSpan) - 1u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_set_attribute(&g_leaf, span, attr);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_end(&g_leaf, span);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_encode_to(&g_leaf, probe_write, NULL, &written);
    }
    return st;
}
#endif

#if MICROTEL_LEAF_METRICS
#if MICROTEL_LEAF_METRIC_HISTOGRAM
/* Latency bounds in microseconds: integers, as the histogram takes them. */
static const int64_t kLatencyBounds[] = {100, 1000, 10000, 100000};
#endif

/* The instrument table, borrowed: in flash, as firmware declares it. */
static const microtel_leaf_instrument_desc_t kInstruments[] = {
    {"requests",
     8u,
     "1",
     1u,
     MICROTEL_LEAF_METRIC_KIND_COUNTER,
     MICROTEL_LEAF_VALUE_INT64,
     NULL,
     0u},
    {"queue.depth",
     11u,
     NULL,
     0u,
     MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER,
     MICROTEL_LEAF_VALUE_INT64,
     NULL,
     0u},
    {"temperature",
     11u,
     "Cel",
     3u,
     MICROTEL_LEAF_METRIC_KIND_GAUGE,
     MICROTEL_LEAF_VALUE_DOUBLE,
     NULL,
     0u},
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    {"latency",
     7u,
     "us",
     2u,
     MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
     MICROTEL_LEAF_VALUE_INT64,
     kLatencyBounds,
     sizeof(kLatencyBounds) / sizeof(kLatencyBounds[0])},
#endif
};

/* One series of each kind with one attribute, streamed. */
static microtel_leaf_status_t probe_metrics(const microtel_leaf_kv_t* attr)
{
    microtel_leaf_metrics_config_t config = {0};
    size_t written = 0;
    microtel_leaf_status_t st;
    config.struct_size = (uint32_t)sizeof(config);
    config.instruments = kInstruments;
    config.instrument_count = sizeof(kInstruments) / sizeof(kInstruments[0]);
    st = microtel_leaf_metrics_attach(&g_leaf, &config, g_series, sizeof(g_series));
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_counter_add(&g_leaf, 0u, 1, attr, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_updown_counter_add(&g_leaf, 1u, -1, attr, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(&g_leaf, 2u, 21.5, attr, 1u);
    }
#if MICROTEL_LEAF_METRIC_HISTOGRAM
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(&g_leaf, 3u, 1500, attr, 1u);
    }
#endif
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_encode_to(&g_leaf, probe_write, NULL, &written);
    }
    return st;
}
#endif

#if MICROTEL_LEAF_LOGS
/* The second record: in a span when traces are compiled in. */
static microtel_leaf_status_t probe_second_log(const char* body, size_t len)
{
#if MICROTEL_LEAF_TRACES
    microtel_leaf_span_t span = 0;
    microtel_leaf_status_t st =
        microtel_leaf_span_start(&g_leaf, &span, "op", 2u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit_in_span(
            &g_leaf, span, MICROTEL_LEAF_SEVERITY_ERROR, body, len, NULL, 0u);
    }
    return st;
#else
    return microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_ERROR, body, len, NULL, 0u);
#endif
}

/* Two records with 32-byte bodies, streamed. */
static microtel_leaf_status_t probe_logs(const microtel_leaf_kv_t* attr)
{
    static const char kReady[] = "sensor bus ready, 4 devices seen";
    static const char kTimeout[] = "i2c timeout on bus 1, will retry";
    microtel_leaf_logs_config_t config = {0};
    size_t written = 0;
    microtel_leaf_status_t st;
    config.struct_size = (uint32_t)sizeof(config);
    st = microtel_leaf_logs_attach(&g_leaf, &config, g_logs, sizeof(g_logs));
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit(
            &g_leaf, MICROTEL_LEAF_SEVERITY_INFO, kReady, sizeof(kReady) - 1u, attr, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = probe_second_log(kTimeout, sizeof(kTimeout) - 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_encode_to(&g_leaf, probe_write, NULL, &written);
    }
    return st;
}
#endif

int main(void)
{
    static const char kService[] = "probe";
    microtel_leaf_kv_t resource;
    microtel_leaf_kv_t attr;
    microtel_leaf_config_t config;
    microtel_leaf_status_t st;

    resource.key = "service.name";
    resource.key_len = sizeof("service.name") - 1u;
    resource.type = MICROTEL_LEAF_VALUE_STRING;
    resource.value.s.ptr = kService;
    resource.value.s.len = sizeof(kService) - 1u;

    config = (microtel_leaf_config_t){0};
    config.struct_size = (uint32_t)sizeof(config);
    config.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    config.now_ns = probe_now_ns;
#if MICROTEL_LEAF_TRACES
    config.random_bytes = probe_random;
#endif
    config.resource = &resource;
    config.resource_count = 1u;
#ifdef PROBE_WITH_SCRATCH
    config.scratch = g_scratch;
    config.scratch_size = sizeof(g_scratch);
#endif

    attr.key = kKey;
    attr.key_len = sizeof(kKey) - 1u;
    attr.type = MICROTEL_LEAF_VALUE_INT64;
    attr.value.i = 42;

    st = microtel_leaf_init(&g_leaf, sizeof(g_leaf), &config, g_records, sizeof(g_records));
#if MICROTEL_LEAF_TRACES
    if (st == MICROTEL_LEAF_OK)
    {
        st = probe_traces(&attr);
    }
#endif
#if MICROTEL_LEAF_METRICS
    if (st == MICROTEL_LEAF_OK)
    {
        st = probe_metrics(&attr);
    }
#endif
#if MICROTEL_LEAF_LOGS
    if (st == MICROTEL_LEAF_OK)
    {
        st = probe_logs(&attr);
    }
#endif
    microtel_leaf_free(&g_leaf);
    return st == MICROTEL_LEAF_OK ? 0 : 1;
}
