// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/composite_metric_producer.hpp"

#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/metric_producer.hpp"

#include <vector>

namespace microtel::sdk
{

std::vector<internal::MetricBatchHandle> CompositeMetricProducer::Collect(
    const internal::CollectRequest& request)
{
    std::vector<internal::MetricBatchHandle> handles = m_sdk.Collect(request);
    m_leaves.DrainInto(handles);
    return handles;
}

}  // namespace microtel::sdk
