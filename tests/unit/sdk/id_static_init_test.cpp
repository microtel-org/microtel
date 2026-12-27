// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// A static initialiser may start a thread that starts spans before the fork
// child handler is installed, which is itself a static initialiser. Until then
// the id generator compares process ids. This binary has a thread generate ids
// right across the installation; TSAN checks that the two do not race.

#include "microtel/trace.hpp"

#include "sdk/id_generator.hpp"
#include "sdk/provider_registry.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <thread>

namespace mts = microtel::sdk;

namespace
{

constexpr auto kBudget = std::chrono::seconds(20);
// Between ids. TSAN drops a race whose earlier access has left its history, and
// a thread that spins fills that at once.
constexpr auto kPause = std::chrono::microseconds(10);

[[nodiscard]] bool HandlerInstalled()
{
    return mts::ForkGeneration() != mts::ForkGenerationFromPid();
}

/// A thread that generates ids from before the handler is installed until it
/// sees that it is.
class EarlyThread
{
public:
    /// Returns once the thread has generated an id, so the rest of static
    /// initialisation, the handler's included, runs while it goes on.
    EarlyThread()
    {
        while (!m_generated.load())
        {
            std::this_thread::yield();
        }
    }

    ~EarlyThread() = default;
    EarlyThread(const EarlyThread&) = delete;
    EarlyThread& operator=(const EarlyThread&) = delete;
    EarlyThread(EarlyThread&&) = delete;
    EarlyThread& operator=(EarlyThread&&) = delete;

    void Join()
    {
        m_thread.join();
    }

    [[nodiscard]] bool StartedBeforeTheHandler() const
    {
        return m_started_before_handler;
    }

    [[nodiscard]] bool SawTheHandler() const
    {
        return m_saw_handler;
    }

    [[nodiscard]] bool RepeatedAnId() const
    {
        return m_repeated;
    }

private:
    void GenerateOne()
    {
        const microtel::SpanId next = mts::GenerateSpanId();
        m_repeated = m_repeated || next.AsBytes() == m_last.AsBytes();
        m_last = next;
    }

    void Run()
    {
        const auto deadline = std::chrono::steady_clock::now() + kBudget;
        m_started_before_handler = !HandlerInstalled();
        GenerateOne();
        m_generated.store(true);
        while (!m_saw_handler && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(kPause);
            m_saw_handler = HandlerInstalled();
            GenerateOne();
        }
    }

    microtel::SpanId m_last;
    std::atomic<bool> m_generated{false};
    bool m_started_before_handler = false;
    bool m_saw_handler = false;
    bool m_repeated = false;
    // Last, so that everything the thread uses exists before it starts.
    std::jthread m_thread{[this] { Run(); }};
};

// This object comes before the microtel archive on the link line, so it is
// initialised before the handler is installed.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,cert-err58-cpp)
EarlyThread g_early_thread;

}  // namespace

TEST(IdStaticInitTest, IdsAreGeneratedWhileTheForkHandlerIsInstalled)
{
    g_early_thread.Join();
    ASSERT_TRUE(g_early_thread.StartedBeforeTheHandler()) << "the link order changed";
    EXPECT_TRUE(g_early_thread.SawTheHandler());
    EXPECT_FALSE(g_early_thread.RepeatedAnId());
}
