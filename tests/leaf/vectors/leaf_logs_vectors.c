/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "leaf_logs_vectors.h"

#if MICROTEL_LEAF_LOGS

#include <string.h>

/* The record buffer holds the Resource and scope and, for the in-span vector,
 * two spans; the log buffer the largest vector's records. Both small enough
 * for the Cortex-M0 runner. */
enum
{
    RECORD_BUFFER_SIZE = 512,
    LOG_BUFFER_SIZE = 512,
    SMALL_BODY_BYTES = 8,
    TWO_ATTRIBUTES = 2
};

#define CLOCK_START 1000000000ULL
#define CLOCK_STEP 1000ULL
#define SYNC_UNIX_NS 1700000000000000000ULL
#define VECTOR_BOOT_ID 77u
#define SEVERITY_ERROR4 ((microtel_leaf_severity_t)20)

static uint64_t g_clock_now;
static uint8_t g_random_byte;

static uint64_t read_clock(void* ctx)
{
    const uint64_t t = g_clock_now;
    (void)ctx;
    g_clock_now += CLOCK_STEP;
    return t;
}

/* A fixed random source for the traces that may be compiled in. */
static void fill_counting(void* ctx, uint8_t* out, size_t len)
{
    size_t i;
    (void)ctx;
    for (i = 0; i < len; ++i)
    {
        out[i] = ++g_random_byte;
    }
}

static microtel_leaf_kv_t make_kv(const char* key, microtel_leaf_value_type_t type)
{
    microtel_leaf_kv_t kv;
    memset(&kv, 0, sizeof(kv));
    kv.key = key;
    kv.key_len = strlen(key);
    kv.type = type;
    return kv;
}

static microtel_leaf_kv_t str_kv(const char* key, const char* value)
{
    microtel_leaf_kv_t kv = make_kv(key, MICROTEL_LEAF_VALUE_STRING);
    kv.value.s.ptr = value;
    kv.value.s.len = strlen(value);
    return kv;
}

static microtel_leaf_kv_t int_kv(const char* key, int64_t value)
{
    microtel_leaf_kv_t kv = make_kv(key, MICROTEL_LEAF_VALUE_INT64);
    kv.value.i = value;
    return kv;
}

static microtel_leaf_status_t emit(microtel_leaf_t* leaf,
                                   microtel_leaf_severity_t severity,
                                   const char* body)
{
    return microtel_leaf_log_emit(leaf, severity, body, strlen(body), NULL, 0u);
}

/* Records with no attribute: a plain one, a severity between the named ones,
 * and an UNSPECIFIED one with an empty body. */
static microtel_leaf_status_t build_basic(microtel_leaf_t* leaf)
{
    microtel_leaf_status_t st = emit(leaf, MICROTEL_LEAF_SEVERITY_INFO, "sensor ready");
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit(leaf, SEVERITY_ERROR4, "i2c timeout");
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit(leaf, MICROTEL_LEAF_SEVERITY_UNSPECIFIED, NULL, 0u, NULL, 0u);
    }
    return st;
}

/* Every attribute type, then a key given twice, whose last value wins. */
static microtel_leaf_status_t build_attributes(microtel_leaf_t* leaf)
{
    microtel_leaf_kv_t kvs[4];
    microtel_leaf_status_t st;
    kvs[0] = str_kv("s", "text");
    kvs[1] = int_kv("i.neg", -1);
    kvs[2] = make_kv("d.negzero", MICROTEL_LEAF_VALUE_DOUBLE);
    kvs[2].value.d = -0.0;
    kvs[3] = make_kv("b", MICROTEL_LEAF_VALUE_BOOL);
    kvs[3].value.b = 1;
    st = microtel_leaf_log_emit(leaf, MICROTEL_LEAF_SEVERITY_WARN, "typed", 5u, kvs, 4u);
    kvs[0] = int_kv("bus", 1);
    kvs[1] = str_kv("dev", "");
    kvs[2] = int_kv("bus", 2);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit(leaf, MICROTEL_LEAF_SEVERITY_DEBUG, "twice", 5u, kvs, 3u);
    }
    return st;
}

/* Bodies cut at 8 bytes: between characters, before a 2-, a 3- and a 4-byte
 * one that does not fit, and one of exactly 8 bytes, not cut. */
static microtel_leaf_status_t build_truncated(microtel_leaf_t* leaf)
{
    static const char* const k_bodies[] = {"0123456789",
                                           "0123456\xc3\xa9",
                                           "012345\xe6\x97\xa5",
                                           "01234\xf0\x9f\x98\x80",
                                           "0123\xf0\x9f\x98\x80"};
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    size_t i;
    for (i = 0; st == MICROTEL_LEAF_OK && i < sizeof(k_bodies) / sizeof(k_bodies[0]); ++i)
    {
        st = emit(leaf, MICROTEL_LEAF_SEVERITY_INFO, k_bodies[i]);
    }
    return st;
}

/* One record refused for its three attributes, where the cap is two. */
static microtel_leaf_status_t drop_one(microtel_leaf_t* leaf)
{
    microtel_leaf_kv_t kvs[3];
    kvs[0] = int_kv("a", 1);
    kvs[1] = int_kv("b", 2);
    kvs[2] = int_kv("c", 3);
    return microtel_leaf_log_emit(leaf, MICROTEL_LEAF_SEVERITY_INFO, "x", 1u, kvs, 3u) ==
                   MICROTEL_LEAF_ERR_LIMIT
               ? MICROTEL_LEAF_OK
               : MICROTEL_LEAF_ERR_STATE;
}

/* Every reserved key a logs payload can carry, on its second payload: synced,
 * with a boot id, a record dropped and a body cut since the first. */
static microtel_leaf_status_t build_reserved(microtel_leaf_t* leaf, uint8_t* out, size_t out_size)
{
    size_t written = 0;
    microtel_leaf_status_t st = microtel_leaf_clock_sync(leaf, SYNC_UNIX_NS, CLOCK_START);
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit(leaf, MICROTEL_LEAF_SEVERITY_INFO, "first");
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_encode(leaf, out, out_size, &written);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = drop_one(leaf);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit(leaf, MICROTEL_LEAF_SEVERITY_FATAL, "the second one");
    }
    return st;
}

/* No record, only the count of the one dropped. */
static microtel_leaf_status_t build_drops_only(microtel_leaf_t* leaf)
{
    return drop_one(leaf);
}

#if MICROTEL_LEAF_TRACES
/* A record in an open span, one in the same span after it ended, and one with
 * no span. */
static microtel_leaf_status_t build_in_span(microtel_leaf_t* leaf)
{
    const microtel_leaf_kv_t kv = int_kv("attempt", 2);
    microtel_leaf_span_t span = 0;
    microtel_leaf_status_t st =
        microtel_leaf_span_start(leaf, &span, "op", 2u, MICROTEL_LEAF_SPAN_KIND_INTERNAL, NULL);
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit_in_span(
            leaf, span, MICROTEL_LEAF_SEVERITY_WARN, "retry", 5u, &kv, 1u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_span_end(leaf, span);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_log_emit_in_span(
            leaf, span, MICROTEL_LEAF_SEVERITY_INFO, "done", 4u, NULL, 0u);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = emit(leaf, MICROTEL_LEAF_SEVERITY_INFO, "idle");
    }
    return st;
}
#endif

typedef struct logs_vector
{
    const char* name;
    microtel_leaf_time_mode_t time_mode;
    int has_clock;
    uint16_t max_body; /* 0: the default */
    uint16_t max_attrs;
    microtel_leaf_status_t (*build)(microtel_leaf_t* leaf);
    /* For a scenario that encodes before its golden payload. */
    microtel_leaf_status_t (*build_with_out)(microtel_leaf_t* leaf, uint8_t* out, size_t out_size);
} logs_vector;

static const logs_vector k_vectors[] = {
    {"logs_basic", MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 1, 0u, 0u, build_basic, NULL},
    {"logs_attributes", MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 1, 0u, 0u, build_attributes, NULL},
    {"logs_truncated",
     MICROTEL_LEAF_TIME_BOOT_RELATIVE,
     1,
     SMALL_BODY_BYTES,
     0u,
     build_truncated,
     NULL},
    {"logs_reserved",
     MICROTEL_LEAF_TIME_SYNC_RELATIVE,
     1,
     SMALL_BODY_BYTES,
     TWO_ATTRIBUTES,
     NULL,
     build_reserved},
    {"logs_no_clock", MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 0, 0u, 0u, build_basic, NULL},
    {"logs_drops_only",
     MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
     1,
     0u,
     TWO_ATTRIBUTES,
     build_drops_only,
     NULL},
#if MICROTEL_LEAF_TRACES
    {"logs_in_span", MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED, 1, 0u, 0u, build_in_span, NULL},
#endif
};

enum
{
    VECTOR_COUNT = sizeof(k_vectors) / sizeof(k_vectors[0])
};

size_t microtel_leaf_test_logs_vector_count(void)
{
    return VECTOR_COUNT;
}

const char* microtel_leaf_test_logs_vector_name(size_t index)
{
    return index < VECTOR_COUNT ? k_vectors[index].name : NULL;
}

static uint64_t g_record[RECORD_BUFFER_SIZE / sizeof(uint64_t)];
static uint64_t g_logs[LOG_BUFFER_SIZE / sizeof(uint64_t)];

static void make_config(const logs_vector* v,
                        microtel_leaf_config_t* config,
                        microtel_leaf_kv_t* res)
{
    memset(config, 0, sizeof(*config));
    res[0] = str_kv("device.id", "leaf-0042");
    res[1] = str_kv("service.name", "thermostat");
    config->struct_size = (uint32_t)sizeof(*config);
    config->time_mode = v->time_mode;
    config->now_ns = v->has_clock != 0 ? read_clock : NULL;
    config->random_bytes = fill_counting;
    config->resource = res;
    config->resource_count = 2;
    config->scope_name = "firmware";
    config->scope_name_len = 8;
    config->scope_version = "2.3.1";
    config->scope_version_len = 5;
    config->boot_id = VECTOR_BOOT_ID;
}

microtel_leaf_status_t microtel_leaf_test_logs_vector_encode(size_t index,
                                                             uint8_t* out,
                                                             size_t out_size,
                                                             size_t* written)
{
    const logs_vector* v;
    microtel_leaf_config_t config;
    microtel_leaf_logs_config_t logs;
    microtel_leaf_kv_t resource[2];
    microtel_leaf_t leaf;
    microtel_leaf_status_t st;
    if (index >= VECTOR_COUNT)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    v = &k_vectors[index];
    g_clock_now = CLOCK_START;
    g_random_byte = 0u;
    make_config(v, &config, resource);
    memset(&logs, 0, sizeof(logs));
    logs.struct_size = (uint32_t)sizeof(logs);
    logs.max_body_bytes = v->max_body;
    logs.max_attributes_per_log = v->max_attrs;
    st = microtel_leaf_init(&leaf, sizeof(leaf), &config, g_record, sizeof(g_record));
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_attach(&leaf, &logs, g_logs, sizeof(g_logs));
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = v->build != NULL ? v->build(&leaf) : v->build_with_out(&leaf, out, out_size);
    }
    if (st == MICROTEL_LEAF_OK)
    {
        st = microtel_leaf_logs_encode(&leaf, out, out_size, written);
    }
    microtel_leaf_free(&leaf);
    return st;
}

#endif /* MICROTEL_LEAF_LOGS */
