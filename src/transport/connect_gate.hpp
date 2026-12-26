// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/transport.hpp"

#include <cstddef>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <thread>

namespace microtel::transport
{

/// @brief One connect attempt at a time; callers that arrive during it wait
///        for its result (ICP 0057).
///
/// The exporters share one transport, so their first sends race to connect it.
/// The first caller runs the attempt on its own thread. Each caller that
/// arrives meanwhile gets that attempt's result, success or error, and starts
/// no attempt of its own.
///
/// A waiter gives up after the time an attempt of its own could take:
/// `connect_timeout` plus `tls_handshake_timeout`, from its own options.
/// `Close` releases it at once. It waits on shared state it holds a reference
/// to, not on this object, so nothing it does after waking touches the
/// transport.
///
/// @threadsafety Thread-safe. `Run` blocks, so it must never be called on the
///               I/O thread. `m_mu` is a leaf: it is not held during the
///               attempt or a wait.
class ConnectGate
{
public:
    using Result = microtel::Expected<void, microtel::Error>;

    /// @brief Run @p attempt, or wait for the one already running.
    ///
    /// A call from inside the running attempt (a log sink that calls
    /// `Connect`) fails with "already connecting" rather than wait for itself.
    ///
    /// @param opts    The caller's options; read for its two timeouts.
    /// @param attempt Called at most once, on this thread, with no lock held.
    ///                What it throws reaches this caller; waiters get an error.
    [[nodiscard]] Result Run(const internal::ConnectOptions& opts,
                             const std::function<Result()>& attempt);

    /// @brief Release every waiter with "transport is closed", and refuse
    ///        every later caller. An attempt already running is not
    ///        interrupted. Idempotent.
    void Close() noexcept;

    /// @brief How many callers have joined the running attempt, for tests that
    ///        must wait for one rather than sleep.
    [[nodiscard]] std::size_t WaitersForTesting() const;

private:
    /// Empty when `Close` ended the wait. The waiter then builds the error, so
    /// that `Close` allocates nothing.
    using Outcome = std::optional<Result>;

    /// End the running attempt and hand @p result to its waiters.
    void Publish(Result result);

    mutable std::mutex m_mu;
    /// The thread running the attempt; default-constructed when there is none.
    std::thread::id m_connector;
    /// Engaged while an attempt has waiters to answer: from its start until
    /// `Publish` or `Close`, whichever comes first.
    std::optional<std::promise<Outcome>> m_promise;
    std::shared_future<Outcome> m_outcome;
    std::size_t m_waiters = 0;
    bool m_closed = false;
};

}  // namespace microtel::transport
