// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Byte identity between the upb and wire backends in one binary
// (docs/leaf-concentrator-design.md §7.2), through microtel_leaf_dual. The
// deterministic half of tests/fuzz/leaf_backend_diff_fuzz.cpp: every golden
// vector, and a fixed set of pseudo-random builder programs, so the
// differential check runs on every PR and not only in the periodic fuzz job.

#include "microtel/leaf.h"

#include "leaf/diff/leaf_diff_program.hpp"
#include "leaf/vectors/leaf_metrics_vectors.h"
#include "leaf/vectors/leaf_vectors.h"
#include "leaf_internal.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

namespace
{

namespace ld = microtel::leaf_diff;

constexpr std::uint32_t kSeed = 20260926U;
constexpr int kPrograms = 2000;
constexpr std::size_t kMaxProgramBytes = 1024;

TEST(LeafBackendDiffTest, EveryGoldenVector_IsByteIdentical)
{
    ASSERT_GT(microtel_leaf_test_vector_count(), 0U);
    for (std::size_t i = 0; i < microtel_leaf_test_vector_count(); ++i)
    {
        const ld::Outcome out = ld::CompareVector(i);
        EXPECT_TRUE(out.mismatch.empty())
            << microtel_leaf_test_vector_name(i) << ": " << out.mismatch;
    }
}

TEST(LeafBackendDiffTest, EveryMetricsGoldenVector_IsByteIdentical)
{
    ASSERT_GT(microtel_leaf_test_metrics_vector_count(), 0U);
    for (std::size_t i = 0; i < microtel_leaf_test_metrics_vector_count(); ++i)
    {
        const ld::Outcome out = ld::CompareMetricsVector(i);
        EXPECT_TRUE(out.mismatch.empty())
            << microtel_leaf_test_metrics_vector_name(i) << ": " << out.mismatch;
    }
}

TEST(LeafBackendDiffTest, RandomPrograms_AreByteIdentical)
{
    // A fixed seed is deliberate: the same programs run on every PR, so a
    // mismatch reproduces; the fuzz target explores beyond them.
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
    std::mt19937 rng(kSeed);
    std::uniform_int_distribution<std::size_t> length(0, kMaxProgramBytes);
    std::uniform_int_distribution<int> byte(0, UINT8_MAX);
    std::size_t encodes = 0;
    std::size_t points = 0;
    for (int p = 0; p < kPrograms; ++p)
    {
        std::vector<std::uint8_t> program(length(rng));
        for (auto& b : program)
        {
            b = static_cast<std::uint8_t>(byte(rng));
        }
        const ld::Outcome out = ld::RunProgram(program.data(), program.size());
        ASSERT_TRUE(out.mismatch.empty()) << "program " << p << ": " << out.mismatch;
        encodes += out.encodes;
        points += out.metrics_points;
    }
    // The programs must actually reach the encoder, or this proves nothing;
    // and for metrics, with series in the payloads.
    EXPECT_GT(encodes, static_cast<std::size_t>(kPrograms));
    EXPECT_GT(points, static_cast<std::size_t>(kPrograms));
}

// ---------------------------------------------------------------------------
// The backends called directly, for what the public API cannot reach
// ---------------------------------------------------------------------------

using Backend = microtel_leaf_status_t (*)(const microtel_leaf_internal_batch*,
                                           const microtel_leaf_internal_sink*,
                                           void*,
                                           std::size_t,
                                           std::size_t*);

constexpr std::array<Backend, 2> kBackends = {&microtel_leaf_internal_encode_upb,
                                              &microtel_leaf_internal_encode_wire};
constexpr std::array<const char*, 2> kBackendNames = {"upb", "wire"};

using MetricsBackend = microtel_leaf_status_t (*)(const microtel_leaf_internal_metrics_batch*,
                                                  const microtel_leaf_internal_sink*,
                                                  void*,
                                                  std::size_t,
                                                  std::size_t*);

constexpr std::array<MetricsBackend, 2> kMetricsBackends = {
    &microtel_leaf_internal_encode_upb_metrics, &microtel_leaf_internal_encode_wire_metrics};
constexpr std::size_t kRecordBytes = 1024;
constexpr std::size_t kOutBytes = 64;

void FillZero(void* /*ctx*/, std::uint8_t* out, std::size_t len)
{
    std::memset(out, 0, len);
}

// Through the API the Resource always carries the reserved attributes (§3.8),
// so an empty Resource is reachable only with a batch built by hand: no
// configured or reserved attributes, no scope, no spans. Every backend still
// writes ResourceSpans.resource and ScopeSpans.scope, as empty messages.
TEST(LeafBackendDirectTest, EmptyResourceAndScope_AreStillEmitted)
{
    std::vector<std::uint8_t> record(kRecordBytes);
    microtel_leaf_config_t cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    cfg.random_bytes = &FillZero;
    microtel_leaf_t leaf{};
    ASSERT_EQ(microtel_leaf_init(&leaf, sizeof(leaf), &cfg, record.data(), record.size()),
              MICROTEL_LEAF_OK);
    microtel_leaf_internal_batch batch{};
    batch.core = leaf.microtel_private;  // where leaf_core.c keeps its state

    // Request { resource_spans { resource {} scope_spans { scope {} } } }
    const std::vector<std::uint8_t> expected = {0x0A, 0x06, 0x0A, 0x00, 0x12, 0x02, 0x0A, 0x00};
    for (std::size_t i = 0; i < kBackends.size(); ++i)
    {
        std::vector<std::uint8_t> out(kOutBytes);
        microtel_leaf_internal_sink sink{};
        sink.buf = out.data();
        sink.cap = out.size();
        std::size_t written = 0;
        ASSERT_EQ(kBackends.at(i)(&batch, &sink, nullptr, 0, &written), MICROTEL_LEAF_OK)
            << kBackendNames.at(i);
        out.resize(written);
        EXPECT_EQ(out, expected) << kBackendNames.at(i);
    }
    microtel_leaf_free(&leaf);
}

// The same for a metrics batch: no Resource attribute, no scope, no metric.
TEST(LeafBackendDirectTest, EmptyMetricsResourceAndScope_AreStillEmitted)
{
    std::vector<std::uint8_t> record(kRecordBytes);
    microtel_leaf_config_t cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    cfg.random_bytes = &FillZero;
    microtel_leaf_t leaf{};
    ASSERT_EQ(microtel_leaf_init(&leaf, sizeof(leaf), &cfg, record.data(), record.size()),
              MICROTEL_LEAF_OK);
    microtel_leaf_internal_metrics_batch batch{};
    batch.core = leaf.microtel_private;

    // Request { resource_metrics { resource {} scope_metrics { scope {} } } }
    const std::vector<std::uint8_t> expected = {0x0A, 0x06, 0x0A, 0x00, 0x12, 0x02, 0x0A, 0x00};
    for (std::size_t i = 0; i < kMetricsBackends.size(); ++i)
    {
        std::vector<std::uint8_t> out(kOutBytes);
        microtel_leaf_internal_sink sink{};
        sink.buf = out.data();
        sink.cap = out.size();
        std::size_t written = 0;
        ASSERT_EQ(kMetricsBackends.at(i)(&batch, &sink, nullptr, 0, &written), MICROTEL_LEAF_OK)
            << kBackendNames.at(i);
        out.resize(written);
        EXPECT_EQ(out, expected) << kBackendNames.at(i);
    }
    microtel_leaf_free(&leaf);
}

}  // namespace
