/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The leaf's target test runner (docs/leaf-concentrator-design.md §7.1,
 * docs/leaf-metrics-logs-design.md §6): the golden vectors and a
 * representative subset of tests/unit/leaf/leaf_test.cpp and
 * leaf_metrics_test.cpp and leaf_logs_test.cpp, in C11 with no test framework, no heap and no
 * stdio, so it runs where the gtest suite cannot: bare-metal Cortex-M0 and Cortex-M4 under
 * qemu-system-arm. The same source also runs as a process (the host build, 32-bit i686,
 * qemu-aarch64); ci/scripts/leaf-target.sh drives every form. It tests the signals the leaf it
 * links is built with: any of traces, metrics and logs, and with metrics the histogram kind when it
 * is on. A histogram's bucket search is integer-only, and its doubles' bit patterns are built at
 * encode in integer arithmetic (no soft float, even on a Cortex-M0+ with no
 * FPU), which the golden vectors and the bucket test below check bit for
 * bit on each core.
 *
 * Every record, series, log and output buffer is used at byte offsets 0 to 3 as
 * well as aligned: an ARMv6-M core (Cortex-M0 / M0+) faults on an unaligned
 * word or halfword access where x86 and ARMv7-M do not, and the leaf promises
 * that its buffers need no alignment. Metric and log attribute keys and string
 * values, and log bodies, have odd lengths (1, 3, 5 and 7 bytes), so a packed field after them is
 * misaligned on every target.
 *
 * With LEAF_TARGET_MEASURE_STACK defined it also reports the stack each public
 * entry point uses, measured by painting (docs/bench-results/leaf-footprint.md).
 *
 * Output is TAP-like: `not ok - <check>` for each failure, `stack <entry>
 * <bytes>` for each measurement, then `PASS` or `FAIL`.
 */

#include "microtel/leaf.h"

#include "leaf_logs_vectors.h"
#include "leaf_metrics_vectors.h"
#include "leaf_target_golden.h"
#include "leaf_target_platform.h"
#include "leaf_vectors.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The signals this runner tests: every one the leaf is built with, unless
 * leaf_target.cmake's SIGNALS leaves some to another runner, for a board
 * without the RAM for all of them. */
#ifndef LEAF_TARGET_TEST_TRACES
#define LEAF_TARGET_TEST_TRACES MICROTEL_LEAF_TRACES
#endif
#ifndef LEAF_TARGET_TEST_METRICS
#define LEAF_TARGET_TEST_METRICS MICROTEL_LEAF_METRICS
#endif
#ifndef LEAF_TARGET_TEST_LOGS
#define LEAF_TARGET_TEST_LOGS MICROTEL_LEAF_LOGS
#endif
#define LEAF_TARGET_TEST_HISTOGRAM (LEAF_TARGET_TEST_METRICS && MICROTEL_LEAF_METRIC_HISTOGRAM)

enum
{
    OUT_BYTES = 4096,
    HALF_OUT_BYTES = OUT_BYTES / 2,
    RECORD_BYTES = 1024,
    SMALL_RECORD_BYTES = 256,
    MISALIGN_LIMIT = 4, /* byte offsets 0..3 */
    RECORD_WORDS = (RECORD_BYTES + MISALIGN_LIMIT + 7) / 8,
    /* The upb encode arena: the rich metrics payload needs a little over 4 KiB
     * under AddressSanitizer, which pads every arena allocation. */
    SCRATCH_BYTES = 8192,
    SERIES_BYTES = 768,
    SMALL_SERIES_BYTES = 160,
    SERIES_WORDS = (SERIES_BYTES + MISALIGN_LIMIT + 7) / 8,
    SERIES_FLOOD_LIMIT = 64,
    LOG_BYTES = 512,
    /* The least the attach takes with 128-byte bodies, with traces or not. */
    SMALL_LOG_BYTES = 200,
    LOG_WORDS = (LOG_BYTES + MISALIGN_LIMIT + 7) / 8,
    LOG_FLOOD_LIMIT = 64,
    DECIMAL_BUFFER = 24,
    DECIMAL_BASE = 10,
    SPAN_FLOOD_LIMIT = 64,
    WORD_BYTES = 4,
    /* The bottom of the painted stack that must stay untouched for a stack
     * figure to count as measured. */
    STACK_GUARD_BYTES = 256
};

#define CLOCK_START 1000000u
#define CLOCK_STEP 1000u
#define RANDOM_SEED 0x2545f491u
#define XS_A 13u
#define XS_B 17u
#define XS_C 5u
#define PAINT_WORD 0x5aa5c33cu
#define NEGATIVE_VALUE (-12345)
#define DOUBLE_VALUE 2.5
#define CANARY 0xa5u
#define GAUGE_FIRST 1.5
#define GAUGE_LAST (-2.25)

static uint8_t g_out[OUT_BYTES];
static uint64_t g_record_words[RECORD_WORDS];
static microtel_leaf_t g_leaf;
#ifdef LEAF_TARGET_BACKEND_UPB
static uint64_t g_scratch[SCRATCH_BYTES / sizeof(uint64_t)];
#endif

#if LEAF_TARGET_TEST_METRICS
static uint64_t g_series_words[SERIES_WORDS];
#endif

#if LEAF_TARGET_TEST_LOGS
static uint64_t g_log_words[LOG_WORDS];
#endif

static unsigned g_checks;
static unsigned g_failures;
static uint64_t g_clock;
static uint32_t g_random;

/* ------------------------------------------------------------------------ */
/* Log and checks                                                           */
/* ------------------------------------------------------------------------ */

static void put_unsigned(size_t value)
{
    char text[DECIMAL_BUFFER];
    size_t pos = sizeof(text) - 1u;
    text[pos] = '\0';
    do
    {
        --pos;
        text[pos] = (char)('0' + (value % DECIMAL_BASE));
        value /= DECIMAL_BASE;
    } while (value != 0u && pos > 0u);
    leaf_target_puts(&text[pos]);
}

static void check(int ok, const char* what)
{
    ++g_checks;
    if (!ok)
    {
        ++g_failures;
        leaf_target_puts("not ok - ");
        leaf_target_puts(what);
        leaf_target_puts("\n");
    }
}

/* ------------------------------------------------------------------------ */
/* The fixture: a leaf with a stepping clock and an xorshift random source  */
/* ------------------------------------------------------------------------ */

static uint64_t read_clock(void* ctx)
{
    const uint64_t now = g_clock;
    (void)ctx;
    g_clock += CLOCK_STEP;
    return now;
}

static void fill_random(void* ctx, uint8_t* out, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; ++i)
    {
        g_random ^= g_random << XS_A;
        g_random ^= g_random >> XS_B;
        g_random ^= g_random << XS_C;
        out[i] = (uint8_t)g_random;
    }
}

static microtel_leaf_kv_t make_kv(const char* key, size_t key_len, microtel_leaf_value_type_t type)
{
    microtel_leaf_kv_t kv;
    memset(&kv, 0, sizeof(kv));
    kv.key = key;
    kv.key_len = key_len;
    kv.type = type;
    return kv;
}

/* The record buffer at `offset` bytes past an 8-byte boundary. */
static uint8_t* records_at(size_t offset)
{
    return (uint8_t*)g_record_words + offset;
}

/* The leaf's configuration, static so a measured call's frame holds none of it. */
static microtel_leaf_config_t g_config;
static microtel_leaf_kv_t g_resource;

/* Sets g_config, and resets the clock and the random source so every run is
 * the same. */
static void fixture_config(void)
{
    static const char k_service[] = "target";
    g_resource = make_kv("service.name", 12u, MICROTEL_LEAF_VALUE_STRING);
    g_resource.value.s.ptr = k_service;
    g_resource.value.s.len = sizeof(k_service) - 1u;
    memset(&g_config, 0, sizeof(g_config));
    g_config.struct_size = (uint32_t)sizeof(g_config);
    g_config.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    g_config.now_ns = read_clock;
    g_config.random_bytes = fill_random;
    g_config.resource = &g_resource;
    g_config.resource_count = 1u;
    g_config.scope_name = "target";
    g_config.scope_name_len = 6u;
#ifdef LEAF_TARGET_BACKEND_UPB
    g_config.scratch = g_scratch;
    g_config.scratch_size = sizeof(g_scratch);
#endif
    g_clock = CLOCK_START;
    g_random = RANDOM_SEED;
}

/* Initialises g_leaf over `size` record bytes at `offset`. */
static microtel_leaf_status_t fixture_init(size_t offset, size_t size)
{
    fixture_config();
    return microtel_leaf_init(&g_leaf, sizeof(g_leaf), &g_config, records_at(offset), size);
}

#if LEAF_TARGET_TEST_TRACES

/* The four attribute types on `span`, a negative int64 and a double among them. */
static microtel_leaf_status_t set_every_attribute_type(microtel_leaf_span_t span)
{
    microtel_leaf_kv_t kvs[4];
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t i;
    kvs[0] = make_kv("s", 1u, MICROTEL_LEAF_VALUE_STRING);
    kvs[0].value.s.ptr = "text";
    kvs[0].value.s.len = 4u;
    kvs[1] = make_kv("i", 1u, MICROTEL_LEAF_VALUE_INT64);
    kvs[1].value.i = NEGATIVE_VALUE;
    kvs[2] = make_kv("d", 1u, MICROTEL_LEAF_VALUE_DOUBLE);
    kvs[2].value.d = DOUBLE_VALUE;
    kvs[3] = make_kv("b", 1u, MICROTEL_LEAF_VALUE_BOOL);
    kvs[3].value.b = 1;
    for (i = 0; i < 4u && st == MICROTEL_LEAF_OK; ++i)
    {
        st = microtel_leaf_span_set_attribute(&g_leaf, span, &kvs[i]);
    }
    return st;
}

/* An event with attributes and a status: the deepest nesting the payload has
 * (Request > ResourceSpans > ScopeSpans > Span > Event > KeyValue > AnyValue). */
static microtel_leaf_status_t add_event_and_status(microtel_leaf_span_t span)
{
    microtel_leaf_kv_t attrs[2];
    microtel_leaf_status_t st;
    attrs[0] = make_kv("attempt", 7u, MICROTEL_LEAF_VALUE_INT64);
    attrs[0].value.i = 2;
    attrs[1] = make_kv("reason", 6u, MICROTEL_LEAF_VALUE_STRING);
    attrs[1].value.s.ptr = "timeout";
    attrs[1].value.s.len = 7u;
    st = microtel_leaf_span_add_event(&g_leaf, span, "retry", 5u, attrs, 2u);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_set_status(&g_leaf, span, MICROTEL_LEAF_STATUS_ERROR, "bad", 3u);
    }
    return st;
}

/* A root span with every attribute type, an event and a status, and one
 * child: every field the backends write. */
static microtel_leaf_status_t build_rich(void)
{
    microtel_leaf_span_t root = 0;
    microtel_leaf_span_t child = 0;
    microtel_leaf_status_t st =
        microtel_leaf_span_start(&g_leaf, &root, "root", 4u, MICROTEL_LEAF_SPAN_KIND_SERVER, NULL);
    if (st == MICROTEL_LEAF_OK)
    {
        st = set_every_attribute_type(root);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = add_event_and_status(root);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_start(
            &g_leaf, &child, "child", 5u, MICROTEL_LEAF_SPAN_KIND_CLIENT, &root);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_end(&g_leaf, child);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_end(&g_leaf, root);
    }
    return st;
}

/* Initialises at `offset`, builds the rich batch and encodes it into `out`. */
static microtel_leaf_status_t encode_rich(size_t offset, uint8_t* out, size_t cap, size_t* written)
{
    microtel_leaf_status_t st = fixture_init(offset, RECORD_BYTES);
    if (st == MICROTEL_LEAF_OK)
    {
        st = build_rich();
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_encode(&g_leaf, out, cap, written);
    }
    return st;
}

#endif /* LEAF_TARGET_TEST_TRACES */

/* ------------------------------------------------------------------------ */
/* Tests                                                                    */
/* ------------------------------------------------------------------------ */

static const leaf_target_golden* find_golden(const char* name)
{
    size_t i;
    for (i = 0; i < leaf_target_golden_count; ++i)
    {
        if (strcmp(leaf_target_goldens[i].name, name) == 0)
        {
            return &leaf_target_goldens[i];
        }
    }
    return NULL;
}

typedef microtel_leaf_status_t (*vector_encode_fn)(size_t index,
                                                   uint8_t* out,
                                                   size_t out_size,
                                                   size_t* written);
typedef const char* (*vector_name_fn)(size_t index);

/* Encodes vector `index` at `offset` bytes into g_out and compares it with
 * its committed .bin. */
static int vector_matches(vector_encode_fn encode,
                          size_t index,
                          const leaf_target_golden* golden,
                          size_t offset)
{
    size_t len = 0;
    const microtel_leaf_status_t st = encode(index, g_out + offset, OUT_BYTES - offset, &len);
    return st == MICROTEL_LEAF_OK && golden != NULL && len == golden->size &&
           memcmp(g_out + offset, golden->bytes, len) == 0;
}

/* One signal's golden vectors, byte for byte, twice (deterministic), each
 * time at a different output offset. */
static void check_vectors(size_t count, vector_name_fn name_of, vector_encode_fn encode)
{
    size_t i;
    for (i = 0; i < count; ++i)
    {
        const char* name = name_of(i);
        const leaf_target_golden* golden = find_golden(name);
        leaf_target_puts("# vector ");
        leaf_target_puts(name);
        leaf_target_puts("\n");
        check(vector_matches(encode, i, golden, i % MISALIGN_LIMIT),
              "golden: bytes match the committed .bin");
        check(vector_matches(encode, i, golden, (i + 1u) % MISALIGN_LIMIT),
              "golden: a second encode gives the same bytes");
    }
}

/* Every golden vector of the signals built in; the runner carries exactly
 * their .bin files (leaf_target.cmake). */
static void test_golden_vectors(void)
{
    size_t vectors = 0;
#if LEAF_TARGET_TEST_TRACES
    vectors += microtel_leaf_test_vector_count();
    check_vectors(microtel_leaf_test_vector_count(),
                  microtel_leaf_test_vector_name,
                  microtel_leaf_test_vector_encode);
#endif
#if LEAF_TARGET_TEST_METRICS
    vectors += microtel_leaf_test_metrics_vector_count();
    check_vectors(microtel_leaf_test_metrics_vector_count(),
                  microtel_leaf_test_metrics_vector_name,
                  microtel_leaf_test_metrics_vector_encode);
#endif
#if LEAF_TARGET_TEST_LOGS
    vectors += microtel_leaf_test_logs_vector_count();
    check_vectors(microtel_leaf_test_logs_vector_count(),
                  microtel_leaf_test_logs_vector_name,
                  microtel_leaf_test_logs_vector_encode);
#endif
    check(vectors == leaf_target_golden_count, "golden: one .bin per vector");
}

#if LEAF_TARGET_TEST_TRACES

/* The same batch from a record buffer and into an output buffer at every
 * byte offset gives the same bytes. */
static void test_unaligned_buffers(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t offset;
    check(encode_rich(0u, reference, HALF_OUT_BYTES, &reference_len) == MICROTEL_LEAF_OK,
          "unaligned: aligned reference encodes");
    microtel_leaf_free(&g_leaf);
    for (offset = 1u; offset < MISALIGN_LIMIT; ++offset)
    {
        size_t len = 0;
        const microtel_leaf_status_t st =
            encode_rich(offset, g_out + offset, HALF_OUT_BYTES - MISALIGN_LIMIT, &len);
        check(st == MICROTEL_LEAF_OK, "unaligned: encodes at an odd offset");
        check(len == reference_len && memcmp(g_out + offset, reference, len) == 0,
              "unaligned: same bytes at every offset");
        microtel_leaf_free(&g_leaf);
    }
}

#endif /* LEAF_TARGET_TEST_TRACES */

#ifdef LEAF_TARGET_BACKEND_WIRE
static int untouched(const uint8_t* bytes, size_t len)
{
    size_t i;
    for (i = 0; i < len; ++i)
    {
        if (bytes[i] != CANARY)
        {
            return 0;
        }
    }
    return 1;
}
#endif

#if LEAF_TARGET_TEST_TRACES

/* A short buffer reports the exact size and consumes nothing. */
static void test_buffer_too_small(void)
{
    size_t needed = 0;
    size_t written = 0;
    microtel_leaf_status_t st = fixture_init(0u, RECORD_BYTES);
    if (st == MICROTEL_LEAF_OK)
    {
        st = build_rich();
    }
    check(st == MICROTEL_LEAF_OK, "short buffer: batch builds");
    check(microtel_leaf_encode(&g_leaf, g_out, 0u, &needed) == MICROTEL_LEAF_ERR_BUFFER_SMALL,
          "short buffer: empty buffer is ERR_BUFFER_SMALL");
    check(needed > 0u && needed <= HALF_OUT_BYTES, "short buffer: reports a size");
#ifdef LEAF_TARGET_BACKEND_WIRE
    memset(g_out, CANARY, needed);
#endif
    check(microtel_leaf_encode(&g_leaf, g_out, needed - 1u, &written) ==
                  MICROTEL_LEAF_ERR_BUFFER_SMALL &&
              written == needed,
          "short buffer: one byte short reports the exact size");
#ifdef LEAF_TARGET_BACKEND_WIRE
    /* The wire backend sizes before it writes (ICP 0051 Decision 4). */
    check(untouched(g_out, needed), "short buffer: wire writes nothing to the buffer");
#endif
    check(microtel_leaf_encode(&g_leaf, g_out, needed, &written) == MICROTEL_LEAF_OK &&
              written == needed,
          "short buffer: nothing was consumed");
    microtel_leaf_free(&g_leaf);
}

#endif /* LEAF_TARGET_TEST_TRACES */

typedef struct sink
{
    uint8_t* out;
    size_t len;
    size_t cap;
    int fail;
} sink;

static int sink_write(void* ctx, const uint8_t* bytes, size_t len)
{
    sink* s = (sink*)ctx;
    if (s->fail != 0 || len > s->cap - s->len)
    {
        return 1;
    }
    memcpy(s->out + s->len, bytes, len);
    s->len += len;
    return 0;
}

#if LEAF_TARGET_TEST_TRACES

/* Streaming gives the buffer encode's bytes; a failing write consumes nothing. */
static void test_encode_to(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t written = 0;
    uint64_t clock_before;
    sink s = {g_out + 1, 0u, HALF_OUT_BYTES - 1u, 1};
    microtel_leaf_status_t st = encode_rich(0u, reference, HALF_OUT_BYTES, &reference_len);
    microtel_leaf_free(&g_leaf);
    if (st == MICROTEL_LEAF_OK)
    {
        st = fixture_init(0u, RECORD_BYTES);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = build_rich();
    }
    check(st == MICROTEL_LEAF_OK, "encode_to: batch builds");
    /* The encode reads the clock once (the encode time): rewind it after the
     * failed attempt so the retry stamps what the reference did. */
    clock_before = g_clock;
    check(microtel_leaf_encode_to(&g_leaf, sink_write, &s, &written) == MICROTEL_LEAF_ERR_ENCODE,
          "encode_to: a failing write is ERR_ENCODE");
    g_clock = clock_before;
    s.fail = 0;
    s.len = 0;
    check(microtel_leaf_encode_to(&g_leaf, sink_write, &s, &written) == MICROTEL_LEAF_OK,
          "encode_to: succeeds after the failed attempt");
    check(written == reference_len && s.len == reference_len &&
              memcmp(s.out, reference, reference_len) == 0,
          "encode_to: same bytes as the buffer encode, nothing consumed by the failure");
    microtel_leaf_free(&g_leaf);
}

/* A full record buffer drops and counts, and recovers after an encode. */
static void test_exhaustion_recovers(void)
{
    microtel_leaf_counters_t counters;
    microtel_leaf_span_t span = 0;
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t written = 0;
    int started = 0;
    check(fixture_init(1u, SMALL_RECORD_BYTES) == MICROTEL_LEAF_OK, "exhaustion: init");
    while (st == MICROTEL_LEAF_OK && started < SPAN_FLOOD_LIMIT)
    {
        st = microtel_leaf_span_start(
            &g_leaf, &span, "flood", 5u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
        if (st == MICROTEL_LEAF_OK)
        {
            st = microtel_leaf_span_end(&g_leaf, span);
            ++started;
        }
    }
    check(st == MICROTEL_LEAF_ERR_NO_SPACE && started > 0, "exhaustion: fills, then NO_SPACE");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_spans == 1u, "exhaustion: the drop is counted");
    check(microtel_leaf_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) == MICROTEL_LEAF_OK,
          "exhaustion: encodes what fitted");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_spans == 0u, "exhaustion: counters reset by the encode");
    check(microtel_leaf_span_start(
              &g_leaf, &span, "again", 5u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
              MICROTEL_LEAF_OK,
          "exhaustion: space is back");
    microtel_leaf_free(&g_leaf);
}

/* Handles: ended and encoded spans refuse changes, even when the slot is reused. */
static void test_handles(void)
{
    microtel_leaf_span_t old_span = 0;
    microtel_leaf_span_t open_span = 0;
    microtel_leaf_span_t reused = 0;
    microtel_leaf_kv_t kv = make_kv("k", 1u, MICROTEL_LEAF_VALUE_BOOL);
    size_t written = 0;
    check(fixture_init(2u, RECORD_BYTES) == MICROTEL_LEAF_OK, "handles: init");
    check(microtel_leaf_span_start(
              &g_leaf, &open_span, "open", 4u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
                  MICROTEL_LEAF_OK &&
              microtel_leaf_span_start(
                  &g_leaf, &old_span, "old", 3u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
                  MICROTEL_LEAF_OK &&
              microtel_leaf_span_end(&g_leaf, old_span) == MICROTEL_LEAF_OK,
          "handles: spans start and end");
    check(microtel_leaf_span_set_attribute(&g_leaf, old_span, &kv) == MICROTEL_LEAF_ERR_STATE,
          "handles: an ended span refuses attributes");
    check(microtel_leaf_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) == MICROTEL_LEAF_OK,
          "handles: encode");
    check(microtel_leaf_span_start(
              &g_leaf, &reused, "new", 3u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
                  MICROTEL_LEAF_OK &&
              reused != old_span,
          "handles: a reused slot gets a new handle");
    check(microtel_leaf_span_end(&g_leaf, old_span) == MICROTEL_LEAF_ERR_STATE,
          "handles: an encoded span's handle is stale");
    check(microtel_leaf_span_set_attribute(&g_leaf, open_span, &kv) == MICROTEL_LEAF_OK &&
              microtel_leaf_span_end(&g_leaf, open_span) == MICROTEL_LEAF_OK,
          "handles: the open span survived the encode");
    check(microtel_leaf_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) == MICROTEL_LEAF_OK,
          "handles: second encode");
    microtel_leaf_free(&g_leaf);
    check(microtel_leaf_span_start(
              &g_leaf, &reused, "x", 1u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL) ==
              MICROTEL_LEAF_ERR_STATE,
          "handles: a freed leaf is ERR_STATE");
}

#endif /* LEAF_TARGET_TEST_TRACES */

/* The version, and init's size guard. */
static void test_init_guards(void)
{
    microtel_leaf_config_t config;
    memset(&config, 0, sizeof(config));
    check(microtel_leaf_version() == MICROTEL_LEAF_VERSION, "version: library matches header");
    check(microtel_leaf_init(&g_leaf, sizeof(g_leaf) - 1u, &config, records_at(0u), RECORD_BYTES) ==
              MICROTEL_LEAF_ERR_ARG,
          "init: a short leaf size is ERR_ARG");
    check(microtel_leaf_init(&g_leaf, sizeof(g_leaf), &config, records_at(0u), RECORD_BYTES) ==
              MICROTEL_LEAF_ERR_ARG,
          "init: a zeroed config is ERR_ARG");
}

#if LEAF_TARGET_TEST_METRICS || LEAF_TARGET_TEST_LOGS
static microtel_leaf_kv_t str_kv(const char* key, size_t key_len, const char* value, size_t len)
{
    microtel_leaf_kv_t kv = make_kv(key, key_len, MICROTEL_LEAF_VALUE_STRING);
    kv.value.s.ptr = value;
    kv.value.s.len = len;
    return kv;
}
#endif

#if LEAF_TARGET_TEST_METRICS

/* ------------------------------------------------------------------------ */
/* Metrics                                                                  */
/* ------------------------------------------------------------------------ */

enum
{
    INST_COUNTER = 0,
    INST_UPDOWN = 1,
    INST_GAUGE_DOUBLE = 2,
    INST_GAUGE_INT = 3,
    INST_HISTOGRAM = 4,
    INST_HISTOGRAM_WIDE = 5
};

#if LEAF_TARGET_TEST_HISTOGRAM
/* 2^53 + 1, whose double rounds to 2^53. */
#define TWO_53_PLUS_1 9007199254740993LL
static const int64_t k_bounds[] = {0, 5, 10, 25};
static const int64_t k_wide_bounds[] = {1, TWO_53_PLUS_1, INT64_MAX};
#endif

/* The instrument table, borrowed by the leaf: static const, as in firmware. */
static const microtel_leaf_instrument_desc_t k_instruments[] = {
    {"c.req", 5u, "1", 1u, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64, NULL, 0u},
    {"u.q",
     3u,
     NULL,
     0u,
     MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER,
     MICROTEL_LEAF_VALUE_INT64,
     NULL,
     0u},
    {"g.t", 3u, "Cel", 3u, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE, NULL, 0u},
    {"g.r", 3u, NULL, 0u, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64, NULL, 0u},
#if LEAF_TARGET_TEST_HISTOGRAM
    {"h.l",
     3u,
     "ms",
     2u,
     MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
     MICROTEL_LEAF_VALUE_INT64,
     k_bounds,
     sizeof(k_bounds) / sizeof(k_bounds[0])},
    {"h.w",
     3u,
     NULL,
     0u,
     MICROTEL_LEAF_METRIC_KIND_HISTOGRAM,
     MICROTEL_LEAF_VALUE_INT64,
     k_wide_bounds,
     sizeof(k_wide_bounds) / sizeof(k_wide_bounds[0])},
#endif
};

static microtel_leaf_metrics_config_t g_metrics;

/* The series buffer at `offset` bytes past an 8-byte boundary. */
static uint8_t* series_at(size_t offset)
{
    return (uint8_t*)g_series_words + offset;
}

/* Sets g_metrics: the instrument table, the default attribute cap. */
static void metrics_config(void)
{
    memset(&g_metrics, 0, sizeof(g_metrics));
    g_metrics.struct_size = (uint32_t)sizeof(g_metrics);
    g_metrics.instruments = k_instruments;
    g_metrics.instrument_count = sizeof(k_instruments) / sizeof(k_instruments[0]);
}

/* Initialises g_leaf over the record buffer at `record_offset` and attaches
 * metrics over `series_size` series bytes at `series_offset`. */
static microtel_leaf_status_t metrics_init(size_t record_offset,
                                           size_t series_offset,
                                           size_t series_size)
{
    microtel_leaf_status_t st = fixture_init(record_offset, SMALL_RECORD_BYTES);
    metrics_config();
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_attach(
            &g_leaf, &g_metrics, series_at(series_offset), series_size);
    }
    return st;
}

/* Every kind, with odd-length keys and values (1, 3, 5, 7 bytes). With
 * `tidy` 0 the calls repeat keys and reorder attributes; with 1 they record
 * the same series and values plainly. Both give the same payload. */
/* The counter: a repeated attribute set reordered, and a key given twice. */
static microtel_leaf_status_t record_rich_counter(int tidy)
{
    microtel_leaf_kv_t kv[2];
    microtel_leaf_status_t st;
    /* A negative counter increment: refused and counted in both forms. */
    (void)microtel_leaf_counter_add(&g_leaf, INST_COUNTER, -1, NULL, 0u);
    kv[0] = str_kv("k", 1u, "abc", 3u);
    kv[1] = make_kv("key", 3u, MICROTEL_LEAF_VALUE_INT64);
    kv[1].value.i = NEGATIVE_VALUE;
    st = microtel_leaf_counter_add(&g_leaf, INST_COUNTER, tidy ? 5 : 2, kv, 2u);
    if (!tidy && st == MICROTEL_LEAF_OK)
    {
        kv[0] = kv[1];
        kv[1] = str_kv("k", 1u, "abc", 3u);
        st = microtel_leaf_counter_add(&g_leaf, INST_COUNTER, 3, kv, 2u);
    }
    kv[0] = str_kv("kkkkk", 5u, "a", 1u);
    kv[1] = str_kv("kkkkk", 5u, "abcdefg", 7u);
    if (st == MICROTEL_LEAF_OK)
    {
        st =
            microtel_leaf_counter_add(&g_leaf, INST_COUNTER, 1, tidy ? &kv[1] : kv, tidy ? 1u : 2u);
    }
    return st;
}

/* The up-down counter and the gauges: a key given twice with one value, and
 * a gauge set twice. */
static microtel_leaf_status_t record_rich_others(int tidy)
{
    microtel_leaf_kv_t kv[2];
    microtel_leaf_status_t st;
    kv[0] = str_kv("kkkkkkk", 7u, "abcde", 5u);
    kv[1] = kv[0];
    st = microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, tidy ? -3 : -4, kv, 1u);
    if (!tidy && st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, 1, kv, 2u);
    }
    kv[0] = str_kv("k", 1u, "x", 1u);
    if (!tidy && st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(&g_leaf, INST_GAUGE_DOUBLE, GAUGE_FIRST, kv, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_f64(&g_leaf, INST_GAUGE_DOUBLE, GAUGE_LAST, kv, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_gauge_set_i64(&g_leaf, INST_GAUGE_INT, NEGATIVE_VALUE, NULL, 0u);
    }
    return st;
}

#if LEAF_TARGET_TEST_HISTOGRAM
/* The histograms: a series reached with its attributes reordered and a key
 * given twice, and values whose doubles round. Both forms record the same
 * values: a histogram's buckets, min and max are not sums. */
static microtel_leaf_status_t record_rich_histograms(int tidy)
{
    microtel_leaf_kv_t kv[3];
    microtel_leaf_status_t st;
    /* A negative value: refused and counted in both forms. */
    (void)microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, -1, NULL, 0u);
    kv[0] = str_kv("kkk", 3u, "a", 1u);
    kv[1] = str_kv("kkkkkkk", 7u, "abcde", 5u);
    st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, 5, kv, 2u);
    kv[2] = kv[0];
    if (!tidy)
    {
        kv[0] = kv[1];
        kv[1] = str_kv("kkk", 3u, "x", 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        /* Untidy: {kkkkkkk, kkk=x, kkk=a}, which is {kkkkkkk, kkk=a}. */
        st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, 26, kv, tidy ? 2u : 3u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM_WIDE, TWO_53_PLUS_1, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM_WIDE, INT64_MAX, NULL, 0u);
    }
    return st;
}
#endif

static microtel_leaf_status_t record_rich_metrics(int tidy)
{
    microtel_leaf_status_t st = record_rich_counter(tidy);
    if (st == MICROTEL_LEAF_OK)
    {
        st = record_rich_others(tidy);
    }
#if LEAF_TARGET_TEST_HISTOGRAM
    if (st == MICROTEL_LEAF_OK)
    {
        st = record_rich_histograms(tidy);
    }
#endif
    return st;
}

/* Attaches at the offsets, records the rich set and encodes it into `out`. */
static microtel_leaf_status_t encode_rich_metrics(
    size_t offset, int tidy, uint8_t* out, size_t cap, size_t* written)
{
    microtel_leaf_status_t st = metrics_init(offset, offset, SERIES_BYTES);
    if (st == MICROTEL_LEAF_OK)
    {
        st = record_rich_metrics(tidy);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_metrics_encode(&g_leaf, out, cap, written);
    }
    return st;
}

/* Buffers at every byte offset, repeated keys and reordered attributes: the
 * same bytes as the plain calls into aligned buffers. */
static void test_metrics_unaligned_and_duplicates(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t offset;
    check(encode_rich_metrics(0u, 1, reference, HALF_OUT_BYTES, &reference_len) == MICROTEL_LEAF_OK,
          "metrics unaligned: aligned plain reference encodes");
    microtel_leaf_free(&g_leaf);
    for (offset = 0u; offset < MISALIGN_LIMIT; ++offset)
    {
        size_t len = 0;
        const microtel_leaf_status_t st =
            encode_rich_metrics(offset, 0, g_out + offset, HALF_OUT_BYTES - MISALIGN_LIMIT, &len);
        check(st == MICROTEL_LEAF_OK, "metrics unaligned: encodes at every offset");
        check(len == reference_len && memcmp(g_out + offset, reference, len) == 0,
              "metrics unaligned: repeated and reordered keys give the plain calls' bytes");
        microtel_leaf_free(&g_leaf);
    }
}

/* A short buffer reports the exact size and consumes nothing. */
static void test_metrics_buffer_too_small(void)
{
    microtel_leaf_counters_t counters;
    size_t needed = 0;
    size_t written = 0;
    microtel_leaf_status_t st = metrics_init(1u, 3u, SERIES_BYTES);
    if (st == MICROTEL_LEAF_OK)
    {
        st = record_rich_metrics(0);
    }
    check(st == MICROTEL_LEAF_OK, "metrics short buffer: series record");
    check(microtel_leaf_metrics_encode(&g_leaf, g_out, 0u, &needed) ==
              MICROTEL_LEAF_ERR_BUFFER_SMALL,
          "metrics short buffer: empty buffer is ERR_BUFFER_SMALL");
    check(needed > 0u && needed <= microtel_leaf_metrics_encoded_size(&g_leaf) &&
              needed <= HALF_OUT_BYTES,
          "metrics short buffer: reports a size within the bound");
#ifdef LEAF_TARGET_BACKEND_WIRE
    memset(g_out, CANARY, needed);
#endif
    check(microtel_leaf_metrics_encode(&g_leaf, g_out, needed - 1u, &written) ==
                  MICROTEL_LEAF_ERR_BUFFER_SMALL &&
              written == needed,
          "metrics short buffer: one byte short reports the exact size");
#ifdef LEAF_TARGET_BACKEND_WIRE
    check(untouched(g_out, needed), "metrics short buffer: wire writes nothing to the buffer");
#endif
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_measurements == 1u + MICROTEL_LEAF_METRIC_HISTOGRAM,
          "metrics short buffer: counters kept");
    check(microtel_leaf_metrics_encode(&g_leaf, g_out, needed, &written) == MICROTEL_LEAF_OK &&
              written == needed,
          "metrics short buffer: nothing was consumed");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_measurements == 0u, "metrics short buffer: the encode resets them");
    microtel_leaf_free(&g_leaf);
}

/* Streaming gives the buffer encode's bytes; a failing write consumes
 * nothing, so the retry carries the same sequence number. */
static void test_metrics_encode_to(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t written = 0;
    uint64_t clock_before;
    sink s = {g_out + 1, 0u, HALF_OUT_BYTES - 1u, 1};
    microtel_leaf_status_t st =
        encode_rich_metrics(2u, 0, reference, HALF_OUT_BYTES, &reference_len);
    microtel_leaf_free(&g_leaf);
    if (st == MICROTEL_LEAF_OK)
    {
        st = metrics_init(2u, 2u, SERIES_BYTES);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = record_rich_metrics(0);
    }
    check(st == MICROTEL_LEAF_OK, "metrics encode_to: series record");
    clock_before = g_clock;
    check(microtel_leaf_metrics_encode_to(&g_leaf, sink_write, &s, &written) ==
              MICROTEL_LEAF_ERR_ENCODE,
          "metrics encode_to: a failing write is ERR_ENCODE");
    g_clock = clock_before;
    s.fail = 0;
    s.len = 0;
    check(microtel_leaf_metrics_encode_to(&g_leaf, sink_write, &s, &written) == MICROTEL_LEAF_OK,
          "metrics encode_to: succeeds after the failed attempt");
    check(written == reference_len && s.len == reference_len &&
              memcmp(s.out, reference, reference_len) == 0,
          "metrics encode_to: same bytes as the buffer encode, nothing consumed by the failure");
    microtel_leaf_free(&g_leaf);
}

/* A full series table drops new series and counts them; existing series keep
 * aggregating, and the encode resets the counter but frees nothing. */
static void test_metrics_table_full(void)
{
    microtel_leaf_counters_t counters;
    microtel_leaf_kv_t kv = make_kv("n", 1u, MICROTEL_LEAF_VALUE_INT64);
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t written = 0;
    int created = 0;
    check(metrics_init(3u, 1u, SMALL_SERIES_BYTES) == MICROTEL_LEAF_OK, "table full: attach");
    while (st == MICROTEL_LEAF_OK && created < SERIES_FLOOD_LIMIT)
    {
        kv.value.i = created;
        st = microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, 1, &kv, 1u);
        created += st == MICROTEL_LEAF_OK ? 1 : 0;
    }
    check(st == MICROTEL_LEAF_ERR_NO_SPACE && created > 0, "table full: fills, then NO_SPACE");
    kv.value.i = 0;
    check(microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, 1, &kv, 1u) == MICROTEL_LEAF_OK,
          "table full: an existing series still aggregates");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_measurements == 1u, "table full: the drop is counted");
    check(microtel_leaf_metrics_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) ==
              MICROTEL_LEAF_OK,
          "table full: encodes");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_measurements == 0u, "table full: the encode resets the counter");
    kv.value.i = -1;
    check(microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, 1, &kv, 1u) ==
              MICROTEL_LEAF_ERR_NO_SPACE,
          "table full: series are cumulative, so the table stays full");
    microtel_leaf_free(&g_leaf);
}

/* A second attach, a call of the wrong kind, a gauge of the wrong value type. */
static void test_metrics_guards(void)
{
    check(metrics_init(0u, 0u, SERIES_BYTES) == MICROTEL_LEAF_OK, "metrics guards: attach");
    check(microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(0u), SERIES_BYTES) ==
              MICROTEL_LEAF_ERR_STATE,
          "metrics guards: a second attach is ERR_STATE");
    check(microtel_leaf_counter_add(&g_leaf, INST_UPDOWN, 1, NULL, 0u) == MICROTEL_LEAF_ERR_ARG,
          "metrics guards: a call of the wrong kind is ERR_ARG");
    check(microtel_leaf_gauge_set_i64(&g_leaf, INST_GAUGE_DOUBLE, 1, NULL, 0u) ==
              MICROTEL_LEAF_ERR_ARG,
          "metrics guards: a gauge of the wrong value type is ERR_ARG");
    microtel_leaf_free(&g_leaf);
    check(microtel_leaf_counter_add(&g_leaf, INST_COUNTER, 1, NULL, 0u) == MICROTEL_LEAF_ERR_STATE,
          "metrics guards: a freed leaf is ERR_STATE");
}

#if LEAF_TARGET_TEST_HISTOGRAM
/* `n` bytes of `needle` somewhere in the `len` bytes of `hay`. */
static int contains(const uint8_t* hay, size_t len, const uint8_t* needle, size_t n)
{
    size_t i;
    for (i = 0u; i + n <= len; ++i)
    {
        if (memcmp(hay + i, needle, n) == 0)
        {
            return 1;
        }
    }
    return 0;
}

/* A packed repeated field: its tag, its length and `count` 64-bit values, as
 * the encoder writes them. Returns the bytes written to `out`. */
static size_t packed(uint8_t* out, uint8_t tag, const uint64_t* values, size_t count)
{
    size_t i;
    size_t b;
    size_t n = 0u;
    out[n++] = tag;
    out[n++] = (uint8_t)(count * 8u);
    for (i = 0u; i < count; ++i)
    {
        for (b = 0u; b < 8u; ++b)
        {
            out[n++] = (uint8_t)(values[i] >> (8u * b));
        }
    }
    return n;
}

enum
{
    TAG_BUCKET_COUNTS = 0x32,   /* HistogramDataPoint.bucket_counts, packed */
    TAG_EXPLICIT_BOUNDS = 0x3a, /* .explicit_bounds, packed */
    PACKED_BYTES = 2 + (8 * 5)
};

/* Upper-inclusive bucket edges, searched in integers, and the bounds as the
 * doubles the encode converts them to, against constant bit patterns: the
 * values below were worked out on the host, so a target on which the
 * integer-only conversion differs fails here. */
static void test_histogram_buckets(void)
{
    static const int64_t k_values[] = {0, 5, 6, 10, 25, 26, 1000};
    static const uint64_t k_counts[] = {1u, 1u, 2u, 1u, 2u};
    static const uint64_t k_bounds_bits[] = {
        0x0000000000000000ull, 0x4014000000000000ull, 0x4024000000000000ull, 0x4039000000000000ull};
    /* 1.0, 2^53 (2^53 + 1 rounded to even) and 2^63 (INT64_MAX rounded). */
    static const uint64_t k_wide_bits[] = {
        0x3ff0000000000000ull, 0x4340000000000000ull, 0x43e0000000000000ull};
    uint8_t expect[PACKED_BYTES];
    size_t written = 0;
    size_t n;
    size_t i;
    microtel_leaf_status_t st = metrics_init(1u, 3u, SERIES_BYTES);
    for (i = 0u; st == MICROTEL_LEAF_OK && i < sizeof(k_values) / sizeof(k_values[0]); ++i)
    {
        st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, k_values[i], NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM_WIDE, 0, NULL, 0u);
    }
    check(st == MICROTEL_LEAF_OK, "histogram: values record");
    check(microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, -1, NULL, 0u) ==
              MICROTEL_LEAF_ERR_ARG,
          "histogram: a negative value is ERR_ARG");
    check(microtel_leaf_metrics_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) ==
              MICROTEL_LEAF_OK,
          "histogram: encodes");
    n = packed(expect, TAG_BUCKET_COUNTS, k_counts, 5u);
    check(contains(g_out, written, expect, n), "histogram: bucket edges are upper-inclusive");
    n = packed(expect, TAG_EXPLICIT_BOUNDS, k_bounds_bits, 4u);
    check(contains(g_out, written, expect, n), "histogram: bounds convert to their doubles");
    n = packed(expect, TAG_EXPLICIT_BOUNDS, k_wide_bits, 3u);
    check(contains(g_out, written, expect, n),
          "histogram: bounds that round convert to the nearest double");
    microtel_leaf_free(&g_leaf);
}

/* Unsorted, repeated, negative, zero and sixteen bounds, and bounds that
 * are one double (2^53 and 2^53 + 1), are refused at the attach; a bound of 0
 * is not, nor 2^53 + 2 after 2^53. */
static void test_histogram_attach_guards(void)
{
    static const int64_t k_unsorted[] = {1, 3, 2};
    static const int64_t k_repeated[] = {1, 1};
    static const int64_t k_negative[] = {-1, 5};
    static const int64_t k_colliding[] = {TWO_53_PLUS_1 - 1, TWO_53_PLUS_1};
    static const int64_t k_distinct[] = {TWO_53_PLUS_1 - 1, TWO_53_PLUS_1 + 1};
    static const int64_t k_sixteen[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    microtel_leaf_instrument_desc_t d = k_instruments[INST_HISTOGRAM];
    size_t i;
    const struct
    {
        const int64_t* bounds;
        size_t count;
    } bad[] = {{k_unsorted, 3u},
               {k_repeated, 2u},
               {k_negative, 2u},
               {k_colliding, 2u},
               {k_bounds, 0u},
               {k_sixteen, 16u}};
    check(fixture_init(0u, SMALL_RECORD_BYTES) == MICROTEL_LEAF_OK, "histogram guards: init");
    metrics_config();
    g_metrics.instruments = &d;
    g_metrics.instrument_count = 1u;
    for (i = 0u; i < sizeof(bad) / sizeof(bad[0]); ++i)
    {
        d.bounds = bad[i].bounds;
        d.bound_count = bad[i].count;
        check(microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(1u), SERIES_BYTES) ==
                  MICROTEL_LEAF_ERR_ARG,
              "histogram guards: bad bounds are ERR_ARG");
    }
    d.bounds = k_sixteen;
    d.bound_count = 15u;
    check(microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(1u), SERIES_BYTES) ==
              MICROTEL_LEAF_OK,
          "histogram guards: fifteen bounds attach");
    microtel_leaf_free(&g_leaf);
    check(fixture_init(0u, SMALL_RECORD_BYTES) == MICROTEL_LEAF_OK, "histogram guards: init");
    metrics_config();
    g_metrics.instruments = &d;
    g_metrics.instrument_count = 1u;
    d.bounds = k_bounds; /* {0, ...} */
    d.bound_count = 1u;
    check(microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(1u), SERIES_BYTES) ==
              MICROTEL_LEAF_OK,
          "histogram guards: a bound of 0 attaches");
    microtel_leaf_free(&g_leaf);
    check(fixture_init(0u, SMALL_RECORD_BYTES) == MICROTEL_LEAF_OK, "histogram guards: init");
    metrics_config();
    g_metrics.instruments = &d;
    g_metrics.instrument_count = 1u;
    d.bounds = k_distinct;
    d.bound_count = 2u;
    check(microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(1u), SERIES_BYTES) ==
              MICROTEL_LEAF_OK,
          "histogram guards: bounds one double apart attach");
    microtel_leaf_free(&g_leaf);
}
#endif /* LEAF_TARGET_TEST_HISTOGRAM */

#endif /* LEAF_TARGET_TEST_METRICS */

#if LEAF_TARGET_TEST_LOGS

/* ------------------------------------------------------------------------ */
/* Logs                                                                     */
/* ------------------------------------------------------------------------ */

static microtel_leaf_logs_config_t g_logs_config;

/* The log buffer at `offset` bytes past an 8-byte boundary. */
static uint8_t* logs_at(size_t offset)
{
    return (uint8_t*)g_log_words + offset;
}

/* Sets g_logs_config: the default caps, every severity kept. */
static void logs_config(void)
{
    memset(&g_logs_config, 0, sizeof(g_logs_config));
    g_logs_config.struct_size = (uint32_t)sizeof(g_logs_config);
}

/* Initialises g_leaf and attaches logs, both buffers at `offset`. */
static microtel_leaf_status_t logs_init(size_t offset, size_t log_size)
{
    microtel_leaf_status_t st = fixture_init(offset, SMALL_RECORD_BYTES);
    logs_config();
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_attach(&g_leaf, &g_logs_config, logs_at(offset), log_size);
    }
    return st;
}

/* Records whose bodies, keys and string values have odd lengths (1, 3, 5 and 7
 * bytes), so the second record and every attribute are misaligned whatever
 * the buffer's offset; with traces, one is in a span. */
static microtel_leaf_status_t emit_rich_logs(void)
{
    microtel_leaf_kv_t kv[3];
    microtel_leaf_status_t st;
    kv[0] = str_kv("k", 1u, "x", 1u); /* superseded by the last */
    kv[1] = make_kv("key", 3u, MICROTEL_LEAF_VALUE_INT64);
    kv[1].value.i = NEGATIVE_VALUE;
    kv[2] = str_kv("k", 1u, "abcde", 5u);
    st = microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "abc", 3u, kv, 3u);
    kv[0] = str_kv("kkkkkkk", 7u, "abc", 3u);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_ERROR, "abcdefg", 7u, kv, 1u);
    }
#if MICROTEL_LEAF_TRACES
    {
        microtel_leaf_span_t span = 0;
        if (st == MICROTEL_LEAF_OK)
        {
            st = microtel_leaf_span_start(
                &g_leaf, &span, "s", 1u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
        }
        if (st == MICROTEL_LEAF_OK)
        {
            st = microtel_leaf_log_emit_in_span(
                &g_leaf, span, MICROTEL_LEAF_SEVERITY_WARN, "in", 2u, kv, 1u);
        }
    }
#endif
    return st;
}

static microtel_leaf_status_t encode_rich_logs(size_t offset,
                                               uint8_t* out,
                                               size_t cap,
                                               size_t* written)
{
    microtel_leaf_status_t st = logs_init(offset, LOG_BYTES);
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit_rich_logs();
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_encode(&g_leaf, out, cap, written);
    }
    return st;
}

/* Buffers at every byte offset give the aligned buffers' bytes. */
static void test_logs_unaligned(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t offset;
    check(encode_rich_logs(0u, reference, HALF_OUT_BYTES, &reference_len) == MICROTEL_LEAF_OK,
          "logs unaligned: aligned reference encodes");
    microtel_leaf_free(&g_leaf);
    for (offset = 1u; offset < MISALIGN_LIMIT; ++offset)
    {
        size_t len = 0;
        check(encode_rich_logs(offset, g_out + offset, HALF_OUT_BYTES - MISALIGN_LIMIT, &len) ==
                  MICROTEL_LEAF_OK,
              "logs unaligned: encodes at an odd offset");
        check(len == reference_len && memcmp(g_out + offset, reference, len) == 0,
              "logs unaligned: same bytes at every offset");
        microtel_leaf_free(&g_leaf);
    }
}

/* A short buffer and a failing write consume nothing: the encode that then
 * succeeds gives the bytes of one that was never interrupted. */
static void test_logs_failed_encodes(void)
{
    uint8_t* reference = g_out + HALF_OUT_BYTES;
    size_t reference_len = 0;
    size_t written = 0;
    uint64_t clock_before;
    sink s = {g_out + 1, 0u, HALF_OUT_BYTES - 1u, 1};
    microtel_leaf_status_t st = encode_rich_logs(1u, reference, HALF_OUT_BYTES, &reference_len);
    microtel_leaf_free(&g_leaf);
    if (st == MICROTEL_LEAF_OK)
    {
        st = logs_init(1u, LOG_BYTES);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit_rich_logs();
    }
    check(st == MICROTEL_LEAF_OK, "logs failed encodes: records emit");
    clock_before = g_clock;
    check(microtel_leaf_logs_encoded_size(&g_leaf) >= reference_len,
          "logs failed encodes: the size bound holds");
#ifdef LEAF_TARGET_BACKEND_WIRE
    memset(g_out, CANARY, reference_len);
#endif
    check(microtel_leaf_logs_encode(&g_leaf, g_out, reference_len - 1u, &written) ==
                  MICROTEL_LEAF_ERR_BUFFER_SMALL &&
              written == reference_len,
          "logs failed encodes: one byte short reports the exact size");
#ifdef LEAF_TARGET_BACKEND_WIRE
    check(untouched(g_out, reference_len), "logs failed encodes: wire writes nothing when short");
#endif
    check(microtel_leaf_logs_encode_to(&g_leaf, sink_write, &s, &written) ==
              MICROTEL_LEAF_ERR_ENCODE,
          "logs failed encodes: a failing write is ERR_ENCODE");
    g_clock = clock_before;
    s.fail = 0;
    s.len = 0;
    check(microtel_leaf_logs_encode_to(&g_leaf, sink_write, &s, &written) == MICROTEL_LEAF_OK,
          "logs failed encodes: succeeds after them");
    check(s.len == reference_len && memcmp(s.out, reference, reference_len) == 0,
          "logs failed encodes: nothing was consumed");
    microtel_leaf_free(&g_leaf);
}

/* A full buffer drops the newest record and counts it; an encode empties it;
 * and with nothing to report an encode writes nothing. */
static void test_logs_full_then_empty(void)
{
    static const char k_long[] = "0123456789012345678901234567890123456789";
    microtel_leaf_counters_t counters;
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t written = 1u;
    sink refuses = {g_out, 0u, 0u, 1};
    int emitted = 0;
    check(logs_init(3u, SMALL_LOG_BYTES) == MICROTEL_LEAF_OK, "logs full: attach");
    check(microtel_leaf_logs_encoded_size(&g_leaf) == 0u, "logs empty: no size");
    check(microtel_leaf_logs_encode(&g_leaf, NULL, 0u, &written) == MICROTEL_LEAF_OK &&
              written == 0u,
          "logs empty: a buffer encode writes nothing");
    written = 1u;
    check(microtel_leaf_logs_encode_to(&g_leaf, sink_write, &refuses, &written) ==
                  MICROTEL_LEAF_OK &&
              written == 0u,
          "logs empty: a streamed encode never calls write");
    while (st == MICROTEL_LEAF_OK && emitted < LOG_FLOOD_LIMIT)
    {
        st = microtel_leaf_log_emit(
            &g_leaf, MICROTEL_LEAF_SEVERITY_INFO, k_long, sizeof(k_long) - 1u, NULL, 0u);
        emitted += st == MICROTEL_LEAF_OK ? 1 : 0;
    }
    check(st == MICROTEL_LEAF_ERR_NO_SPACE && emitted > 0, "logs full: fills, then NO_SPACE");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_logs == 1u, "logs full: the drop is counted");
    check(microtel_leaf_logs_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) == MICROTEL_LEAF_OK &&
              written > 0u,
          "logs full: encodes");
    microtel_leaf_get_counters(&g_leaf, &counters, sizeof(counters));
    check(counters.dropped_logs == 0u, "logs full: the encode resets the counter");
    check(microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "x", 1u, NULL, 0u) ==
              MICROTEL_LEAF_OK,
          "logs full: the encode empties the buffer");
    microtel_leaf_free(&g_leaf);
}

/* A body cut before the 4-byte character that does not fit. */
static void test_logs_truncation(void)
{
    static const char k_body[] = "01234\xf0\x9f\x98\x80";
    /* LogRecord.body (field 5) of 7 bytes, AnyValue.string_value of 5. */
    static const uint8_t k_want[] = {0x2a, 7u, 0x0a, 5u, '0', '1', '2', '3', '4'};
    size_t written = 0;
    size_t i;
    int found = 0;
    check(fixture_init(0u, SMALL_RECORD_BYTES) == MICROTEL_LEAF_OK, "logs truncation: init");
    logs_config();
    g_logs_config.max_body_bytes = 8u;
    check(microtel_leaf_logs_attach(&g_leaf, &g_logs_config, logs_at(1u), LOG_BYTES) ==
              MICROTEL_LEAF_OK,
          "logs truncation: attach");
    check(microtel_leaf_log_emit(
              &g_leaf, MICROTEL_LEAF_SEVERITY_INFO, k_body, sizeof(k_body) - 1u, NULL, 0u) ==
              MICROTEL_LEAF_OK,
          "logs truncation: emit");
    check(microtel_leaf_logs_encode(&g_leaf, g_out, HALF_OUT_BYTES, &written) == MICROTEL_LEAF_OK,
          "logs truncation: encode");
    for (i = 0; i + sizeof(k_want) <= written && !found; ++i)
    {
        found = memcmp(g_out + i, k_want, sizeof(k_want)) == 0;
    }
    check(found, "logs truncation: the body ends before the character");
    microtel_leaf_free(&g_leaf);
}

/* A second attach, a buffer too small for one full body, a bad severity. */
static void test_logs_guards(void)
{
    check(logs_init(0u, SMALL_LOG_BYTES) == MICROTEL_LEAF_OK, "logs guards: attach");
    check(microtel_leaf_logs_attach(&g_leaf, &g_logs_config, logs_at(0u), LOG_BYTES) ==
              MICROTEL_LEAF_ERR_STATE,
          "logs guards: a second attach is ERR_STATE");
    check(microtel_leaf_log_emit(&g_leaf, (microtel_leaf_severity_t)25, "x", 1u, NULL, 0u) ==
              MICROTEL_LEAF_ERR_ARG,
          "logs guards: a severity above 24 is ERR_ARG");
    microtel_leaf_free(&g_leaf);
    check(microtel_leaf_log_emit(&g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "x", 1u, NULL, 0u) ==
              MICROTEL_LEAF_ERR_STATE,
          "logs guards: a freed leaf is ERR_STATE");
    check(logs_init(0u, SMALL_LOG_BYTES / 2u) == MICROTEL_LEAF_ERR_NO_SPACE,
          "logs guards: a buffer too small for one full body is NO_SPACE");
    microtel_leaf_free(&g_leaf);
}

#endif /* LEAF_TARGET_TEST_LOGS */

/* ------------------------------------------------------------------------ */
/* Stack measurement                                                        */
/* ------------------------------------------------------------------------ */

#ifdef LEAF_TARGET_MEASURE_STACK

typedef void (*step_fn)(void);

static microtel_leaf_status_t g_step_status;
#if MICROTEL_LEAF_TRACES && (LEAF_TARGET_TEST_TRACES || LEAF_TARGET_TEST_LOGS)
static microtel_leaf_span_t g_step_span;
#endif
static size_t g_step_written;
static volatile uint8_t g_link_register;

/* Stores in *frame the address of a local in a frame one call below the
 * caller's: where the measured function's frame will start. Stored through
 * the caller's pointer, not returned: the address outlives the frame on
 * purpose, and returning a local's address is what -Wreturn-stack-address
 * rejects. */
__attribute__((noinline)) static void callee_frame(volatile uintptr_t* frame)
{
    volatile uint32_t local = 0;
    *frame = (uintptr_t)&local;
}

/* The bottom of the region painted below `top`, word-aligned: the bottom of
 * the stack region on bare metal, of a window below `top` in a process. */
static uintptr_t paint_floor(uintptr_t top)
{
    return (leaf_target_stack_floor(top) + WORD_BYTES - 1u) & ~(uintptr_t)(WORD_BYTES - 1);
}

/* Whether a run whose lowest write was at `lowest` left the bottom
 * STACK_GUARD_BYTES of the region painted from `floor` untouched. If not, the
 * stack reached the bottom of the painted region, or ran past it: a figure
 * taken from it is the region's size, not a measurement, and on bare metal
 * the stack may have run into .bss. */
static int guard_intact(uintptr_t floor, uintptr_t lowest)
{
    return lowest - floor >= STACK_GUARD_BYTES;
}

/* Paints the stack below the next call's frame, runs `step`, and returns how
 * far down it wrote; *fits is 0 if it wrote into the guard band. Under-reads
 * by at most the few bytes of callee_frame's frame above its local. The
 * painting and the scan are inline: a call of their own would write into the
 * painted region. */
__attribute__((noinline)) static size_t stack_used_by(step_fn step, int* fits)
{
    volatile uintptr_t frame = 0;
    uintptr_t top;
    uintptr_t floor;
    uintptr_t p;
    callee_frame(&frame);
    top = frame & ~(uintptr_t)(WORD_BYTES - 1);
    floor = paint_floor(top);
    for (p = floor; p < top; p += WORD_BYTES)
    {
        *(volatile uint32_t*)p = PAINT_WORD;
    }
    step();
    for (p = floor; p < top && *(volatile uint32_t*)p == PAINT_WORD; p += WORD_BYTES)
    {
    }
    *fits = guard_intact(floor, p);
    return (size_t)(top - p);
}

/* The stack region painted before the tests and checked after them. */
static uintptr_t g_run_floor;
static uintptr_t g_run_top;

/* Paints everything below main's callees, so that check_run_stack can tell
 * whether any test, not only a measured call, ran out of stack. */
__attribute__((noinline)) static void paint_run_stack(void)
{
    volatile uintptr_t frame = 0;
    uintptr_t p;
    callee_frame(&frame);
    g_run_top = frame & ~(uintptr_t)(WORD_BYTES - 1);
    g_run_floor = paint_floor(g_run_top);
    for (p = g_run_floor; p < g_run_top; p += WORD_BYTES)
    {
        *(volatile uint32_t*)p = PAINT_WORD;
    }
}

/* Called from main, as paint_run_stack was: its own frame is above the
 * painted region. */
__attribute__((noinline)) static void check_run_stack(void)
{
    uintptr_t p;
    for (p = g_run_floor; p < g_run_top && *(volatile uint32_t*)p == PAINT_WORD; p += WORD_BYTES)
    {
    }
    check(guard_intact(g_run_floor, p),
          "stack: the tests reached the bottom of the stack region (give the board more stack)");
}

/* The size probe (examples/leaf/size_probe.c): one span, one int64 attribute;
 * with metrics, one series of each kind with that attribute; with logs, one
 * record with it. */
static microtel_leaf_kv_t g_probe_attribute;

static void step_probe_init(void)
{
    g_step_status =
        microtel_leaf_init(&g_leaf, sizeof(g_leaf), &g_config, records_at(0u), SMALL_RECORD_BYTES);
}

static void step_nothing(void)
{
    g_step_status = MICROTEL_LEAF_OK;
}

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

#if MICROTEL_LEAF_TRACES && (LEAF_TARGET_TEST_TRACES || LEAF_TARGET_TEST_LOGS)
static void step_probe_start(void)
{
    g_step_status = microtel_leaf_span_start(
        &g_leaf, &g_step_span, "sample", 6u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
}
#endif

#if LEAF_TARGET_TEST_TRACES

static void step_probe_attribute(void)
{
    g_step_status = microtel_leaf_span_set_attribute(&g_leaf, g_step_span, &g_probe_attribute);
}

static void step_probe_end(void)
{
    g_step_status = microtel_leaf_span_end(&g_leaf, g_step_span);
}

static void step_encode_to(void)
{
    g_step_status = microtel_leaf_encode_to(&g_leaf, probe_write, NULL, &g_step_written);
}

static void step_encode(void)
{
    g_step_status = microtel_leaf_encode(&g_leaf, g_out, HALF_OUT_BYTES, &g_step_written);
}

#endif /* LEAF_TARGET_TEST_TRACES */

#if LEAF_TARGET_TEST_METRICS
static void step_metrics_attach(void)
{
    g_step_status = microtel_leaf_metrics_attach(&g_leaf, &g_metrics, series_at(0u), SERIES_BYTES);
}

static void step_counter_add(void)
{
    g_step_status = microtel_leaf_counter_add(&g_leaf, INST_COUNTER, 1, &g_probe_attribute, 1u);
}

static void step_updown_counter_add(void)
{
    g_step_status =
        microtel_leaf_updown_counter_add(&g_leaf, INST_UPDOWN, -1, &g_probe_attribute, 1u);
}

static void step_gauge_set_f64(void)
{
    g_step_status = microtel_leaf_gauge_set_f64(
        &g_leaf, INST_GAUGE_DOUBLE, GAUGE_FIRST, &g_probe_attribute, 1u);
}

static void step_gauge_set_i64(void)
{
    g_step_status = microtel_leaf_gauge_set_i64(&g_leaf, INST_GAUGE_INT, 1, &g_probe_attribute, 1u);
}

#if LEAF_TARGET_TEST_HISTOGRAM
static void step_histogram_record(void)
{
    g_step_status =
        microtel_leaf_histogram_record(&g_leaf, INST_HISTOGRAM, 7, &g_probe_attribute, 1u);
}
#endif

static void step_metrics_encode_to(void)
{
    g_step_status = microtel_leaf_metrics_encode_to(&g_leaf, probe_write, NULL, &g_step_written);
}

static void step_metrics_encode(void)
{
    g_step_status = microtel_leaf_metrics_encode(&g_leaf, g_out, HALF_OUT_BYTES, &g_step_written);
}
#endif /* LEAF_TARGET_TEST_METRICS */

#if LEAF_TARGET_TEST_LOGS
static void step_logs_attach(void)
{
    g_step_status = microtel_leaf_logs_attach(&g_leaf, &g_logs_config, logs_at(0u), LOG_BYTES);
}

static void step_log_emit(void)
{
    g_step_status = microtel_leaf_log_emit(
        &g_leaf, MICROTEL_LEAF_SEVERITY_INFO, "sample taken", 12u, &g_probe_attribute, 1u);
}

#if MICROTEL_LEAF_TRACES
static void step_log_emit_in_span(void)
{
    g_step_status = microtel_leaf_log_emit_in_span(&g_leaf,
                                                   g_step_span,
                                                   MICROTEL_LEAF_SEVERITY_INFO,
                                                   "sample taken",
                                                   12u,
                                                   &g_probe_attribute,
                                                   1u);
}
#endif

static void step_logs_encode_to(void)
{
    g_step_status = microtel_leaf_logs_encode_to(&g_leaf, probe_write, NULL, &g_step_written);
}

static void step_logs_encode(void)
{
    g_step_status = microtel_leaf_logs_encode(&g_leaf, g_out, HALF_OUT_BYTES, &g_step_written);
}
#endif /* LEAF_TARGET_TEST_LOGS */

static size_t measure(const char* entry, step_fn step)
{
    int fits = 0;
    const size_t used = stack_used_by(step, &fits);
    check(g_step_status == MICROTEL_LEAF_OK, entry);
    check(fits,
          "stack: the next figure reached the bottom of the painted region, so it is a cap, "
          "not a measurement (give the board more stack)");
    leaf_target_puts("stack ");
    leaf_target_puts(entry);
    leaf_target_puts(" ");
    put_unsigned(used);
    leaf_target_puts("\n");
    return used;
}

#if LEAF_TARGET_TEST_TRACES
static void rebuild_probe_span(void)
{
    step_probe_start();
    step_probe_attribute();
    step_probe_end();
}

static void measure_trace_stack(void)
{
    (void)measure("span_start", step_probe_start);
    (void)measure("span_set_attribute", step_probe_attribute);
    (void)measure("span_end", step_probe_end);
    (void)measure("encode_to", step_encode_to);
    rebuild_probe_span();
    (void)measure("encode", step_encode);
    microtel_leaf_free(&g_leaf);
    /* The deepest nesting: an event with attributes. */
    g_step_status = fixture_init(0u, RECORD_BYTES);
    if (g_step_status == MICROTEL_LEAF_OK)
    {
        g_step_status = build_rich();
    }
    check(g_step_status == MICROTEL_LEAF_OK, "stack: rich batch builds");
    (void)measure("encode_to_nested", step_encode_to);
    microtel_leaf_free(&g_leaf);
}
#endif /* LEAF_TARGET_TEST_TRACES */

#if LEAF_TARGET_TEST_METRICS
/* The record calls each create their series here, the deeper path. */
static void measure_metrics_stack(void)
{
    microtel_leaf_free(&g_leaf);
    fixture_config();
    metrics_config();
    step_probe_init();
    (void)measure("metrics_attach", step_metrics_attach);
    (void)measure("counter_add", step_counter_add);
    (void)measure("updown_counter_add", step_updown_counter_add);
    (void)measure("gauge_set_f64", step_gauge_set_f64);
    (void)measure("gauge_set_i64", step_gauge_set_i64);
#if LEAF_TARGET_TEST_HISTOGRAM
    (void)measure("histogram_record", step_histogram_record);
#endif
    (void)measure("metrics_encode_to", step_metrics_encode_to);
    (void)measure("metrics_encode", step_metrics_encode);
    microtel_leaf_free(&g_leaf);
    /* Every kind, with attributes: the deepest metrics payload. */
    g_step_status = metrics_init(0u, 0u, SERIES_BYTES);
    if (g_step_status == MICROTEL_LEAF_OK)
    {
        g_step_status = record_rich_metrics(1);
    }
    check(g_step_status == MICROTEL_LEAF_OK, "stack: rich metrics record");
    (void)measure("metrics_encode_to_rich", step_metrics_encode_to);
    microtel_leaf_free(&g_leaf);
}
#endif /* LEAF_TARGET_TEST_METRICS */

#if LEAF_TARGET_TEST_LOGS
static void measure_logs_stack(void)
{
    microtel_leaf_free(&g_leaf);
    fixture_config();
    logs_config();
    step_probe_init();
    (void)measure("logs_attach", step_logs_attach);
    (void)measure("log_emit", step_log_emit);
#if MICROTEL_LEAF_TRACES
    step_probe_start();
    (void)measure("log_emit_in_span", step_log_emit_in_span);
#endif
    (void)measure("logs_encode_to", step_logs_encode_to);
    step_log_emit();
    (void)measure("logs_encode", step_logs_encode);
    microtel_leaf_free(&g_leaf);
    g_step_status = logs_init(0u, LOG_BYTES);
    if (g_step_status == MICROTEL_LEAF_OK)
    {
        g_step_status = emit_rich_logs();
    }
    check(g_step_status == MICROTEL_LEAF_OK, "stack: rich logs emit");
    (void)measure("logs_encode_to_rich", step_logs_encode_to);
    microtel_leaf_free(&g_leaf);
}
#endif /* LEAF_TARGET_TEST_LOGS */

static void measure_stack(void)
{
    fixture_config();
    g_probe_attribute = make_kv("sensor.value", 12u, MICROTEL_LEAF_VALUE_INT64);
    g_probe_attribute.value.i = 42;
    (void)measure("baseline", step_nothing);
    (void)measure("init", step_probe_init);
#if LEAF_TARGET_TEST_TRACES
    measure_trace_stack();
#endif
#if LEAF_TARGET_TEST_METRICS
    measure_metrics_stack();
#endif
#if LEAF_TARGET_TEST_LOGS
    measure_logs_stack();
#endif
}

#endif /* LEAF_TARGET_MEASURE_STACK */

#ifdef LEAF_TARGET_EXPECT_ALIGNMENT_FAULT
/* The control for the offset tests: an unaligned word load, which must fault
 * on the core under test, or passing them would prove nothing. */
static void provoke_alignment_fault(void)
{
    /* Through a volatile pointer, or the compiler, seeing the misalignment,
     * would load byte by byte. */
    uint8_t* volatile address = records_at(1u);
    const volatile uint32_t* word = (const volatile uint32_t*)(void*)address;
    leaf_target_puts("# unaligned load, expecting a fault\n");
    (void)*word;
    leaf_target_puts("no alignment fault: this core allows unaligned access\n");
}
#endif

int main(void)
{
    leaf_target_puts("# microtel leaf target tests, " LEAF_TARGET_BACKEND_NAME " backend\n");
#ifdef LEAF_TARGET_EXPECT_ALIGNMENT_FAULT
    provoke_alignment_fault();
    return 1;
#endif
#ifdef LEAF_TARGET_MEASURE_STACK
    paint_run_stack();
#endif
    test_init_guards();
    test_golden_vectors();
#if LEAF_TARGET_TEST_TRACES
    test_unaligned_buffers();
    test_buffer_too_small();
    test_encode_to();
    test_exhaustion_recovers();
    test_handles();
#endif
#if LEAF_TARGET_TEST_METRICS
    test_metrics_unaligned_and_duplicates();
    test_metrics_buffer_too_small();
    test_metrics_encode_to();
    test_metrics_table_full();
    test_metrics_guards();
#endif
#if LEAF_TARGET_TEST_HISTOGRAM
    test_histogram_buckets();
    test_histogram_attach_guards();
#endif
#if LEAF_TARGET_TEST_LOGS
    test_logs_unaligned();
    test_logs_failed_encodes();
    test_logs_full_then_empty();
    test_logs_truncation();
    test_logs_guards();
#endif
#ifdef LEAF_TARGET_MEASURE_STACK
    check_run_stack();
    measure_stack();
#endif
    put_unsigned(g_checks);
    leaf_target_puts(" checks, ");
    put_unsigned(g_failures);
    leaf_target_puts(g_failures == 0u ? " failed\nPASS\n" : " failed\nFAIL\n");
    return g_failures == 0u ? 0 : 1;
}
