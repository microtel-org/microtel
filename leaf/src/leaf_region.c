/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The append-only region (docs/leaf-metrics-logs-design.md §1.2): a bump
 * allocator over a caller-owned buffer, for data that is written once and
 * freed all at once, so it needs no compaction. Compiled when metrics or logs
 * are on. With traces off it holds the Resource and scope in the record
 * buffer, and the chunk arena (leaf_arena.c) is not linked.
 *
 * Offsets, not pointers: the caller reads and writes every multi-byte field
 * through memcpy, so the buffer needs no alignment.
 */

/* The attribute set's one copy, when metrics and logs share it. */
#define LEAF_ATTR_SET_DEFINE
#include "leaf_attr_set.h"
#include "leaf_core.h"

#include <stdint.h>

#if MICROTEL_LEAF_METRICS || MICROTEL_LEAF_LOGS

uint32_t microtel_leaf_internal_region_alloc(microtel_leaf_internal_region* region, uint64_t size)
{
    const uint32_t off = region->used;
    if (size > (uint64_t)(region->size - region->used))
    {
        return NONE32;
    }
    region->used += (uint32_t)size;
    return off;
}

#endif /* MICROTEL_LEAF_METRICS || MICROTEL_LEAF_LOGS */
