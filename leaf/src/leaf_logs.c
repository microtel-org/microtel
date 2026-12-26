/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Logs (docs/leaf-metrics-logs-design.md §3): the log buffer, the emit calls,
 * the log cursors the encoder backends read (§1.4) and the logs encode.
 * Compiled when MICROTEL_LEAF_LOGS is 1.
 *
 * The log buffer
 * --------------
 *
 * The caller's log buffer is an append-only region (leaf_region.c, §1.2):
 *
 *   [logs_hdr][record][record]...
 *
 * The header is the signal's own state, kept here so the 256-byte leaf state
 * does not grow; the leaf state holds only a pointer to the buffer. Each
 * record is a log_hdr, then its trace and span ids when it has a span, its
 * body, and its attributes packed as leaf_core.c packs every attribute. A
 * record never changes once emitted, and a successful encode frees them all
 * at once, so nothing is ever compacted.
 *
 * Every multi-byte field in the buffer is read and written through memcpy, so
 * the buffer needs no alignment (§1.2).
 */

#include "leaf_core.h"

#if MICROTEL_LEAF_LOGS

#include "leaf_attr_set.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MICROTEL_LEAF_BACKEND_ENCODE
#error "MICROTEL_LEAF_BACKEND_ENCODE must name the backend entry point (leaf/CMakeLists.txt)"
#endif

/* The backend's logs entry point: its trace entry point's name with `_logs`
 * appended. */
#define LOGS_ENTRY_(base) base##_logs
#define LOGS_ENTRY(base) LOGS_ENTRY_(base)
#define BACKEND_ENCODE_LOGS LOGS_ENTRY(MICROTEL_LEAF_BACKEND_ENCODE)

#define DEFAULT_MAX_BODY 128u
#define DEFAULT_MAX_ATTRS 4u
#define MAX_SEVERITY 24u
#define MAX_BUFFER 0xfffffff0u

/* UTF-8 (§3.2): 10xxxxxx continues a character, 11xxxxxx starts a longer one,
 * and a character has at most three continuation bytes. */
#define UTF8_CONTINUATION_MASK 0xc0u
#define UTF8_CONTINUATION 0x80u
#define UTF8_LEAD_MIN 0xc0u
#define UTF8_MAX_CONTINUATION 3u

static const char k_key_dropped_logs[] = "microtel.leaf.dropped_logs";
static const char k_key_truncated_bodies[] = "microtel.leaf.truncated_bodies";

/* The signal's state, at the start of the log buffer. */
typedef struct logs_hdr
{
    microtel_leaf_internal_region region; /* the records, from sizeof(logs_hdr) */
    uint32_t seq;                         /* successful encodes so far */
    uint16_t max_body;
    uint16_t max_attrs;
    uint8_t min_severity;
    uint8_t pad[3];
} logs_hdr;

/* One record, followed by its ids when has_span is set, its body and
 * `attr_count` packed attributes. Padded by hand, so its size does not depend
 * on a target's alignment of a uint64_t. */
typedef struct log_hdr
{
    uint64_t time; /* the leaf clock at the emit */
    uint32_t size; /* the whole record, this header included */
    uint16_t body_len;
    uint16_t attr_count;
    uint8_t severity;
    uint8_t has_span;
    uint8_t pad[6];
} log_hdr;

/* The sizes leaf.h and leaf/README.md give for sizing a log buffer. */
_Static_assert(sizeof(logs_hdr) == 20u, "logs_hdr is not the documented 20 bytes");
_Static_assert(sizeof(log_hdr) == 24u, "log_hdr is not the documented 24 bytes");

/* What an emit call is given. */
typedef struct log_call
{
    uint32_t severity;
    const char* body;
    size_t body_len;
    const microtel_leaf_kv_t* attrs;
    size_t attr_count;
    const microtel_leaf_span_t* span; /* NULL: no trace correlation */
} log_call;

static logs_hdr get_hdr(const leaf_state* st)
{
    logs_hdr h;
    memcpy(&h, st->logs, sizeof(h));
    return h;
}

static void put_hdr(leaf_state* st, const logs_hdr* h)
{
    memcpy(st->logs, h, sizeof(*h));
}

/* ------------------------------------------------------------------------ */
/* Attach                                                                   */
/* ------------------------------------------------------------------------ */

static uint16_t value_or(uint16_t value, uint16_t fallback)
{
    return value != 0u ? value : fallback;
}

/* The smallest buffer that holds a record with a full body, so that one that
 * can never log is refused at the attach (§3.2). Attributes are not counted:
 * a record need have none, so a high cap must not refuse a usable buffer. */
static uint64_t minimum_size(uint16_t max_body)
{
    const uint64_t ids = MICROTEL_LEAF_TRACES ? MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES : 0u;
    return (uint64_t)sizeof(logs_hdr) + sizeof(log_hdr) + ids + max_body;
}

microtel_leaf_status_t microtel_leaf_logs_attach(microtel_leaf_t* leaf,
                                                 const microtel_leaf_logs_config_t* config,
                                                 void* log_buffer,
                                                 size_t log_buffer_size)
{
    logs_hdr h;
    leaf_state* st;
    const microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    if (config == NULL || log_buffer == NULL || config->struct_size < sizeof(*config) ||
        config->min_severity > MAX_SEVERITY)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    st = state_of(leaf);
    if (st->logs != NULL)
    {
        return MICROTEL_LEAF_ERR_STATE;
    }
    memset(&h, 0, sizeof(h));
    h.region.size = log_buffer_size > MAX_BUFFER ? MAX_BUFFER : (uint32_t)log_buffer_size;
    h.region.used = (uint32_t)sizeof(logs_hdr);
    h.max_body = value_or(config->max_body_bytes, DEFAULT_MAX_BODY);
    h.max_attrs = value_or(config->max_attributes_per_log, DEFAULT_MAX_ATTRS);
    h.min_severity = config->min_severity;
    if (h.region.size < minimum_size(h.max_body))
    {
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    st->logs = (uint8_t*)log_buffer;
    put_hdr(st, &h);
    return MICROTEL_LEAF_OK;
}

/* ------------------------------------------------------------------------ */
/* Emit                                                                     */
/* ------------------------------------------------------------------------ */

/* How much of a body longer than `max` to keep (§3.2). Steps back from `max`
 * over the continuation bytes of a character that does not fit, to its lead
 * byte, where the body is cut. When no lead byte is found the body is not
 * valid UTF-8 there, and all `max` bytes are kept: a complete character that
 * ends at `max` may be followed by a stray continuation byte, and stepping
 * back would split it. */
static size_t cut_length(const char* body, size_t max)
{
    size_t cut = max;
    while (cut > 0u && max - cut < UTF8_MAX_CONTINUATION &&
           ((uint8_t)body[cut] & UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION)
    {
        --cut;
    }
    return (uint8_t)body[cut] >= UTF8_LEAD_MIN ? cut : max;
}

/* The arguments' own validity: not counted when it fails. */
static int call_valid(const log_call* c, size_t* distinct)
{
    int valid = 1;
    if ((c->body == NULL && c->body_len > 0u) || (c->attrs == NULL && c->attr_count > 0u))
    {
        return 0;
    }
    *distinct = microtel_leaf_internal_distinct_count(c->attrs, c->attr_count, &valid);
    return valid;
}

/* Appends the record; `r` has its body length, attribute count and severity,
 * and `ids` is NULL when it has no span. */
static microtel_leaf_status_t append(
    leaf_state* st, logs_hdr* h, const log_call* c, log_hdr* r, const uint8_t* ids)
{
    const uint32_t fixed =
        (uint32_t)sizeof(*r) + (ids != NULL ? MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES : 0u);
    const uint64_t size =
        microtel_leaf_internal_attrs_size(fixed + r->body_len, c->attrs, c->attr_count);
    const uint32_t off = microtel_leaf_internal_region_alloc(&h->region, size);
    uint8_t* p;
    if (off == NONE32)
    {
        ++st->counters.dropped_logs;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    r->time = microtel_leaf_internal_read_clock(st);
    r->size = (uint32_t)size;
    r->has_span = ids != NULL ? 1u : 0u;
    p = st->logs + off;
    memcpy(p, r, sizeof(*r));
    p += sizeof(*r);
    if (ids != NULL)
    {
        memcpy(p, ids, MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES);
        p += MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES;
    }
    if (r->body_len > 0u)
    {
        memcpy(p, c->body, r->body_len);
        p += r->body_len;
    }
    microtel_leaf_internal_pack_attrs(p, c->attrs, c->attr_count);
    st->counters.truncated_bodies += r->body_len < c->body_len ? 1u : 0u;
    put_hdr(st, h);
    return MICROTEL_LEAF_OK;
}

/* The severity filter comes before every look at the body, the attributes and
 * the span, so a discarded call costs little (§3.1). */
static microtel_leaf_status_t emit(microtel_leaf_t* leaf, const log_call* c)
{
    logs_hdr h;
    log_hdr r;
    leaf_state* st;
    const uint8_t* ids = NULL;
    size_t distinct = 0;
    const microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    if (st->logs == NULL)
    {
        return MICROTEL_LEAF_ERR_STATE;
    }
    h = get_hdr(st);
    if (c->severity > MAX_SEVERITY)
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    if (c->severity < h.min_severity)
    {
        return MICROTEL_LEAF_OK;
    }
    if (!call_valid(c, &distinct))
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
#if MICROTEL_LEAF_TRACES
    if (c->span != NULL)
    {
        ids = microtel_leaf_internal_span_ids(st, *c->span);
        if (ids == NULL)
        {
            return MICROTEL_LEAF_ERR_STATE;
        }
    }
#endif
    if (distinct > h.max_attrs)
    {
        ++st->counters.dropped_logs;
        return MICROTEL_LEAF_ERR_LIMIT;
    }
    memset(&r, 0, sizeof(r));
    r.body_len =
        (uint16_t)(c->body_len > h.max_body ? cut_length(c->body, h.max_body) : c->body_len);
    r.attr_count = (uint16_t)distinct;
    r.severity = (uint8_t)c->severity;
    return append(st, &h, c, &r, ids);
}

microtel_leaf_status_t microtel_leaf_log_emit(microtel_leaf_t* leaf,
                                              microtel_leaf_severity_t severity,
                                              const char* body,
                                              size_t body_len,
                                              const microtel_leaf_kv_t* attrs,
                                              size_t attr_count)
{
    const log_call c = {(uint32_t)severity, body, body_len, attrs, attr_count, NULL};
    return emit(leaf, &c);
}

#if MICROTEL_LEAF_TRACES
microtel_leaf_status_t microtel_leaf_log_emit_in_span(microtel_leaf_t* leaf,
                                                      microtel_leaf_span_t span,
                                                      microtel_leaf_severity_t severity,
                                                      const char* body,
                                                      size_t body_len,
                                                      const microtel_leaf_kv_t* attrs,
                                                      size_t attr_count)
{
    const log_call c = {(uint32_t)severity, body, body_len, attrs, attr_count, &span};
    return emit(leaf, &c);
}
#endif

/* ------------------------------------------------------------------------ */
/* The batch view (§1.4)                                                    */
/* ------------------------------------------------------------------------ */

int microtel_leaf_internal_next_log(const microtel_leaf_internal_logs_batch* batch,
                                    microtel_leaf_internal_cursor* cursor,
                                    microtel_leaf_internal_log* out)
{
    const uint32_t off = cursor->index == 0u ? (uint32_t)sizeof(logs_hdr) : cursor->pos;
    const uint8_t* p;
    log_hdr r;
    if (off >= batch->logs_end)
    {
        return 0;
    }
    p = batch->logs + off;
    memcpy(&r, p, sizeof(r));
    p += sizeof(r);
    memset(out, 0, sizeof(*out));
    out->time_unix_nano = r.time + batch->time_offset;
    out->severity_number = r.severity;
    if (r.has_span != 0u)
    {
        out->span_ids = p;
        p += MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES;
    }
    out->body = (const char*)p;
    out->body_len = r.body_len;
    out->attr_count = r.attr_count;
    out->attrs = p + r.body_len;
    cursor->pos = off + r.size;
    ++cursor->index;
    return 1;
}

int microtel_leaf_internal_next_log_attr(const microtel_leaf_internal_log* log,
                                         microtel_leaf_internal_cursor* cursor,
                                         microtel_leaf_kv_t* out)
{
    if (cursor->index >= log->attr_count)
    {
        return 0;
    }
    cursor->pos += microtel_leaf_internal_unpack_kv(log->attrs + cursor->pos, out);
    ++cursor->index;
    return 1;
}

/* Appends a drop counter's reserved key when it is non-zero (§2.3). */
static void put_counter(microtel_leaf_internal_logs_batch* b,
                        const char* key,
                        size_t key_len,
                        uint32_t count)
{
    if (count > 0u)
    {
        microtel_leaf_internal_put_reserved(b->reserved,
                                            &b->reserved_count,
                                            MICROTEL_LEAF_INTERNAL_MAX_LOGS_RESERVED,
                                            key,
                                            key_len,
                                            (int64_t)count);
    }
}

/* The payload header (leaf_payload.c), the logs counters, and the records. */
static void build_logs_batch(const leaf_state* st,
                             const logs_hdr* h,
                             microtel_leaf_internal_logs_batch* b)
{
    microtel_leaf_internal_begin_logs_batch(st, b, h->seq + 1u);
    put_counter(b, k_key_dropped_logs, sizeof(k_key_dropped_logs) - 1u, st->counters.dropped_logs);
    put_counter(b,
                k_key_truncated_bodies,
                sizeof(k_key_truncated_bodies) - 1u,
                st->counters.truncated_bodies);
    b->resource_count = st->resource_count + b->reserved_count;
    b->logs = st->logs;
    b->logs_end = h->region.used;
}

/* ------------------------------------------------------------------------ */
/* Encoding                                                                 */
/* ------------------------------------------------------------------------ */

/* No record, and none dropped since the last payload. Such a payload would be
 * a header only, which the concentrator rejects, and its sequence number would
 * then read as a lost payload: so there is none, and `seq` does not advance
 * (§2.3, §3.1; ICP 0050 Decision 3). No body can have been cut without its
 * record being here. */
static int nothing_to_report(const leaf_state* st, const logs_hdr* h)
{
    return h->region.used == sizeof(logs_hdr) && st->counters.dropped_logs == 0u;
}

static microtel_leaf_status_t logs_encode_with(leaf_state* st,
                                               const microtel_leaf_internal_sink* sink,
                                               size_t* written)
{
    microtel_leaf_internal_logs_batch batch;
    logs_hdr h;
    microtel_leaf_status_t status;
    if (st->logs == NULL)
    {
        return MICROTEL_LEAF_ERR_STATE;
    }
    h = get_hdr(st);
    if (nothing_to_report(st, &h))
    {
        *written = 0u;
        return MICROTEL_LEAF_OK;
    }
    build_logs_batch(st, &h, &batch);
    status = BACKEND_ENCODE_LOGS(&batch, sink, st->scratch, st->scratch_size, written);
    if (status == MICROTEL_LEAF_OK)
    {
        /* The records are sent: empty the buffer, and reset only this
         * signal's counters (§2.1, §3.3). */
        ++h.seq;
        h.region.used = (uint32_t)sizeof(logs_hdr);
        put_hdr(st, &h);
        st->counters.dropped_logs = 0u;
        st->counters.truncated_bodies = 0u;
    }
    return status;
}

microtel_leaf_status_t microtel_leaf_logs_encode(microtel_leaf_t* leaf,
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
    return logs_encode_with(state_of(leaf), &sink, written);
}

microtel_leaf_status_t microtel_leaf_logs_encode_to(microtel_leaf_t* leaf,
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
    return logs_encode_with(state_of(leaf), &sink, written);
}

/* ------------------------------------------------------------------------ */
/* Size bound                                                               */
/* ------------------------------------------------------------------------ */

/* A LogRecord: its time, its severity, its body (an AnyValue holding a
 * string), its ids and its attributes. */
static size_t bound_log(const microtel_leaf_internal_log* log)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    size_t n =
        BOUND_TAG + BOUND_FIXED64 + BOUND_TAG + BOUND_VARINT +
        microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(log->body_len));
    if (log->span_ids != NULL)
    {
        n += microtel_leaf_internal_bound_field(MICROTEL_LEAF_INTERNAL_TRACE_ID_BYTES) +
             microtel_leaf_internal_bound_field(MICROTEL_LEAF_INTERNAL_SPAN_ID_BYTES);
    }
    while (microtel_leaf_internal_next_log_attr(log, &c, &kv))
    {
        n += microtel_leaf_internal_bound_kv(&kv);
    }
    return microtel_leaf_internal_bound_field(n);
}

size_t microtel_leaf_logs_encoded_size(const microtel_leaf_t* leaf)
{
    microtel_leaf_internal_logs_batch b;
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_cursor lc = {0u, 0u};
    microtel_leaf_internal_log log;
    microtel_leaf_kv_t kv;
    size_t resource = 0;
    size_t logs = 0;
    size_t scope;
    logs_hdr h;
    const leaf_state* st;
    if (microtel_leaf_internal_check_leaf(leaf) != MICROTEL_LEAF_OK ||
        cstate_of(leaf)->logs == NULL)
    {
        return 0u;
    }
    st = cstate_of(leaf);
    h = get_hdr(st);
    if (nothing_to_report(st, &h))
    {
        return 0u;
    }
    /* A bound, not the next payload: no clock read, every reserved attribute. */
    memset(&b, 0, sizeof(b));
    b.core = st;
    b.logs = st->logs;
    b.logs_end = h.region.used;
    while (microtel_leaf_internal_next_logs_resource_attr(&b, &c, &kv))
    {
        resource += microtel_leaf_internal_bound_kv(&kv);
    }
    memset(&kv, 0, sizeof(kv));
    kv.key_len = sizeof(k_key_truncated_bodies) - 1u; /* the longest reserved key */
    resource += MICROTEL_LEAF_INTERNAL_MAX_LOGS_RESERVED * microtel_leaf_internal_bound_kv(&kv);
    while (microtel_leaf_internal_next_log(&b, &lc, &log))
    {
        logs += bound_log(&log);
    }
    scope = microtel_leaf_internal_bound_field(
        microtel_leaf_internal_bound_field(st->scope_name_len) +
        microtel_leaf_internal_bound_field(st->scope_version_len));
    return microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(resource) +
                                              microtel_leaf_internal_bound_field(scope + logs));
}

#endif /* MICROTEL_LEAF_LOGS */
