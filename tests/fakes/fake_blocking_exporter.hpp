// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"
#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/status.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace microtel::testing
{

/// @brief A gate an exporter's `Export` parks on until the test opens it.
///
/// Models an exporter stalled inside `Export` — a slow or wedged backend —
/// so a test can drive a batch processor's `Shutdown` against a worker that
/// does not come back within the timeout. Thread-safe: `Export` runs on the
/// processor's worker, `Release` and `WaitEntered` on the test thread.
class ExportGate
{
public:
    /// @brief Park the caller until `Release` has been called.
    void Enter() noexcept
    {
        std::unique_lock lock{m_mu};
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return m_released; });
    }

    /// @brief Open the gate: every parked and every later `Enter` returns.
    void Release() noexcept
    {
        const std::scoped_lock lock{m_mu};
        m_released = true;
        m_cv.notify_all();
    }

    /// @brief Wait until some caller has reached `Enter`.
    /// @return `false` if none did within @p timeout.
    [[nodiscard]] bool WaitEntered(std::chrono::milliseconds timeout) noexcept
    {
        std::unique_lock lock{m_mu};
        return m_cv.wait_for(lock, timeout, [this] { return m_entered; });
    }

private:
    std::mutex m_mu;
    std::condition_variable m_cv;
    bool m_entered{false};
    bool m_released{false};
};

/// @brief Fake `IExporter` whose `Export` blocks on an `ExportGate`.
class FakeBlockingExporter : public internal::IExporter
{
public:
    ExportGate gate;

    [[nodiscard]] internal::ExportResult Export(internal::BatchHandle&& /*batch*/) noexcept override
    {
        gate.Enter();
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

/// @brief Fake `ILogExporter` whose `Export` blocks on an `ExportGate`.
class FakeBlockingLogExporter : public internal::ILogExporter
{
public:
    ExportGate gate;

    internal::ExportResult Export(internal::LogBatchHandle&& /*batch*/) noexcept override
    {
        gate.Enter();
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
