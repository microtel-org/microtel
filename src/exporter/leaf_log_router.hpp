// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/resource.hpp"
#include "microtel/status.hpp"

#include <chrono>
#include <memory>

namespace microtel::exporter
{

/// @brief The log exporter of a Provider with a leaf receiver: sends the
///        Provider's own batches to one exporter and the leaves' to another
///        (ICP 0056).
///
/// The two share no queue and no worker, so the Provider's own logs are
/// exported as they are without a leaf receiver, however many leaves there are
/// and however slowly theirs go.
///
/// A batch is the Provider's own when its Resource **is** the Provider's, by
/// address: a leaf's record always carries a Resource object of its own
/// (ICP 0050 Decision 6), and the log processor puts the Provider's on every
/// other. Without a Resource to compare with, every batch is the Provider's.
///
/// @threadsafety As the two exporters: `Export`, `ForceFlush` and `Shutdown`
///   from any thread.
class LeafLogRouter final : public internal::ILogExporter
{
public:
    /// @brief The leaves' pipeline. The codec is declared first, so it
    ///        outlives the exporter that borrows it.
    struct LeafPipeline
    {
        std::unique_ptr<internal::IWireCodec> codec;
        std::unique_ptr<internal::ILogExporter> exporter;
    };

    /// @param own_resource the Provider's. Shared, not borrowed, so that no
    ///        leaf's Resource can ever be allocated at its address.
    /// @param own exports the Provider's own batches. Non-null.
    /// @param leaves exports the others. Non-null exporter.
    LeafLogRouter(std::shared_ptr<const Resource> own_resource,
                  std::unique_ptr<internal::ILogExporter> own,
                  LeafPipeline leaves) noexcept;

    [[nodiscard]] internal::ExportResult Export(internal::LogBatchHandle&& batch) noexcept override;

    /// @brief Flush the Provider's own logs, then the leaves', under one
    ///        @p timeout, and return the worse outcome.
    [[nodiscard]] Status ForceFlush(std::chrono::milliseconds timeout) noexcept override;

    /// @brief Shut down the Provider's own pipeline, then the leaves', under
    ///        one @p timeout, and return the worse outcome. The leaves' is
    ///        always told to stop, even with no time left to wait for it.
    [[nodiscard]] Status Shutdown(std::chrono::milliseconds timeout) noexcept override;

private:
    std::shared_ptr<const Resource> m_own_resource;
    std::unique_ptr<internal::ILogExporter> m_own;
    LeafPipeline m_leaves;
};

}  // namespace microtel::exporter
