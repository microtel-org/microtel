/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The leaf's clock (docs/leaf-concentrator-design.md §5, docs/leaf-metrics-
 * logs-design.md §1.1): reading `now_ns`, recording a wall-clock sync, and
 * the three time modes as a payload applies them, with its encode time E.
 * Compiled in every build.
 */

#include "leaf_core.h"

#include <stddef.h>
#include <stdint.h>

uint64_t microtel_leaf_internal_read_clock(const leaf_state* st)
{
    return st->now_ns != NULL ? st->now_ns(st->clock_ctx) : 0u;
}

void microtel_leaf_internal_payload_time_of(const leaf_state* st,
                                            microtel_leaf_internal_payload_time* out)
{
    out->has_clock = st->now_ns != NULL;
    out->encode_time = microtel_leaf_internal_read_clock(st);
    out->offset = 0u;
    out->mode = st->time_mode;
    if (out->mode == MICROTEL_LEAF_TIME_SYNC_RELATIVE && st->synced == 0u)
    {
        out->mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    }
    if (out->mode == MICROTEL_LEAF_TIME_SYNC_RELATIVE)
    {
        out->offset = st->sync_unix - st->sync_leaf;
    }
}

microtel_leaf_status_t microtel_leaf_clock_sync(microtel_leaf_t* leaf,
                                                uint64_t unix_ns,
                                                uint64_t leaf_now_ns)
{
    leaf_state* st;
    const microtel_leaf_status_t status = microtel_leaf_internal_check_leaf(leaf);
    if (status != MICROTEL_LEAF_OK)
    {
        return status;
    }
    st = state_of(leaf);
    if (st->now_ns == NULL || unix_ns == 0u || leaf_now_ns > microtel_leaf_internal_read_clock(st))
    {
        return MICROTEL_LEAF_ERR_CLOCK;
    }
    st->sync_unix = unix_ns;
    st->sync_leaf = leaf_now_ns;
    st->synced = 1u;
    return MICROTEL_LEAF_OK;
}
