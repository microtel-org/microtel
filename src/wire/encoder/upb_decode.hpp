// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/ (CLAUDE.md rule 13,
// docs/memory-model.md §3.1). This header includes them, so only the
// directory's own translation units may include it.

#pragma once

#include "wire/encoder/decode_arena.hpp"

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "opentelemetry/proto/common/v1/common.upb.h"
#include "upb/mem/alloc.h"
#include "upb/mem/arena.h"
#include "upb/wire/decode.h"
#pragma GCC diagnostic pop

#include "microtel/attribute.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

/// @file
/// The parts of a upb decode the trace, metrics and logs decoders share: the
/// per-call arena over a counting, capped allocator, and the conversion of
/// common OTLP values into plain C++ ones.

namespace microtel::wire::upb_decode
{

using UpbKV = opentelemetry_proto_common_v1_KeyValue;
using UpbAnyValue = opentelemetry_proto_common_v1_AnyValue;

/// @brief A `upb_alloc` that refuses to hand out more than `cap` bytes in
///        total, so a payload that would blow up in memory fails as
///        `kUpb_DecodeStatus_OutOfMemory` (design §3.4). The `upb_alloc` must
///        be the first member: upb hands the function back a pointer to it,
///        and the function reaches the counters through that pointer.
struct CountingAlloc
{
    upb_alloc base;
    std::size_t used = 0;
    std::size_t cap = 0;
};

/// @brief The function behind `CountingAlloc`.
void* CountingAllocFunc(upb_alloc* alloc, void* ptr, std::size_t oldsize, std::size_t size);

/// @brief The bytes of the stack first block a decode under @p cap may use:
///        the whole block, or none when the cap is smaller, so a small cap
///        meets the arena exactly as it would with no block at all.
[[nodiscard]] constexpr std::size_t InitialBlockFor(std::size_t cap) noexcept
{
    return cap >= kDecodeArenaInitialBlockBytes ? kDecodeArenaInitialBlockBytes : 0;
}

/// @brief RAII owner of one decode arena and its allocator.
///
/// The arena starts in a block on the stack, which is charged to the counter
/// up front, so the cap bounds the whole arena and not only its heap blocks.
/// Neither movable nor copyable: upb keeps its state inside the block and
/// holds the allocator's address for the arena's life.
class CountingArena
{
public:
    // m_block is left uninitialised on purpose; see its declaration.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,hicpp-member-init)
    explicit CountingArena(std::size_t cap) noexcept
        : m_alloc{.base = {.func = &CountingAllocFunc}, .used = InitialBlockFor(cap), .cap = cap},
          m_arena(upb_Arena_Init(m_block.data(), m_alloc.used, &m_alloc.base))
    {
    }

    ~CountingArena() noexcept
    {
        if (m_arena != nullptr)
        {
            upb_Arena_Free(m_arena);
        }
    }

    CountingArena(const CountingArena&) = delete;
    CountingArena& operator=(const CountingArena&) = delete;
    CountingArena(CountingArena&&) = delete;
    CountingArena& operator=(CountingArena&&) = delete;

    /// @brief Borrowed; null when even the first block was over the cap.
    [[nodiscard]] upb_Arena* Get() const noexcept
    {
        return m_arena;
    }

    /// @brief Bytes the arena has taken so far, its stack block included;
    ///        never more than the cap.
    [[nodiscard]] std::size_t Used() const noexcept
    {
        return m_alloc.used;
    }

private:
    // Left uninitialised: upb writes every byte it hands out before reading
    // it, and zeroing the block on every call would cost what it saves.
    alignas(std::max_align_t) std::array<std::byte, kDecodeArenaInitialBlockBytes> m_block;
    CountingAlloc m_alloc;
    upb_Arena* m_arena;
};

/// @brief Why a `upb_Decode` failed, as a `DecodeFailure`: the arena cap and
///        the depth limit are bounds the call was given, so both are
///        `TooLarge` (design §3.7); anything else is `Malformed`.
[[nodiscard]] internal::DecodeFailure FailureFor(upb_DecodeStatus status) noexcept;

/// @brief A copy of @p v.
[[nodiscard]] std::string ToString(upb_StringView v);

/// @brief A leaf timestamp as a time point; nullopt past the range of
///        `system_clock`.
[[nodiscard]] std::optional<std::chrono::system_clock::time_point> ToTime(
    std::uint64_t ns) noexcept;

/// @brief @p v as a `TraceId` or `SpanId`; nullopt unless it has exactly that
///        id's size.
template <typename Id>
[[nodiscard]] std::optional<Id> ToId(upb_StringView v) noexcept
{
    typename Id::Bytes bytes{};
    if (v.size != bytes.size())
    {
        return std::nullopt;
    }
    std::memcpy(bytes.data(), v.data, bytes.size());
    return Id{bytes};
}

/// @brief @p v as an `AttributeValue`, by the rules of `ConvertAttributes`;
///        nullopt when it is null, has no value set, or has no
///        `AttributeValue`.
[[nodiscard]] std::optional<AttributeValue> ConvertValue(const UpbAnyValue* v);

/// @brief Append the representable attributes of @p kvs to @p out (design
///        §3.4, ICP 0015 Option B: `bytes` become lowercase hex; `kvlist`,
///        nested and mixed-type arrays have no `AttributeValue`).
/// @return how many were dropped as unrepresentable.
std::uint64_t ConvertAttributes(const UpbKV* const* kvs, std::size_t n, std::vector<KeyValue>& out);

}  // namespace microtel::wire::upb_decode
