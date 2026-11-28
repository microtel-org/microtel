// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"
#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_blocking_exporter.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <vector>

namespace microtel::testing
{

/// @brief The sizes of the batches an exporter has received, in order, for a
///        test to wait on from its own thread.
///
/// A batch processor's worker calls `Export`, so a test that reads what it
/// exported without a `ForceFlush` — which wakes the worker itself, and so
/// would hide whether anything else did — needs the reads synchronised.
/// Thread-safe.
class ExportedBatches
{
public:
    /// @brief Note one batch of @p records records.
    void Record(std::size_t records) noexcept
    {
        const std::scoped_lock lock{m_mu};
        m_sizes.push_back(records);
        m_cv.notify_all();
    }

    /// @brief Wait until at least @p count batches have arrived.
    /// @return `false` if they did not within @p timeout.
    [[nodiscard]] bool WaitFor(std::size_t count, std::chrono::milliseconds timeout) noexcept
    {
        std::unique_lock lock{m_mu};
        return m_cv.wait_for(lock, timeout, [this, count] { return m_sizes.size() >= count; });
    }

    /// @brief A copy of the sizes so far.
    [[nodiscard]] std::vector<std::size_t> Sizes() const
    {
        const std::scoped_lock lock{m_mu};
        return m_sizes;
    }

private:
    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    std::vector<std::size_t> m_sizes;
};

/// @brief Fake `IExporter` that notes each batch's span count. When `gate` is
///        set, `Export` first parks on it, as `FakeBlockingExporter` does.
class FakeCountingExporter : public internal::IExporter
{
public:
    ExportedBatches batches;
    /// Non-owning; `nullptr` for no gate.
    ExportGate* gate = nullptr;

    [[nodiscard]] internal::ExportResult Export(internal::BatchHandle&& batch) noexcept override
    {
        if (gate != nullptr)
        {
            gate->Enter();
        }
        batches.Record(batch.Spans().size());
        return internal::ExportResult::Success;
    }

    [[nodiscard]] microtel::Status ForceFlush(
        std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return microtel::Status::Completed;
    }

    [[nodiscard]] microtel::Status Shutdown(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return microtel::Status::Completed;
    }
};

/// @brief Fake `ILogExporter` that notes each batch's record count, with the
///        same optional gate as `FakeCountingExporter`.
class FakeCountingLogExporter : public internal::ILogExporter
{
public:
    ExportedBatches batches;
    /// Non-owning; `nullptr` for no gate.
    ExportGate* gate = nullptr;

    [[nodiscard]] internal::ExportResult Export(internal::LogBatchHandle&& batch) noexcept override
    {
        if (gate != nullptr)
        {
            gate->Enter();
        }
        batches.Record(batch.Records().size());
        return internal::ExportResult::Success;
    }

    [[nodiscard]] microtel::Status ForceFlush(
        std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return microtel::Status::Completed;
    }

    [[nodiscard]] microtel::Status Shutdown(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return microtel::Status::Completed;
    }
};

}  // namespace microtel::testing
