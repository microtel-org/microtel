/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The run-time backend switch of the test-only `microtel_leaf_dual`
 * (leaf_dual.h). The leaf's sources are compiled there with
 * MICROTEL_LEAF_BACKEND_ENCODE=microtel_leaf_internal_encode_dual. Each
 * signal's entry point exists only when that signal is on, like the
 * backends' own.
 */

#include "leaf_dual.h"

#include "leaf_internal.h"

static microtel_leaf_dual_backend s_backend = MICROTEL_LEAF_DUAL_UPB;

void microtel_leaf_dual_select(microtel_leaf_dual_backend backend)
{
    s_backend = backend;
}

#if MICROTEL_LEAF_TRACES
microtel_leaf_status_t microtel_leaf_internal_encode_dual(const microtel_leaf_internal_batch* batch,
                                                          const microtel_leaf_internal_sink* sink,
                                                          void* scratch,
                                                          size_t scratch_size,
                                                          size_t* written)
{
    if (s_backend == MICROTEL_LEAF_DUAL_WIRE)
    {
        return microtel_leaf_internal_encode_wire(batch, sink, scratch, scratch_size, written);
    }
    return microtel_leaf_internal_encode_upb(batch, sink, scratch, scratch_size, written);
}
#endif /* MICROTEL_LEAF_TRACES */

#if MICROTEL_LEAF_METRICS
microtel_leaf_status_t microtel_leaf_internal_encode_dual_metrics(
    const microtel_leaf_internal_metrics_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    if (s_backend == MICROTEL_LEAF_DUAL_WIRE)
    {
        return microtel_leaf_internal_encode_wire_metrics(
            batch, sink, scratch, scratch_size, written);
    }
    return microtel_leaf_internal_encode_upb_metrics(batch, sink, scratch, scratch_size, written);
}
#endif /* MICROTEL_LEAF_METRICS */

#if MICROTEL_LEAF_LOGS
microtel_leaf_status_t microtel_leaf_internal_encode_dual_logs(
    const microtel_leaf_internal_logs_batch* batch,
    const microtel_leaf_internal_sink* sink,
    void* scratch,
    size_t scratch_size,
    size_t* written)
{
    if (s_backend == MICROTEL_LEAF_DUAL_WIRE)
    {
        return microtel_leaf_internal_encode_wire_logs(batch, sink, scratch, scratch_size, written);
    }
    return microtel_leaf_internal_encode_upb_logs(batch, sink, scratch, scratch_size, written);
}
#endif /* MICROTEL_LEAF_LOGS */
