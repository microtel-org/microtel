// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/fork_aware.hpp"

#include "sdk/provider_registry.hpp"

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

/// Atomic slots and nothing else, for the reasons `Registry` in
/// provider_registry.hpp gives: a fork child handler walks it.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
constinit std::array<std::atomic<ForkClosable*>, kMaxForkClosables> g_closables{};

/// Replace the first slot that holds @p from by @p to, if there is one.
void ReplaceFirst(ForkClosable* from, ForkClosable* to) noexcept
{
    for (auto& slot : g_closables)
    {
        ForkClosable* expected = from;
        if (slot.compare_exchange_strong(expected, to))
        {
            return;
        }
    }
}

}  // namespace

void RegisterForkClosable(ForkClosable& closable) noexcept
{
    ReplaceFirst(nullptr, &closable);
}

void DeregisterForkClosable(ForkClosable& closable) noexcept
{
    ReplaceFirst(&closable, nullptr);
}

void CloseForkClosables() noexcept
{
    for (const auto& slot : g_closables)
    {
        if (auto* const closable = slot.load(); closable != nullptr)
        {
            closable->CloseInForkedChild();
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
