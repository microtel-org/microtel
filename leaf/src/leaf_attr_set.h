/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file leaf_attr_set.h
 * @brief The attribute set of a record call, which metrics and logs store the
 *        same way (docs/leaf-metrics-logs-design.md §2.1, §3.1). Not
 *        installed.
 *
 * The attributes are read in place, never copied to the stack. One whose key
 * appears again later in the call is superseded (the last value wins) and
 * skipped, so what is stored has no duplicate key.
 *
 * A leaf with both signals holds one copy, which leaf_region.c defines
 * (LEAF_ATTR_SET_DEFINE). With one signal the functions are static in its
 * file, where the compiler can inline them: as calls into another file they
 * cost a metrics-only Cortex-M0+ leaf 96 bytes of flash and 32 of stack.
 */

#ifndef MICROTEL_LEAF_ATTR_SET_H
#define MICROTEL_LEAF_ATTR_SET_H

#include "leaf_core.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#if MICROTEL_LEAF_METRICS && MICROTEL_LEAF_LOGS
#define LEAF_ATTR_SET_LINKAGE
#else
#define LEAF_ATTR_SET_LINKAGE static inline
#ifndef LEAF_ATTR_SET_DEFINE
#define LEAF_ATTR_SET_DEFINE
#endif
#endif

LEAF_ATTR_SET_LINKAGE int microtel_leaf_internal_same_key(const microtel_leaf_kv_t* a,
                                                          const microtel_leaf_kv_t* b);

/* Whether attrs[i] is superseded: a later attribute of the call has its key. */
LEAF_ATTR_SET_LINKAGE int microtel_leaf_internal_superseded(const microtel_leaf_kv_t* attrs,
                                                            size_t count,
                                                            size_t i);

/* Validates every attribute, then counts the distinct keys; 0 with *valid
 * cleared when one is invalid. Every attribute is validated before any is
 * compared: a duplicate check reads the keys of the ones after it. */
LEAF_ATTR_SET_LINKAGE size_t microtel_leaf_internal_distinct_count(const microtel_leaf_kv_t* attrs,
                                                                   size_t count,
                                                                   int* valid);

/* `size` plus the packed size of the set. */
LEAF_ATTR_SET_LINKAGE uint64_t microtel_leaf_internal_attrs_size(uint64_t size,
                                                                 const microtel_leaf_kv_t* attrs,
                                                                 size_t count);

/* Packs the set at `dst`, and returns the end of it. */
LEAF_ATTR_SET_LINKAGE uint8_t* microtel_leaf_internal_pack_attrs(uint8_t* dst,
                                                                 const microtel_leaf_kv_t* attrs,
                                                                 size_t count);

#ifdef LEAF_ATTR_SET_DEFINE

LEAF_ATTR_SET_LINKAGE int microtel_leaf_internal_same_key(const microtel_leaf_kv_t* a,
                                                          const microtel_leaf_kv_t* b)
{
    return a->key_len == b->key_len && memcmp(a->key, b->key, a->key_len) == 0;
}

LEAF_ATTR_SET_LINKAGE int microtel_leaf_internal_superseded(const microtel_leaf_kv_t* attrs,
                                                            size_t count,
                                                            size_t i)
{
    size_t j;
    for (j = i + 1u; j < count; ++j)
    {
        if (microtel_leaf_internal_same_key(&attrs[i], &attrs[j]))
        {
            return 1;
        }
    }
    return 0;
}

LEAF_ATTR_SET_LINKAGE size_t microtel_leaf_internal_distinct_count(const microtel_leaf_kv_t* attrs,
                                                                   size_t count,
                                                                   int* valid)
{
    size_t n = 0;
    size_t i;
    *valid = 1;
    for (i = 0; i < count; ++i)
    {
        if (!microtel_leaf_internal_kv_valid(&attrs[i]))
        {
            *valid = 0;
            return 0;
        }
    }
    for (i = 0; i < count; ++i)
    {
        n += microtel_leaf_internal_superseded(attrs, count, i) ? 0u : 1u;
    }
    return n;
}

LEAF_ATTR_SET_LINKAGE uint64_t microtel_leaf_internal_attrs_size(uint64_t size,
                                                                 const microtel_leaf_kv_t* attrs,
                                                                 size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i)
    {
        size += microtel_leaf_internal_superseded(attrs, count, i)
                    ? 0u
                    : microtel_leaf_internal_kv_size(&attrs[i]);
    }
    return size;
}

LEAF_ATTR_SET_LINKAGE uint8_t* microtel_leaf_internal_pack_attrs(uint8_t* dst,
                                                                 const microtel_leaf_kv_t* attrs,
                                                                 size_t count)
{
    size_t i;
    for (i = 0; i < count; ++i)
    {
        if (!microtel_leaf_internal_superseded(attrs, count, i))
        {
            dst += microtel_leaf_internal_pack_kv(dst, &attrs[i]);
        }
    }
    return dst;
}

#endif /* LEAF_ATTR_SET_DEFINE */

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_ATTR_SET_H */
