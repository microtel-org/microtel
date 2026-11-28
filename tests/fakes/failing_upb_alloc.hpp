// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

// upb C headers use flexible array members (C99/C11, not ISO C++).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include "upb/mem/alloc.h"
#pragma GCC diagnostic pop

#include <cstddef>
#include <cstdlib>

namespace microtel::testing
{

/// @brief While alive, every allocation through upb's global allocator fails,
/// so `upb_Arena_New()` returns null. Frees still free.
///
/// upb routes every arena it creates through the mutable `upb_alloc_global`,
/// and its header names fault injection as what that hook is for. Swapping
/// its function is the only way to drive the encoder's arena-creation failure
/// path deterministically. Only for TUs that already reach upb headers (and
/// so carry the `microtel_upb_rename.h` force-include).
///
/// @threadsafety Process-wide and unsynchronised: use only in a
/// single-threaded test, and only around the call under test.
class ScopedFailingUpbAlloc
{
public:
    ScopedFailingUpbAlloc() noexcept : m_saved(upb_alloc_global.func)
    {
        upb_alloc_global.func = &Fail;
    }

    ~ScopedFailingUpbAlloc() noexcept
    {
        upb_alloc_global.func = m_saved;
    }

    ScopedFailingUpbAlloc(const ScopedFailingUpbAlloc&) = delete;
    ScopedFailingUpbAlloc& operator=(const ScopedFailingUpbAlloc&) = delete;
    ScopedFailingUpbAlloc(ScopedFailingUpbAlloc&&) = delete;
    ScopedFailingUpbAlloc& operator=(ScopedFailingUpbAlloc&&) = delete;

private:
    // upb frees by calling the same function with size 0. An arena made
    // before the swap and freed during it must still be freed.
    static void* Fail(upb_alloc* /*alloc*/,
                      void* ptr,
                      std::size_t /*oldsize*/,
                      std::size_t size) noexcept
    {
        if (size == 0)
        {
            // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
            std::free(ptr);
        }
        return nullptr;
    }

    upb_alloc_func* m_saved;
};

/// @brief While alive, upb's global allocator grants the first @p allowed
/// allocations and refuses every one after, so a test can fail an encode at
/// each of its allocation points in turn. Frees and grants go to the
/// allocator it replaced.
///
/// `Granted()` counts the allocations it let through, so one run with a large
/// budget measures how many an encode makes.
///
/// @threadsafety As `ScopedFailingUpbAlloc`: process-wide and unsynchronised.
/// The budget lives in statics, because upb hands the function only the
/// global `upb_alloc`; one instance at a time.
class ScopedCountdownUpbAlloc
{
public:
    explicit ScopedCountdownUpbAlloc(std::size_t allowed) noexcept
    {
        s_saved = upb_alloc_global.func;
        s_left = allowed;
        s_granted = 0;
        upb_alloc_global.func = &Countdown;
    }

    ~ScopedCountdownUpbAlloc() noexcept
    {
        upb_alloc_global.func = s_saved;
    }

    ScopedCountdownUpbAlloc(const ScopedCountdownUpbAlloc&) = delete;
    ScopedCountdownUpbAlloc& operator=(const ScopedCountdownUpbAlloc&) = delete;
    ScopedCountdownUpbAlloc(ScopedCountdownUpbAlloc&&) = delete;
    ScopedCountdownUpbAlloc& operator=(ScopedCountdownUpbAlloc&&) = delete;

    /// @brief Allocations granted so far.
    [[nodiscard]] static std::size_t Granted() noexcept
    {
        return s_granted;
    }

private:
    static void* Countdown(upb_alloc* alloc,
                           void* ptr,
                           std::size_t oldsize,
                           std::size_t size) noexcept
    {
        if (size != 0)
        {
            if (s_left == 0)
            {
                return nullptr;
            }
            --s_left;
            ++s_granted;
        }
        return s_saved(alloc, ptr, oldsize, size);
    }

    static inline upb_alloc_func* s_saved = nullptr;
    static inline std::size_t s_left = 0;
    static inline std::size_t s_granted = 0;
};

}  // namespace microtel::testing
