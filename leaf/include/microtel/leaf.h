/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf.h
 * @brief microtel-leaf: build spans, metrics and log records in caller-owned
 *        memory and encode them as OTLP ExportTraceServiceRequest,
 *        ExportMetricsServiceRequest and ExportLogsServiceRequest payloads.
 *
 * **Experimental in v1.2.** This C API may change in any 1.x minor release; it
 * becomes stable in v2.0. The design is `docs/leaf-concentrator-design.md` §1.
 *
 * The leaf never allocates. The caller provides the leaf state
 * (`microtel_leaf_t`), a record buffer that holds every started span until it
 * is encoded, and an output buffer (or a write callback) per encode. It starts
 * no thread, does no I/O and does not frame its payloads: the application owns
 * the transport and sends the bytes to a concentrator (`LeafReceiver`).
 *
 * A `microtel_leaf_t` is not thread-safe. Serialise access to one leaf, or use
 * one leaf per execution context.
 *
 * Every string parameter is UTF-8 with an explicit length and is copied into
 * the record buffer (for metrics the series buffer, for logs the log buffer),
 * so the caller's pointer need only be valid for the call. The one exception is the metrics
 * instrument table, which is borrowed (microtel_leaf_instrument_desc_t).
 * The leaf does not validate UTF-8; the concentrator rejects a payload that is
 * not valid UTF-8.
 *
 * **Ids on weak entropy (§1.6.1).** Ids are never taken from `random_bytes`
 * directly: each 64-bit id word is `splitmix64(device_key + counter) XOR
 * random`, where `device_key` hashes the configured Resource and `boot_id`. A
 * fleet whose `random_bytes` is the same PRNG sequence on every device still
 * gets distinct ids, as long as the Resource names the device (`device.id`,
 * `service.instance.id`, a serial number) and `boot_id` changes per boot. What
 * this cannot fix: a fleet whose PRNG, Resource and `boot_id` are all identical
 * on every device produces the same ids everywhere.
 *
 * **Signals are chosen at compile time** (`microtel/leaf_config.h`, included
 * first): traces are on by default, metrics and logs are off. With
 * `MICROTEL_LEAF_TRACES=0` the span and encode functions below are not
 * declared, and a call to one fails to compile with an error naming the switch;
 * the same holds for `MICROTEL_LEAF_METRICS`, each metric kind and
 * `MICROTEL_LEAF_LOGS`. Every type is declared, with the same layout, in every
 * build.
 *
 * Valid C11 (`-std=c11 -pedantic-errors`) and valid C++.
 */

#ifndef MICROTEL_LEAF_H
#define MICROTEL_LEAF_H

#include "microtel/leaf_config.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** @name Library version
 *  Equal to the microtel release. `microtel_leaf_version()` returns the same
 *  numbers from the compiled library, so a firmware can detect a header /
 *  archive mismatch.
 *  @{ */
#define MICROTEL_LEAF_VERSION_MAJOR 1u
#define MICROTEL_LEAF_VERSION_MINOR 4u
#define MICROTEL_LEAF_VERSION_PATCH 0u
/** @} */

/** Packs a version as `(major << 16) | (minor << 8) | patch`. */
#define MICROTEL_LEAF_VERSION_PACK(major, minor, patch)                                            \
    ((((uint32_t)(major)) << 16u) | (((uint32_t)(minor)) << 8u) | ((uint32_t)(patch)))

/** The version this header describes, packed as by MICROTEL_LEAF_VERSION_PACK. */
#define MICROTEL_LEAF_VERSION                                                                      \
    MICROTEL_LEAF_VERSION_PACK(                                                                    \
        MICROTEL_LEAF_VERSION_MAJOR, MICROTEL_LEAF_VERSION_MINOR, MICROTEL_LEAF_VERSION_PATCH)

/** Size of the opaque leaf state, in 64-bit words. */
#define MICROTEL_LEAF_STATE_WORDS 32u

/**
 * @brief Opaque leaf state, allocated by the caller (static, stack or heap).
 *
 * Pass `sizeof(microtel_leaf_t)` to `microtel_leaf_init`, which refuses a size
 * smaller than the library was built with, so a header older than the archive
 * cannot make the library write past the caller's object.
 */
typedef struct microtel_leaf
{
    uint64_t microtel_private[MICROTEL_LEAF_STATE_WORDS];
} microtel_leaf_t;

/**
 * @brief A span handle: slot index in the low 16 bits, generation count in the
 *        high 16 bits. A handle whose span has since been encoded is rejected
 *        with `MICROTEL_LEAF_ERR_STATE`. 0 is never a valid handle.
 */
typedef uint32_t microtel_leaf_span_t;

/** @brief Result of every leaf call. Negative values are errors. */
typedef enum microtel_leaf_status
{
    MICROTEL_LEAF_OK = 0,
    MICROTEL_LEAF_ERR_ARG = -1,          /**< NULL or out-of-range argument */
    MICROTEL_LEAF_ERR_STATE = -2,        /**< not initialised, freed, stale or ended handle */
    MICROTEL_LEAF_ERR_NO_SPACE = -3,     /**< the signal's buffer is full; the item was dropped */
    MICROTEL_LEAF_ERR_LIMIT = -4,        /**< a per-item cap was reached; the item was dropped */
    MICROTEL_LEAF_ERR_BUFFER_SMALL = -5, /**< output buffer too small; nothing consumed */
    MICROTEL_LEAF_ERR_ENCODE = -6,       /**< backend failure, or the write callback failed */
    MICROTEL_LEAF_ERR_CLOCK = -7         /**< clock_sync given an invalid time */
} microtel_leaf_status_t;

/** @brief How the leaf's timestamps relate to wall time (design §5). */
typedef enum microtel_leaf_time_mode
{
    MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED = 0,
    MICROTEL_LEAF_TIME_SYNC_RELATIVE = 1,
    MICROTEL_LEAF_TIME_BOOT_RELATIVE = 2
} microtel_leaf_time_mode_t;

/** @brief Attribute value types the leaf can emit. */
typedef enum microtel_leaf_value_type
{
    MICROTEL_LEAF_VALUE_BOOL = 0,
    MICROTEL_LEAF_VALUE_INT64 = 1,
    MICROTEL_LEAF_VALUE_DOUBLE = 2,
    MICROTEL_LEAF_VALUE_STRING = 3
} microtel_leaf_value_type_t;

/** @brief One attribute. Keys must be non-empty. The layout is frozen for 1.x. */
typedef struct microtel_leaf_kv
{
    const char* key;
    size_t key_len;
    microtel_leaf_value_type_t type;
    union
    {
        int b; /**< MICROTEL_LEAF_VALUE_BOOL: 0 is false, anything else true */
        int64_t i;
        double d;
        struct
        {
            const char* ptr;
            size_t len;
        } s;
    } value;
} microtel_leaf_kv_t;

/**
 * @brief Leaf configuration. Zero-initialise it, then set `struct_size` to
 *        `sizeof(microtel_leaf_config_t)`.
 */
typedef struct microtel_leaf_config
{
    /** `sizeof(microtel_leaf_config_t)`. A later minor may append fields. */
    uint32_t struct_size;
    microtel_leaf_time_mode_t time_mode;

    /** Monotonic clock in nanoseconds. NULL means the leaf has no clock, which
     *  is allowed only in MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED. */
    uint64_t (*now_ns)(void* ctx);
    void* clock_ctx;

    /** Required with traces on: fills `out` with `len` random bytes, for
     *  trace and span ids. The byte stream must differ between devices and
     *  between boots of one device: seed it from a hardware RNG, or at least
     *  from a per-chip unique id plus boot_id. It need not be cryptographically
     *  secure. May be NULL when traces are compiled out. */
    void (*random_bytes)(void* ctx, uint8_t* out, size_t len);
    void* random_ctx;

    /** The leaf's own Resource. Copied at init. Keys starting with
     *  `microtel.leaf.` are reserved and rejected. */
    const microtel_leaf_kv_t* resource;
    size_t resource_count;

    /** Instrumentation scope for every span. Copied at init. */
    const char* scope_name;
    size_t scope_name_len;
    const char* scope_version;
    size_t scope_version_len;

    /** Per-span caps; 0 selects the default in brackets. */
    uint16_t max_attributes_per_span;  /**< [16] */
    uint16_t max_events_per_span;      /**< [4] */
    uint16_t max_attributes_per_event; /**< [4] */

    /** A value that differs on every boot: mixed into ids, and sent as the
     *  boot identity: on trace payloads in boot-relative mode, on metrics and
     *  logs payloads whenever it is non-zero, in every time mode (ICP 0050
     *  Decision 4). 0 if unavailable. */
    uint32_t boot_id;

    /** upb backend only: memory for the encode arena. NULL means the heap.
     *  With a buffer, an encode that needs more fails with
     *  MICROTEL_LEAF_ERR_ENCODE instead of touching the heap. */
    void* scratch;
    size_t scratch_size;
} microtel_leaf_config_t;

/** @brief Span kinds; the values match OTLP's. */
typedef enum microtel_leaf_span_kind
{
    MICROTEL_LEAF_SPAN_KIND_INTERNAL = 1,
    MICROTEL_LEAF_SPAN_KIND_SERVER = 2,
    MICROTEL_LEAF_SPAN_KIND_CLIENT = 3,
    MICROTEL_LEAF_SPAN_KIND_PRODUCER = 4,
    MICROTEL_LEAF_SPAN_KIND_CONSUMER = 5
} microtel_leaf_span_kind_t;

/** @brief Span status codes; the values match OTLP's. */
typedef enum microtel_leaf_status_code
{
    MICROTEL_LEAF_STATUS_UNSET = 0,
    MICROTEL_LEAF_STATUS_OK = 1,
    MICROTEL_LEAF_STATUS_ERROR = 2
} microtel_leaf_status_code_t;

/**
 * @brief Leaf-side drop counters. Each signal's successful encode resets that
 *        signal's counters only, and a failed encode resets none: the trace
 *        encode the first three, the metrics encode `dropped_measurements`,
 *        the logs encode `dropped_logs` and `truncated_bodies`.
 *
 * Fields are only ever appended, so a caller built against an older header
 * still gets the fields it knows (microtel_leaf_get_counters copies at most
 * the size it is given).
 */
typedef struct microtel_leaf_counters
{
    uint32_t dropped_spans;        /**< spans refused at start for lack of space */
    uint32_t dropped_attributes;   /**< attributes refused for space or limits */
    uint32_t dropped_events;       /**< events refused for space or limits */
    uint32_t dropped_measurements; /**< metrics: new series refused, or a bad value */
    uint32_t dropped_logs;         /**< logs: records refused for space or limits */
    uint32_t truncated_bodies;     /**< logs: bodies cut to max_body_bytes */
} microtel_leaf_counters_t;

/** @brief Metric instrument kinds (docs/leaf-metrics-logs-design.md §2.1). */
typedef enum microtel_leaf_metric_kind
{
    MICROTEL_LEAF_METRIC_KIND_COUNTER = 0,
    MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER = 1,
    MICROTEL_LEAF_METRIC_KIND_GAUGE = 2,
    MICROTEL_LEAF_METRIC_KIND_HISTOGRAM = 3
} microtel_leaf_metric_kind_t;

/**
 * @brief One metric instrument.
 *
 * **Borrowed, not copied:** the instrument table and everything it points to
 * (name, unit, bounds) are read for the leaf's lifetime. Declare them
 * `static const`, in flash.
 */
typedef struct microtel_leaf_instrument_desc
{
    const char* name; /**< non-empty */
    size_t name_len;
    const char* unit; /**< may be NULL, with unit_len 0; sent only when set */
    size_t unit_len;
    microtel_leaf_metric_kind_t kind;
    /** MICROTEL_LEAF_VALUE_INT64, or MICROTEL_LEAF_VALUE_DOUBLE for a gauge. */
    microtel_leaf_value_type_t value_type;
    /** histogram: the explicit bucket bounds, strictly ascending and none
     *  negative (0 is a bound; a negative value is never recorded), and
     *  strictly ascending as doubles too: above 2^53 distinct int64s can be
     *  one double (2^53 and 2^53 + 1), which the attach refuses. A value v
     *  falls in the first bucket i with v <= bounds[i], else in the last.
     *  Ignored for the other kinds. */
    const int64_t* bounds;
    size_t bound_count; /**< histogram: 1 to 15, so 2 to 16 buckets */
} microtel_leaf_instrument_desc_t;

/** @brief An instrument: its index in the instrument table. */
typedef uint16_t microtel_leaf_instrument_t;

/**
 * @brief Metrics configuration. Zero-initialise it, then set `struct_size` to
 *        `sizeof(microtel_leaf_metrics_config_t)`.
 */
typedef struct microtel_leaf_metrics_config
{
    /** `sizeof(microtel_leaf_metrics_config_t)`. A later minor may append fields. */
    uint32_t struct_size;
    const microtel_leaf_instrument_desc_t* instruments; /**< borrowed, 1 to 65535 */
    size_t instrument_count;
    uint16_t max_attributes_per_point; /**< 0 selects [4] */
} microtel_leaf_metrics_config_t;

/** @brief Log severities, the OTel SeverityNumber values. 0 is UNSPECIFIED and
 *         is allowed; a value above 24 is MICROTEL_LEAF_ERR_ARG. */
typedef enum microtel_leaf_severity
{
    MICROTEL_LEAF_SEVERITY_UNSPECIFIED = 0,
    MICROTEL_LEAF_SEVERITY_TRACE = 1,  /**< TRACE2..4 = 2..4 */
    MICROTEL_LEAF_SEVERITY_DEBUG = 5,  /**< DEBUG2..4 = 6..8 */
    MICROTEL_LEAF_SEVERITY_INFO = 9,   /**< INFO2..4  = 10..12 */
    MICROTEL_LEAF_SEVERITY_WARN = 13,  /**< WARN2..4  = 14..16 */
    MICROTEL_LEAF_SEVERITY_ERROR = 17, /**< ERROR2..4 = 18..20 */
    MICROTEL_LEAF_SEVERITY_FATAL = 21  /**< FATAL2..4 = 22..24 */
} microtel_leaf_severity_t;

/**
 * @brief Logs configuration. Zero-initialise it, then set `struct_size` to
 *        `sizeof(microtel_leaf_logs_config_t)`.
 */
typedef struct microtel_leaf_logs_config
{
    /** `sizeof(microtel_leaf_logs_config_t)`. A later minor may append fields. */
    uint32_t struct_size;
    uint16_t max_body_bytes;         /**< 0 selects [128] */
    uint16_t max_attributes_per_log; /**< 0 selects [4] */
    uint8_t min_severity; /**< records below are discarded uncounted; 0 keeps all; at most 24 */
} microtel_leaf_logs_config_t;

/** @brief The compiled library's version, packed as MICROTEL_LEAF_VERSION. */
uint32_t microtel_leaf_version(void);

/**
 * @brief The signals and metric kinds the library was built with, as the
 *        MICROTEL_LEAF_FEATURE_* bits of `microtel/leaf_config.h`. Compare it
 *        with MICROTEL_LEAF_FEATURES at boot to catch a header built with
 *        other switches than the archive.
 */
uint32_t microtel_leaf_features(void);

/**
 * @brief Initialises a leaf.
 *
 * Checks `leaf_size` first and returns MICROTEL_LEAF_ERR_ARG without writing
 * anything if it is smaller than `sizeof(microtel_leaf_t)` as the library was
 * built. Then validates the config and copies the Resource and scope into the
 * record buffer. On any error neither `leaf` nor the record buffer is touched.
 * With traces compiled out the record buffer holds only the Resource and scope.
 *
 * @param leaf               caller-allocated state
 * @param leaf_size          `sizeof(microtel_leaf_t)`
 * @param config             copied; need not outlive the call
 * @param record_buffer      holds spans until they are encoded; owned by the
 *                           caller and borrowed until microtel_leaf_free
 * @param record_buffer_size its size in bytes
 * @return MICROTEL_LEAF_OK, MICROTEL_LEAF_ERR_ARG, or MICROTEL_LEAF_ERR_NO_SPACE
 *         when the buffer cannot hold the Resource and scope
 */
microtel_leaf_status_t microtel_leaf_init(microtel_leaf_t* leaf,
                                          size_t leaf_size,
                                          const microtel_leaf_config_t* config,
                                          void* record_buffer,
                                          size_t record_buffer_size);

/**
 * @brief Ends the leaf's use of its memory. Releases nothing (there is nothing
 *        to release) but clears the state, so later calls return
 *        MICROTEL_LEAF_ERR_STATE. The record buffer may then be reused.
 */
void microtel_leaf_free(microtel_leaf_t* leaf);

#if MICROTEL_LEAF_TRACES

/**
 * @brief Starts a span.
 * @param parent NULL for a root span, or a handle to an open or ended (not yet
 *               encoded) span of the same leaf
 */
microtel_leaf_status_t microtel_leaf_span_start(microtel_leaf_t* leaf,
                                                microtel_leaf_span_t* out_span,
                                                const char* name,
                                                size_t name_len,
                                                microtel_leaf_span_kind_t kind,
                                                const microtel_leaf_span_t* parent);

/** @brief Starts a span whose parent came from upstream. Both ids must be non-zero. */
microtel_leaf_status_t microtel_leaf_span_start_remote(microtel_leaf_t* leaf,
                                                       microtel_leaf_span_t* out_span,
                                                       const char* name,
                                                       size_t name_len,
                                                       microtel_leaf_span_kind_t kind,
                                                       const uint8_t trace_id[16],
                                                       const uint8_t parent_span_id[8]);

/** @brief Sets an attribute on an open span. Setting a key twice overwrites
 *         the value and keeps the attribute's position. */
microtel_leaf_status_t microtel_leaf_span_set_attribute(microtel_leaf_t* leaf,
                                                        microtel_leaf_span_t span,
                                                        const microtel_leaf_kv_t* attr);

/** @brief Adds an event to an open span. Attributes past
 *         max_attributes_per_event are dropped and counted. */
microtel_leaf_status_t microtel_leaf_span_add_event(microtel_leaf_t* leaf,
                                                    microtel_leaf_span_t span,
                                                    const char* name,
                                                    size_t name_len,
                                                    const microtel_leaf_kv_t* attrs,
                                                    size_t attr_count);

/** @brief Sets an open span's status. A second call overwrites the first. */
microtel_leaf_status_t microtel_leaf_span_set_status(microtel_leaf_t* leaf,
                                                     microtel_leaf_span_t span,
                                                     microtel_leaf_status_code_t code,
                                                     const char* message,
                                                     size_t message_len);

/** @brief Ends an open span; it is encoded by the next microtel_leaf_encode. */
microtel_leaf_status_t microtel_leaf_span_end(microtel_leaf_t* leaf, microtel_leaf_span_t span);

#endif /* MICROTEL_LEAF_TRACES */

/**
 * @brief Records a wall-clock sync for MICROTEL_LEAF_TIME_SYNC_RELATIVE: the leaf
 *        clock read `leaf_now_ns` when Unix time was `unix_ns`.
 * @return MICROTEL_LEAF_ERR_CLOCK when `unix_ns` is 0, the leaf has no clock, or
 *         `leaf_now_ns` is ahead of the leaf's own clock
 */
microtel_leaf_status_t microtel_leaf_clock_sync(microtel_leaf_t* leaf,
                                                uint64_t unix_ns,
                                                uint64_t leaf_now_ns);

/** @brief Writes min(out_size, sizeof(microtel_leaf_counters_t)) bytes. */
void microtel_leaf_get_counters(const microtel_leaf_t* leaf,
                                microtel_leaf_counters_t* out,
                                size_t out_size);

#if MICROTEL_LEAF_TRACES

/**
 * @brief Encodes every ended span into one ExportTraceServiceRequest in `out`.
 *
 * The payload is the protobuf body only: no gRPC prefix, no compression, one
 * ResourceSpans holding one ScopeSpans. On MICROTEL_LEAF_OK the encoded spans
 * are released from the record buffer and the drop counters reset. On
 * MICROTEL_LEAF_ERR_BUFFER_SMALL nothing is consumed and `*written` is the size
 * needed.
 *
 * With no span ended and every drop counter zero, the encode is a header only,
 * which a concentrator rejects as malformed: do not send it.
 */
microtel_leaf_status_t microtel_leaf_encode(microtel_leaf_t* leaf,
                                            uint8_t* out,
                                            size_t out_size,
                                            size_t* written);

/**
 * @brief Streaming form: bytes are handed to `write` in order. `write` returns 0
 *        on success; any other value aborts the encode with
 *        MICROTEL_LEAF_ERR_ENCODE and leaves the spans in the buffer. The upb
 *        backend calls `write` once with the whole payload; the wire backend
 *        calls it for each piece as it is encoded (every tag with its length
 *        or value, and every string), so the payload is never held whole.
 *        `write` must not call the leaf it is given bytes from: a span, a
 *        measurement or a log record made during the encode may be lost.
 */
microtel_leaf_status_t microtel_leaf_encode_to(microtel_leaf_t* leaf,
                                               int (*write)(void* ctx,
                                                            const uint8_t* bytes,
                                                            size_t len),
                                               void* write_ctx,
                                               size_t* written);

/** @brief Upper bound on the next encode's size, for sizing `out`. 0 on error. */
size_t microtel_leaf_encoded_size(const microtel_leaf_t* leaf);

#else /* !MICROTEL_LEAF_TRACES */

/** @name Trace functions with traces compiled out
 *  Each expands to an undeclared identifier, so a call is a compile error in
 *  every C and C++ compiler, and the error names the switch to set.
 *  @{ */
#define microtel_leaf_span_start(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_span_start_remote(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_span_set_attribute(...)                                                      \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_span_add_event(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_span_set_status(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_span_end(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_encode(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_encode_to(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#define microtel_leaf_encoded_size(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
/** @} */

#endif /* MICROTEL_LEAF_TRACES */

/*
 * Metrics (docs/leaf-metrics-logs-design.md §2). Measurements are aggregated
 * on the leaf, one series per (instrument, attribute set), in a series table
 * in a caller-owned buffer that needs no alignment. Every value is cumulative
 * since the attach: series are never released during a boot, and each payload
 * carries every series. A record call that fails drops the measurement; the
 * failures counted in `dropped_measurements` are a new series that does not
 * fit (MICROTEL_LEAF_ERR_NO_SPACE), too many attributes
 * (MICROTEL_LEAF_ERR_LIMIT) and a negative counter increment or histogram
 * value (MICROTEL_LEAF_ERR_ARG). Other argument errors are not counted.
 *
 * **Attributes.** A record call's attributes are an unordered set: `{a=1,
 * b=2}` and `{b=2, a=1}` are one series. A key given twice keeps its last
 * value. Keys and string values are copied into the series buffer when they
 * create a series, so they may be on the caller's stack; a call that updates
 * an existing series only reads them. Values compare by type and bits, so
 * 0.0 and -0.0 are two series.
 */
#if MICROTEL_LEAF_METRICS

/**
 * @brief Attaches the metrics signal to an initialised leaf, once.
 *
 * Reads the clock once: every point's start time is the attach time. On any
 * error neither the leaf nor `series_buffer` is touched.
 *
 * @param config        copied, except the instrument table, which is borrowed
 * @param series_buffer the series table, owned by the caller and borrowed
 *                      until microtel_leaf_free; no alignment needed
 * @return MICROTEL_LEAF_OK; MICROTEL_LEAF_ERR_ARG for a NULL argument, an
 *         empty or oversized table, or a descriptor that is invalid or whose
 *         kind is compiled out (a histogram's bounds must be 1 to 15,
 *         strictly ascending as int64s and as doubles, none negative);
 *         MICROTEL_LEAF_ERR_STATE when the leaf is not
 *         initialised or metrics are already attached;
 *         MICROTEL_LEAF_ERR_NO_SPACE when the buffer cannot hold the table's
 *         header
 */
microtel_leaf_status_t microtel_leaf_metrics_attach(microtel_leaf_t* leaf,
                                                    const microtel_leaf_metrics_config_t* config,
                                                    void* series_buffer,
                                                    size_t series_buffer_size);

#if MICROTEL_LEAF_METRIC_COUNTER
/** @brief Adds `increment` (>= 0) to a counter's series for `attrs`. */
microtel_leaf_status_t microtel_leaf_counter_add(microtel_leaf_t* leaf,
                                                 microtel_leaf_instrument_t inst,
                                                 int64_t increment,
                                                 const microtel_leaf_kv_t* attrs,
                                                 size_t attr_count);
#else
#define microtel_leaf_counter_add(...)                                                             \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_COUNTER_to_1)
#endif

#if MICROTEL_LEAF_METRIC_UPDOWN_COUNTER
/** @brief Adds `delta`, of either sign, to an up-down counter's series. */
microtel_leaf_status_t microtel_leaf_updown_counter_add(microtel_leaf_t* leaf,
                                                        microtel_leaf_instrument_t inst,
                                                        int64_t delta,
                                                        const microtel_leaf_kv_t* attrs,
                                                        size_t attr_count);
#else
#define microtel_leaf_updown_counter_add(...)                                                      \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_UPDOWN_COUNTER_to_1)
#endif

#if MICROTEL_LEAF_METRIC_GAUGE
/** @brief Sets an INT64 gauge's series to `value`; the last value set is sent. */
microtel_leaf_status_t microtel_leaf_gauge_set_i64(microtel_leaf_t* leaf,
                                                   microtel_leaf_instrument_t inst,
                                                   int64_t value,
                                                   const microtel_leaf_kv_t* attrs,
                                                   size_t attr_count);

/** @brief Sets a DOUBLE gauge's series to `value`; the last value set is sent. */
microtel_leaf_status_t microtel_leaf_gauge_set_f64(microtel_leaf_t* leaf,
                                                   microtel_leaf_instrument_t inst,
                                                   double value,
                                                   const microtel_leaf_kv_t* attrs,
                                                   size_t attr_count);
#else
#define microtel_leaf_gauge_set_i64(...)                                                           \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1)
#define microtel_leaf_gauge_set_f64(...)                                                           \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1)
#endif

#if MICROTEL_LEAF_METRIC_HISTOGRAM
/**
 * @brief Records `value` (>= 0) in a histogram's series: its count, its sum,
 *        its min and max, and one bucket of the instrument's bounds.
 *
 * Integers only: the leaf does no floating point, so a core with no FPU
 * links no soft-float routine. The sum (a uint64, wrapping at 2^64), min,
 * max and bounds become doubles only when a payload is encoded, rounded to
 * nearest, their bit patterns built in integer arithmetic.
 */
microtel_leaf_status_t microtel_leaf_histogram_record(microtel_leaf_t* leaf,
                                                      microtel_leaf_instrument_t inst,
                                                      int64_t value,
                                                      const microtel_leaf_kv_t* attrs,
                                                      size_t attr_count);
#else
#define microtel_leaf_histogram_record(...)                                                        \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_HISTOGRAM_to_1)
#endif

/**
 * @brief Encodes every series into one ExportMetricsServiceRequest in `out`.
 *
 * One Metric per instrument with at least one series, in table order, its
 * points in series-creation order; counters and up-down counters as
 * cumulative Sums, gauges as Gauges, histograms as cumulative Histograms
 * with explicit bounds. Series are not released. On
 * MICROTEL_LEAF_OK the sequence number advances and `dropped_measurements`
 * resets; on MICROTEL_LEAF_ERR_BUFFER_SMALL nothing changes and `*written` is
 * the size needed.
 *
 * @return as microtel_leaf_encode, and MICROTEL_LEAF_ERR_STATE when metrics
 *         are not attached
 */
microtel_leaf_status_t microtel_leaf_metrics_encode(microtel_leaf_t* leaf,
                                                    uint8_t* out,
                                                    size_t out_size,
                                                    size_t* written);

/** @brief Streaming form of microtel_leaf_metrics_encode, as microtel_leaf_encode_to. */
microtel_leaf_status_t microtel_leaf_metrics_encode_to(microtel_leaf_t* leaf,
                                                       int (*write)(void* ctx,
                                                                    const uint8_t* bytes,
                                                                    size_t len),
                                                       void* write_ctx,
                                                       size_t* written);

/** @brief Upper bound on the next metrics encode's size. 0 on error or when
 *         metrics are not attached. */
size_t microtel_leaf_metrics_encoded_size(const microtel_leaf_t* leaf);

#else /* !MICROTEL_LEAF_METRICS */

/** @name Metrics functions with metrics compiled out
 *  As for traces: each call is an undeclared identifier naming the switch.
 *  @{ */
#define microtel_leaf_metrics_attach(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_METRICS_to_1)
#define microtel_leaf_counter_add(...)                                                             \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_COUNTER_to_1)
#define microtel_leaf_updown_counter_add(...)                                                      \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_UPDOWN_COUNTER_to_1)
#define microtel_leaf_gauge_set_i64(...)                                                           \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1)
#define microtel_leaf_gauge_set_f64(...)                                                           \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_GAUGE_to_1)
#define microtel_leaf_histogram_record(...)                                                        \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRIC_HISTOGRAM_to_1)
#define microtel_leaf_metrics_encode(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_METRICS_to_1)
#define microtel_leaf_metrics_encode_to(...)                                                       \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRICS_to_1)
#define microtel_leaf_metrics_encoded_size(...)                                                    \
    (microtel_leaf_disabled__set_MICROTEL_LEAF_METRICS_to_1)
/** @} */

#endif /* MICROTEL_LEAF_METRICS */

/*
 * Logs (docs/leaf-metrics-logs-design.md §3). Records are appended to a
 * caller-owned log buffer, which needs no alignment, and a successful encode
 * empties it. A record is immutable once emitted; when one does not fit, the
 * new record is dropped, not an older one.
 *
 * **What an emit does.** The body (after truncation) and the attributes' keys
 * and string values are copied, so they may be on the caller's stack. The
 * timestamp is the leaf clock at the call. A failed call drops the record;
 * counted in `dropped_logs` are a record that does not fit
 * (MICROTEL_LEAF_ERR_NO_SPACE) and one with too many attributes
 * (MICROTEL_LEAF_ERR_LIMIT). Argument and state errors are not counted.
 *
 * **Severity filter.** A record whose severity is numerically below
 * `min_severity`, MICROTEL_LEAF_SEVERITY_UNSPECIFIED included, is discarded:
 * the call returns MICROTEL_LEAF_OK, counts nothing, and does not look at the
 * body, the attributes or the span.
 *
 * **Body.** At most `max_body_bytes` bytes are kept. A longer body is cut on a
 * UTF-8 character boundary, so valid UTF-8 stays valid, and counted in
 * `truncated_bodies` when its record is stored. A body that is not valid UTF-8
 * is not repaired. An empty body (NULL with length 0 included) is sent as an
 * empty string.
 *
 * **Attributes.** A key given twice keeps its last value; the
 * `max_attributes_per_log` cap applies to the distinct keys.
 */
#if MICROTEL_LEAF_LOGS

/**
 * @brief Attaches the logs signal to an initialised leaf, once.
 *
 * The buffer must hold a record with a body of `max_body_bytes`, so that a
 * configuration that can never log fails here: a header of 20 bytes, 24 bytes
 * for the record, 24 for its trace and span ids when traces are compiled in,
 * and `max_body_bytes`. Attributes are not part of that minimum: each takes 24
 * bytes, its key and its string value, and a record they make too large is
 * dropped when it is emitted. On any error neither the leaf nor `log_buffer`
 * is touched.
 *
 * @param config     copied
 * @param log_buffer holds records until they are encoded; owned by the caller
 *                   and borrowed until microtel_leaf_free; no alignment needed
 * @return MICROTEL_LEAF_OK; MICROTEL_LEAF_ERR_ARG for a NULL argument, a small
 *         `struct_size` or a `min_severity` above 24; MICROTEL_LEAF_ERR_STATE
 *         when the leaf is not initialised or logs are already attached;
 *         MICROTEL_LEAF_ERR_NO_SPACE when the buffer is smaller than that
 *         minimum
 */
microtel_leaf_status_t microtel_leaf_logs_attach(microtel_leaf_t* leaf,
                                                 const microtel_leaf_logs_config_t* config,
                                                 void* log_buffer,
                                                 size_t log_buffer_size);

/** @brief Appends a log record with no trace correlation. */
microtel_leaf_status_t microtel_leaf_log_emit(microtel_leaf_t* leaf,
                                              microtel_leaf_severity_t severity,
                                              const char* body,
                                              size_t body_len,
                                              const microtel_leaf_kv_t* attrs,
                                              size_t attr_count);

#if MICROTEL_LEAF_TRACES
/**
 * @brief Appends a log record with `span`'s trace and span ids, copied, so the
 *        span may be encoded before the record is.
 *
 * `span` is open, or ended and not yet encoded. Any other handle returns
 * MICROTEL_LEAF_ERR_STATE and stores nothing, uncounted: emit before the
 * trace encode that releases the span, or use microtel_leaf_log_emit.
 */
microtel_leaf_status_t microtel_leaf_log_emit_in_span(microtel_leaf_t* leaf,
                                                      microtel_leaf_span_t span,
                                                      microtel_leaf_severity_t severity,
                                                      const char* body,
                                                      size_t body_len,
                                                      const microtel_leaf_kv_t* attrs,
                                                      size_t attr_count);
#else
#define microtel_leaf_log_emit_in_span(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_TRACES_to_1)
#endif

/**
 * @brief Encodes every buffered record into one ExportLogsServiceRequest in
 *        `out`, in emit order.
 *
 * **Nothing to report:** with no record, and none dropped since the last
 * payload, it returns MICROTEL_LEAF_OK with `*written` 0, whatever `out_size`,
 * and changes nothing. There is no payload then: do not send one. Drops alone
 * are reported, in a payload with no record.
 *
 * Otherwise, on MICROTEL_LEAF_OK the log buffer is emptied, the sequence
 * number advances, and `dropped_logs` and `truncated_bodies` reset. On any
 * error nothing changes, and the next encode carries the same records and
 * sequence number; on MICROTEL_LEAF_ERR_BUFFER_SMALL `*written` is the size
 * needed.
 *
 * @return as microtel_leaf_metrics_encode, and MICROTEL_LEAF_ERR_STATE when
 *         logs are not attached
 */
microtel_leaf_status_t microtel_leaf_logs_encode(microtel_leaf_t* leaf,
                                                 uint8_t* out,
                                                 size_t out_size,
                                                 size_t* written);

/** @brief Streaming form of microtel_leaf_logs_encode; with nothing to report
 *         `write` is never called and `*written` is 0. `write` returns 0 on
 *         success; any other value aborts the encode with
 *         MICROTEL_LEAF_ERR_ENCODE. It must not call this leaf: a record
 *         emitted from it, to report a link error for instance, would be
 *         erased with the buffer when the encode succeeds. */
microtel_leaf_status_t microtel_leaf_logs_encode_to(microtel_leaf_t* leaf,
                                                    int (*write)(void* ctx,
                                                                 const uint8_t* bytes,
                                                                 size_t len),
                                                    void* write_ctx,
                                                    size_t* written);

/** @brief Upper bound on the next logs encode's size. 0 when there is nothing
 *         to report, so that a caller can check before it opens a transport
 *         frame; and, as for the other signals, on error or when logs are not
 *         attached. */
size_t microtel_leaf_logs_encoded_size(const microtel_leaf_t* leaf);

#else /* !MICROTEL_LEAF_LOGS */

/** @name Logs functions with logs compiled out
 *  As for traces: each call is an undeclared identifier naming the switch.
 *  @{ */
#define microtel_leaf_logs_attach(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
#define microtel_leaf_log_emit(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
#define microtel_leaf_log_emit_in_span(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
#define microtel_leaf_logs_encode(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
#define microtel_leaf_logs_encode_to(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
#define microtel_leaf_logs_encoded_size(...) (microtel_leaf_disabled__set_MICROTEL_LEAF_LOGS_to_1)
/** @} */

#endif /* MICROTEL_LEAF_LOGS */

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_H */
