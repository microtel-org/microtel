// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The id engine, its seeding and the zero check (issue #655). That ids stay
// unique across fork() is fork_ids_test.cpp's subject.

#include "sdk/id_generator.hpp"

#include "microtel/trace.hpp"

#include "sdk/provider_registry.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <set>
#include <thread>
#include <tuple>

#include <sys/random.h>

namespace mt = microtel;
namespace mts = microtel::sdk;

namespace
{

constexpr std::uint64_t kAnyWord = 0x0123456789ABCDEFULL;

/// xoshiro256++ returns `rotl(s0 + s3, 23) + s0`, so this state's first output
/// is 0.
constexpr mts::IdSeed kFirstOutputIsZero{0, kAnyWord, ~kAnyWord, 0};

ssize_t WouldBlock(void* /*buffer*/, std::size_t /*length*/, unsigned int flags)
{
    EXPECT_NE(flags & GRND_NONBLOCK, 0U);
    errno = EAGAIN;
    return -1;
}

ssize_t ShortRead(void* buffer, std::size_t /*length*/, unsigned int /*flags*/)
{
    std::memset(buffer, 0, 1);
    return 1;
}

ssize_t AllZeroes(void* buffer, std::size_t length, unsigned int /*flags*/)
{
    std::memset(buffer, 0, length);
    return static_cast<ssize_t>(length);
}

ssize_t AllOnes(void* buffer, std::size_t length, unsigned int /*flags*/)
{
    std::memset(buffer, 0xFF, length);
    return static_cast<ssize_t>(length);
}

using TraceIds = std::array<mt::TraceId::Bytes, 1000>;

void Generate(TraceIds& ids)
{
    std::ranges::generate(ids, [] { return mts::GenerateTraceId().AsBytes(); });
}

}  // namespace

// The first outputs from the state {1, 2, 3, 4} of the authors' own source,
// https://prng.di.unimi.it/xoshiro256plusplus.c.
TEST(IdEngineTest, MatchesTheReferenceImplementation)
{
    constexpr std::array<std::uint64_t, 10> kExpected{41943041U,
                                                      58720359U,
                                                      3588806011781223U,
                                                      3591011842654386U,
                                                      9228616714210784205U,
                                                      9973669472204895162U,
                                                      14011001112246962877U,
                                                      12406186145184390807U,
                                                      15849039046786891736U,
                                                      10450023813501588000U};
    mts::IdEngine engine{{1, 2, 3, 4}};
    for (const std::uint64_t expected : kExpected)
    {
        EXPECT_EQ(engine.Next(), expected);
    }
}

TEST(IdGeneratorTest, ZeroIsNeverAnId)
{
    mts::IdEngine zero_first{kFirstOutputIsZero};
    ASSERT_EQ(zero_first.Next(), 0U);

    mts::IdEngine for_span{kFirstOutputIsZero};
    EXPECT_TRUE(mts::DrawSpanId(for_span).IsValid());

    // The left half skipped the 0, so the id holds the second and third output.
    mts::IdEngine for_trace{kFirstOutputIsZero};
    const mt::TraceId trace = mts::DrawTraceId(for_trace);
    std::array<std::uint64_t, 2> halves{};
    std::memcpy(halves.data(), trace.AsBytes().data(), sizeof(halves));
    EXPECT_EQ(halves[0], zero_first.Next());
    EXPECT_EQ(halves[1], zero_first.Next());
    EXPECT_NE(halves[0], 0U);
}

TEST(IdSeedTest, EverySeedBitComesFromTheEntropySource)
{
    constexpr std::uint64_t kOnes = ~std::uint64_t{0};
    EXPECT_EQ(mts::MakeIdSeed(&AllOnes), (mts::IdSeed{kOnes, kOnes, kOnes, kOnes}));
}

// Early in boot, or under a seccomp filter: no block, no throw, and seeds that
// still differ, within a thread and between threads.
TEST(IdSeedTest, FailingEntropySourceStillGivesDistinctSeeds)
{
    std::set<mts::IdSeed> seeds;
    seeds.insert(mts::MakeIdSeed(&WouldBlock));
    seeds.insert(mts::MakeIdSeed(&WouldBlock));
    seeds.insert(mts::MakeIdSeed(&ShortRead));
    std::thread{[&seeds] { seeds.insert(mts::MakeIdSeed(&WouldBlock)); }}.join();
    EXPECT_EQ(seeds.size(), 4U);
}

// The caller of StartSpan may be between a system call and its errno check.
TEST(IdSeedTest, ErrnoIsLeftAlone)
{
    errno = EBADF;
    (void)mts::MakeIdSeed(&WouldBlock);
    EXPECT_EQ(errno, EBADF);
}

// The engine never leaves the all-zero state, and an id must not be zero.
TEST(IdSeedTest, AllZeroEntropyIsNotUsed)
{
    EXPECT_NE(mts::MakeIdSeed(&AllZeroes), mts::IdSeed{});
}

TEST(IdGeneratorTest, ThreadsDoNotRepeatEachOther)
{
    constexpr std::size_t kThreads = 4;
    std::array<TraceIds, kThreads> ids{};
    std::array<std::thread, kThreads> threads;
    std::ranges::transform(
        ids, threads.begin(), [](TraceIds& mine) { return std::thread{Generate, std::ref(mine)}; });
    std::ranges::for_each(threads, &std::thread::join);

    std::set<mt::TraceId::Bytes> unique;
    for (const TraceIds& mine : ids)
    {
        unique.insert(mine.begin(), mine.end());
    }
    EXPECT_EQ(unique.size(), kThreads * std::tuple_size_v<TraceIds>);
}

// Without the child handler the process id stands in for the count of forks.
// The two never compare equal, so installing the handler reseeds.
TEST(ForkGenerationTest, PidFallbackNeverEqualsTheHandlersCount)
{
    EXPECT_EQ(mts::ForkGeneration(), mts::ForkSweepRuns());
    EXPECT_NE(mts::ForkGenerationFromPid(), mts::ForkGeneration());
    EXPECT_EQ(mts::ForkGenerationFromPid(), mts::ForkGenerationFromPid());
}
