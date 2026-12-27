// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/trace.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

#include <sys/types.h>

namespace microtel::sdk
{

/// @brief The whole state of an `IdEngine`: 256 bits.
using IdSeed = std::array<std::uint64_t, 4>;

/// @brief xoshiro256++ 1.0 (Blackman and Vigna), the generator behind every id.
///
/// Chosen over `std::mt19937_64` because its whole state is 32 bytes, which one
/// `getrandom` call fills. The Mersenne Twister's is 2.5 KB a thread, and
/// `std::seed_seq`, the usual way to fill it, allocates and may throw.
///
/// Not for secrets: its outputs reveal its state.
///
/// @threadsafety Not thread-safe; each thread has its own.
class IdEngine
{
public:
    /// @param seed the state. Must not be all zeroes, the one state xoshiro
    ///        never leaves; `MakeIdSeed` never returns it.
    constexpr explicit IdEngine(const IdSeed& seed) noexcept : m_state(seed) {}

    /// @return the next 64 uniformly distributed bits. May be 0.
    [[nodiscard]] std::uint64_t Next() noexcept;

private:
    IdSeed m_state;
};

/// @brief The signature of `getrandom(2)`, so that a test can make it fail.
using EntropySource = ssize_t (*)(void* buffer, std::size_t length, unsigned int flags);

/// @brief A fresh seed: 256 bits from @p source.
///
/// @p source is asked not to block. If it cannot answer (early in boot, an old
/// kernel, a seccomp filter) or answers all zeroes, the seed is made from the
/// wall and monotonic clocks, the process and thread ids and a per-process
/// count. Such seeds still differ between the processes and threads of a host,
/// but hold far fewer than 256 random bits.
///
/// @return a seed that is never all zeroes. `errno` is left as it was.
///
/// @threadsafety Thread-safe. Allocates nothing and never throws.
[[nodiscard]] IdSeed MakeIdSeed(EntropySource source) noexcept;

/// @brief Draw a trace id that is not all zeroes. The right-most 8 bytes are
///        uniformly distributed.
[[nodiscard]] TraceId DrawTraceId(IdEngine& engine) noexcept;

/// @brief Draw a span id that is not all zeroes.
[[nodiscard]] SpanId DrawSpanId(IdEngine& engine) noexcept;

/// @brief A new trace id from the calling thread's engine.
///
/// The engine is seeded on the thread's first id, and again on its first id in
/// a forked child (issue #655; `docs/threading-model.md` §7). No call allocates
/// or takes a lock, and only those that seed make a system call, with one
/// exception: while the `pthread_atfork` child handler is not installed (before
/// its static initialiser has run, or if installing it failed), every id costs
/// a `getpid`, and `ForkGenerationFromPid`'s limits apply.
///
/// @threadsafety Thread-safe.
[[nodiscard]] TraceId GenerateTraceId() noexcept;

/// @brief A new span id from the calling thread's engine. See `GenerateTraceId`.
///
/// @threadsafety Thread-safe.
[[nodiscard]] SpanId GenerateSpanId() noexcept;

}  // namespace microtel::sdk
