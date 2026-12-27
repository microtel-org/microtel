// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The two build rules that the migration guide gives an application, as targets
// (see CMakeLists.txt): the library with the startup code links the shim and
// microtel::microtel, and one that only uses the API links the shim alone. Most
// of the test is that they compile and link.

#include "adapters/otelcpp/global_registration.hpp"

#include <gtest/gtest.h>

bool StartTelemetry();
bool RecordFromASharedLibrary();

TEST(OtelCppBuildRules, ASharedLibraryRecordsToTheProviderOfTheStartupLibrary)
{
    ASSERT_FALSE(RecordFromASharedLibrary());

    ASSERT_TRUE(StartTelemetry());
    EXPECT_TRUE(RecordFromASharedLibrary());

    microtel::adapters::otelcpp::UnregisterGlobally();
}
