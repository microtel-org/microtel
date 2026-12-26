// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests: ConnectGate (`src/transport/connect_gate.hpp`, ICP 0057).

#include "transport/connect_gate.hpp"

#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/transport.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtt = microtel::transport;

using Result = mtt::ConnectGate::Result;

namespace
{

constexpr std::chrono::seconds kPatience{20};
constexpr std::size_t kWaiters = 3;

mti::ConnectOptions Options(std::chrono::milliseconds connect_timeout = kPatience)
{
    mti::ConnectOptions opts;
    opts.connect_timeout = connect_timeout;
    opts.tls_handshake_timeout = std::chrono::milliseconds{0};
    return opts;
}

Result Refused()
{
    return mt::make_unexpected(
        mt::Error{.kind = mt::Error::Kind::Network, .message = "connection refused"});
}

std::string Message(const Result& r)
{
    return r ? std::string{"connected"} : r.error().message;
}

/// A gate with one attempt under way on its own thread, held until `Finish`.
class HeldAttempt
{
public:
    explicit HeldAttempt(Result result)
        : m_connector(std::async(std::launch::async,
                                 [this, result]
                                 {
                                     return gate.Run(Options(),
                                                     [this, &result]
                                                     {
                                                         m_started.set_value();
                                                         m_release.get_future().wait();
                                                         return result;
                                                     });
                                 }))
    {
        m_started.get_future().wait();
    }

    /// Let the attempt end. @return What the connecting caller got.
    Result Finish()
    {
        m_release.set_value();
        return m_connector.get();
    }

    /// Start a caller, and return once it is waiting for the attempt.
    std::future<Result> AddWaiter(std::chrono::milliseconds connect_timeout = kPatience)
    {
        const std::size_t before = gate.WaitersForTesting();
        auto waiter = std::async(std::launch::async,
                                 [this, connect_timeout]
                                 {
                                     return gate.Run(Options(connect_timeout),
                                                     [this]
                                                     {
                                                         extra_attempts.fetch_add(1);
                                                         return Result{};
                                                     });
                                 });
        while (gate.WaitersForTesting() == before)
        {
            std::this_thread::yield();
        }
        return waiter;
    }

    mtt::ConnectGate gate;
    std::atomic<int> extra_attempts{0};

private:
    std::promise<void> m_started;
    std::promise<void> m_release;
    std::future<Result> m_connector;
};

}  // namespace

TEST(ConnectGateTest, OneCaller_GetsItsAttemptsResult)
{
    mtt::ConnectGate gate;
    EXPECT_EQ(Message(gate.Run(Options(), [] { return Refused(); })), "connection refused");
    EXPECT_EQ(Message(gate.Run(Options(), [] { return Result{}; })), "connected")
        << "a failed attempt must not block the next one";
}

TEST(ConnectGateTest, Waiters_ShareASuccessfulAttempt)
{
    HeldAttempt held{Result{}};
    std::vector<std::future<Result>> waiters;
    for (std::size_t i = 0; i < kWaiters; ++i)
    {
        waiters.push_back(held.AddWaiter());
    }
    EXPECT_EQ(Message(held.Finish()), "connected");
    for (auto& waiter : waiters)
    {
        EXPECT_EQ(Message(waiter.get()), "connected");
    }
    EXPECT_EQ(held.extra_attempts.load(), 0);
}

TEST(ConnectGateTest, Waiters_ShareAFailedAttempt_AndNoneStartsAnother)
{
    HeldAttempt held{Refused()};
    std::vector<std::future<Result>> waiters;
    for (std::size_t i = 0; i < kWaiters; ++i)
    {
        waiters.push_back(held.AddWaiter());
    }
    EXPECT_EQ(Message(held.Finish()), "connection refused");
    for (auto& waiter : waiters)
    {
        EXPECT_EQ(Message(waiter.get()), "connection refused");
    }
    EXPECT_EQ(held.extra_attempts.load(), 0);
}

TEST(ConnectGateTest, Waiter_LeavesAtItsOwnDeadline)
{
    HeldAttempt held{Result{}};
    auto impatient = held.AddWaiter(std::chrono::milliseconds{10});
    auto patient = held.AddWaiter();

    const Result timed_out = impatient.get();  // while the attempt is still held
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error().kind, mt::Error::Kind::Cancelled);
    EXPECT_EQ(timed_out.error().message, "timed out waiting for another thread's connect");

    EXPECT_EQ(Message(held.Finish()), "connected");
    EXPECT_EQ(Message(patient.get()), "connected");
}

TEST(ConnectGateTest, Waiter_UnboundedTimeout_Waits)
{
    HeldAttempt held{Result{}};
    auto waiter = held.AddWaiter(std::chrono::milliseconds::max());
    EXPECT_EQ(Message(held.Finish()), "connected");
    EXPECT_EQ(Message(waiter.get()), "connected");
}

TEST(ConnectGateTest, Close_WakesWaitersAndRefusesLaterCallers)
{
    HeldAttempt held{Result{}};
    auto waiter = held.AddWaiter();
    held.gate.Close();
    EXPECT_EQ(Message(waiter.get()), "transport is closed");  // the attempt is still held

    bool ran = false;
    const Result late = held.gate.Run(Options(),
                                      [&ran]
                                      {
                                          ran = true;
                                          return Result{};
                                      });
    EXPECT_EQ(Message(late), "transport is closed");
    EXPECT_FALSE(ran);
    EXPECT_EQ(Message(held.Finish()), "connected") << "the running attempt keeps its own result";
}

// A log sink runs on the connecting thread; one that calls Connect must not
// wait for itself.
TEST(ConnectGateTest, ConnectFromInsideTheAttempt_IsRefusedAtOnce)
{
    mtt::ConnectGate gate;
    std::string inner;
    const Result outer =
        gate.Run(Options(std::chrono::milliseconds::max()),
                 [&]
                 {
                     inner = Message(gate.Run(Options(std::chrono::milliseconds::max()),
                                              [] { return Result{}; }));
                     return Result{};
                 });
    EXPECT_EQ(inner, "already connecting");
    EXPECT_EQ(Message(outer), "connected");
}

TEST(ConnectGateTest, AttemptThatThrows_ReleasesWaitersAndTheGate)
{
    mtt::ConnectGate gate;
    std::promise<void> release;
    std::promise<void> started;
    auto connector = std::async(std::launch::async,
                                [&]
                                {
                                    return gate.Run(Options(),
                                                    [&]() -> Result
                                                    {
                                                        started.set_value();
                                                        release.get_future().wait();
                                                        throw std::runtime_error{"no memory"};
                                                    });
                                });
    started.get_future().wait();
    auto waiter = std::async(std::launch::async,
                             [&] { return gate.Run(Options(), [] { return Result{}; }); });
    while (gate.WaitersForTesting() == 0)
    {
        std::this_thread::yield();
    }
    release.set_value();

    EXPECT_THROW((void)connector.get(), std::runtime_error);
    EXPECT_EQ(Message(waiter.get()), "connect failed");
    EXPECT_EQ(Message(gate.Run(Options(), [] { return Result{}; })), "connected");
}

// Callers arriving at every point of an attempt, over and over: no lost
// wakeup, never two attempts at once. Mostly for TSAN.
TEST(ConnectGateTest, Hammer_NeverRunsTwoAttemptsAtOnce)
{
    constexpr int kThreads = 4;
    constexpr int kRounds = 500;
    mtt::ConnectGate gate;
    std::atomic<int> running{0};
    std::atomic<int> overlaps{0};
    std::atomic<int> unexpected{0};
    std::vector<std::thread> callers;
    callers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        callers.emplace_back(
            [&]
            {
                for (int i = 0; i < kRounds; ++i)
                {
                    const Result r = gate.Run(Options(),
                                              [&]
                                              {
                                                  overlaps.fetch_add(running.fetch_add(1));
                                                  std::this_thread::yield();
                                                  running.fetch_sub(1);
                                                  return Refused();
                                              });
                    unexpected.fetch_add(Message(r) == "connection refused" ? 0 : 1);
                }
            });
    }
    for (auto& caller : callers)
    {
        caller.join();
    }
    EXPECT_EQ(overlaps.load(), 0);
    EXPECT_EQ(unexpected.load(), 0);
}
