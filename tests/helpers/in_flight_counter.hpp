// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Counts the requests a `FakeTransport` is holding unanswered.
//
// Wired to `FakeTransport::on_abandon`, which `Send` calls on the codec's
// thread once it has stored a promise it will not fulfil. A test running a
// codec's `SendAll` on another thread waits here to learn how many requests
// the codec put on the wire before it waited for any of them.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace microtel::testing
{

class InFlightCounter
{
public:
    /// @brief One more request is in flight. Call from `on_abandon`.
    void Increment()
    {
        {
            const std::scoped_lock lk{m_mu};
            ++m_count;
        }
        m_cv.notify_all();
    }

    /// @brief Wait until at least @p n requests are in flight, or @p bound passes.
    /// @return the number in flight when the wait ended.
    [[nodiscard]] std::size_t WaitFor(std::size_t n, std::chrono::milliseconds bound)
    {
        std::unique_lock lk{m_mu};
        (void)m_cv.wait_for(lk, bound, [this, n] { return m_count >= n; });
        return m_count;
    }

private:
    std::mutex m_mu;
    std::condition_variable m_cv;
    std::size_t m_count = 0;
};

}  // namespace microtel::testing
