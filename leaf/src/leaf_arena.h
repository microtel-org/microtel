/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf_arena.h
 * @brief The trace record buffer's layout, shared by leaf_arena.c (the span
 *        table and chunk arena) and leaf_trace.c (the span API and cursors).
 *        Not installed; included only when traces are on.
 *
 * Record buffer layout
 * --------------------
 *
 *   [ span table -> ...free... <- chunks | Resource + scope ]
 *   0              slot_count   data_low   persist_off      buf_size
 *
 * The span table grows from the front, one fixed-size record per slot. A
 * slot keeps its index for the life of its span, so a handle stays valid
 * across encodes; a handle also carries a generation, so one whose span has
 * been encoded is rejected even after the slot is reused.
 *
 * Everything variable-sized (names, attributes, events, status messages) is a
 * chunk in the region below the Resource, allocated downward. Each span links
 * its chunks in a list; the list order is the emit order, so an attribute
 * overwrite that no longer fits is spliced into the old one's place. A chunk
 * that is overwritten, or whose span has been encoded, is dead; compaction
 * (mark, fix references, slide up) reclaims dead chunks when an allocation
 * fails and after every successful encode. The Resource and scope are written
 * once at init, above the chunks, and never move (leaf_core.c).
 */

#ifndef MICROTEL_LEAF_ARENA_H
#define MICROTEL_LEAF_ARENA_H

#include "leaf_core.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define TRACE_ID_BYTES 16u
#define SPAN_ID_BYTES 8u

enum span_state
{
    SLOT_FREE = 0,
    SLOT_OPEN = 1,
    SLOT_ENDED = 2
};

enum chunk_kind
{
    CHUNK_DEAD = 0,
    CHUNK_NAME = 1,
    CHUNK_ATTR = 2,
    CHUNK_EVENT = 3,
    CHUNK_STATUS = 4
};

/* ------------------------------------------------------------------------ */
/* Records kept in the caller's buffer                                      */
/* ------------------------------------------------------------------------ */

typedef struct span_rec
{
    uint64_t start;
    uint64_t end;
    uint8_t trace_id[TRACE_ID_BYTES];
    uint8_t span_id[SPAN_ID_BYTES];
    uint8_t parent_span_id[SPAN_ID_BYTES];
    uint32_t head; /* first chunk, in emit order */
    uint32_t tail;
    uint16_t gen;
    uint16_t next_ended; /* next slot in end order */
    uint16_t attr_count;
    uint16_t event_count;
    uint8_t state;
    uint8_t kind;
    uint8_t status_code;
    uint8_t has_parent;
} span_rec;

typedef struct chunk_hdr
{
    uint32_t next;  /* next chunk of the owner's list */
    uint32_t size;  /* bytes including this header */
    uint32_t used;  /* payload bytes in use */
    uint32_t fwd;   /* compaction: new offset */
    uint32_t below; /* compaction: the chunk just below this one */
    uint16_t owner; /* slot index */
    uint8_t kind;
    uint8_t pad;
} chunk_hdr;

/* ------------------------------------------------------------------------ */
/* Buffer access                                                            */
/* ------------------------------------------------------------------------ */

static inline uint32_t slot_off(uint16_t slot)
{
    return (uint32_t)slot * (uint32_t)sizeof(span_rec);
}

/* A slot's state byte alone, for the loops that test nothing else: it spares
 * them copying the whole record. */
static inline uint8_t slot_state(const leaf_state* st, uint16_t slot)
{
    return st->buf[slot_off(slot) + offsetof(span_rec, state)];
}

static inline uint8_t* chunk_payload(const leaf_state* st, uint32_t off)
{
    return st->buf + off + sizeof(chunk_hdr);
}

static inline uint32_t table_end(const leaf_state* st)
{
    return slot_off(st->slot_count);
}

/* Whether `size` more bytes fit between the span table and the chunks. */
static inline int fits_below(const leaf_state* st, uint64_t size)
{
    return (uint64_t)table_end(st) + size <= (uint64_t)st->data_low;
}

span_rec microtel_leaf_internal_get_slot(const leaf_state* st, uint16_t slot);
void microtel_leaf_internal_put_slot(leaf_state* st, uint16_t slot, const span_rec* rec);
chunk_hdr microtel_leaf_internal_get_chunk(const leaf_state* st, uint32_t off);
void microtel_leaf_internal_put_chunk(leaf_state* st, uint32_t off, const chunk_hdr* hdr);

/* ------------------------------------------------------------------------ */
/* Allocation and the span table                                           */
/* ------------------------------------------------------------------------ */

/** Reclaims every dead chunk. */
void microtel_leaf_internal_compact(leaf_state* st);

/** Allocates a chunk with `payload` bytes for `owner`, compacting once if it
 *  does not fit. Returns its offset, or NONE32. The chunk is not linked. */
uint32_t microtel_leaf_internal_alloc_chunk(leaf_state* st,
                                            uint16_t owner,
                                            uint8_t kind,
                                            uint64_t payload);

/** A chunk with a string payload: a name or a status message. */
uint32_t microtel_leaf_internal_alloc_string(
    leaf_state* st, uint16_t owner, uint8_t kind, const char* s, size_t n);

/** A free slot, growing the table if needed. Returns NONE16 if there is no
 *  room. Inline: its one caller is span start, and a call costs flash. */
static inline uint16_t acquire_slot(leaf_state* st)
{
    uint16_t slot;
    span_rec rec;
    for (slot = 0; slot < st->slot_count; ++slot)
    {
        if (slot_state(st, slot) == SLOT_FREE)
        {
            return slot;
        }
    }
    if (st->slot_count == NONE16)
    {
        return NONE16;
    }
    if (!fits_below(st, sizeof(span_rec)))
    {
        microtel_leaf_internal_compact(st);
        if (!fits_below(st, sizeof(span_rec)))
        {
            return NONE16;
        }
    }
    slot = st->slot_count++;
    memset(&rec, 0, sizeof(rec));
    rec.state = SLOT_FREE;
    microtel_leaf_internal_put_slot(st, slot, &rec);
    return slot;
}

/** Drops trailing free slots so the table gives their space back. */
void microtel_leaf_internal_trim_slots(leaf_state* st);

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_ARENA_H */
