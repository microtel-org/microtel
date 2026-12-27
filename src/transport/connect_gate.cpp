// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "transport/connect_gate.hpp"

#include "common/deadline.hpp"
#include "common/scope_exit.hpp"

#include <algorithm>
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

std::chrono::milliseconds SumTimeouts(
    std::initializer_list<std::chrono::milliseconds> timeouts) noexcept
{
    using std::chrono::milliseconds;
    milliseconds sum{0};
    for (const milliseconds timeout : timeouts)
    {
        sum += std::clamp(timeout, milliseconds{0}, milliseconds::max() - sum);
    }
    return sum;
}

ConnectGate::Result ConnectGate::Run(std::chrono::milliseconds max_wait,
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
        return Await(running, max_wait);
    }

    common::ScopeExit abandon{[this]() noexcept { Publish({.end = End::Threw, .error = {}}); }};
    Result result = attempt();
    Outcome outcome;
    if (!result)
    {
        outcome.error = result.error();  // may throw
    }
    abandon.Release();
    Publish(std::move(outcome));
    return result;
}

// static
ConnectGate::Result ConnectGate::Await(const std::shared_future<Outcome>& running,
                                       std::chrono::milliseconds max_wait)
{
    const auto deadline = common::DeadlineAfter<std::chrono::steady_clock>(max_wait);
    if (running.wait_until(deadline) != std::future_status::ready)
    {
        return Fail(microtel::Error::Kind::Cancelled,
                    "timed out waiting for another thread's connect");
    }
    const Outcome& outcome = running.get();
    switch (outcome.end)
    {
        case End::Closed:
            return Fail(microtel::Error::Kind::Network, "transport is closed");
        case End::Threw:
            return Fail(microtel::Error::Kind::InternalFailure, "connect failed");
        case End::Returned:
            break;
    }
    if (outcome.error)
    {
        return microtel::make_unexpected(microtel::Error{*outcome.error});
    }
    return {};
}

void ConnectGate::Publish(Outcome outcome) noexcept
{
    std::optional<std::promise<Outcome>> promise;
    {
        const std::scoped_lock lk{m_mu};
        m_connector = {};
        promise.swap(m_promise);
    }
    if (promise)
    {
        promise->set_value(std::move(outcome));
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
        promise->set_value({.end = End::Closed, .error = {}});
    }
}

std::size_t ConnectGate::WaitersForTesting() const
{
    const std::scoped_lock lk{m_mu};
    return m_waiters;
}

}  // namespace microtel::transport
