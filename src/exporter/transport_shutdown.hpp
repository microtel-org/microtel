// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/transport.hpp"
#include "microtel/status.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>

namespace microtel::exporter
{

/// @brief Close the built-in transport once the provider has requested it
/// and every exporter has finished using it (#588).
///
/// A worker still in a codec can be in lazy Connect or submitting a request.
/// Close tears down the same connection resources. The last participant
/// closes outside all exporter locks, even if the provider has stopped waiting.
class TransportShutdown final
{
public:
    /// @param transport borrowed from the provider, outlives all workers.
    explicit TransportShutdown(internal::ITransport& transport) noexcept : m_transport(transport) {}

    /// @brief Called once per exporter during construction of the pipeline.
    void RegisterWorker() noexcept
    {
        ++m_users;
    }

    /// @brief The worker has made its last codec call.
    void WorkerDone() noexcept
    {
        if (--m_users == 0)
        {
            (void)m_transport.Close(std::chrono::milliseconds::zero());
        }
    }

    /// @brief The provider's final shutdown stage. A late worker takes over
    ///        closing the connection if the shutdown budget expired.
    [[nodiscard]] Status Close(std::chrono::milliseconds timeout) noexcept
    {
        if (m_requested.exchange(true))
        {
            return Status::AlreadyShutDown;
        }
        return --m_users == 0 ? m_transport.Close(timeout) : Status::TimedOut;
    }

private:
    internal::ITransport& m_transport;
    std::atomic<std::size_t> m_users{1};  // provider, plus each registered worker
    std::atomic<bool> m_requested{false};
};

}  // namespace microtel::exporter
