// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/wire_codec.hpp"
#include "microtel/internal/wire_result.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace microtel::testing
{

/// @brief A scripted codec that records every request and when it was sent.
///
/// - Serves `script` in order, then `fallback`.
/// - `hold_first`: the first `Send` waits until `Release`, so the test can
///   queue batches behind it.
/// - `blackhole`: every `Send` waits out its deadline, or until `Cancel`,
///   which wakes only the `Send` in flight, as a real link's does.
class ScriptedWireCodec final : public internal::IWireCodec
{
public:
    std::deque<internal::WireResult> script;
    internal::WireResult fallback{.success = true};
    bool hold_first = false;
    /// When set, the `Send` of this number (from 1) waits too, until
    /// `ReleaseHeld`.
    std::size_t hold_send = 0;
    /// When set, the `Send` of this number (from 1) takes `slow_for` before
    /// it answers, whatever its deadline.
    std::size_t slow_send = 0;
    std::chrono::milliseconds slow_for{0};
    bool blackhole = false;

    [[nodiscard]] internal::WireResult Send(internal::EncodedPayload&& payload,
                                            std::chrono::milliseconds deadline) override
    {
        const internal::EncodedPayload request = std::move(payload);
        std::unique_lock lock{m_mu};
        const auto bytes = request.Bytes();
        m_sent.emplace_back(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        m_deadlines.push_back(deadline);
        ++m_in_flight;
        m_max_in_flight = std::max(m_max_in_flight, m_in_flight);
        m_cv.notify_all();
        if (hold_first && m_sent.size() == 1)
        {
            m_cv.wait(lock, [this] { return m_released; });
        }
        if (hold_send != 0 && m_sent.size() == hold_send)
        {
            m_cv.wait(lock, [this] { return m_held_released; });
        }
        if (slow_send != 0 && m_sent.size() == slow_send)
        {
            lock.unlock();
            std::this_thread::sleep_for(slow_for);
            lock.lock();
        }
        if (blackhole)
        {
            const std::size_t cancels = m_cancels;
            (void)m_cv.wait_for(lock, deadline, [this, cancels] { return m_cancels > cancels; });
            --m_in_flight;
            return internal::WireResult{.success = false, .retryable = true};
        }
        --m_in_flight;
        if (script.empty())
        {
            return fallback;
        }
        internal::WireResult r = script.front();
        script.pop_front();
        return r;
    }

    void Release()
    {
        const std::scoped_lock lock{m_mu};
        m_released = true;
        m_cv.notify_all();
    }

    void ReleaseHeld()
    {
        const std::scoped_lock lock{m_mu};
        m_held_released = true;
        m_cv.notify_all();
    }

    void Cancel()
    {
        const std::scoped_lock lock{m_mu};
        ++m_cancels;
        m_cv.notify_all();
    }

    [[nodiscard]] bool WaitForSends(std::size_t n)
    {
        std::unique_lock lock{m_mu};
        return m_cv.wait_for(
            lock, std::chrono::seconds(5), [this, n] { return m_sent.size() >= n; });
    }

    [[nodiscard]] std::vector<std::string> Sent() const
    {
        const std::scoped_lock lock{m_mu};
        return m_sent;
    }

    [[nodiscard]] std::vector<std::chrono::milliseconds> Deadlines() const
    {
        const std::scoped_lock lock{m_mu};
        return m_deadlines;
    }

    [[nodiscard]] std::size_t MaxInFlight() const
    {
        const std::scoped_lock lock{m_mu};
        return m_max_in_flight;
    }

private:
    mutable std::mutex m_mu;
    std::condition_variable m_cv;
    std::vector<std::string> m_sent;
    std::vector<std::chrono::milliseconds> m_deadlines;
    std::size_t m_in_flight = 0;
    std::size_t m_max_in_flight = 0;
    std::size_t m_cancels = 0;
    bool m_released = false;
    bool m_held_released = false;
};

}  // namespace microtel::testing
