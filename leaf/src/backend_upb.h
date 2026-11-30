/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file backend_upb.h
 * @brief What the upb backend's files share (docs/leaf-concentrator-design.md
 *        §2.2; docs/leaf-metrics-logs-design.md §1.4): the arena, the
 *        KeyValue, Resource and scope builders every signal's request uses,
 *        and delivery to the sink (backend_upb.c). Each signal's request is
 *        in its own file (backend_upb_trace.c). Not installed; only the upb
 *        backend's own files include it, and with it upb's headers.
 */

#ifndef MICROTEL_LEAF_BACKEND_UPB_H
#define MICROTEL_LEAF_BACKEND_UPB_H

#include "leaf_internal.h"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "opentelemetry/proto/resource/v1/resource.upb.h"
#include "upb/mem/arena.h"
#include "upb/message/message.h"
#include "upb/mini_table/message.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** A view of `len` bytes; strings alias the record buffer, which outlives
 *  the encode. */
static inline upb_StringView view(const char* data, size_t len)
{
    return upb_StringView_FromDataAndSize(data, len);
}

/** The encode arena: in `scratch` with an allocator that refuses every
 *  request, or on the heap when `scratch` is NULL. NULL on failure. */
upb_Arena* microtel_leaf_internal_upb_arena(void* scratch, size_t scratch_size);

/** Sets double field `number` of `msg`, whose mini-table is `mt`, to the
 *  double whose bit pattern is `bits`, with its presence or oneof case.
 *  Through a pointer to the bits, never a `double` value: an x87 FPU (i686)
 *  quiets a signalling NaN when it loads one, and the bytes must not change
 *  (leaf-concentrator-design.md §2.3, rule 4). Returns 0 when the field is
 *  not in the mini-table. */
int microtel_leaf_internal_upb_set_double_bits(upb_Message* msg,
                                               const upb_MiniTable* mt,
                                               uint32_t number,
                                               uint64_t bits);

/** Fills an allocated KeyValue. Returns 0 on arena exhaustion, or when `out`
 *  is NULL because its allocation failed. */
int microtel_leaf_internal_upb_set_kv(opentelemetry_proto_common_v1_KeyValue* out,
                                      const microtel_leaf_kv_t* kv,
                                      upb_Arena* arena);

/** Adds the batch's configured and reserved attributes to `res`, which may
 *  be NULL (its allocation failed). Returns 0 on failure. */
int microtel_leaf_internal_upb_set_resource(const microtel_leaf_internal_batch* batch,
                                            opentelemetry_proto_resource_v1_Resource* res,
                                            upb_Arena* arena);

/** Sets the batch's scope name and version on `scope`. */
void microtel_leaf_internal_upb_set_scope(
    const microtel_leaf_internal_batch* batch,
    opentelemetry_proto_common_v1_InstrumentationScope* scope);

/** Hands the encoded bytes to the sink. upb cannot stream, so a streaming
 *  sink gets the whole payload in one write (§1.8). */
microtel_leaf_status_t microtel_leaf_internal_upb_deliver(const microtel_leaf_internal_sink* sink,
                                                          const char* bytes,
                                                          size_t size);

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_BACKEND_UPB_H */
