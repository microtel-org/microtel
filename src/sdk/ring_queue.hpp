// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

namespace microtel::sdk
{

/// @brief The batch processors' record queue: a FIFO over a ring of slots
///        that grows on demand and never shrinks (`memory-model.md` §8.2).
///
/// `std::deque` was the queue until phase 2.3. A queued span or log record is
/// larger than libstdc++'s 512-byte deque block, so every push allocated a
/// node and every pop freed one, both under the processor's `m_mu`: one
/// allocation per `Span::End` and `Log::Emit` on the caller thread, and a
/// worker holding the lock through a free per record it drained. The ring
/// allocates only when it grows, so once it has reached the deepest queue
/// seen a push and a pop allocate nothing.
///
/// What it costs is that the slots are kept: the ring holds
/// `sizeof(T)` times the deepest queue it has seen, rounded up to a power of
/// two, for as long as it lives. The processors' `max_queue_size` bounds
/// that depth.
///
/// @tparam T the queued item. Every slot holds one: default-constructed when
///         the ring grows, moved from once popped. It must be
///         default-constructible, and nothrow move-constructible and
///         move-assignable.
///
/// @threadsafety None; the owning processor's `m_mu` guards it.
template <typename T>
class RingQueue final
{
    static_assert(std::is_default_constructible_v<T>);
    static_assert(std::is_nothrow_move_constructible_v<T>);
    static_assert(std::is_nothrow_move_assignable_v<T>);

public:
    RingQueue() noexcept = default;

    /// @brief How many items are queued.
    [[nodiscard]] std::size_t Size() const noexcept
    {
        return m_size;
    }

    /// @brief Whether nothing is queued.
    [[nodiscard]] bool Empty() const noexcept
    {
        return m_size == 0;
    }

    /// @brief How many items fit before the next push grows the ring.
    [[nodiscard]] std::size_t Capacity() const noexcept
    {
        return m_slots.size();
    }

    /// @brief The oldest item. @pre `!Empty()`.
    [[nodiscard]] T& Front() noexcept
    {
        return m_slots[m_head];
    }

    /// @brief Queue @p item after every other.
    ///
    /// Allocates only when the ring is full, doubling it.
    /// @throws std::bad_alloc or std::length_error if it must grow and
    ///         cannot; the queue is then unchanged.
    void PushBack(T&& item)
    {
        if (m_size == m_slots.size())
        {
            Grow();
        }
        m_slots[Index(m_size)] = std::move(item);
        ++m_size;
    }

    /// @brief Discard the oldest item, releasing what it owns. @pre `!Empty()`.
    ///
    /// The item is moved out and destroyed here, so the slot keeps only a
    /// moved-from husk until a push reuses it. To take the item rather than
    /// discard it, use `PopFrontInto`, which moves it once.
    void PopFront() noexcept
    {
        {
            [[maybe_unused]] const T discarded(std::move(m_slots[m_head]));
        }
        Advance();
    }

    /// @brief Move the oldest item onto the end of @p out and drop it from the
    ///        queue. @pre `!Empty()`.
    ///
    /// The item is moved exactly once. Its slot keeps the moved-from husk
    /// until a push overwrites it, so a `T` whose moved-from state still owns
    /// something holds it until then; the processors' items own only
    /// `std::string`, `std::vector` and `std::shared_ptr` members, which a
    /// move leaves empty.
    /// @throws what `out.push_back` throws; the queue is then unchanged.
    void PopFrontInto(std::vector<T>& out)
    {
        out.push_back(std::move(m_slots[m_head]));
        Advance();
    }

private:
    /// @brief The first capacity the ring grows to.
    static constexpr std::size_t kInitialCapacity = 16;

    /// @brief Drop the front slot from the queue.
    void Advance() noexcept
    {
        m_head = Index(1);
        --m_size;
    }

    /// @brief The slot @p offset places after the front.
    [[nodiscard]] std::size_t Index(std::size_t offset) const noexcept
    {
        // Capacity is a power of two, so the mask is the modulus.
        return (m_head + offset) & (m_slots.size() - 1U);
    }

    /// @brief Double the ring, moving the items to its start in order.
    void Grow()
    {
        std::vector<T> slots(std::max(kInitialCapacity, m_slots.size() * 2U));
        for (std::size_t i = 0; i < m_size; ++i)
        {
            slots[i] = std::move(m_slots[Index(i)]);
        }
        m_slots.swap(slots);
        m_head = 0;
    }

    std::vector<T> m_slots;
    std::size_t m_head = 0;
    std::size_t m_size = 0;
};

}  // namespace microtel::sdk
