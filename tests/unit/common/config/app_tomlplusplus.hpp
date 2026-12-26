// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string_view>

/// @brief Parses `text` with the application's own header-only toml++.
/// @return How many of that copy's precondition checks ran.
int AppParseChecks(std::string_view text);

/// @brief Precondition checks run by the application's copy so far, whoever called it.
int AppChecksSoFar();
