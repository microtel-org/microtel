// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/transport.hpp"
#include "microtel/status.hpp"

#include "common/deadline.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>

namespace microtel::exporter
{

/// @brief Close the built-in transport once the provider has requested it
/// and everyone has finished using it (#588).
///
/// A user can be inside `ITransport::Connect` or submitting a request, and
/// `Close` tears down the same connection resources. The users are the
/// exporter workers, from construction to their last codec call, and
/// `Provider::Connect` for the length of each call (ICP 0057). If the provider
/// stops waiting for them, the last to leave closes, outside all exporter
/// locks.
///
/// @threadsafety Thread-safe, except `RegisterWorker`, which runs while the
///               pipeline is built. `m_mu` is a leaf: the transport is closed
///               after it is released.
class TransportShutdown final
{
public:
    /// @param transport borrowed from the provider, outlives all users.
    explicit TransportShutdown(internal::ITransport& transport) noexcept : m_transport(transport) {}

    /// @brief Called once per exporter during construction of the pipeline.
    void RegisterWorker() noexcept
    {
        (void)TryEnter();
    }

    /// @brief Become a user of the transport until `Leave`.
    /// @return false once `Close` has been called; do not touch the transport.
    [[nodiscard]] bool TryEnter() noexcept
    {
        const std::scoped_lock lk{m_mu};
        if (m_requested)
        {
            return false;
        }
        ++m_users;
        return true;
    }

    /// @brief The user has made its last call on the transport. Closes it if
    ///        this was the last user and the provider is no longer waiting.
    void Leave() noexcept
    {
        {
            const std::scoped_lock lk{m_mu};
            --m_users;
            if (m_users != 0 || !m_handed_over)
            {
                // Under the lock: once it is released a waiting Close can
                // return, and its caller may destroy this object.
                m_cv.notify_all();
                return;
            }
        }
        (void)m_transport.Close(std::chrono::milliseconds::zero());
    }

    /// @brief The provider's final shutdown stage. Admits no more users, waits
    ///        up to @p timeout for those inside, and closes.
    /// @return `TimedOut` if some are still inside: the last of them closes.
    [[nodiscard]] Status Close(std::chrono::milliseconds timeout) noexcept
    {
        const auto deadline = common::DeadlineAfter<std::chrono::steady_clock>(timeout);
        {
            std::unique_lock lk{m_mu};
            if (m_requested)
            {
                return Status::AlreadyShutDown;
            }
            m_requested = true;
            if (!m_cv.wait_until(lk, deadline, [this] { return m_users == 0; }))
            {
                m_handed_over = true;
                return Status::TimedOut;
            }
        }
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        return m_transport.Close(std::max(left, std::chrono::milliseconds::zero()));
    }

private:
    internal::ITransport& m_transport;
    std::mutex m_mu;
    std::condition_variable m_cv;
    std::size_t m_users = 0;
    bool m_requested = false;
    /// `Close` gave up waiting, so the last user closes.
    bool m_handed_over = false;
};

}  // namespace microtel::exporter
