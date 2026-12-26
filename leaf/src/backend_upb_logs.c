/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The upb encoder backend's logs request (docs/leaf-metrics-logs-design.md
 * §1.4, §3.1): builds the ExportLogsServiceRequest with the generated
 * accessors under gen/ and the shared builders of backend_upb.c, and
 * serialises it. Compiled when logs are on, so a build without logs includes
 * no logs accessor and references no logs mini-table.
 */

#include "leaf_internal.h"

#if MICROTEL_LEAF_LOGS

#include "backend_upb.h"
#include "opentelemetry/proto/collector/logs/v1/logs_service.upb.h"
#include "opentelemetry/proto/logs/v1/logs.upb.h"

#include <stddef.h>
#include <stdint.h>

typedef opentelemetry_proto_logs_v1_LogRecord log_msg;
typedef microtel_leaf_internal_logs_batch batch_t;

/* The body: always present, its string member set even when empty. */
static int set_body(const microtel_leaf_internal_log* log, log_msg* msg, upb_Arena* arena)
{
    opentelemetry_proto_common_v1_AnyValue* body =
        opentelemetry_proto_logs_v1_LogRecord_mutable_body(msg, arena);
    if (body == NULL)
    {
        return 0;
    }
    opentelemetry_proto_common_v1_AnyValue_set_string_value(body, view(log->body, log->body_len));
    return 1;
}

static int build_log(const microtel_leaf_internal_log* log, log_msg* msg, upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    int ok = msg != NULL;
    if (!ok)
    {
        return 0;
    }
    opentelemetry_proto_logs_v1_LogRecord_set_time_unix_nano(msg, log->time_unix_nano);
    opentelemetry_proto_logs_v1_LogRecord_set_severity_number(msg, (int32_t)log->severity_number);
    if (log->span_ids != NULL)
    {
        opentelemetry_proto_logs_v1_LogRecord_set_trace_id(
            msg, view((const char*)log->span_ids, MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES));
        opentelemetry_proto_logs_v1_LogRecord_set_span_id(
            msg,
            view((const char*)log->span_ids + MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES,
                 MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES));
    }
    ok = set_body(log, msg, arena);
    while (ok && microtel_leaf_internal_next_log_attr(log, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_logs_v1_LogRecord_add_attributes(msg, arena), &kv, arena);
    }
    return ok;
}

static int build_resource(const batch_t* b,
                          opentelemetry_proto_resource_v1_Resource* res,
                          upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    int ok = res != NULL;
    while (ok && microtel_leaf_internal_next_logs_resource_attr(b, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_resource_v1_Resource_add_attributes(res, arena), &kv, arena);
    }
    return ok;
}

static int build_scope_logs(const batch_t* b,
                            opentelemetry_proto_logs_v1_ResourceLogs* rl,
                            upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_log log;
    opentelemetry_proto_common_v1_InstrumentationScope* scope = NULL;
    opentelemetry_proto_logs_v1_ScopeLogs* sl =
        opentelemetry_proto_logs_v1_ResourceLogs_add_scope_logs(rl, arena);
    int ok;
    if (sl != NULL)
    {
        scope = opentelemetry_proto_logs_v1_ScopeLogs_mutable_scope(sl, arena);
    }
    ok = scope != NULL;
    if (ok)
    {
        opentelemetry_proto_common_v1_InstrumentationScope_set_name(
            scope, view(b->scope.name, b->scope.name_len));
        opentelemetry_proto_common_v1_InstrumentationScope_set_version(
            scope, view(b->scope.version, b->scope.version_len));
    }
    while (ok && microtel_leaf_internal_next_log(b, &c, &log))
    {
        ok = build_log(
            &log, opentelemetry_proto_logs_v1_ScopeLogs_add_log_records(sl, arena), arena);
    }
    return ok;
}

/* Builds the request and encodes it into the arena. */
static microtel_leaf_status_t encode_request(const batch_t* b,
                                             upb_Arena* arena,
                                             char** bytes,
                                             size_t* size)
{
    opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest* req =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_new(arena);
    opentelemetry_proto_logs_v1_ResourceLogs* rl = NULL;
    if (req != NULL)
    {
        rl = opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_add_resource_logs(
            req, arena);
    }
    if (rl == NULL ||
        !build_resource(
            b, opentelemetry_proto_logs_v1_ResourceLogs_mutable_resource(rl, arena), arena) ||
        !build_scope_logs(b, rl, arena))
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    *bytes =
        opentelemetry_proto_collector_logs_v1_ExportLogsServiceRequest_serialize(req, arena, size);
    return *bytes != NULL ? MICROTEL_LEAF_OK : MICROTEL_LEAF_ERR_ENCODE;
}

microtel_leaf_status_t microtel_leaf_internal_encode_upb_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    char* bytes = NULL;
    size_t size = 0;
    microtel_leaf_status_t status;
    upb_Arena* arena = microtel_leaf_internal_upb_arena(scratch, scratch_size);
    *written = 0;
    if (arena == NULL)
    {
        return MICROTEL_LEAF_ERR_ENCODE;
    }
    status = encode_request(batch, arena, &bytes, &size);
    if (status == MICROTEL_LEAF_OK)
    {
        status = microtel_leaf_internal_upb_deliver(sink, bytes, size);
    }
    if (status == MICROTEL_LEAF_OK || status == MICROTEL_LEAF_ERR_BUFFER_SMALL)
    {
        *written = size;
    }
    upb_Arena_Free(arena);
    return status;
}

#endif /* MICROTEL_LEAF_LOGS */
