// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// microtel's private toml++ copy: its header stands alone (so it stays the
// first include here), and it does not share definitions with an application's.

// clang-format off
#include "common/config/tomlplusplus.hpp"
// clang-format on

#include "app_tomlplusplus.hpp"
#include "common/config/toml_loader.hpp"

#include <gtest/gtest.h>

// Issue #511: app_tomlplusplus.cpp is linked ahead of libmicrotel_config.a, so
// under shared names the linker would give microtel the application's parser.
TEST(TomlplusplusTest, MicrotelAndApplicationEachRunTheirOwnParser)
{
    ASSERT_GT(AppParseChecks("a = 1"), 0);

    const int before = AppChecksSoFar();
    EXPECT_FALSE(microtel::config::ParseTomlString("[;").has_value());
    EXPECT_EQ(AppChecksSoFar(), before);
}
