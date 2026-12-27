// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "sdk/fork_aware.hpp"

#include "sdk/provider_registry.hpp"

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

}  // namespace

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
