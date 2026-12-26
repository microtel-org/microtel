// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "transport/connect_gate.hpp"

#include "common/deadline.hpp"

#include <chrono>
#include <exception>
#include <utility>

namespace microtel::transport
{

namespace
{

[[nodiscard]] ConnectGate::Result Fail(microtel::Error::Kind kind, const char* message)
{
    return microtel::make_unexpected(microtel::Error{.kind = kind, .message = message});
}

}  // namespace

ConnectGate::Result ConnectGate::Run(const internal::ConnectOptions& opts,
                                     const std::function<Result()>& attempt)
{
    const auto self = std::this_thread::get_id();
    std::shared_future<Outcome> running;
    {
        const std::scoped_lock lk{m_mu};
        if (m_closed)
        {
            return Fail(microtel::Error::Kind::Network, "transport is closed");
        }
        if (m_connector == self)
        {
            return Fail(microtel::Error::Kind::Network, "already connecting");
        }
        if (m_connector != std::thread::id{})
        {
            running = m_outcome;
            ++m_waiters;
        }
        else
        {
            m_outcome = m_promise.emplace().get_future().share();
            m_connector = self;
            m_waiters = 0;
        }
    }

    if (running.valid())
    {
        const auto deadline = common::DeadlineAfter(
            common::DeadlineAfter<std::chrono::steady_clock>(opts.connect_timeout),
            opts.tls_handshake_timeout);
        if (running.wait_until(deadline) != std::future_status::ready)
        {
            return Fail(microtel::Error::Kind::Cancelled,
                        "timed out waiting for another thread's connect");
        }
        const Outcome& outcome = running.get();
        return outcome ? *outcome : Fail(microtel::Error::Kind::Network, "transport is closed");
    }

    try
    {
        Result result = attempt();
        Publish(result);
        return result;
    }
    catch (const std::exception&)
    {
        // Short enough not to allocate: this may be running out of memory.
        Publish(Fail(microtel::Error::Kind::InternalFailure, "connect failed"));
        throw;
    }
}

void ConnectGate::Publish(Result result)
{
    std::optional<std::promise<Outcome>> promise;
    {
        const std::scoped_lock lk{m_mu};
        m_connector = {};
        promise.swap(m_promise);
    }
    if (promise)
    {
        promise->set_value(std::move(result));
    }
}

void ConnectGate::Close() noexcept
{
    std::optional<std::promise<Outcome>> promise;
    {
        const std::scoped_lock lk{m_mu};
        m_closed = true;
        promise.swap(m_promise);
    }
    if (promise)
    {
        promise->set_value(std::nullopt);
    }
}

std::size_t ConnectGate::WaitersForTesting() const
{
    const std::scoped_lock lk{m_mu};
    return m_waiters;
}

}  // namespace microtel::transport
