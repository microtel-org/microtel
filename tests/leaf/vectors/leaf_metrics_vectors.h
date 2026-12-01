/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Golden-vector scenarios for leaf metrics (docs/leaf-metrics-logs-design.md
 * §2.3, §6), as leaf_vectors.h is for traces: each builds one scenario with a
 * fixed clock and encodes it, and every backend's bytes are compared with the
 * committed `<name>.bin` beside this file. Defined when metrics, with the
 * counter, up-down counter and gauge kinds, are compiled in; the
 * `metrics_histogram` vector only when the histogram kind is too.
 */

#ifndef MICROTEL_LEAF_TEST_METRICS_VECTORS_H
#define MICROTEL_LEAF_TEST_METRICS_VECTORS_H

#include "microtel/leaf.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** Number of metrics vectors. */
size_t microtel_leaf_test_metrics_vector_count(void);

/** Name of metrics vector `index`; also the stem of its golden file. */
const char* microtel_leaf_test_metrics_vector_name(size_t index);

/**
 * Builds metrics vector `index` and encodes it into `out`.
 * @return the status of the last microtel_leaf_metrics_encode, or of the
 *         first call that failed unexpectedly
 */
microtel_leaf_status_t microtel_leaf_test_metrics_vector_encode(size_t index,
                                                                uint8_t* out,
                                                                size_t out_size,
                                                                size_t* written);

#ifdef __cplusplus
}
#endif

#endif /* MICROTEL_LEAF_TEST_METRICS_VECTORS_H */
