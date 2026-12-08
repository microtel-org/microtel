# Copyright (c) 2026 The microtel Authors.
# SPDX-License-Identifier: Apache-2.0
#
# Unit tests for src/common/ (layer-independent utilities).

add_subdirectory(raii)

# Issue #572: the saturating deadline helper, header-only.
microtel_add_test(
    NAME    deadline_test
    SOURCES deadline_test.cpp)
target_include_directories(deadline_test PRIVATE ${PROJECT_SOURCE_DIR}/src)

# #568 — SaturatingAdd, for sums of configured bounds.
microtel_add_test(
    NAME    saturating_test
    SOURCES saturating_test.cpp)
target_include_directories(saturating_test PRIVATE ${PROJECT_SOURCE_DIR}/src)

# M6-A: config layer unit tests.
add_subdirectory(config)

# M6-B: auth provider unit tests.
add_subdirectory(auth)
