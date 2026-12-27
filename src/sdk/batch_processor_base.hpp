// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/sdk_builder.hpp"  // BatchOptions
#include "microtel/status.hpp"

#include "common/deadline.hpp"
#include "sdk/fork_aware.hpp"
#include "sdk/ring_queue.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace microtel::sdk
{

/// @brief The worker lifecycle `BatchSpanProcessor` and
///        `BatchLogRecordProcessor` share.
///
/// Owns the queue, its lock, the worker thread, and everything that drives the
/// worker: the drain trigger (`schedule_delay`, a full batch, `ForceFlush`,
/// `Shutdown`), the flush bookkeeping, and the bounded `Shutdown`. The derived
/// processor owns the enqueue path — what it admits and what it drops — and
/// what a drained batch turns into.
///
/// It is a CRTP base, so the worker reaches the derived processor without a
/// virtual call. `Derived` befriends the base and provides:
///
/// ```cpp
/// // Worker thread, no lock held.
/// void ExportBatch(std::vector<Item> batch) noexcept;
/// // What one queued item charges against m_queue_bytes; 0 when the
/// // processor keeps no byte budget.
/// static std::size_t BytesOf(const Item& item) noexcept;
/// ```
///
/// and must keep two rules, because the worker calls back into it:
///
/// - its constructor calls `StartWorker()` last, once every member the worker
///   touches is built;
/// - its destructor calls `ShutdownAndJoinWorker()` first, before any of those
///   members is destroyed.
///
/// **Locks** (`docs/threading-model.md` §4). `m_mu` guards the queue, the
/// shutdown flag, the flush bookkeeping and `m_opts`; every read of `m_opts`
/// is inside it, because `SetOptions` writes it while the worker runs.
/// `m_done_mu` guards only the worker-exited flag. Neither is held across a
/// call out, and no thread holds both.
///
/// @tparam Derived the processor; `final`.
/// @tparam Interface the processor interface it realises, whose `ForceFlush`
///         and `Shutdown` this base overrides.
/// @tparam Item one queued record, as the derived processor stores it.
///
/// @threadsafety `ForceFlush`, `Shutdown` and `SetOptions` are thread-safe.
///               `JoinWorker` is not thread-safe with itself, nor with the
///               destructor.
template <typename Derived, typename Interface, typename Item>
class BatchProcessorBase : public Interface, private ForkClosable
{
public:
    ~BatchProcessorBase() noexcept override = default;

    BatchProcessorBase(const BatchProcessorBase&) = delete;
    BatchProcessorBase& operator=(const BatchProcessorBase&) = delete;
    BatchProcessorBase(BatchProcessorBase&&) = delete;
    BatchProcessorBase& operator=(BatchProcessorBase&&) = delete;

    /// @brief Wait until every record queued before the call has been handed
    ///        to the exporter, or for @p timeout.
    /// @return `Completed`, `TimedOut`, or `AlreadyShutDown` after `Shutdown`.
    [[nodiscard]] microtel::Status ForceFlush(std::chrono::milliseconds timeout) noexcept override
    {
        std::unique_lock lock{m_mu};
        if (m_shutdown)
        {
            return microtel::Status::AlreadyShutDown;
        }
        const std::size_t target = ++m_flush_seq;
        m_cv.notify_one();
        const bool done = m_flush_cv.wait_until(
            lock, Deadline(timeout), [this, target] { return m_flush_done_seq >= target; });
        return done ? microtel::Status::Completed : microtel::Status::TimedOut;
    }

    /// @brief Stop accepting records, drain the queue, and wait up to
    ///        @p timeout for the worker to exit.
    ///
    /// The timeout bounds how long the caller waits, and the status says
    /// whether the worker finished in it. A worker still inside the exporter
    /// when the timeout runs out is left running, and `TimedOut` is returned;
    /// it is joined later, by `JoinWorker` or the destructor, never detached.
    /// A zero timeout always returns `TimedOut`: the worker exits only after
    /// this signals it, so no wait at all cannot see it finish.
    ///
    /// @return `Completed` if the worker exited in time, `TimedOut` if not,
    ///         `AlreadyShutDown` on every call after the first.
    [[nodiscard]] microtel::Status Shutdown(std::chrono::milliseconds timeout) noexcept override
    {
        {
            const std::scoped_lock lock{m_mu};
            if (m_shutdown)
            {
                return microtel::Status::AlreadyShutDown;
            }
            m_shutdown = true;
            m_cv.notify_one();
        }
        return WaitForWorkerExit(timeout) ? microtel::Status::Completed
                                          : microtel::Status::TimedOut;
    }

    /// @brief Retune the batching knobs while the processor runs (ICP 0026).
    ///
    /// Takes `m_mu`, assigns `m_opts`, notifies the worker. The notify is not
    /// only politeness: it makes the worker re-evaluate its predicate against
    /// the **new** `max_export_batch_size`, which can drain immediately if the
    /// queue already exceeds it. A shortened `schedule_delay` still costs at
    /// most one old-length tick, because the wait fixed its deadline at
    /// entry and a notify whose predicate is false does not shorten it.
    ///
    /// After `Shutdown` this does nothing.
    ///
    /// Only `BatchOptions` is retunable. A derived processor's other budgets —
    /// the span processor's `MemoryLimitOptions` caps — are not touched.
    ///
    /// Validation belongs to the caller — `SdkProvider::SetBatchOptions`
    /// rejects an incoherent `opts` before reaching this.
    ///
    /// @param opts borrowed; copied under the lock. Not retained.
    ///
    /// @threadsafety Thread-safe.
    void SetOptions(const BatchOptions& opts) noexcept
    {
        const std::scoped_lock lock{m_mu};
        if (m_shutdown)
        {
            return;
        }
        m_opts = opts;
        m_cv.notify_one();
    }

    /// @brief Block until the worker thread has exited, without a timeout.
    ///
    /// `Shutdown` waits for the worker only up to its timeout, so its worker
    /// may still be inside the exporter when it returns. The processor is
    /// shared with tracers or loggers and may outlive the exporter (issues
    /// #285, #417), so `~SdkProvider` calls this after `Shutdown` and before
    /// the exporter is destroyed.
    ///
    /// @pre `Shutdown` has been called, or this blocks until someone calls it.
    /// @threadsafety Not thread-safe with itself, nor with the destructor.
    void JoinWorker() noexcept
    {
        if (m_worker.joinable())
        {
            m_worker.join();
        }
    }

protected:
    /// The batch one wake of the worker collects.
    struct WakeResult
    {
        std::vector<Item> batch;
        bool done = false;
        std::size_t pending_flush_seq{0};
    };

    /// @brief Start the worker. The derived constructor's last statement.
    void StartWorker() noexcept
    {
        m_worker = std::thread([this] { WorkerLoop(); });
        RegisterForkClosable(*this);
    }

    /// @brief `Shutdown` with the destructor's timeout, then `JoinWorker`.
    ///        The derived destructor's first statement.
    ///
    /// The join is unbounded. Detaching instead would leave the worker running
    /// against a destroyed processor; a worker wedged in the exporter blocks
    /// the destructor until the exporter returns.
    void ShutdownAndJoinWorker() noexcept
    {
        DeregisterForkClosable(*this);
        (void)Shutdown(kDestructorShutdownTimeout);
        JoinWorker();
    }

    /// @brief Whether the push just made filled a batch: the queue is now
    ///        exactly `max_export_batch_size` long. Call with `m_mu` held,
    ///        after a push; if it is true, call `WakeWorker` once `m_mu` is
    ///        released.
    ///
    /// Only that crossing needs a wake. The worker sleeps only after it has
    /// seen, under `m_mu`, a queue shorter than a batch, and a push adds one
    /// record, so a queue that reaches a batch while it sleeps passes through
    /// exactly this length. Two other ways change its predicate, and both
    /// wake it themselves: `SetOptions`, which can shrink the batch below the
    /// queue's length (ICP 0026), and `ForceFlush`. A worker that is
    /// exporting when the crossing happens re-checks its predicate before it
    /// next sleeps, so a wake that finds it busy loses nothing.
    [[nodiscard]] bool BatchJustFilledLocked() const noexcept
    {
        return m_queue.Size() == m_opts.max_export_batch_size;
    }

    /// @brief Wake the worker. Called without `m_mu`, after
    ///        `BatchJustFilledLocked` said so.
    void WakeWorker() noexcept
    {
        m_cv.notify_one();
    }

    /// Guarded by `m_mu` (ICP 0026). Every read is inside the lock — the
    /// derived enqueue path under its `scoped_lock`, `WaitAndCollect` under the
    /// `unique_lock` — and that is normative: `SetOptions` writes it while the
    /// worker runs. No read may be hoisted into a local that outlives its
    /// critical section, and none into the worker's thread lambda.
    BatchOptions m_opts;
    std::mutex m_mu;
    /// Wakes the worker, its only waiter. `ForceFlush`, `Shutdown` and
    /// `SetOptions` notify it under `m_mu`; the enqueue path, through
    /// `WakeWorker`, after releasing it.
    std::condition_variable m_cv;
    /// Guarded by `m_mu`.
    RingQueue<Item> m_queue;
    /// Summed `Derived::BytesOf` of everything currently in `m_queue`: the
    /// span processor's byte budget, always 0 for a processor without one.
    /// Guarded by `m_mu`. The derived enqueue path adds; `WaitAndCollect`
    /// subtracts as it drains.
    std::uint64_t m_queue_bytes{0};
    /// Guarded by `m_mu`. Set once, by `Shutdown`.
    bool m_shutdown{false};

private:
    friend Derived;

    /// How long the destructor's `Shutdown` waits before it joins regardless.
    static constexpr auto kDestructorShutdownTimeout = std::chrono::milliseconds(5000);

    explicit BatchProcessorBase(BatchOptions opts) noexcept : m_opts(opts) {}

    /// @brief @p timeout from now, saturated (issue #572).
    ///
    /// Every timed wait here is a `wait_until` on this rather than a
    /// `wait_for`: libstdc++'s `wait_for` adds its duration to `now()` itself,
    /// unsaturated, so a caller's `milliseconds::max()` wrapped into the past
    /// and the wait returned at once.
    [[nodiscard]] static std::chrono::steady_clock::time_point Deadline(
        std::chrono::milliseconds timeout) noexcept
    {
        return common::DeadlineAfter<std::chrono::steady_clock>(timeout);
    }

    /// @brief Refuse every later record, in a forked child (issue #666).
    ///
    /// Another thread of the parent may have held `m_mu` at the fork, and no
    /// thread of the child will ever release it. So it is not locked but made
    /// anew. A record that arrives then drops as `PostShutdown` instead of
    /// blocking for ever, and so does a span that ends only because its handle
    /// is released. What the lock guards, which may be half changed, is not
    /// looked at again: every entry point reads `m_shutdown` first.
    ///
    /// The forking thread cannot hold `m_mu` itself: no application code runs
    /// under it, so none can fork there.
    void CloseInForkedChild() noexcept override
    {
        std::construct_at(&m_mu);
        m_shutdown = true;
    }

    [[nodiscard]] Derived& Self() noexcept
    {
        return static_cast<Derived&>(*this);
    }

    WakeResult WaitAndCollect() noexcept
    {
        std::unique_lock<std::mutex> lock{m_mu};
        m_cv.wait_until(lock,
                        Deadline(m_opts.schedule_delay),
                        [this]
                        {
                            return m_shutdown || m_flush_seq > m_flush_done_seq ||
                                   m_queue.Size() >= m_opts.max_export_batch_size;
                        });

        const std::size_t count =
            std::min(m_queue.Size(), static_cast<std::size_t>(m_opts.max_export_batch_size));
        std::vector<Item> batch;
        batch.reserve(count);
        for (std::size_t i = 0; i < count; ++i)
        {
            m_queue_bytes -= Derived::BytesOf(m_queue.Front());
            m_queue.PopFrontInto(batch);
        }

        std::size_t pending_flush_seq = 0;
        if (m_flush_seq > m_flush_done_seq && m_queue.Empty())
        {
            pending_flush_seq = m_flush_seq;
        }

        return {
            .batch = std::move(batch),
            .done = m_shutdown && m_queue.Empty(),
            .pending_flush_seq = pending_flush_seq,
        };
    }

    void WorkerLoop() noexcept
    {
        while (true)
        {
            auto [batch, done, pending_flush_seq] = WaitAndCollect();
            if (!batch.empty())
            {
                Self().ExportBatch(std::move(batch));
            }
            if (pending_flush_seq > 0)
            {
                const std::scoped_lock lock{m_mu};
                m_flush_done_seq = pending_flush_seq;
                m_flush_cv.notify_all();
            }
            if (done)
            {
                break;
            }
        }
        // The worker's last act. Notified under the lock, so a `Shutdown` that
        // sees `m_done` cannot race the notify; `JoinWorker` then returns at
        // once, the thread having nothing left to do.
        const std::scoped_lock lock{m_done_mu};
        m_done = true;
        m_done_cv.notify_all();
    }

    /// @brief Wait up to @p timeout for the worker to leave `WorkerLoop`, and
    ///        join it if it did.
    /// @return whether it exited in time.
    [[nodiscard]] bool WaitForWorkerExit(std::chrono::milliseconds timeout) noexcept
    {
        // No budget, no wait: ICP 0041 hands a stage 0 ms once the provider's
        // deadline has passed. The worker exits only after Shutdown signals
        // it, so a zero-length wait could see it finish only by winning a
        // race; report TimedOut every time instead, as the old deadline check
        // did, and leave the join to JoinWorker.
        if (timeout <= std::chrono::milliseconds::zero())
        {
            return false;
        }
        // Wait for the worker to publish its exit, bounded by the caller's
        // timeout. This used to check the deadline and then call a bare
        // join(), so a worker stalled in a slow exporter hung Shutdown -- and
        // through it Provider::Shutdown -- and still reported Completed.
        const bool exited_in_time = [&]
        {
            std::unique_lock lock{m_done_mu};
            return m_done_cv.wait_until(lock, Deadline(timeout), [this] { return m_done; });
        }();

        // Not detached on a timeout: the worker touches members of `this`, so
        // detaching a thread that has not finished would leave it running
        // against a destroyed processor. The timeout governs how long the
        // caller waits before being told the truth, not whether the join
        // happens -- JoinWorker or the destructor joins it later.
        if (exited_in_time)
        {
            JoinWorker();
        }
        return exited_in_time;
    }

    /// Guarded by `m_mu`.
    std::size_t m_flush_seq{0};
    /// Guarded by `m_mu`.
    std::size_t m_flush_done_seq{0};
    /// Notified under `m_mu` once a flush's records have been exported.
    std::condition_variable m_flush_cv;

    /// Guards `m_done`, the worker-exited flag `Shutdown` waits on. A leaf:
    /// held for the flag's read or write, never with `m_mu`.
    std::mutex m_done_mu;
    std::condition_variable m_done_cv;
    bool m_done{false};

    std::thread m_worker;
};

}  // namespace microtel::sdk
