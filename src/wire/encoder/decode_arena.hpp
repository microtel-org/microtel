// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>

/// @file
/// What the upb decoders behind the leaf receiver share about their per-call
/// arena, without a upb type: the size of its stack first block and the
/// stats a test or fuzzer may observe.

namespace microtel::wire
{

/// @brief The decode arena's first block, on the calling thread's stack. Used
///        only when `max_arena_bytes` is at least this large, and counted
///        against it like any other block.
inline constexpr std::size_t kDecodeArenaInitialBlockBytes = 4096;

/// @brief What one `Decode` call's arena cost, for tests and the fuzzers
///        (`docs/leaf-concentrator-design.md` §7.3: "the decode arena never
///        exceeds its cap").
struct DecodeArenaStats
{
    /// bytes the arena took: its stack first block, if it had one, and what
    /// the counting allocator handed out
    std::size_t used = 0;
    std::size_t cap = 0;  ///< the `max_arena_bytes` the call was given
};

}  // namespace microtel::wire
