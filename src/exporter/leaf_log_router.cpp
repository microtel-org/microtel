// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/leaf_log_router.hpp"

#include "common/deadline.hpp"
#include "common/lifecycle.hpp"

#include <chrono>
#include <memory>
#include <utility>

namespace microtel::exporter
{

LeafLogRouter::LeafLogRouter(std::shared_ptr<const Resource> own_resource,
                             std::unique_ptr<internal::ILogExporter> own,
                             LeafPipeline leaves) noexcept
    : m_own_resource(std::move(own_resource)), m_own(std::move(own)), m_leaves(std::move(leaves))
{
}

internal::ExportResult LeafLogRouter::Export(internal::LogBatchHandle&& batch) noexcept
{
    const bool own = m_own_resource == nullptr || &batch.ResourceRef() == m_own_resource.get();
    return (own ? m_own : m_leaves.exporter)->Export(std::move(batch));
}

Status LeafLogRouter::ForceFlush(std::chrono::milliseconds timeout) noexcept
{
    const auto deadline = common::DeadlineAfter<std::chrono::steady_clock>(timeout);
    const Status own = m_own->ForceFlush(timeout);
    return common::WorseOf(own, m_leaves.exporter->ForceFlush(common::Remaining(deadline)));
}

Status LeafLogRouter::Shutdown(std::chrono::milliseconds timeout) noexcept
{
    const auto deadline = common::DeadlineAfter<std::chrono::steady_clock>(timeout);
    const Status own = m_own->Shutdown(timeout);
    return common::WorseOf(own, m_leaves.exporter->Shutdown(common::Remaining(deadline)));
}

}  // namespace microtel::exporter
