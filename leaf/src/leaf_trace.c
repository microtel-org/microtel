/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Traces (docs/leaf-concentrator-design.md §1, docs/leaf-metrics-logs-
 * design.md §1.1): the span API, events and status, id derivation, the trace
 * batch cursors the encoder backends read (§2.2), and the trace encode.
 * Spans live in the chunk arena (leaf_arena.c). Compiled when
 * MICROTEL_LEAF_TRACES is 1.
 */

#include "leaf_core.h"

#if MICROTEL_LEAF_TRACES

#include "leaf_arena.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MICROTEL_LEAF_BACKEND_ENCODE
#error "MICROTEL_LEAF_BACKEND_ENCODE must name the backend entry point (leaf/CMakeLists.txt)"
#endif

#define DEFAULT_MAX_ATTRS 16u
#define DEFAULT_MAX_EVENTS 4u
#define DEFAULT_MAX_EVENT_ATTRS 4u

#define WORD_BYTES 8u
#define BITS_PER_BYTE 8u
#define BOOT_ID_BYTES 4u
#define BYTE_MASK 0xffu
#define GEN_SHIFT 16u
#define SLOT_MASK 0xffffu

#define FNV_OFFSET 0xcbf29ce484222325ULL
#define FNV_PRIME 0x100000001b3ULL
#define SPLITMIX_GAMMA 0x9e3779b97f4a7c15ULL
#define SPLITMIX_MUL1 0xbf58476d1ce4e5b9ULL
#define SPLITMIX_MUL2 0x94d049bb133111ebULL
#define SPLITMIX_SHIFT1 30u
#define SPLITMIX_SHIFT2 27u
#define SPLITMIX_SHIFT3 31u

static const char k_key_dropped_spans[] = "microtel.leaf.dropped_spans";
static const char k_key_dropped_items[] = "microtel.leaf.dropped_items";

/* An event chunk's payload: this header, the name, then packed attributes. */
typedef struct event_hdr
{
    uint64_t time;
    uint32_t name_len;
    uint32_t attr_count;
} event_hdr;

static int kvs_valid(const microtel_leaf_kv_t* kvs, size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i)
    {
        if (!microtel_leaf_internal_kv_valid(&kvs[i]))
        {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Ids (§1.6.1)                                                             */
/* ------------------------------------------------------------------------ */

static uint64_t fnv1a(uint64_t h, const void* data, size_t len)
{
    const uint8_t* p = (const uint8_t*)data;
    size_t i;
    for (i = 0; i < len; ++i)
    {
        h ^= p[i];
        h *= FNV_PRIME;
    }
    return h;
}

static uint64_t splitmix64(uint64_t x)
{
    uint64_t z = x + SPLITMIX_GAMMA;
    z = (z ^ (z >> SPLITMIX_SHIFT1)) * SPLITMIX_MUL1;
    z = (z ^ (z >> SPLITMIX_SHIFT2)) * SPLITMIX_MUL2;
    return z ^ (z >> SPLITMIX_SHIFT3);
}

static void store_le(uint8_t* out, uint64_t v, size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i)
    {
        out[i] = (uint8_t)((v >> (BITS_PER_BYTE * i)) & BYTE_MASK);
    }
}

static uint64_t load_le64(const uint8_t* in)
{
    uint64_t v = 0;
    size_t i;
    for (i = 0; i < WORD_BYTES; ++i)
    {
        v |= (uint64_t)in[i] << (BITS_PER_BYTE * i);
    }
    return v;
}

static void store_be64(uint8_t* out, uint64_t v)
{
    size_t i;
    for (i = 0; i < WORD_BYTES; ++i)
    {
        out[i] = (uint8_t)((v >> (BITS_PER_BYTE * (WORD_BYTES - 1u - i))) & BYTE_MASK);
    }
}

/* FNV-1a over each attribute's key, type and value bytes, then boot_id, finished
 * with a splitmix64 mix. Not cryptographic: it only has to separate devices. */
static uint64_t device_key(const microtel_leaf_kv_t* resource, size_t count, uint32_t boot_id)
{
    uint64_t h = FNV_OFFSET;
    uint8_t scalar[WORD_BYTES];
    uint8_t boot[BOOT_ID_BYTES];
    size_t i;
    for (i = 0; i < count; ++i)
    {
        const microtel_leaf_kv_t* kv = &resource[i];
        const uint8_t type = (uint8_t)kv->type;
        h = fnv1a(h, kv->key, kv->key_len);
        h = fnv1a(h, &type, 1u);
        if (kv->type == MICROTEL_LEAF_VALUE_STRING)
        {
            h = fnv1a(h, kv->value.s.ptr, kv->value.s.len);
            continue;
        }
        store_le(scalar, microtel_leaf_internal_kv_scalar(kv), WORD_BYTES);
        h = fnv1a(h, scalar, kv->type == MICROTEL_LEAF_VALUE_BOOL ? 1u : WORD_BYTES);
    }
    store_le(boot, boot_id, BOOT_ID_BYTES);
    h = fnv1a(h, boot, BOOT_ID_BYTES);
    return splitmix64(h);
}

/* id_word = splitmix64(device_key + counter++) XOR random_word. */
static uint64_t next_id_word(leaf_state* st)
{
    uint8_t r[WORD_BYTES];
    memset(r, 0, sizeof(r));
    st->random_bytes(st->random_ctx, r, sizeof(r));
    return splitmix64(st->device_key + st->id_counter++) ^ load_le64(r);
}

static void new_trace_id(leaf_state* st, uint8_t* out)
{
    uint64_t hi = 0;
    uint64_t lo = 0;
    while (hi == 0u && lo == 0u)
    {
        hi = next_id_word(st);
        lo = next_id_word(st);
    }
    store_be64(out, hi);
    store_be64(out + WORD_BYTES, lo);
}

static void new_span_id(leaf_state* st, uint8_t* out)
{
    uint64_t w = 0;
    while (w == 0u)
    {
        w = next_id_word(st);
    }
    store_be64(out, w);
}

static int all_zero(const uint8_t* p, size_t n)
{
    size_t i;
    for (i = 0; i < n; ++i)
    {
        if (p[i] != 0u)
        {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Init                                                                     */
/* ------------------------------------------------------------------------ */

static uint16_t cap_or(uint16_t value, uint16_t fallback)
{
    return value != 0u ? value : fallback;
}

void microtel_leaf_internal_trace_init(leaf_state* st, const microtel_leaf_config_t* c)
{
    st->next_gen = 1u;
    st->ended_head = NONE16;
    st->ended_tail = NONE16;
    st->max_attrs = cap_or(c->max_attributes_per_span, DEFAULT_MAX_ATTRS);
    st->max_events = cap_or(c->max_events_per_span, DEFAULT_MAX_EVENTS);
    st->max_event_attrs = cap_or(c->max_attributes_per_event, DEFAULT_MAX_EVENT_ATTRS);
    st->device_key = device_key(c->resource, c->resource_count, c->boot_id);
}

/* ------------------------------------------------------------------------ */
/* Chunk lists: each span's chunks, in emit order (leaf_arena.h)            */
/* ------------------------------------------------------------------------ */

/* Sets chunk `off`'s next link, and nothing else of its header. */
static void set_next(leaf_state* st, uint32_t off, uint32_t next)
{
    memcpy(st->buf + off + offsetof(chunk_hdr, next), &next, sizeof(next));
}

/* Appends chunk `off` to the end of `slot`'s list. */
static void link_chunk(leaf_state* st, uint16_t slot, uint32_t off)
{
    span_rec rec = microtel_leaf_internal_get_slot(st, slot);
    if (rec.head == NONE32)
    {
        rec.head = off;
    }
    else
    {
        set_next(st, rec.tail, off);
    }
    rec.tail = off;
    microtel_leaf_internal_put_slot(st, slot, &rec);
}

static void kill_chunk(leaf_state* st, uint32_t off)
{
    chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
    hdr.kind = CHUNK_DEAD;
    microtel_leaf_internal_put_chunk(st, off, &hdr);
}


/* Whether chunk `off` is of `kind` and, when `key` is given, an attribute
 * with that key. */
static int chunk_matches(const leaf_state* st,
                         uint32_t off,
                         uint8_t kind,
                         const microtel_leaf_kv_t* key)
{
    microtel_leaf_kv_t found;
    if (microtel_leaf_internal_get_chunk(st, off).kind != kind)
    {
        return 0;
    }
    if (key == NULL)
    {
        return 1;
    }
    (void)microtel_leaf_internal_unpack_kv(chunk_payload(st, off), &found);
    return found.key_len == key->key_len && memcmp(found.key, key->key, key->key_len) == 0;
}

/* Finds the first chunk of `kind` in `slot`'s list (and, for attributes, with
 * `key`). Returns its offset or NONE32; `*prev` is the chunk before it. */
static uint32_t find_chunk(const leaf_state* st,
                           uint16_t slot,
                           uint8_t kind,
                           const microtel_leaf_kv_t* key,
                           uint32_t* prev)
{
    uint32_t off = microtel_leaf_internal_get_slot(st, slot).head;
    *prev = NONE32;
    while (off != NONE32 && !chunk_matches(st, off, kind, key))
    {
        *prev = off;
        off = microtel_leaf_internal_get_chunk(st, off).next;
    }
    return off;
}

/* Puts chunk `repl` where `old` is in `slot`'s list, and kills `old`. */
static void splice_chunk(leaf_state* st, uint16_t slot, uint32_t prev, uint32_t old, uint32_t repl)
{
    span_rec rec = microtel_leaf_internal_get_slot(st, slot);
    set_next(st, repl, microtel_leaf_internal_get_chunk(st, old).next);
    if (prev == NONE32)
    {
        rec.head = repl;
    }
    else
    {
        set_next(st, prev, repl);
    }
    if (rec.tail == old)
    {
        rec.tail = repl;
    }
    microtel_leaf_internal_put_slot(st, slot, &rec);
    kill_chunk(st, old);
}

/* Removes chunk `off` (preceded by `prev`) from `slot`'s list, and kills it. */
static void unlink_chunk(leaf_state* st, uint16_t slot, uint32_t prev, uint32_t off)
{
    span_rec rec = microtel_leaf_internal_get_slot(st, slot);
    const uint32_t next = microtel_leaf_internal_get_chunk(st, off).next;
    if (prev == NONE32)
    {
        rec.head = next;
    }
    else
    {
        set_next(st, prev, next);
    }
    if (rec.tail == off)
    {
        rec.tail = prev;
    }
    microtel_leaf_internal_put_slot(st, slot, &rec);
    kill_chunk(st, off);
}

/* ------------------------------------------------------------------------ */
/* Handles                                                                  */
/* ------------------------------------------------------------------------ */

/* Resolves a handle to an open or ended span. Returns 0 if it is stale. */
static int resolve(const leaf_state* st, microtel_leaf_span_t handle, uint16_t* slot)
{
    const uint16_t index = (uint16_t)(handle & SLOT_MASK);
    const uint16_t gen = (uint16_t)(handle >> GEN_SHIFT);
    span_rec rec;
    if (index >= st->slot_count || gen == 0u)
    {
        return 0;
    }
    rec = microtel_leaf_internal_get_slot(st, index);
    if (rec.state == SLOT_FREE || rec.gen != gen)
    {
        return 0;
    }
    *slot = index;
    return 1;
}

#if MICROTEL_LEAF_LOGS
/* A record copies both ids at once, so they must be adjacent. */
_Static_assert(offsetof(span_rec, span_id) == offsetof(span_rec, trace_id) + TRACE_ID_BYTES,
               "span_rec's span id does not follow its trace id");
_Static_assert(TRACE_ID_BYTES + SPAN_ID_BYTES == MICROTEL_LEAF_INTERNAL_SPAN_IDS_BYTES,
               "a log record's ids are not a span's");

const uint8_t* microtel_leaf_internal_span_ids(const leaf_state* st, microtel_leaf_span_t span)
{
    uint16_t slot = 0;
    return resolve(st, span, &slot) ? st->buf + slot_off(slot) + offsetof(span_rec, trace_id)
                                    : NULL;
}
#endif

/* Resolves a handle to an open span, the only kind a mutation accepts. */
static int resolve_open(const leaf_state* st, microtel_leaf_span_t handle, uint16_t* slot)
{
    return resolve(st, handle, slot) && slot_state(st, *slot) == SLOT_OPEN;
}

static uint16_t next_generation(leaf_state* st)
{
    const uint16_t gen = st->next_gen;
    st->next_gen = (uint16_t)(gen == NONE16 ? 1u : gen + 1u);
    return gen;
}

/* ------------------------------------------------------------------------ */
/* Building spans                                                           */
/* ------------------------------------------------------------------------ */

typedef struct span_ids
{
    const uint8_t* trace_id;  /* NULL: generate */
    const uint8_t* parent_id; /* NULL: root */
} span_ids;

static microtel_leaf_status_t start_span(leaf_state* st,
                                         microtel_leaf_span_t* out_span,
                                         const char* name,
                                         size_t name_len,
                                         microtel_leaf_span_kind_t kind,
                                         const span_ids* ids)
{
    span_rec rec;
    const uint16_t slot = acquire_slot(st);
    uint32_t name_off = NONE32;
    if (slot != NONE16 && name_len > 0u)
    {
        name_off = microtel_leaf_internal_alloc_string(st, slot, CHUNK_NAME, name, name_len);
    }
    if (slot == NONE16 || (name_len > 0u && name_off == NONE32))
    {
        microtel_leaf_internal_trim_slots(st);
        ++st->counters.dropped_spans;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    memset(&rec, 0, sizeof(rec));
    if (ids->trace_id != NULL)
    {
        memcpy(rec.trace_id, ids->trace_id, TRACE_ID_BYTES);
    }
    else
    {
        new_trace_id(st, rec.trace_id);
    }
    new_span_id(st, rec.span_id);
    rec.has_parent = ids->parent_id != NULL ? 1u : 0u;
    if (ids->parent_id != NULL)
    {
        memcpy(rec.parent_span_id, ids->parent_id, SPAN_ID_BYTES);
    }
    rec.head = NONE32;
    rec.tail = NONE32;
    rec.gen = next_generation(st);
    rec.next_ended = NONE16;
    rec.state = SLOT_OPEN;
    rec.kind = (uint8_t)kind;
    rec.start = microtel_leaf_internal_read_clock(st);
    microtel_leaf_internal_put_slot(st, slot, &rec);
    if (name_off != NONE32)
    {
        link_chunk(st, slot, name_off);
    }
    *out_span = ((uint32_t)rec.gen << GEN_SHIFT) | slot;
    return MICROTEL_LEAF_OK;
}

static int start_args_valid(const microtel_leaf_span_t* out_span,
                            const char* name,
                            size_t name_len,
                            microtel_leaf_span_kind_t kind)
{
    return out_span != NULL && (name != NULL || name_len == 0u) &&
           kind >= MICROTEL_LEAF_SPAN_KIND_INTERNAL && kind <= MICROTEL_LEAF_SPAN_KIND_CONSUMER;
}

microtel_leaf_status_t microtel_leaf_span_start(microtel_leaf_t* leaf,
                                                microtel_leaf_span_t* out_span,
                                                const char* name,
                                                size_t name_len,
                                                microtel_leaf_span_kind_t kind,
                                                const microtel_leaf_span_t* parent)
{
    leaf_state* st;
    span_rec parent_rec;
    span_ids ids = {NULL, NULL};
    uint16_t parent_slot = 0;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    if (!start_args_valid(out_span, name, name_len, kind))
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    st = state_of(leaf);
    if (parent != NULL)
    {
        if (!resolve(st, *parent, &parent_slot))
        {
            return MICROTEL_LEAF_ERR_STATE;
        }
        parent_rec = microtel_leaf_internal_get_slot(st, parent_slot);
        ids.trace_id = parent_rec.trace_id;
        ids.parent_id = parent_rec.span_id;
    }
    return start_span(st, out_span, name, name_len, kind, &ids);
}

microtel_leaf_status_t microtel_leaf_span_start_remote(microtel_leaf_t* leaf,
                                                       microtel_leaf_span_t* out_span,
                                                       const char* name,
                                                       size_t name_len,
                                                       microtel_leaf_span_kind_t kind,
                                                       const uint8_t trace_id[16],
                                                       const uint8_t parent_span_id[8])
{
    span_ids ids;
    const microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    if (!start_args_valid(out_span, name, name_len, kind) || trace_id == NULL ||
        parent_span_id == NULL || all_zero(trace_id, TRACE_ID_BYTES) ||
        all_zero(parent_span_id, SPAN_ID_BYTES))
    {
        return MICROTEL_LEAF_ERR_ARG;
    }
    ids.trace_id = trace_id;
    ids.parent_id = parent_span_id;
    return start_span(state_of(leaf), out_span, name, name_len, kind, &ids);
}

/* Common prologue of the span mutators: a live leaf and an open span. */
static microtel_leaf_status_t open_span(microtel_leaf_t* leaf,
                                        microtel_leaf_span_t span,
                                        uint16_t* slot)
{
    const microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    return resolve_open(state_of(leaf), span, slot) ? MICROTEL_LEAF_OK : MICROTEL_LEAF_ERR_STATE;
}

/* Replaces the value of attribute chunk `old`, in place if it fits. */
static microtel_leaf_status_t overwrite_attr(leaf_state* st,
                                             uint16_t slot,
                                             uint32_t old,
                                             const microtel_leaf_kv_t* attr)
{
    const uint64_t size = microtel_leaf_internal_kv_size(attr);
    chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, old);
    uint32_t repl;
    uint32_t prev;
    if (size <= (uint64_t)hdr.size - sizeof(chunk_hdr))
    {
        hdr.used = microtel_leaf_internal_pack_kv(chunk_payload(st, old), attr);
        microtel_leaf_internal_put_chunk(st, old, &hdr);
        return MICROTEL_LEAF_OK;
    }
    repl = microtel_leaf_internal_alloc_chunk(st, slot, CHUNK_ATTR, size);
    if (repl == NONE32)
    {
        ++st->counters.dropped_attributes;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    (void)microtel_leaf_internal_pack_kv(chunk_payload(st, repl), attr);
    /* The allocation may have compacted: look the old chunk up again. */
    old = find_chunk(st, slot, CHUNK_ATTR, attr, &prev);
    splice_chunk(st, slot, prev, old, repl);
    return MICROTEL_LEAF_OK;
}

static microtel_leaf_status_t add_attr(leaf_state* st,
                                       uint16_t slot,
                                       const microtel_leaf_kv_t* attr)
{
    span_rec rec = microtel_leaf_internal_get_slot(st, slot);
    uint32_t off;
    if (rec.attr_count >= st->max_attrs)
    {
        ++st->counters.dropped_attributes;
        return MICROTEL_LEAF_ERR_LIMIT;
    }
    off = microtel_leaf_internal_alloc_chunk(
        st, slot, CHUNK_ATTR, microtel_leaf_internal_kv_size(attr));
    if (off == NONE32)
    {
        ++st->counters.dropped_attributes;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    (void)microtel_leaf_internal_pack_kv(chunk_payload(st, off), attr);
    link_chunk(st, slot, off);
    rec = microtel_leaf_internal_get_slot(st, slot);
    ++rec.attr_count;
    microtel_leaf_internal_put_slot(st, slot, &rec);
    return MICROTEL_LEAF_OK;
}

microtel_leaf_status_t microtel_leaf_span_set_attribute(microtel_leaf_t* leaf,
                                                        microtel_leaf_span_t span,
                                                        const microtel_leaf_kv_t* attr)
{
    uint16_t slot = 0;
    uint32_t prev;
    uint32_t existing;
    leaf_state* st;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK && (attr == NULL || !microtel_leaf_internal_kv_valid(attr)))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK)
    {
        status = open_span(leaf, span, &slot);
    }
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    existing = find_chunk(st, slot, CHUNK_ATTR, attr, &prev);
    if (existing != NONE32)
    {
        return overwrite_attr(st, slot, existing, attr);
    }
    return add_attr(st, slot, attr);
}

/* Writes an event's payload into chunk `off`. */
static void write_event(leaf_state* st,
                        uint32_t off,
                        const char* name,
                        size_t name_len,
                        const microtel_leaf_kv_t* attrs,
                        size_t kept)
{
    uint8_t* p = chunk_payload(st, off);
    event_hdr hdr;
    size_t i;
    hdr.time = microtel_leaf_internal_read_clock(st);
    hdr.name_len = (uint32_t)name_len;
    hdr.attr_count = (uint32_t)kept;
    memcpy(p, &hdr, sizeof(hdr));
    p += sizeof(hdr);
    if (name_len > 0u)
    {
        memcpy(p, name, name_len);
    }
    p += name_len;
    for (i = 0; i < kept; ++i)
    {
        p += microtel_leaf_internal_pack_kv(p, &attrs[i]);
    }
}

microtel_leaf_status_t microtel_leaf_span_add_event(microtel_leaf_t* leaf,
                                                    microtel_leaf_span_t span,
                                                    const char* name,
                                                    size_t name_len,
                                                    const microtel_leaf_kv_t* attrs,
                                                    size_t attr_count)
{
    uint16_t slot = 0;
    leaf_state* st;
    span_rec rec;
    size_t kept;
    size_t i;
    uint64_t size;
    uint32_t off;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK &&
        ((name == NULL && name_len > 0u) || (attrs == NULL && attr_count > 0u) ||
         (attrs != NULL && !kvs_valid(attrs, attr_count))))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK)
    {
        status = open_span(leaf, span, &slot);
    }
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    rec = microtel_leaf_internal_get_slot(st, slot);
    if (rec.event_count >= st->max_events)
    {
        ++st->counters.dropped_events;
        return MICROTEL_LEAF_ERR_LIMIT;
    }
    kept = attr_count < st->max_event_attrs ? attr_count : st->max_event_attrs;
    size = (uint64_t)sizeof(event_hdr) + (uint64_t)name_len;
    for (i = 0; i < kept; ++i)
    {
        size += microtel_leaf_internal_kv_size(&attrs[i]);
    }
    off = microtel_leaf_internal_alloc_chunk(st, slot, CHUNK_EVENT, size);
    if (off == NONE32)
    {
        ++st->counters.dropped_events;
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    write_event(st, off, name, name_len, attrs, kept);
    link_chunk(st, slot, off);
    rec = microtel_leaf_internal_get_slot(st, slot);
    ++rec.event_count;
    microtel_leaf_internal_put_slot(st, slot, &rec);
    st->counters.dropped_attributes += (uint32_t)(attr_count - kept);
    return MICROTEL_LEAF_OK;
}

/* Replaces (or, with an empty message, removes) the status message chunk. */
static microtel_leaf_status_t set_status_message(leaf_state* st,
                                                 uint16_t slot,
                                                 const char* message,
                                                 size_t message_len)
{
    uint32_t prev;
    uint32_t old = find_chunk(st, slot, CHUNK_STATUS, NULL, &prev);
    uint32_t repl;
    if (old != NONE32)
    {
        chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, old);
        if (message_len > 0u && (uint64_t)message_len <= (uint64_t)hdr.size - sizeof(chunk_hdr))
        {
            memcpy(chunk_payload(st, old), message, message_len);
            hdr.used = (uint32_t)message_len;
            microtel_leaf_internal_put_chunk(st, old, &hdr);
            return MICROTEL_LEAF_OK;
        }
    }
    if (message_len == 0u)
    {
        if (old != NONE32)
        {
            unlink_chunk(st, slot, prev, old);
        }
        return MICROTEL_LEAF_OK;
    }
    repl = microtel_leaf_internal_alloc_string(st, slot, CHUNK_STATUS, message, message_len);
    if (repl == NONE32)
    {
        return MICROTEL_LEAF_ERR_NO_SPACE;
    }
    /* The allocation may have compacted: look the old chunk up again. */
    old = find_chunk(st, slot, CHUNK_STATUS, NULL, &prev);
    if (old != NONE32)
    {
        unlink_chunk(st, slot, prev, old);
    }
    link_chunk(st, slot, repl);
    return MICROTEL_LEAF_OK;
}

microtel_leaf_status_t microtel_leaf_span_set_status(microtel_leaf_t* leaf,
                                                     microtel_leaf_span_t span,
                                                     microtel_leaf_status_code_t code,
                                                     const char* message,
                                                     size_t message_len)
{
    uint16_t slot = 0;
    leaf_state* st;
    span_rec rec;
    microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status == MICROTEL_LEAF_OK &&
        (code > MICROTEL_LEAF_STATUS_ERROR || (message == NULL && message_len > 0u)))
    {
        status = MICROTEL_LEAF_ERR_ARG;
    }
    if (status == MICROTEL_LEAF_OK)
    {
        status = open_span(leaf, span, &slot);
    }
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    status = set_status_message(st, slot, message, message_len);
    if (status == MICROTEL_LEAF_OK)
    {
        rec = microtel_leaf_internal_get_slot(st, slot);
        rec.status_code = (uint8_t)code;
        microtel_leaf_internal_put_slot(st, slot, &rec);
    }
    return status;
}

microtel_leaf_status_t microtel_leaf_span_end(microtel_leaf_t* leaf, microtel_leaf_span_t span)
{
    uint16_t slot = 0;
    leaf_state* st;
    span_rec rec;
    const microtel_leaf_status_t status = open_span(leaf, span, &slot);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    rec = microtel_leaf_internal_get_slot(st, slot);
    rec.state = SLOT_ENDED;
    rec.end = microtel_leaf_internal_read_clock(st);
    rec.next_ended = NONE16;
    microtel_leaf_internal_put_slot(st, slot, &rec);
    if (st->ended_tail == NONE16)
    {
        st->ended_head = slot;
    }
    else
    {
        span_rec tail = microtel_leaf_internal_get_slot(st, st->ended_tail);
        tail.next_ended = slot;
        microtel_leaf_internal_put_slot(st, st->ended_tail, &tail);
    }
    st->ended_tail = slot;
    ++st->ended_count;
    return MICROTEL_LEAF_OK;
}

/* ------------------------------------------------------------------------ */
/* The batch view (§2.2)                                                    */
/* ------------------------------------------------------------------------ */

static const leaf_state* batch_state(const microtel_leaf_internal_batch* batch)
{
    return (const leaf_state*)batch->core;
}

/* The payload header (leaf_payload.c), then the spans and the trace drop
 * counters (§3.8). */
static void build_batch(const leaf_state* st, microtel_leaf_internal_batch* b)
{
    const uint64_t dropped_items =
        (uint64_t)st->counters.dropped_attributes + (uint64_t)st->counters.dropped_events;
    microtel_leaf_internal_begin_batch(st, b);
    b->span_count = st->ended_count;
    if (st->counters.dropped_spans > 0u)
    {
        microtel_leaf_internal_add_reserved(b,
                                            k_key_dropped_spans,
                                            sizeof(k_key_dropped_spans) - 1u,
                                            (int64_t)st->counters.dropped_spans);
    }
    if (dropped_items > 0u)
    {
        microtel_leaf_internal_add_reserved(
            b, k_key_dropped_items, sizeof(k_key_dropped_items) - 1u, (int64_t)dropped_items);
    }
    b->resource_count = st->resource_count + b->reserved_count;
}

/* Fills the name and status message of `out` from `slot`'s chunks. */
static void span_strings(const leaf_state* st, uint32_t head, microtel_leaf_internal_span* out)
{
    uint32_t off = head;
    while (off != NONE32)
    {
        const chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        if (hdr.kind == CHUNK_NAME)
        {
            out->name = (const char*)chunk_payload(st, off);
            out->name_len = hdr.used;
        }
        else if (hdr.kind == CHUNK_STATUS)
        {
            out->status_message = (const char*)chunk_payload(st, off);
            out->status_message_len = hdr.used;
        }
        off = hdr.next;
    }
}

int microtel_leaf_internal_next_span(const microtel_leaf_internal_batch* batch,
                                     microtel_leaf_internal_cursor* cursor,
                                     microtel_leaf_internal_span* out)
{
    const leaf_state* st = batch_state(batch);
    const uint8_t* base;
    span_rec rec;
    const uint16_t slot = cursor->index == 0u ? st->ended_head : (uint16_t)cursor->pos;
    if (slot == NONE16)
    {
        return 0;
    }
    rec = microtel_leaf_internal_get_slot(st, slot);
    base = st->buf + slot_off(slot);
    memset(out, 0, sizeof(*out));
    out->trace_id = base + offsetof(span_rec, trace_id);
    out->span_id = base + offsetof(span_rec, span_id);
    out->parent_span_id = rec.has_parent != 0u ? base + offsetof(span_rec, parent_span_id) : NULL;
    out->kind = rec.kind;
    out->start_time_unix_nano = rec.start + batch->time_offset;
    out->end_time_unix_nano = rec.end + batch->time_offset;
    out->status_code = rec.status_code;
    out->attr_count = rec.attr_count;
    out->event_count = rec.event_count;
    out->chain = rec.head;
    span_strings(st, rec.head, out);
    out->has_status = rec.status_code != MICROTEL_LEAF_STATUS_UNSET || out->status_message_len > 0u;
    cursor->pos = rec.next_ended;
    ++cursor->index;
    return 1;
}

/* Advances `cursor` along a span's chunk list to the next chunk of `kind`. */
static uint32_t next_of_kind(const leaf_state* st,
                             const microtel_leaf_internal_span* span,
                             microtel_leaf_internal_cursor* cursor,
                             uint8_t kind)
{
    uint32_t off = cursor->index == 0u ? span->chain : cursor->pos;
    while (off != NONE32)
    {
        const chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        if (hdr.kind == kind)
        {
            cursor->pos = hdr.next;
            ++cursor->index;
            return off;
        }
        off = hdr.next;
    }
    cursor->pos = NONE32;
    ++cursor->index;
    return NONE32;
}

int microtel_leaf_internal_next_attr(const microtel_leaf_internal_batch* batch,
                                     const microtel_leaf_internal_span* span,
                                     microtel_leaf_internal_cursor* cursor,
                                     microtel_leaf_kv_t* out)
{
    const leaf_state* st = batch_state(batch);
    const uint32_t off = next_of_kind(st, span, cursor, CHUNK_ATTR);
    if (off == NONE32)
    {
        return 0;
    }
    (void)microtel_leaf_internal_unpack_kv(chunk_payload(st, off), out);
    return 1;
}

int microtel_leaf_internal_next_event(const microtel_leaf_internal_batch* batch,
                                      const microtel_leaf_internal_span* span,
                                      microtel_leaf_internal_cursor* cursor,
                                      microtel_leaf_internal_event* out)
{
    const leaf_state* st = batch_state(batch);
    const uint32_t off = next_of_kind(st, span, cursor, CHUNK_EVENT);
    const uint8_t* p;
    event_hdr hdr;
    if (off == NONE32)
    {
        return 0;
    }
    p = chunk_payload(st, off);
    memcpy(&hdr, p, sizeof(hdr));
    memset(out, 0, sizeof(*out));
    out->time_unix_nano = hdr.time + batch->time_offset;
    out->name = (const char*)(p + sizeof(hdr));
    out->name_len = hdr.name_len;
    out->attr_count = hdr.attr_count;
    out->attrs = p + sizeof(hdr) + hdr.name_len;
    return 1;
}

int microtel_leaf_internal_next_event_attr(const microtel_leaf_internal_event* event,
                                           microtel_leaf_internal_cursor* cursor,
                                           microtel_leaf_kv_t* out)
{
    if (cursor->index >= event->attr_count)
    {
        return 0;
    }
    cursor->pos += microtel_leaf_internal_unpack_kv(event->attrs + cursor->pos, out);
    ++cursor->index;
    return 1;
}

/* ------------------------------------------------------------------------ */
/* Encoding (§1.8)                                                          */
/* ------------------------------------------------------------------------ */

/* Releases every ended span after a successful encode, and resets the trace
 * drop counters. */
static void release_ended(leaf_state* st)
{
    uint16_t slot = st->ended_head;
    while (slot != NONE16)
    {
        span_rec rec = microtel_leaf_internal_get_slot(st, slot);
        const uint16_t next = rec.next_ended;
        rec.state = SLOT_FREE;
        microtel_leaf_internal_put_slot(st, slot, &rec);
        slot = next;
    }
    st->ended_head = NONE16;
    st->ended_tail = NONE16;
    st->ended_count = 0u;
    microtel_leaf_internal_trim_slots(st);
    microtel_leaf_internal_compact(st);
    /* The trace counters, the first three: each signal's encode resets its
     * own (docs/leaf-metrics-logs-design.md §2.1). */
    memset(&st->counters, 0, offsetof(microtel_leaf_counters_t, dropped_measurements));
}

static microtel_leaf_status_t encode_with(leaf_state* st,
                                          const microtel_leaf_internal_sink* sink,
                                          size_t* written)
{
    microtel_leaf_internal_batch batch;
    microtel_leaf_status_t status;
    build_batch(st, &batch);
    status = MICROTEL_LEAF_BACKEND_ENCODE(&batch, sink, st->scratch, st->scratch_size, written);
    if (status == MICROTEL_LEAF_OK)
    {
        release_ended(st);
    }
    return status;
}

microtel_leaf_status_t microtel_leaf_encode(microtel_leaf_t* leaf,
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
    return encode_with(state_of(leaf), &sink, written);
}

microtel_leaf_status_t microtel_leaf_encode_to(microtel_leaf_t* leaf,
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
    return encode_with(state_of(leaf), &sink, written);
}

/* ------------------------------------------------------------------------ */
/* Size bound                                                               */
/* ------------------------------------------------------------------------ */

static size_t bound_event(const microtel_leaf_internal_event* ev)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    size_t n = BOUND_TAG + BOUND_FIXED64 + microtel_leaf_internal_bound_field(ev->name_len);
    while (microtel_leaf_internal_next_event_attr(ev, &c, &kv))
    {
        n += microtel_leaf_internal_bound_kv(&kv);
    }
    return microtel_leaf_internal_bound_field(n);
}

static size_t bound_span(const microtel_leaf_internal_batch* b,
                         const microtel_leaf_internal_span* s)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_cursor e = {0u, 0u};
    microtel_leaf_internal_event ev;
    microtel_leaf_kv_t kv;
    size_t n =
        microtel_leaf_internal_bound_field(TRACE_ID_BYTES) +
        2u * microtel_leaf_internal_bound_field(SPAN_ID_BYTES) +
        microtel_leaf_internal_bound_field(s->name_len) + (size_t)3u * (BOUND_TAG + BOUND_VARINT) +
        microtel_leaf_internal_bound_field(
            microtel_leaf_internal_bound_field(s->status_message_len) + BOUND_TAG + BOUND_VARINT);
    while (microtel_leaf_internal_next_attr(b, s, &c, &kv))
    {
        n += microtel_leaf_internal_bound_kv(&kv);
    }
    while (microtel_leaf_internal_next_event(b, s, &e, &ev))
    {
        n += bound_event(&ev);
    }
    return microtel_leaf_internal_bound_field(n);
}

size_t microtel_leaf_encoded_size(const microtel_leaf_t* leaf)
{
    microtel_leaf_internal_batch b;
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_internal_cursor sc = {0u, 0u};
    microtel_leaf_internal_span span;
    microtel_leaf_kv_t kv;
    size_t resource = 0;
    size_t spans = 0;
    size_t scope;
    const leaf_state* st;
    if (microtel_leaf_internal_check_leaf(leaf) != MICROTEL_LEAF_OK)
    {
        return 0u;
    }
    st = cstate_of(leaf);
    /* A bound, not the next payload: no clock read, every reserved attribute. */
    memset(&b, 0, sizeof(b));
    b.core = st;
    while (microtel_leaf_internal_next_resource_attr(&b, &c, &kv))
    {
        resource += microtel_leaf_internal_bound_kv(&kv);
    }
    memset(&kv, 0, sizeof(kv));
    kv.key_len = sizeof(k_key_dropped_spans) - 1u; /* the longest reserved key */
    resource += MICROTEL_LEAF_INTERNAL_MAX_RESERVED * microtel_leaf_internal_bound_kv(&kv);
    b.time_offset = 0u;
    while (microtel_leaf_internal_next_span(&b, &sc, &span))
    {
        spans += bound_span(&b, &span);
    }
    scope = microtel_leaf_internal_bound_field(
        microtel_leaf_internal_bound_field(st->scope_name_len) +
        microtel_leaf_internal_bound_field(st->scope_version_len));
    return microtel_leaf_internal_bound_field(microtel_leaf_internal_bound_field(resource) +
                                              microtel_leaf_internal_bound_field(scope + spans));
}

#endif /* MICROTEL_LEAF_TRACES */
