// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/id_generator.hpp"

#include "microtel/trace.hpp"

#include "sdk/provider_registry.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <limits>

#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace microtel::sdk
{

namespace
{

/// 2^64 divided by the golden ratio: SplitMix64's increment.
constexpr std::uint64_t kGoldenGamma = 0x9E3779B97F4A7C15ULL;

/// No fork generation has this value, so a new thread's first id seeds.
constexpr std::uint64_t kNeverSeeded = std::numeric_limits<std::uint64_t>::max();

/// SplitMix64's output function: every input bit affects every output bit.
[[nodiscard]] std::uint64_t Mix(std::uint64_t value) noexcept
{
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
    value = (value ^ (value >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27U)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
}

template <typename Clock>
[[nodiscard]] std::uint64_t Ticks() noexcept
{
    return static_cast<std::uint64_t>(Clock::now().time_since_epoch().count());
}

/// The seed when the kernel has no random bytes to give.
///
/// No address and no `AT_RANDOM` goes in, though both hold random bits: an
/// engine's state can be worked out from its ids, and ids are public. They
/// would give away the address-space layout and the stack canary.
///
/// Never all zeroes, the one state an `IdEngine` cannot leave.
[[nodiscard]] IdSeed MakeFallbackSeed() noexcept
{
    constinit static std::atomic<std::uint64_t> s_count{0};
    constexpr unsigned kPidShift = 32;
    // By number: glibc has the `gettid` function only since 2.30, and RHEL 8 has
    // 2.28. Through `uint32_t`, so that no id is sign-extended over the other.
    const auto tid = static_cast<std::uint32_t>(::syscall(SYS_gettid));
    IdSeed seed{
        Ticks<std::chrono::system_clock>(),
        Ticks<std::chrono::steady_clock>(),
        (std::uint64_t{static_cast<std::uint32_t>(::getpid())} << kPidShift) | tid,
        s_count.fetch_add(1, std::memory_order_relaxed),
    };
    // Spread every input over every word of the seed.
    std::uint64_t all = 0;
    for (const std::uint64_t word : seed)
    {
        all = Mix(all + word + kGoldenGamma);
    }
    for (std::uint64_t& word : seed)
    {
        all += kGoldenGamma;
        word = Mix(word + all);
    }
    seed.front() |= 1U;
    return seed;
}

[[nodiscard]] std::uint64_t NextNonZero(IdEngine& engine) noexcept
{
    std::uint64_t value = engine.Next();
    while (value == 0)
    {
        value = engine.Next();
    }
    return value;
}

struct ThreadEngine
{
    IdEngine engine{IdSeed{1}};  // A placeholder: the first id seeds it.
    std::uint64_t fork_generation = kNeverSeeded;
};

/// The calling thread's engine, seeded in this process.
[[nodiscard]] IdEngine& LocalEngine() noexcept
{
    // One per thread: no lock, and no two threads share a sequence.
    constinit thread_local ThreadEngine s_local;
    const std::uint64_t generation = ForkGeneration();
    if (s_local.fork_generation != generation)
    {
        s_local.engine = IdEngine{MakeIdSeed(&::getrandom)};
        s_local.fork_generation = generation;
    }
    return s_local.engine;
}

}  // namespace

std::uint64_t IdEngine::Next() noexcept
{
    // The shift and rotations are xoshiro256++'s published constants.
    constexpr int kOutputRotation = 23;
    constexpr unsigned kStateShift = 17;
    constexpr int kStateRotation = 45;

    auto& [s0, s1, s2, s3] = m_state;
    const std::uint64_t result = std::rotl(s0 + s3, kOutputRotation) + s0;
    const std::uint64_t shifted = s1 << kStateShift;
    s2 ^= s0;
    s3 ^= s1;
    s1 ^= s2;
    s0 ^= s3;
    s2 ^= shifted;
    s3 = std::rotl(s3, kStateRotation);
    return result;
}

IdSeed MakeIdSeed(EntropySource source) noexcept
{
    // Starting a span must not change the caller's errno.
    const int saved_errno = errno;
    IdSeed seed{};
    // The kernel answers a request this small in full or not at all.
    const bool filled =
        source(seed.data(), sizeof(seed), GRND_NONBLOCK) == static_cast<ssize_t>(sizeof(seed));
    if (!filled || seed == IdSeed{})
    {
        seed = MakeFallbackSeed();
    }
    errno = saved_errno;
    return seed;
}

TraceId DrawTraceId(IdEngine& engine) noexcept
{
    // Only the left half avoids zero, which keeps the right half, the part W3C
    // Trace Context wants random, exactly uniform.
    const std::array<std::uint64_t, 2> halves{NextNonZero(engine), engine.Next()};
    return TraceId{std::bit_cast<TraceId::Bytes>(halves)};
}

SpanId DrawSpanId(IdEngine& engine) noexcept
{
    return SpanId{std::bit_cast<SpanId::Bytes>(NextNonZero(engine))};
}

TraceId GenerateTraceId() noexcept
{
    return DrawTraceId(LocalEngine());
}

SpanId GenerateSpanId() noexcept
{
    return DrawSpanId(LocalEngine());
}

}  // namespace microtel::sdk
