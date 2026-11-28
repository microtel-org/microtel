// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for RingQueue, the batch processors' record queue (phase 2.3):
// FIFO order across wrap-around and growth, and that a popped item releases
// what it owned.

#include "sdk/ring_queue.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{

using microtel::sdk::RingQueue;

/// @p value as a temporary, for `PushBack`, which takes only an rvalue.
int Copy(int value)
{
    return value;
}

TEST(RingQueueTest, StartsEmptyWithNoSlots)
{
    const RingQueue<int> queue;
    EXPECT_TRUE(queue.Empty());
    EXPECT_EQ(queue.Size(), std::size_t{0});
    EXPECT_EQ(queue.Capacity(), std::size_t{0});
}

TEST(RingQueueTest, PopsInPushOrder)
{
    RingQueue<int> queue;
    for (int i = 0; i < 5; ++i)
    {
        queue.PushBack(Copy(i));
    }
    EXPECT_EQ(queue.Size(), std::size_t{5});
    for (int i = 0; i < 5; ++i)
    {
        ASSERT_FALSE(queue.Empty());
        EXPECT_EQ(queue.Front(), i);
        queue.PopFront();
    }
    EXPECT_TRUE(queue.Empty());
}

TEST(RingQueueTest, KeepsOrderAcrossTheWrap)
{
    RingQueue<int> queue;
    int next_in = 0;
    int next_out = 0;
    // Steady push/pop well past the first capacity, never more than a few
    // queued: the indices wrap many times while the ring stays its first size.
    for (int round = 0; round < 100; ++round)
    {
        queue.PushBack(next_in++);
        queue.PushBack(next_in++);
        EXPECT_EQ(queue.Front(), next_out++);
        queue.PopFront();
    }
    while (!queue.Empty())
    {
        EXPECT_EQ(queue.Front(), next_out++);
        queue.PopFront();
    }
    EXPECT_EQ(next_out, next_in);
}

TEST(RingQueueTest, GrowingWhileWrapped_KeepsOrder)
{
    RingQueue<int> queue;
    int next_in = 0;
    int next_out = 0;
    // Fill the first capacity, then move the head past the start so the
    // queued items wrap the end of the ring when it next has to grow.
    while (queue.Size() < 16)
    {
        queue.PushBack(next_in++);
    }
    const std::size_t first_capacity = queue.Capacity();
    for (int i = 0; i < 10; ++i)
    {
        EXPECT_EQ(queue.Front(), next_out++);
        queue.PopFront();
        queue.PushBack(next_in++);
    }
    ASSERT_EQ(queue.Capacity(), first_capacity) << "the ring grew before it was full";

    queue.PushBack(next_in++);
    EXPECT_EQ(queue.Capacity(), first_capacity * 2);

    while (!queue.Empty())
    {
        EXPECT_EQ(queue.Front(), next_out++);
        queue.PopFront();
    }
    EXPECT_EQ(next_out, next_in);
}

TEST(RingQueueTest, DrainedRing_KeepsItsCapacity)
{
    RingQueue<int> queue;
    for (int i = 0; i < 40; ++i)
    {
        queue.PushBack(Copy(i));
    }
    const std::size_t grown = queue.Capacity();
    EXPECT_GE(grown, std::size_t{40});
    while (!queue.Empty())
    {
        queue.PopFront();
    }
    for (int i = 0; i < 40; ++i)
    {
        queue.PushBack(Copy(i));
    }
    EXPECT_EQ(queue.Capacity(), grown) << "refilling to the same depth reallocated the ring";
}

TEST(RingQueueTest, PopFront_ReleasesWhatTheItemOwned)
{
    RingQueue<std::shared_ptr<int>> queue;
    auto owned = std::make_shared<int>(7);
    const std::weak_ptr<int> watch = owned;
    queue.PushBack(std::move(owned));
    ASSERT_FALSE(watch.expired());

    queue.PopFront();
    EXPECT_TRUE(watch.expired()) << "the emptied slot still holds the popped item";
}

TEST(RingQueueTest, FrontIsMovableOutOfBeforeThePop)
{
    RingQueue<std::string> queue;
    queue.PushBack(std::string(64, 'x'));
    const std::string taken = std::move(queue.Front());
    queue.PopFront();
    EXPECT_EQ(taken, std::string(64, 'x'));
    EXPECT_TRUE(queue.Empty());
}

/// Counts the moves made from it, into a counter the test owns.
struct MoveCounted
{
    int value = 0;
    int* moves = nullptr;

    MoveCounted() noexcept = default;
    MoveCounted(int v, int* counter) noexcept : value(v), moves(counter) {}
    ~MoveCounted() = default;
    MoveCounted(const MoveCounted&) = delete;
    MoveCounted& operator=(const MoveCounted&) = delete;
    MoveCounted(MoveCounted&& other) noexcept : value(other.value), moves(other.moves)
    {
        Count();
    }
    MoveCounted& operator=(MoveCounted&& other) noexcept
    {
        value = other.value;
        moves = other.moves;
        Count();
        return *this;
    }

private:
    void Count() const noexcept
    {
        if (moves != nullptr)
        {
            ++*moves;
        }
    }
};

// The worker drains a batch through PopFrontInto under the processor's lock,
// so each record must be moved once, straight into the batch. Moving it out
// a second time, to destroy a husk, cost the span worker about a fifth of its
// time per span (phase 2.3 follow-up).
TEST(RingQueueTest, PopFrontInto_MovesEachItemOnceInOrder)
{
    int moves = 0;
    RingQueue<MoveCounted> queue;
    for (int i = 0; i < 5; ++i)
    {
        queue.PushBack(MoveCounted{i, &moves});
    }
    std::vector<MoveCounted> out;
    out.reserve(5);

    moves = 0;
    while (!queue.Empty())
    {
        queue.PopFrontInto(out);
    }

    EXPECT_EQ(moves, 5) << "PopFrontInto moved an item more than once";
    ASSERT_EQ(out.size(), std::size_t{5});
    for (int i = 0; i < 5; ++i)
    {
        EXPECT_EQ(out[static_cast<std::size_t>(i)].value, i);
    }
}

TEST(RingQueueTest, PopFrontInto_LeavesTheSlotForTheNextPush)
{
    RingQueue<std::shared_ptr<int>> queue;
    queue.PushBack(std::make_shared<int>(1));
    std::vector<std::shared_ptr<int>> out;
    queue.PopFrontInto(out);
    ASSERT_EQ(out.size(), std::size_t{1});
    EXPECT_EQ(out.front().use_count(), 1) << "the slot still shares the item it gave away";

    queue.PushBack(std::make_shared<int>(2));
    EXPECT_EQ(*queue.Front(), 2);
    EXPECT_EQ(queue.Size(), std::size_t{1});
}

}  // namespace
