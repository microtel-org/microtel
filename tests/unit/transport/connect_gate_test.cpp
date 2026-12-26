// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests: ConnectGate (`src/transport/connect_gate.hpp`, ICP 0057).

#include "transport/connect_gate.hpp"

#include "microtel/error.hpp"
#include "microtel/expected.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mtt = microtel::transport;

using Result = mtt::ConnectGate::Result;

namespace
{

constexpr std::chrono::seconds kPatience{20};
constexpr std::size_t kWaiters = 3;

Result Refused()
{
    return mt::make_unexpected(
        mt::Error{.kind = mt::Error::Kind::Network, .message = "connection refused"});
}

std::string Message(const Result& r)
{
    return r ? std::string{"connected"} : r.error().message;
}

/// A gate with one attempt under way on its own thread, held until `Finish`,
/// or until this object goes if a test fails before then.
class HeldAttempt
{
public:
    /// @param end How the attempt ends once released: returns or throws.
    explicit HeldAttempt(std::function<Result()> end)
        : m_connector(std::async(std::launch::async,
                                 [this, end = std::move(end)]
                                 {
                                     return gate.Run(kPatience,
                                                     [this, &end]
                                                     {
                                                         m_started.set_value();
                                                         m_release.get_future().wait();
                                                         return end();
                                                     });
                                 }))
    {
        m_started.get_future().wait();
    }
    ~HeldAttempt()
    {
        Release();
    }
    HeldAttempt(const HeldAttempt&) = delete;
    HeldAttempt& operator=(const HeldAttempt&) = delete;
    HeldAttempt(HeldAttempt&&) = delete;
    HeldAttempt& operator=(HeldAttempt&&) = delete;

    /// Let the attempt end. @return What the connecting caller got.
    Result Finish()
    {
        Release();
        return m_connector.get();
    }

    /// Start a caller, and return once it is waiting for the attempt. Kept
    /// here too, so that a test which fails early does not block on the
    /// future before the attempt is released.
    std::shared_future<Result> AddWaiter(std::chrono::milliseconds max_wait = kPatience)
    {
        const std::size_t before = gate.WaitersForTesting();
        m_waiters.push_back(std::async(std::launch::async,
                                       [this, max_wait]
                                       {
                                           return gate.Run(max_wait,
                                                           [this]
                                                           {
                                                               extra_attempts.fetch_add(1);
                                                               return Result{};
                                                           });
                                       })
                                .share());
        while (gate.WaitersForTesting() == before)
        {
            std::this_thread::yield();
        }
        return m_waiters.back();
    }

    mtt::ConnectGate gate;
    std::atomic<int> extra_attempts{0};

private:
    void Release()
    {
        if (!std::exchange(m_released, true))
        {
            m_release.set_value();
        }
    }

    bool m_released = false;
    std::promise<void> m_started;
    std::promise<void> m_release;
    std::vector<std::shared_future<Result>> m_waiters;
    std::future<Result> m_connector;
};

Result Connected()
{
    return {};
}

}  // namespace

TEST(ConnectGateTest, OneCaller_GetsItsAttemptsResult)
{
    mtt::ConnectGate gate;
    EXPECT_EQ(Message(gate.Run(kPatience, [] { return Refused(); })), "connection refused");
    EXPECT_EQ(Message(gate.Run(kPatience, [] { return Result{}; })), "connected")
        << "a failed attempt must not block the next one";
}

TEST(ConnectGateTest, Waiters_ShareASuccessfulAttempt)
{
    HeldAttempt held{Connected};
    std::vector<std::shared_future<Result>> waiters;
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
    HeldAttempt held{Refused};
    std::vector<std::shared_future<Result>> waiters;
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
    HeldAttempt held{Connected};
    auto impatient = held.AddWaiter(std::chrono::milliseconds{10});
    auto patient = held.AddWaiter();

    const Result& timed_out = impatient.get();  // while the attempt is still held
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error().kind, mt::Error::Kind::Cancelled);
    EXPECT_EQ(timed_out.error().message, "timed out waiting for another thread's connect");

    EXPECT_EQ(Message(held.Finish()), "connected");
    EXPECT_EQ(Message(patient.get()), "connected");
}

TEST(ConnectGateTest, Waiter_UnboundedTimeout_Waits)
{
    HeldAttempt held{Connected};
    auto waiter = held.AddWaiter(std::chrono::milliseconds::max());
    EXPECT_EQ(Message(held.Finish()), "connected");
    EXPECT_EQ(Message(waiter.get()), "connected");
}

TEST(ConnectGateTest, Close_WakesWaitersAndRefusesLaterCallers)
{
    HeldAttempt held{Connected};
    auto waiter = held.AddWaiter();
    held.gate.Close();
    EXPECT_EQ(Message(waiter.get()), "transport is closed");  // the attempt is still held

    bool ran = false;
    const Result late = held.gate.Run(kPatience,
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
    const Result outer = gate.Run(
        std::chrono::milliseconds::max(),
        [&]
        {
            inner = Message(gate.Run(std::chrono::milliseconds::max(), [] { return Result{}; }));
            return Result{};
        });
    EXPECT_EQ(inner, "already connecting");
    EXPECT_EQ(Message(outer), "connected");
}

TEST(ConnectGateTest, AttemptThatThrows_ReleasesWaitersAndTheGate)
{
    HeldAttempt held{[]() -> Result { throw std::runtime_error{"no memory"}; }};
    const auto waiter = held.AddWaiter();
    EXPECT_THROW((void)held.Finish(), std::runtime_error);
    EXPECT_EQ(Message(waiter.get()), "connect failed");
    EXPECT_EQ(Message(held.gate.Run(kPatience, Connected)), "connected");
}

TEST(ConnectGateTest, AttemptThatThrowsANonStandardException_ReleasesTheGateToo)
{
    mtt::ConnectGate gate;
    // NOLINTNEXTLINE(hicpp-exception-baseclass)
    EXPECT_THROW((void)gate.Run(kPatience, []() -> Result { throw 1; }), int);
    EXPECT_EQ(Message(gate.Run(kPatience, Connected)), "connected");
}

TEST(SumTimeoutsTest, SaturatesAndIgnoresNegatives)
{
    using std::chrono::milliseconds;
    EXPECT_EQ(mtt::SumTimeouts({milliseconds{1}, milliseconds{2}, milliseconds{3}}),
              milliseconds{6});
    EXPECT_EQ(mtt::SumTimeouts({milliseconds::max(), milliseconds{1}, milliseconds::max()}),
              milliseconds::max());
    EXPECT_EQ(mtt::SumTimeouts({milliseconds::min(), milliseconds{2}}), milliseconds{2});
}

namespace
{

struct HammerCounts
{
    std::atomic<int> running{0};
    std::atomic<int> overlaps{0};
    std::atomic<int> unexpected{0};
};

/// One thread's share of the hammer: failing connects, back to back.
void HammerGate(mtt::ConnectGate& gate, HammerCounts& counts)
{
    constexpr int kRounds = 500;
    const auto attempt = [&counts]
    {
        counts.overlaps.fetch_add(counts.running.fetch_add(1));
        std::this_thread::yield();
        counts.running.fetch_sub(1);
        return Refused();
    };
    for (int i = 0; i < kRounds; ++i)
    {
        const Result r = gate.Run(kPatience, attempt);
        counts.unexpected.fetch_add(Message(r) == "connection refused" ? 0 : 1);
    }
}

}  // namespace

// Callers arriving at every point of an attempt, over and over: no lost
// wakeup, never two attempts at once. Mostly for TSAN.
TEST(ConnectGateTest, Hammer_NeverRunsTwoAttemptsAtOnce)
{
    constexpr int kThreads = 4;
    mtt::ConnectGate gate;
    HammerCounts counts;
    std::vector<std::thread> callers;
    callers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        callers.emplace_back([&] { HammerGate(gate, counts); });
    }
    for (auto& caller : callers)
    {
        caller.join();
    }
    EXPECT_EQ(counts.overlaps.load(), 0);
    EXPECT_EQ(counts.unexpected.load(), 0);
}
