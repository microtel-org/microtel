// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The unsampled span and the static pool it lives in (ICP 0058), and the
// out-of-line SpanDeleter::operator() definition.

#include "sdk/noop_span.hpp"

#include "microtel/attribute.hpp"
#include "microtel/span.hpp"
#include "microtel/trace.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string_view>

namespace
{

/// @brief A span that records nothing and has no context.
///
/// One process-lifetime instance stands in for an unsampled span when the pool
/// below is full and allocating one fails too. The SpanDeleter for those handles holds `nullptr`,
/// so unique_ptr never releases it.
class NoopSpan : public microtel::Span
{
public:
    NoopSpan() noexcept = default;
    ~NoopSpan() noexcept override = default;

    NoopSpan(const NoopSpan&) = delete;
    NoopSpan& operator=(const NoopSpan&) = delete;
    NoopSpan(NoopSpan&&) noexcept = delete;
    NoopSpan& operator=(NoopSpan&&) noexcept = delete;

    [[nodiscard]] microtel::SpanContext GetContext() const noexcept override
    {
        return {};
    }

    [[nodiscard]] bool IsSampled() const noexcept override
    {
        return false;
    }

    // Every mutator below is empty by design, and all of them for the same
    // reason: this is the span an unsampled decision hands back. It records
    // nothing, so there is nothing for a mutator to do, and doing nothing is
    // what makes an unsampled span free. Storing the values only to discard
    // them at End() would make the disabled path cost more than the enabled
    // one. Named separately rather than shared, because each body is its own
    // interface contract.

    void SetAttribute(std::string_view /*key*/,
                      microtel::AttributeValue /*value*/) noexcept override
    {
        // Intentionally empty: an unsampled span keeps no attributes.
    }

    void AddEvent(std::string_view /*name*/,
                  microtel::AttributeSpan /*attributes*/,
                  std::chrono::system_clock::time_point /*timestamp*/) noexcept override
    {
        // Intentionally empty: an unsampled span keeps no events.
    }

    void AddLink(const microtel::SpanContext& /*linked_context*/,
                 microtel::AttributeSpan /*attributes*/) noexcept override
    {
        // Intentionally empty: an unsampled span keeps no links.
    }

    void SetStatus(microtel::StatusCode /*code*/,
                   std::string_view /*description*/) noexcept override
    {
        // Intentionally empty: an unsampled span carries no status.
    }

    void UpdateName(std::string_view /*name*/) noexcept override
    {
        // Intentionally empty: an unsampled span has no name to update.
    }

    void End(std::chrono::system_clock::time_point /*end_time*/) noexcept override
    {
        // Intentionally empty: nothing was recorded, so nothing is exported.
        // In particular there is no processor call — an unsampled span must
        // never reach OnEnd.
    }
};

/// @brief Storage that never runs its span's destructor.
///
/// A handle may be used in a static initialiser or during process exit, so the
/// shared span exists before the first and is never destroyed. The pool below
/// is constant-initialised and has no destructor for the same reason.
union ImmortalNoopSpan
{
    constexpr ImmortalNoopSpan() noexcept : span{} {}
    // Not `= default`: that would be deleted, because `span` has a destructor.
    // NOLINTNEXTLINE(modernize-use-equals-default)
    constexpr ~ImmortalNoopSpan() {}

    ImmortalNoopSpan(const ImmortalNoopSpan&) = delete;
    ImmortalNoopSpan& operator=(const ImmortalNoopSpan&) = delete;
    ImmortalNoopSpan(ImmortalNoopSpan&&) = delete;
    ImmortalNoopSpan& operator=(ImmortalNoopSpan&&) = delete;

    NoopSpan span;
};

// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
constinit ImmortalNoopSpan g_noop_instance;

/// @brief The usual unsampled span: a no-op span with its own ids.
///
/// Holds the parts of its `SpanContext` rather than the struct so that a slot
/// is one cache line. `remote` is not kept: a span started here is never.
class UnsampledSpan final : public NoopSpan
{
public:
    UnsampledSpan(const microtel::SpanContext& context, std::uint32_t slot) noexcept
        : m_trace_id(context.trace_id),
          m_span_id(context.span_id),
          m_trace_flags(context.trace_flags),
          m_slot(slot),
          m_trace_state(context.trace_state)
    {
    }

    [[nodiscard]] microtel::SpanContext GetContext() const noexcept override
    {
        return {.trace_id = m_trace_id,
                .span_id = m_span_id,
                .trace_flags = m_trace_flags,
                .trace_state = m_trace_state,
                .remote = false};
    }

    [[nodiscard]] std::uint32_t Slot() const noexcept
    {
        return m_slot;
    }

private:
    microtel::TraceId m_trace_id;
    microtel::SpanId m_span_id;
    microtel::TraceFlags m_trace_flags;
    std::uint32_t m_slot;
    microtel::TraceState m_trace_state;
};

constexpr std::size_t kSlotBytes = 64;
constexpr std::size_t kSlotsPerWord = 64;
constexpr std::size_t kWordCount = microtel::sdk::kUnsampledSpanCapacity / kSlotsPerWord;
/// Threads start this many words apart, so that they do not share a cache line.
constexpr std::size_t kWordsPerThread = 8;
constexpr std::uint64_t kFullWord = ~std::uint64_t{0};
constexpr std::size_t kCacheLineBytes = 64;
/// After finding the pool full, a thread looks only at its home word for this
/// many spans before it searches the whole bitmap again.
constexpr std::size_t kSpansBetweenSearches = 64;
/// `Slot()` of a span that was allocated because the pool was full.
constexpr std::uint32_t kNoSlot = microtel::sdk::kUnsampledSpanCapacity;

struct alignas(kSlotBytes) SlotStorage
{
    std::array<std::byte, kSlotBytes> bytes;
};
static_assert(sizeof(UnsampledSpan) <= kSlotBytes);
static_assert(alignof(UnsampledSpan) <= kSlotBytes);
static_assert(kWordCount % kWordsPerThread == 0);

/// @brief Where a thread looks for a free slot.
struct ThreadWords
{
    std::size_t home;  ///< looked at first; the first 128 threads share none
    /// Where the last slot came from while `home` was full. From `kWordCount`
    /// up it is a pause instead, set on finding the pool full: how many spans to
    /// go before the next search. One member for both, so that the usual path
    /// ends a pause with the store that it makes anyway.
    std::size_t last;
};

// Zero-initialised, so the pool costs address space until its slots are used,
// and trivially destructible, so a handle may be released during process exit.
// A set bit in `g_slots_in_use` is a slot that holds an UnsampledSpan.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::array<SlotStorage, microtel::sdk::kUnsampledSpanCapacity> g_slots{};
alignas(
    kCacheLineBytes) constinit std::array<std::atomic<std::uint64_t>, kWordCount> g_slots_in_use{};
constinit std::atomic<std::size_t> g_threads_seen{0};
// NOLINTNEXTLINE(readability-identifier-naming)
constinit thread_local std::optional<ThreadWords> tl_words;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

/// @brief Set a clear bit of @p word and return its index, if there is one.
///
/// The acquire pairs with `ReleaseUnsampledSpan`'s release, so the slot's last
/// owner is done with it before this one constructs into it.
std::optional<std::size_t> ClaimBit(std::atomic<std::uint64_t>& word) noexcept
{
    std::uint64_t used = word.load(std::memory_order_relaxed);
    while (used != kFullWord)
    {
        const auto bit = static_cast<std::size_t>(std::countr_one(used));
        if (word.compare_exchange_weak(used,
                                       used | (std::uint64_t{1} << bit),
                                       std::memory_order_acquire,
                                       std::memory_order_relaxed))
        {
            return bit;
        }
    }
    return std::nullopt;
}

/// @brief Claim a slot of @p word, which is an index into `g_slots_in_use`.
std::optional<std::size_t> ClaimInWord(std::size_t word) noexcept
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    const auto bit = ClaimBit(g_slots_in_use[word]);
    if (!bit.has_value())
    {
        return std::nullopt;
    }
    return (word * kSlotsPerWord) + *bit;
}

ThreadWords& WordsOfThisThread() noexcept
{
    if (!tl_words.has_value())
    {
        const std::size_t thread = g_threads_seen.fetch_add(1, std::memory_order_relaxed);
        const std::size_t home = (thread * kWordsPerThread) % kWordCount;
        tl_words = ThreadWords{.home = home, .last = home};
    }
    return *tl_words;
}

/// @brief Claim a free slot, or nothing if every word was full when looked at.
///
/// A search of a full pool is expensive, so its result stands for the thread's
/// next `kSpansBetweenSearches` spans, unless its home word has room.
///
/// `home` comes first, so a thread that spilled onto other threads' words
/// returns to its own as soon as one of its slots there is free.
std::optional<std::size_t> ClaimSlot() noexcept
{
    ThreadWords& words = WordsOfThisThread();
    if (const auto slot = ClaimInWord(words.home); slot.has_value())
    {
        words.last = words.home;
        return slot;
    }
    if (words.last > kWordCount)
    {
        --words.last;
        return std::nullopt;
    }
    const std::size_t first = words.last == kWordCount ? words.home : words.last;
    for (std::size_t i = 0; i < kWordCount; ++i)
    {
        const std::size_t word = (first + i) % kWordCount;
        if (const auto slot = ClaimInWord(word); slot.has_value())
        {
            words.last = word;
            return slot;
        }
    }
    words.last = kWordCount + kSpansBetweenSearches;
    return std::nullopt;
}

/// @brief `SpanDeleter` for a pooled span: destroy it, then free its slot.
void ReleaseUnsampledSpan(microtel::Span* span) noexcept
{
    // Set only by MakeUnsampledHandle, on a span it made.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
    auto* const unsampled = static_cast<UnsampledSpan*>(span);
    const std::size_t slot = unsampled->Slot();
    std::destroy_at(unsampled);
    const std::uint64_t bit = std::uint64_t{1} << (slot % kSlotsPerWord);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    g_slots_in_use[slot / kSlotsPerWord].fetch_and(~bit, std::memory_order_release);
}

}  // namespace

namespace microtel
{

namespace internal
{

void SpanDeleter::operator()(Span* span) const noexcept
{
    if (deleter != nullptr)
    {
        deleter(span);
    }
}

}  // namespace internal

namespace sdk
{

namespace
{

/// @brief An unsampled span on the heap, for when the pool is full.
SpanHandle AllocateUnsampledHandle(const SpanContext& context) noexcept
{
    std::unique_ptr<UnsampledSpan> span{new (std::nothrow) UnsampledSpan(context, kNoSlot)};
    if (span == nullptr)
    {
        return SpanHandle{&g_noop_instance.span, internal::SpanDeleter{nullptr}};
    }
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory) — intentional: this IS the owning deleter
    return SpanHandle{span.release(), internal::SpanDeleter{[](Span* s) noexcept { delete s; }}};
}

}  // namespace

SpanHandle MakeUnsampledHandle(const SpanContext& context) noexcept
{
    const auto slot = ClaimSlot();
    if (!slot.has_value())
    {
        return AllocateUnsampledHandle(context);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index)
    void* const storage = g_slots[*slot].bytes.data();
    auto* const span = std::construct_at(
        static_cast<UnsampledSpan*>(storage), context, static_cast<std::uint32_t>(*slot));
    return SpanHandle{span, internal::SpanDeleter{&ReleaseUnsampledSpan}};
}

}  // namespace sdk

}  // namespace microtel
