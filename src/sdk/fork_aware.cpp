// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/fork_aware.hpp"

#include "sdk/provider_registry.hpp"

#include <algorithm>
#include <array>
#include <atomic>

#include <unistd.h>

namespace microtel::sdk
{

namespace
{

/// Everything this process has abandoned, newest first. Never read by
/// microtel: it only keeps the objects reachable.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::atomic<Abandonable*> g_abandoned{nullptr};  // NOSONAR(cpp:S5421) mutable by design

/// A registration. `inherited` says that a fork child handler closed the object
/// in this process; it is not kept in the object, which may be gone by the time
/// another thread looks for a slot to take.
struct ClosableSlot
{
    std::atomic<ForkClosable*> closable{nullptr};
    std::atomic<bool> inherited{false};
};

/// Atomics and nothing else, for the reasons `Registry` in
/// provider_registry.hpp gives: a fork child handler walks it.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::array<ClosableSlot, kMaxForkClosables> g_closables{};

/// Put @p closable in a free slot. @return false if there is none.
[[nodiscard]] bool TakeFreeSlot(ForkClosable& closable) noexcept
{
    return std::ranges::any_of(g_closables,
                               [&closable](ClosableSlot& slot)
                               {
                                   ForkClosable* expected = nullptr;
                                   return slot.closable.compare_exchange_strong(expected,
                                                                                &closable);
                               });
}

/// Put @p closable in the place of an inherited one, if there is one.
///
/// Clearing the mark claims the slot, so two threads cannot take the same one.
/// A fork between the two steps finds the old object unmarked; the handler
/// closes it once more and marks it again.
void TakeInheritedSlot(ForkClosable& closable) noexcept
{
    const auto claimed = std::ranges::find_if(
        g_closables, [](ClosableSlot& slot) { return slot.inherited.exchange(false); });
    if (claimed != g_closables.end())
    {
        claimed->closable.store(&closable);
    }
}

}  // namespace

void RegisterForkClosable(ForkClosable& closable) noexcept
{
    if (!TakeFreeSlot(closable))
    {
        TakeInheritedSlot(closable);
    }
}

void DeregisterForkClosable(ForkClosable& closable) noexcept
{
    const auto slot = std::ranges::find_if(g_closables,
                                           [&closable](const ClosableSlot& candidate)
                                           { return candidate.closable.load() == &closable; });
    if (slot != g_closables.end())
    {
        // The mark first: a free slot must not carry one.
        slot->inherited.store(false);
        slot->closable.store(nullptr);
    }
}

void CloseForkClosables() noexcept
{
    for (ClosableSlot& slot : g_closables)
    {
        if (auto* const closable = slot.closable.load(); closable != nullptr)
        {
            closable->CloseInForkedChild();
            slot.inherited.store(true);
        }
    }
}

ProcessMark::ProcessMark() noexcept : m_fork_count(ForkSweepRuns()), m_pid(::getpid()) {}

bool ProcessMark::Inherited() const noexcept
{
    return m_fork_count != ForkSweepRuns() || m_pid != ::getpid();
}

void Abandonable::Abandon(Abandonable& object) noexcept
{
    object.m_next = g_abandoned.load();
    while (!g_abandoned.compare_exchange_weak(object.m_next, &object))
    {
        // object.m_next now holds the head another thread put there.
    }
}

}  // namespace microtel::sdk
