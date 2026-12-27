// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/error.hpp"
#include "microtel/internal/clock.hpp"
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/exporter.hpp"
#include "microtel/provider.hpp"
#include "microtel/status.hpp"

#include "common/deadline.hpp"
#include "exporter/flush_tracker.hpp"
#include "exporter/retry_engine.hpp"
#include "exporter/retry_policy.hpp"
#include "exporter/transport_shutdown.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace microtel::exporter
{

/// @brief The export pipeline `OtlpExporter`, `OtlpMetricExporter`,
///        `OtlpLogExporter` and `OtlpLeafLogExporter` share.
///
/// Owns the batch queue, its lock and condition variables, the flush tracker,
/// the retry engine, the shutdown flag and the worker thread, and implements
/// everything that drives them: `Export`, `ForceFlush`, `Shutdown`, the
/// worker loop and its drain, and the drop and drain-failure accounting. The
/// derived exporter owns what a drained batch turns into on the wire.
///
/// It is a CRTP base, so the worker reaches the derived exporter without a
/// virtual call. `Derived` befriends the base and provides:
///
/// ```cpp
/// // Worker thread, no lock held. Appends one entry per batch, in order:
/// // whether it was exported. May throw; DrainQueue counts the loss.
/// void ProcessBatches(std::vector<Handle>& batches, std::vector<bool>& delivered);
/// // The records in one batch, for drop accounting.
/// static std::size_t ItemCount(const Handle& batch) noexcept;
/// // The queue bound in batches; read under m_mu.
/// std::size_t MaxQueueSize() const noexcept;
/// // Called by Shutdown when its drain wait expires; may be empty.
/// const std::function<void()>& OnShutdownTimeout() const noexcept;
/// ```
///
/// and may hide these defaults, which the trace exporter does for its span
/// budget and its queue-depth gauge:
///
/// ```cpp
/// // Under m_mu: a further admission bound, past MaxQueueSize.
/// static bool AdmitsLocked(std::uint64_t items) noexcept;   // true
/// // Under m_mu: a batch of `items` records was queued.
/// static void OnQueuedLocked(std::uint64_t items) noexcept; // nothing
/// // Under m_mu: the whole queue was taken by the worker.
/// static void OnDrainedLocked() noexcept;                   // nothing
/// // Whether this exporter publishes IDiagnosticsSink::SetQueueDepth.
/// static constexpr bool kPublishesQueueDepth = false;
/// ```
///
/// Only the trace exporter publishes the queue depth: one sink serves all
/// three signals, and `queue_depth_now` is the trace queue's.
///
/// It keeps two rules, because the worker calls back into the derived
/// exporter:
///
/// - the derived constructor calls `StartWorker()` last, once every member
///   the worker touches is built;
/// - the derived destructor calls `ShutdownAndJoinWorker()` first, before any
///   of those members is destroyed.
///
/// **Locks** (`docs/threading-model.md` §4). `m_mu` guards the queue and the
/// flush tracker. `DrainQueue` releases it before `ProcessBatches`, so the
/// worker never holds it across a call out.
///
/// **Wakes.** Two condition variables, so that a wake meant for one waiter
/// cannot land on the other. `m_work_cv` wakes the worker when the queue goes
/// from empty to non-empty and on `Shutdown`, notified after `m_mu` is
/// released. `m_flush_cv` wakes `ForceFlush` and `Shutdown` after each
/// drained round and when the worker exits.
///
/// @tparam Derived the exporter; `final`.
/// @tparam Interface the exporter interface it realises, whose `Export`,
///         `ForceFlush` and `Shutdown` this base overrides.
/// @tparam Handle one queued batch.
///
/// @threadsafety `Export` is thread-safe. `ForceFlush` and `Shutdown` are
///   caller-thread-safe and idempotent.
template <typename Derived, typename Interface, typename Handle>
class OtlpExporterBase : public Interface
{
public:
    ~OtlpExporterBase() noexcept override = default;

    OtlpExporterBase(const OtlpExporterBase&) = delete;
    OtlpExporterBase& operator=(const OtlpExporterBase&) = delete;
    OtlpExporterBase(OtlpExporterBase&&) = delete;
    OtlpExporterBase& operator=(OtlpExporterBase&&) = delete;

    /// @brief Register once during pipeline assembly, before Shutdown.
    /// @param close borrowed from the provider until the worker exits.
    void RegisterTransportWorker(TransportShutdown& close) noexcept
    {
        close.RegisterWorker();
        m_transport_shutdown = &close;
    }

    /// @brief Enqueue a batch for export. Non-blocking.
    ///
    /// @return `AlreadyShutDown` if `Shutdown` has been called, `Dropped` if
    ///         the queue is at capacity, otherwise `Success`.
    [[nodiscard]] internal::ExportResult Export(Handle&& batch) noexcept override
    {
        bool wake = false;
        const internal::ExportResult result = [this, &batch, &wake]
        {
            const std::scoped_lock lock{m_mu};
            const bool was_empty = m_queue.empty();
            const internal::ExportResult queued = EnqueueLocked(std::move(batch));
            wake = was_empty && queued == internal::ExportResult::Success;
            return queued;
        }();
        if (wake)
        {
            WakeWorker();
        }
        return result;
    }

    /// @brief Wait up to @p timeout for every batch accepted before the call.
    ///
    /// Waits for those batches, not for an empty queue: under sustained load
    /// the queue never empties (ICP 0041, #484).
    [[nodiscard]] microtel::Status ForceFlush(std::chrono::milliseconds timeout) noexcept override
    {
        std::unique_lock lock{m_mu};
        return m_flush.Wait(lock, m_flush_cv, timeout);
    }

    /// @brief Stop accepting batches and wait up to @p timeout for the worker.
    ///
    /// Wake the worker and interrupt retry backoff. On expiry, run the
    /// cancellation hook once and leave the join to the derived destructor.
    /// A failure in the flush range still takes precedence over a timeout.
    /// Subsequent calls return `AlreadyShutDown`.
    [[nodiscard]] microtel::Status Shutdown(std::chrono::milliseconds timeout) noexcept override
    {
        const auto deadline = common::DeadlineAfter<std::chrono::steady_clock>(timeout);
        microtel::Status status;
        {
            std::unique_lock lock{m_mu};
            if (m_shutdown.exchange(true, std::memory_order_relaxed))
            {
                return microtel::Status::AlreadyShutDown;
            }
            // Register before unlocking so overlapping flushes cannot consume
            // failures in our range. No more admissions: exit covers the drain.
            const FlushTracker::Waiter waiter{m_flush};
            lock.unlock();
            WakeWorker();
            m_retry.Abort();
            lock.lock();
            const bool exited =
                timeout > std::chrono::milliseconds::zero() &&
                m_flush_cv.wait_until(lock, deadline, [this] { return m_worker_done; });
            status = waiter.StatusOf(exited);
            if (!exited)
            {
                m_shutdown_timed_out.store(true);
            }
        }
        if (ShutdownTimedOut())
        {
            if (const auto& on_timeout = Self().OnShutdownTimeout(); on_timeout)
            {
                on_timeout();
            }
        }
        else
        {
            m_worker.join();
        }
        return status;
    }

    /// @brief A snapshot of the flush accounting, for tests that must wait on
    ///        it rather than sleep. Production code never reads it.
    struct FlushProgress
    {
        std::uint64_t processed = 0;  ///< batches processed so far
        std::size_t waiting = 0;      ///< flushes waiting now
    };

    /// @threadsafety Thread-safe; takes `m_mu`.
    [[nodiscard]] FlushProgress FlushProgressForTesting() noexcept
    {
        const std::scoped_lock lock{m_mu};
        return FlushProgress{.processed = m_flush.Processed(), .waiting = m_flush.Waiting()};
    }

protected:
    /// @param retry_policy copied into the retry engine.
    /// @param diag non-owning diagnostics sink, or `nullptr` to disable drop
    ///        and batch accounting. Borrowed for the exporter's lifetime.
    /// @param clock non-owning steady clock for the retry budget, or `nullptr`
    ///        for `std::chrono::steady_clock`. Borrowed, as `diag` is.
    OtlpExporterBase(const RetryPolicyConfig& retry_policy,
                     internal::IDiagnosticsSink* diag,
                     internal::ISteadyClock* clock) noexcept
        : m_diag(diag), m_retry(retry_policy, diag, clock)
    {
    }

    /// @brief Start the worker. The derived constructor's last step.
    void StartWorker() noexcept
    {
        m_worker = std::thread([this] { WorkerLoop(); });
    }

    /// @brief The implicit shutdown. The derived destructor's first step.
    void ShutdownAndJoinWorker() noexcept
    {
        (void)OtlpExporterBase::Shutdown(kDestructorShutdownTimeout);
        // A timed-out worker still borrows the derived exporter and its codec.
        if (m_worker.joinable())
        {
            m_worker.join();
        }
    }

    /// @brief Queue every batch of @p batches under one lock, so the worker
    ///        cannot wake between two of them and send the first alone
    ///        (`docs/leaf-concentrator-design.md` §3.6.1). A batch that cannot
    ///        be queued is counted, as `Export` counts it.
    void EnqueueGroup(std::vector<Handle>&& batches) noexcept
    {
        std::vector<Handle> group = std::move(batches);
        bool queued = false;
        bool was_empty = false;
        {
            const std::scoped_lock lock{m_mu};
            was_empty = m_queue.empty();
            for (auto& batch : group)
            {
                queued =
                    (EnqueueLocked(std::move(batch)) == internal::ExportResult::Success) || queued;
            }
        }
        if (was_empty && queued)
        {
            WakeWorker();
        }
    }

    /// @brief Whether a `Shutdown` stopped waiting for the queue: a worker
    ///        that sends one request after another sends no further one.
    [[nodiscard]] bool ShutdownTimedOut() const noexcept
    {
        return m_shutdown_timed_out.load();
    }

    /// @brief Retry loop and final-outcome accounting, for `ProcessBatches`.
    [[nodiscard]] RetryEngine& Retry() noexcept
    {
        return m_retry;
    }

    /// @brief Default: no admission bound past `MaxQueueSize`.
    [[nodiscard]] static bool AdmitsLocked(std::uint64_t /*items*/) noexcept
    {
        return true;
    }

    /// @brief Default: nothing to track per queued batch.
    static void OnQueuedLocked(std::uint64_t /*items*/) noexcept {}

    /// @brief Default: nothing to reset when the queue is taken.
    static void OnDrainedLocked() noexcept {}

    /// @brief Default: the queue depth is not published.
    static constexpr bool kPublishesQueueDepth = false;

private:
    /// @brief How long the destructor waits for the worker to drain.
    static constexpr std::chrono::seconds kDestructorShutdownTimeout{5};

    [[nodiscard]] Derived& Self() noexcept
    {
        return static_cast<Derived&>(*this);
    }

    /// @brief Queue one batch, or count why not. Caller must hold `m_mu`.
    [[nodiscard]] internal::ExportResult EnqueueLocked(Handle&& batch) noexcept
    {
        // Read before the move: a rejected batch is still counted in records,
        // and after `push_back` consumes it there is nothing left to count.
        const auto items = static_cast<std::uint64_t>(Derived::ItemCount(batch));
        if (m_shutdown.load(std::memory_order_relaxed))
        {
            RecordDropped(DropReason::PostShutdown, items);
            return internal::ExportResult::AlreadyShutDown;
        }
        if (m_queue.size() >= Self().MaxQueueSize() || !Self().AdmitsLocked(items))
        {
            RecordDropped(DropReason::QueueFull, items);
            return internal::ExportResult::Dropped;
        }
        try
        {
            m_queue.push_back(std::move(batch));
        }
        // std::exception, not std::bad_alloc: push_back can also throw
        // std::length_error, and Export is noexcept, so anything that escapes
        // terminates the host process rather than dropping one batch.
        catch (const std::exception&)
        {
            // Same loss as a full queue from the caller's side: the batch
            // never entered the pipeline because it would not fit.
            RecordDropped(DropReason::QueueFull, items);
            return internal::ExportResult::Dropped;
        }
        Self().OnQueuedLocked(items);
        m_flush.Accept();
        PublishQueueDepth();
        return internal::ExportResult::Success;
    }

    /// @brief Wake the worker. Called without `m_mu`, once the queue has gone
    ///        from empty to non-empty, or `m_shutdown` has been set, under it.
    ///
    /// Only those two need a wake. The worker sleeps only after it has seen,
    /// under `m_mu`, an empty queue and no shutdown. A batch queued while it
    /// is draining is found by `DrainQueue`'s own loop, so a wake that finds
    /// the worker busy loses nothing.
    void WakeWorker() noexcept
    {
        m_work_cv.notify_one();
    }

    void WorkerLoop() noexcept
    {
        while (true)
        {
            std::unique_lock lock{m_mu};
            m_work_cv.wait(
                lock,
                [this] { return !m_queue.empty() || m_shutdown.load(std::memory_order_relaxed); });

            DrainQueue(lock);

            if (m_shutdown.load(std::memory_order_relaxed))
            {
                break;
            }
        }
        // Registration precedes Shutdown, observed under m_mu above. A late
        // worker may close the transport here, so hold no exporter lock.
        if (m_transport_shutdown != nullptr)
        {
            m_transport_shutdown->WorkerDone();
        }
        const std::scoped_lock lock{m_mu};
        m_worker_done = true;
        m_flush_cv.notify_all();
    }

    /// @brief Drain until the queue is empty. Caller holds @p lock.
    ///
    /// The lock is released while `ProcessBatches` runs, so `Export` can
    /// enqueue more batches mid-drain. Each round reports its outcomes to
    /// `m_flush`, which is what a flush waits on: the batches queued before
    /// it, not an empty queue (ICP 0041).
    ///
    /// A round takes the whole queue by swapping it with `m_drain`. The lock
    /// is held for the swap, not for a move per batch, and neither buffer is
    /// reallocated once both have grown to the deepest queue seen.
    void DrainQueue(std::unique_lock<std::mutex>& lock) noexcept
    {
        while (!m_queue.empty())
        {
            m_drain.swap(m_queue);
            Self().OnDrainedLocked();
            lock.unlock();
            const std::size_t count = m_drain.size();
            ProcessDrained();
            lock.lock();
            m_flush.Complete(count, m_delivered);
            m_flush_cv.notify_all();
            PublishQueueDepth();
        }
    }

    /// @brief One round's `ProcessBatches`, over `m_drain` into
    ///        `m_delivered`. Worker thread, no lock held. Leaves `m_drain`
    ///        empty: its batches are destroyed here, not under `m_mu`.
    void ProcessDrained() noexcept
    {
        m_delivered.clear();
        try
        {
            Self().ProcessBatches(m_drain, m_delivered);
        }
        // The batches are gone either way — the worker is `noexcept` and
        // there is nowhere to put them — but a swallowed failure that
        // nothing counts leaves GetExporterHealth() reporting a clean
        // pipeline, against error-model.md §5.1 (issue #224).
        catch (const std::exception& e)
        {
            RecordDrainFailure(e.what());
        }
        m_drain.clear();
    }

    /// @brief Add @p n to the counter for @p reason. No-op without a sink.
    ///        Lock-free, so it is safe under `m_mu`.
    void RecordDropped(DropReason reason, std::uint64_t n) noexcept
    {
        if (m_diag != nullptr)
        {
            m_diag->RecordDrop(reason, n);
        }
    }

    /// @brief Account for a batch lost to an exception escaping
    ///        `ProcessBatches`. No-op without a sink.
    ///
    /// The worker is `noexcept` and holds nowhere to put the batch, so the
    /// loss is unavoidable — but it is recorded rather than swallowed, which
    /// is what `error-model.md` §5.1 requires of the worker's top-level catch
    /// (issue #224). Counted as a failed batch, not a `DropReason`: no
    /// existing reason names this, and adding one is an ICP
    /// (`docs/interfaces.md` §3.5) — so the failed-batch counter and the last
    /// error carry it, which is what an operator reads out of
    /// `GetExporterHealth()`.
    ///
    /// @param what the exception's `what()`. Borrowed; copied into the error.
    void RecordDrainFailure(std::string_view what) noexcept
    {
        if (m_diag == nullptr)
        {
            return;
        }
        m_diag->RecordBatchFailed(Error{
            .kind = Error::Kind::InternalFailure, .message = std::string{what}, .os_errno = 0});
    }

    /// @brief Publish the current queue depth, if `Derived` does. Caller must
    ///        hold `m_mu`.
    void PublishQueueDepth() noexcept
    {
        if constexpr (Derived::kPublishesQueueDepth)
        {
            if (m_diag != nullptr)
            {
                m_diag->SetQueueDepth(static_cast<std::uint64_t>(m_queue.size()));
            }
        }
    }

    internal::IDiagnosticsSink* m_diag;
    /// @brief Retry loop and final-outcome accounting. Before `m_worker`,
    ///        which uses it from the moment it starts.
    RetryEngine m_retry;

    /// @brief The queued batches, oldest first. Guarded by `m_mu`.
    std::vector<Handle> m_queue;
    /// @brief The round being processed: swapped with `m_queue` under `m_mu`,
    ///        then read and emptied by the worker alone, without it.
    std::vector<Handle> m_drain;
    /// @brief One round's outcomes, one per batch of `m_drain`. Written by
    ///        the worker without `m_mu`; read by `m_flush.Complete` under it.
    std::vector<bool> m_delivered;
    std::mutex m_mu;
    /// @brief Wakes the worker, its only waiter. See `WakeWorker`.
    std::condition_variable m_work_cv;
    /// Wakes flushes after each drain and shutdown on worker exit.
    std::condition_variable m_flush_cv;
    // Both guarded by m_mu. Shutdown waits on exit and tracks batch failures.
    bool m_worker_done = false;
    FlushTracker m_flush;
    std::atomic<bool> m_shutdown{false};
    /// Set by `Shutdown` when its wait for the queue expired.
    std::atomic<bool> m_shutdown_timed_out{false};
    TransportShutdown* m_transport_shutdown = nullptr;
    std::thread m_worker;
};

}  // namespace microtel::exporter
