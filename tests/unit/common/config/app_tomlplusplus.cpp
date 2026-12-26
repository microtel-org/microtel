// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Stands in for an application that uses toml++ header-only under its upstream
// namespace. Its precondition checks count instead of asserting, so a test can
// tell which copy of the parser ran in any build type.

#include "app_tomlplusplus.hpp"

#include <cstdint>
#include <string_view>
#include <type_traits>

namespace
{
int& Checks()
{
    static int s_checks = 0;
    return s_checks;
}
}  // namespace

#include <toml++/impl/preprocessor.hpp>
#undef TOML_ASSERT_ASSUME
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage) - replaces a toml++ macro
#define TOML_ASSERT_ASSUME(expr) static_cast<void>(std::is_constant_evaluated() ? 0 : ++Checks())
#include <toml++/toml.hpp>

int AppParseChecks(std::string_view text)
{
    const int before = Checks();
    static_cast<void>(toml::parse(text));
    return Checks() - before;
}

int AppChecksSoFar()
{
    return Checks();
}
