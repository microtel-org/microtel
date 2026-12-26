// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/error.hpp"
#include "microtel/expected.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <thread>

namespace microtel::transport
{

/// @brief The sum of @p timeouts, saturated at `milliseconds::max()`. A
///        negative one counts as zero.
///
/// For a transport's worst-case connect time, whose parts may each be a
/// caller's "wait forever".
[[nodiscard]] std::chrono::milliseconds SumTimeouts(
    std::initializer_list<std::chrono::milliseconds> timeouts) noexcept;

/// @brief One connect attempt at a time; callers that arrive during it wait
///        for its result (ICP 0057).
///
/// The exporters share one transport, so their first sends race to connect it.
/// The first caller runs the attempt on its own thread. Each caller that
/// arrives meanwhile gets that attempt's result, success or error, and starts
/// no attempt of its own.
///
/// A waiter gives up after a bound it passes in, and `Close` releases it at
/// once. It waits on shared state it holds a reference to, not on this object,
/// so nothing it does after waking touches the transport.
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
    /// @param max_wait How long to wait for another caller's attempt: the
    ///                 longest an attempt with this caller's options can take.
    ///                 Not applied to @p attempt itself.
    /// @param attempt  Called at most once, on this thread, with no lock held.
    ///                 What it throws reaches this caller; waiters get an
    ///                 error, and the next caller can connect.
    [[nodiscard]] Result Run(std::chrono::milliseconds max_wait,
                             const std::function<Result()>& attempt);

    /// @brief Release every waiter with "transport is closed", and refuse
    ///        every later caller. An attempt already running is not
    ///        interrupted. Idempotent.
    void Close() noexcept;

    /// @brief How many callers have joined the running attempt, for tests that
    ///        must wait for one rather than sleep.
    [[nodiscard]] std::size_t WaitersForTesting() const;

private:
    enum class End : std::uint8_t
    {
        Returned,  ///< The attempt returned: `Outcome::error`, or success.
        Threw,     ///< The attempt was unwound.
        Closed,    ///< `Close` ended the wait.
    };

    /// What a waiter wakes to. It builds the error for `Threw` and `Closed`
    /// itself, so that publishing either allocates nothing. An `Error`, not a
    /// `Result`: `tl::expected` terminates if copying its error throws.
    struct Outcome
    {
        End end = End::Returned;
        std::optional<microtel::Error> error;
    };

    [[nodiscard]] static Result Await(const std::shared_future<Outcome>& running,
                                      std::chrono::milliseconds max_wait);

    /// End the running attempt and hand @p outcome to its waiters.
    void Publish(Outcome outcome) noexcept;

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
