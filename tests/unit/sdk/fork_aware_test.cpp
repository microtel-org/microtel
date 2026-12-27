// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// `MakeForkAware` and `ForkClosable` (issue #666). What they are for, letting
// go of an inherited Provider, is
// tests/integration/sdk/fork_destroy_test.cpp's subject.

#include "sdk/fork_aware.hpp"

#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "helpers/forked_child.hpp"
#include "mocks/mock_exporter.hpp"
#include "mocks/mock_log_exporter.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/batch_span_processor.hpp"
#include "sdk/provider_registry.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace mts = microtel::sdk;

using microtel::testing::kChildSucceeded;
using microtel::testing::RunInForkedChild;

namespace
{

/// Counts its destructions.
class Counted
{
public:
    explicit Counted(int& destroyed) noexcept : m_destroyed(&destroyed) {}
    ~Counted()
    {
        ++*m_destroyed;
    }
    Counted(const Counted&) = delete;
    Counted& operator=(const Counted&) = delete;
    Counted(Counted&&) = delete;
    Counted& operator=(Counted&&) = delete;

private:
    int* m_destroyed;
};

/// Holds its caller in `RecordDrop` until released. The batch processors count
/// a refused record under their queue's lock, so that lock is then held.
class BlockingSink : public microtel::testing::FakeDiagnosticsSink
{
public:
    void RecordDrop(microtel::DropReason /*reason*/, std::uint64_t /*n*/) noexcept override
    {
        inside.store(true);
        while (!released.load())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    std::atomic<bool> inside{false};
    std::atomic<bool> released{false};
};

/// Fork while another thread is inside @p record, holding the lock it takes,
/// and call @p record in the child.
std::string RecordInChildOfLockHolder(BlockingSink& sink, const std::function<void()>& record)
{
    std::thread holder{record};
    while (!sink.inside.load())
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    const std::string ended = RunInForkedChild(
        [&]
        {
            sink.released.store(true);
            record();
            return 0;
        });
    sink.released.store(true);
    holder.join();
    return ended;
}

/// Counts how often it was closed.
class CountingClosable final : public mts::ForkClosable
{
public:
    void CloseInForkedChild() noexcept override
    {
        ++closed;
    }

    int closed = 0;
};

}  // namespace

TEST(ForkAwareTest, LastReferenceDestroysInTheSameProcess)
{
    int destroyed = 0;
    auto object = mts::MakeForkAware<Counted>(destroyed);
    auto other = object;
    object.reset();
    EXPECT_EQ(destroyed, 0);
    other.reset();
    EXPECT_EQ(destroyed, 1);
}

TEST(ForkAwareTest, ChildAbandonsWhatItInheritedAndDestroysItsOwn)
{
    int destroyed = 0;
    auto object = mts::MakeForkAware<Counted>(destroyed);

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      object.reset();
                      if (destroyed != 0)
                      {
                          return 1;
                      }
                      (void)mts::MakeForkAware<Counted>(destroyed);
                      return destroyed == 1 ? 0 : 2;
                  }),
              kChildSucceeded);

    object.reset();
    EXPECT_EQ(destroyed, 1);
}

// An abandoned object stays reachable, so LSan, which runs as the child exits
// normally, has nothing to report.
TEST(ForkAwareTest, AbandonedObjectIsNotALeak)
{
    auto first = mts::MakeForkAware<std::string>(1000, 'x');
    auto second = mts::MakeForkAware<std::string>(1000, 'y');

    EXPECT_EQ(RunInForkedChild(
                  [&]() -> int
                  {
                      first.reset();
                      second.reset();
                      std::exit(0);  // NOLINT(concurrency-mt-unsafe) — the leak check is the test
                  }),
              kChildSucceeded);
}

// The process id has not changed here, as in a child that was given an
// ancestor's: the count of handler runs has to tell.
TEST(ForkAwareTest, HandlerRunAloneMarksAFork)
{
    int destroyed = 0;
    auto first = mts::MakeForkAware<Counted>(destroyed);
    auto second = mts::MakeForkAware<Counted>(destroyed);
    const mts::ProcessMark mark;
    EXPECT_FALSE(mark.Inherited());

    mts::MarkForkedChildProviders();

    EXPECT_TRUE(mark.Inherited());
    EXPECT_FALSE(mts::ProcessMark{}.Inherited());
    first.reset();
    second.reset();
    EXPECT_EQ(destroyed, 0);
}

// No Provider is involved, as after a tracer or logger outlived it.
TEST(ForkClosableTest, SpanEndsInTheChildAlthoughTheQueueWasLocked)
{
    BlockingSink sink;
    microtel::testing::MockExporter exporter;
    mts::BatchSpanProcessor processor{&exporter,
                                      std::make_shared<microtel::Resource>(),
                                      {},
                                      microtel::MemoryLimitOptions{}.max_record_bytes,
                                      microtel::MemoryLimitOptions{}.max_total_queue_bytes,
                                      &sink};
    ASSERT_EQ(processor.Shutdown(std::chrono::seconds{5}), microtel::Status::Completed);

    EXPECT_EQ(RecordInChildOfLockHolder(sink, [&] { processor.OnEnd({}, {}); }), kChildSucceeded);
}

TEST(ForkClosableTest, RecordIsEmittedInTheChildAlthoughTheQueueWasLocked)
{
    BlockingSink sink;
    microtel::testing::MockLogExporter exporter;
    mts::BatchLogRecordProcessor processor{
        &exporter, std::make_shared<microtel::Resource>(), {}, &sink};
    ASSERT_EQ(processor.Shutdown(std::chrono::seconds{5}), microtel::Status::Completed);

    EXPECT_EQ(RecordInChildOfLockHolder(sink, [&] { processor.OnEmit({}, {}); }), kChildSucceeded);
}

TEST(ForkClosableTest, ClosesWhatIsRegisteredAndNothingBeyondTheLimit)
{
    std::array<CountingClosable, mts::kMaxForkClosables + 1> closables;
    for (auto& closable : closables)
    {
        mts::RegisterForkClosable(closable);
    }
    mts::CloseForkClosables();
    EXPECT_EQ(closables.front().closed, 1);
    EXPECT_EQ(closables[mts::kMaxForkClosables - 1].closed, 1);
    EXPECT_EQ(closables.back().closed, 0);

    for (auto& closable : closables)
    {
        mts::DeregisterForkClosable(closable);
    }
    mts::CloseForkClosables();
    EXPECT_EQ(closables.front().closed, 1);
}
