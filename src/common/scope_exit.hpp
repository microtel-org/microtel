// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <type_traits>
#include <utility>

namespace microtel::common
{

/// @brief Runs a function when the scope ends, however it ends, unless
///        `Release` was called.
///
/// For undoing a multi-step change that has no single owning type: a return
/// on an error path and an exception then take the same way out.
///
/// @tparam F `void() noexcept`: it can run during unwinding.
template <typename F>
class ScopeExit
{
    static_assert(std::is_nothrow_invocable_v<F&>, "it can run during unwinding");

public:
    explicit ScopeExit(F on_exit) noexcept(std::is_nothrow_move_constructible_v<F>)
        : m_on_exit(std::move(on_exit))
    {
    }
    ~ScopeExit() noexcept
    {
        if (m_armed)
        {
            m_on_exit();
        }
    }
    ScopeExit(const ScopeExit&) = delete;
    ScopeExit& operator=(const ScopeExit&) = delete;
    ScopeExit(ScopeExit&&) = delete;
    ScopeExit& operator=(ScopeExit&&) = delete;

    /// @brief The change is complete: keep it.
    void Release() noexcept
    {
        m_armed = false;
    }

private:
    F m_on_exit;
    bool m_armed = true;
};

}  // namespace microtel::common
