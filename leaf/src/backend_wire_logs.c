/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The wire encoder backend's logs request (docs/leaf-metrics-logs-design.md
 * §1.4, §2.3, §3.1; ICP 0051): ExportLogsServiceRequest, ResourceLogs,
 * ScopeLogs and LogRecord, written with the shared writers of backend_wire.c.
 * Compiled when logs are on.
 *
 * As the trace request (backend_wire_trace.c): one function per message, the
 * request's own lengths sized once before the first byte is written, each
 * record sized again when it is emitted, nothing recursive.
 *
 * Byte identity with the upb backend: fields in ascending field-number order;
 * Resource and InstrumentationScope always present; the time and the severity
 * number omitted when 0; the body always written, as an AnyValue whose string
 * member is written even when empty; the ids only on a record with a span.
 *
 * Buffer mode sizes the whole request first. When it does not fit, nothing
 * is written to the buffer and MICROTEL_LEAF_ERR_BUFFER_SMALL reports the
 * size (ICP 0051 Decision 4).
 */

#include "backend_wire.h"

#if MICROTEL_LEAF_LOGS

#include <stddef.h>
#include <stdint.h>

/* ScopeLogs (the rest of the request is backend_wire.h's) */
#define TAG_SL_LOG_RECORDS TAG(2u, WT_LEN)
/* LogRecord (its attributes, field 6, are written by backend_wire.c) */
#define TAG_LOG_TIME TAG(1u, WT_I64)
#define TAG_LOG_SEVERITY TAG(2u, WT_VARINT)
#define TAG_LOG_BODY TAG(5u, WT_LEN)
#define TAG_LOG_TRACE_ID TAG(9u, WT_LEN)
#define TAG_LOG_SPAN_ID TAG(10u, WT_LEN)
/* AnyValue */
#define TAG_BODY_STRING TAG(1u, WT_LEN)

typedef microtel_leaf_internal_logs_batch batch_t;
typedef microtel_leaf_internal_log log_t;
typedef microtel_leaf_internal_cursor cursor_t;

/* ------------------------------------------------------------------------ */
/* Sizing                                                                   */
/* ------------------------------------------------------------------------ */

static size_t log_size(const log_t* log)
{
    size_t n = opt_fixed64_field(log->time_unix_nano) + opt_varint_field(log->severity_number) +
               microtel_leaf_internal_wire_len_field(
                   microtel_leaf_internal_wire_len_field(log->body_len)) +
               microtel_leaf_internal_wire_attrs_size(ATTRS_LOG, NULL, log);
    if (log->span_ids != NULL)
    {
        n += microtel_leaf_internal_wire_len_field(MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES) +
             microtel_leaf_internal_wire_len_field(MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES);
    }
    return n;
}

/* Every record as repeated LogRecord fields. */
static size_t logs_size(const void* batch)
{
    const batch_t* b = (const batch_t*)batch;
    cursor_t c = {0u, 0u};
    log_t log;
    size_t n = 0u;
    while (microtel_leaf_internal_next_log(b, &c, &log))
    {
        n += microtel_leaf_internal_wire_len_field(log_size(&log));
    }
    return n;
}

/* ------------------------------------------------------------------------ */
/* Emitting                                                                 */
/* ------------------------------------------------------------------------ */

static void emit_log(wire_out* out, const log_t* log)
{
    microtel_leaf_internal_wire_put_varint_field(out, TAG_SL_LOG_RECORDS, log_size(log));
    put_opt_fixed64_field(out, TAG_LOG_TIME, log->time_unix_nano);
    put_opt_varint_field(out, TAG_LOG_SEVERITY, log->severity_number);
    microtel_leaf_internal_wire_put_varint_field(
        out, TAG_LOG_BODY, microtel_leaf_internal_wire_len_field(log->body_len));
    microtel_leaf_internal_wire_put_len_field(out, TAG_BODY_STRING, log->body, log->body_len);
    microtel_leaf_internal_wire_emit_attrs(out, ATTRS_LOG, NULL, log);
    if (log->span_ids != NULL)
    {
        microtel_leaf_internal_wire_put_len_field(
            out, TAG_LOG_TRACE_ID, log->span_ids, MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES);
        microtel_leaf_internal_wire_put_len_field(out,
                                                  TAG_LOG_SPAN_ID,
                                                  log->span_ids +
                                                      MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES,
                                                  MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES);
    }
}

static void emit_logs(wire_out* out, const void* batch)
{
    const batch_t* b = (const batch_t*)batch;
    cursor_t c = {0u, 0u};
    log_t log;
    while (!out->failed && microtel_leaf_internal_next_log(b, &c, &log))
    {
        emit_log(out, &log);
    }
}

/* ------------------------------------------------------------------------ */
/* Entry point                                                              */
/* ------------------------------------------------------------------------ */

microtel_leaf_status_t microtel_leaf_internal_encode_wire_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    (void)scratch;
    (void)scratch_size;
    WIRE_REQUEST(ATTRS_LOGS_RESOURCE, NULL, batch, logs_size, emit_logs, batch, sink, written);
}

#endif /* MICROTEL_LEAF_LOGS */
