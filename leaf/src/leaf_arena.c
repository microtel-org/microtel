/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The chunk arena (docs/leaf-concentrator-design.md §1.4, docs/leaf-metrics-
 * logs-design.md §1.1): the span table, the chunk heap below the Resource,
 * chunk lists and compaction. The layout is described in leaf_arena.h.
 * Compiled when traces are on.
 */

#include "leaf_core.h"

#if MICROTEL_LEAF_TRACES

#include "leaf_arena.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Buffer access                                                            */
/* ------------------------------------------------------------------------ */

span_rec microtel_leaf_internal_get_slot(const leaf_state* st, uint16_t slot)
{
    span_rec rec;
    memcpy(&rec, st->buf + slot_off(slot), sizeof(rec));
    return rec;
}

void microtel_leaf_internal_put_slot(leaf_state* st, uint16_t slot, const span_rec* rec)
{
    memcpy(st->buf + slot_off(slot), rec, sizeof(*rec));
}

chunk_hdr microtel_leaf_internal_get_chunk(const leaf_state* st, uint32_t off)
{
    chunk_hdr hdr;
    memcpy(&hdr, st->buf + off, sizeof(hdr));
    return hdr;
}

void microtel_leaf_internal_put_chunk(leaf_state* st, uint32_t off, const chunk_hdr* hdr)
{
    memcpy(st->buf + off, hdr, sizeof(*hdr));
}

/* ------------------------------------------------------------------------ */
/* Compaction                                                               */
/* ------------------------------------------------------------------------ */

static int chunk_live(const leaf_state* st, const chunk_hdr* hdr)
{
    if (hdr->kind == CHUNK_DEAD || hdr->owner >= st->slot_count)
    {
        return 0;
    }
    return slot_state(st, hdr->owner) != SLOT_FREE;
}

/* Pass 1: forwarding offsets that pack live chunks against the Resource,
 * in their current order, and `below` links for the top-down move. The first
 * walk marks each chunk live (fwd 0) or dead (NONE32) and totals the live
 * bytes; the second gives each live chunk its place. Returns the offset of
 * the topmost chunk, or NONE32. */
static uint32_t compact_plan(leaf_state* st, uint32_t* new_low)
{
    uint32_t live = 0;
    uint32_t off = st->data_low;
    uint32_t below = NONE32;
    uint32_t pos;
    while (off < st->persist_off)
    {
        chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        hdr.below = below;
        hdr.fwd = NONE32;
        if (chunk_live(st, &hdr))
        {
            hdr.fwd = 0u;
            live += hdr.size;
        }
        microtel_leaf_internal_put_chunk(st, off, &hdr);
        below = off;
        off += hdr.size;
    }
    *new_low = st->persist_off - live;
    pos = *new_low;
    off = st->data_low;
    while (off < st->persist_off)
    {
        chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        if (hdr.fwd != NONE32)
        {
            hdr.fwd = pos;
            pos += hdr.size;
            microtel_leaf_internal_put_chunk(st, off, &hdr);
        }
        off += hdr.size;
    }
    return below;
}

static uint32_t forward(const leaf_state* st, uint32_t off)
{
    return off == NONE32 ? NONE32 : microtel_leaf_internal_get_chunk(st, off).fwd;
}

/* Pass 2: rewrite every reference to its forwarding offset. */
static void compact_fix(leaf_state* st)
{
    uint32_t off = st->data_low;
    uint16_t slot;
    for (slot = 0; slot < st->slot_count; ++slot)
    {
        span_rec rec = microtel_leaf_internal_get_slot(st, slot);
        if (rec.state != SLOT_FREE)
        {
            rec.head = forward(st, rec.head);
            rec.tail = forward(st, rec.tail);
            microtel_leaf_internal_put_slot(st, slot, &rec);
        }
    }
    while (off < st->persist_off)
    {
        chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        if (hdr.fwd != NONE32)
        {
            hdr.next = forward(st, hdr.next);
            microtel_leaf_internal_put_chunk(st, off, &hdr);
        }
        off += hdr.size;
    }
}

/* Pass 3: slide live chunks up, topmost first, so no move overwrites a chunk
 * that has not moved yet. */
static void compact_move(leaf_state* st, uint32_t top)
{
    uint32_t off = top;
    while (off != NONE32)
    {
        const chunk_hdr hdr = microtel_leaf_internal_get_chunk(st, off);
        if (hdr.fwd != NONE32 && hdr.fwd != off)
        {
            memmove(st->buf + hdr.fwd, st->buf + off, hdr.size);
        }
        off = hdr.below;
    }
}

void microtel_leaf_internal_compact(leaf_state* st)
{
    uint32_t new_low = st->persist_off;
    uint32_t top;
    if (st->slot_count == 0u)
    {
        /* No span holds a chunk, so every chunk is dead: the result of the
         * three passes, without them. */
        st->data_low = new_low;
        return;
    }
    top = compact_plan(st, &new_low);
    compact_fix(st);
    compact_move(st, top);
    st->data_low = new_low;
}

/* ------------------------------------------------------------------------ */
/* Allocation                                                               */
/* ------------------------------------------------------------------------ */

uint32_t microtel_leaf_internal_alloc_chunk(leaf_state* st,
                                            uint16_t owner,
                                            uint8_t kind,
                                            uint64_t payload)
{
    const uint64_t size = (uint64_t)sizeof(chunk_hdr) + payload;
    chunk_hdr hdr;
    if (!fits_below(st, size))
    {
        microtel_leaf_internal_compact(st);
        if (!fits_below(st, size))
        {
            return NONE32;
        }
    }
    st->data_low -= (uint32_t)size;
    memset(&hdr, 0, sizeof(hdr));
    hdr.next = NONE32;
    hdr.size = (uint32_t)size;
    hdr.used = (uint32_t)payload;
    hdr.owner = owner;
    hdr.kind = kind;
    microtel_leaf_internal_put_chunk(st, st->data_low, &hdr);
    return st->data_low;
}

uint32_t microtel_leaf_internal_alloc_string(
    leaf_state* st, uint16_t owner, uint8_t kind, const char* s, size_t n)
{
    const uint32_t off = microtel_leaf_internal_alloc_chunk(st, owner, kind, n);
    if (off != NONE32 && n > 0u)
    {
        memcpy(chunk_payload(st, off), s, n);
    }
    return off;
}

/* ------------------------------------------------------------------------ */
/* The span table                                                           */
/* ------------------------------------------------------------------------ */

void microtel_leaf_internal_trim_slots(leaf_state* st)
{
    while (st->slot_count > 0u && slot_state(st, (uint16_t)(st->slot_count - 1u)) == SLOT_FREE)
    {
        --st->slot_count;
    }
}

#endif /* MICROTEL_LEAF_TRACES */
