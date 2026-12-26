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
#include "leaf/vectors/leaf_logs_vectors.h"
#include "leaf/vectors/leaf_metrics_vectors.h"
#include "leaf/vectors/leaf_vectors.h"
#include "leaf_dual.h"
#include "leaf_internal.h"

#include <gtest/gtest.h>

#include <algorithm>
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
constexpr std::size_t kMaxProgramBytes = 2048;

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

TEST(LeafBackendDiffTest, EveryLogsGoldenVector_IsByteIdentical)
{
    ASSERT_GT(microtel_leaf_test_logs_vector_count(), 0U);
    for (std::size_t i = 0; i < microtel_leaf_test_logs_vector_count(); ++i)
    {
        const ld::Outcome out = ld::CompareLogsVector(i);
        EXPECT_TRUE(out.mismatch.empty())
            << microtel_leaf_test_logs_vector_name(i) << ": " << out.mismatch;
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
    std::size_t histogram_points = 0;
    std::size_t log_records = 0;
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
        histogram_points += out.histogram_points;
        log_records += out.log_records;
    }
    // The programs must actually reach the encoder, or this proves nothing;
    // with series in the metrics payloads, histograms among them, and records
    // in the logs ones.
    EXPECT_GT(encodes, static_cast<std::size_t>(kPrograms));
    EXPECT_GT(points, static_cast<std::size_t>(kPrograms));
    EXPECT_GT(histogram_points, static_cast<std::size_t>(kPrograms) / 8);
    EXPECT_GT(log_records, static_cast<std::size_t>(kPrograms) / 2);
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

using LogsBackend = microtel_leaf_status_t (*)(const microtel_leaf_internal_logs_batch*,
                                               const microtel_leaf_internal_sink*,
                                               void*,
                                               std::size_t,
                                               std::size_t*);

constexpr std::array<LogsBackend, 2> kLogsBackends = {&microtel_leaf_internal_encode_upb_logs,
                                                      &microtel_leaf_internal_encode_wire_logs};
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

// The same for a logs batch: no Resource attribute, no scope, no record.
TEST(LeafBackendDirectTest, EmptyLogsResourceAndScope_AreStillEmitted)
{
    std::vector<std::uint8_t> record(kRecordBytes);
    microtel_leaf_config_t cfg{};
    cfg.struct_size = sizeof(cfg);
    cfg.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
    cfg.random_bytes = &FillZero;
    microtel_leaf_t leaf{};
    ASSERT_EQ(microtel_leaf_init(&leaf, sizeof(leaf), &cfg, record.data(), record.size()),
              MICROTEL_LEAF_OK);
    microtel_leaf_internal_logs_batch batch{};
    batch.core = leaf.microtel_private;

    // Request { resource_logs { resource {} scope_logs { scope {} } } }
    const std::vector<std::uint8_t> expected = {0x0A, 0x06, 0x0A, 0x00, 0x12, 0x02, 0x0A, 0x00};
    for (std::size_t i = 0; i < kLogsBackends.size(); ++i)
    {
        std::vector<std::uint8_t> out(kOutBytes);
        microtel_leaf_internal_sink sink{};
        sink.buf = out.data();
        sink.cap = out.size();
        std::size_t written = 0;
        ASSERT_EQ(kLogsBackends.at(i)(&batch, &sink, nullptr, 0, &written), MICROTEL_LEAF_OK)
            << kBackendNames.at(i);
        out.resize(written);
        EXPECT_EQ(out, expected) << kBackendNames.at(i);
    }
    microtel_leaf_free(&leaf);
}

// ---------------------------------------------------------------------------
// Doubles keep their bit pattern on every backend (§2.3 rule 4)
// ---------------------------------------------------------------------------

// A signalling NaN: the quiet bit (51) clear. An x87 FPU (i686) sets that bit
// when it loads the value, so a backend that passes the double by value can
// change it.
constexpr std::uint64_t kSignalingNan = 0x7FF1E53213B438F4ULL;
constexpr std::size_t kNanOutBytes = 1024;

std::uint64_t ReadFixedClock(void* /*ctx*/)
{
    constexpr std::uint64_t kNow = 5000;
    return kNow;
}

void FillCounting(void* ctx, std::uint8_t* out, std::size_t len)
{
    auto* next = static_cast<std::uint8_t*>(ctx);
    for (std::size_t i = 0; i < len; ++i)
    {
        out[i] = ++*next;
    }
}

microtel_leaf_kv_t NanKv()
{
    microtel_leaf_kv_t kv{};
    kv.key = "nan";
    kv.key_len = 3;
    kv.type = MICROTEL_LEAF_VALUE_DOUBLE;
    std::memcpy(&kv.value.d, &kSignalingNan, sizeof(kSignalingNan));
    return kv;
}

bool HasNanBits(const std::vector<std::uint8_t>& payload)
{
    std::array<std::uint8_t, sizeof(kSignalingNan)> bits{};
    for (std::size_t i = 0; i < bits.size(); ++i)
    {
        bits.at(i) = static_cast<std::uint8_t>(kSignalingNan >> (8U * i));
    }
    return std::search(payload.begin(), payload.end(), bits.begin(), bits.end()) != payload.end();
}

// One leaf per backend, built the same way; returns each backend's payload.
template <typename Build>
std::array<std::vector<std::uint8_t>, 2> EncodeOnEachBackend(const Build& build)
{
    const std::array<microtel_leaf_dual_backend, 2> backends = {MICROTEL_LEAF_DUAL_UPB,
                                                                MICROTEL_LEAF_DUAL_WIRE};
    std::array<std::vector<std::uint8_t>, 2> payloads;
    for (std::size_t i = 0; i < backends.size(); ++i)
    {
        std::uint8_t random = 0;
        std::vector<std::uint8_t> record(kRecordBytes);
        microtel_leaf_config_t cfg{};
        cfg.struct_size = sizeof(cfg);
        cfg.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
        cfg.now_ns = &ReadFixedClock;
        cfg.random_bytes = &FillCounting;
        cfg.random_ctx = &random;
        microtel_leaf_t leaf{};
        EXPECT_EQ(microtel_leaf_init(&leaf, sizeof(leaf), &cfg, record.data(), record.size()),
                  MICROTEL_LEAF_OK);
        microtel_leaf_dual_select(backends.at(i));
        payloads.at(i) = build(&leaf);
        microtel_leaf_free(&leaf);
    }
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_UPB);
    return payloads;
}

TEST(LeafBackendDoubleBitsTest, SignalingNanSpanAttribute_KeepsItsBits)
{
    const auto payloads = EncodeOnEachBackend(
        [](microtel_leaf_t* leaf)
        {
            const microtel_leaf_kv_t kv = NanKv();
            microtel_leaf_span_t span = 0;
            EXPECT_EQ(microtel_leaf_span_start(
                          leaf, &span, "s", 1, MICROTEL_LEAF_SPAN_KIND_INTERNAL, nullptr),
                      MICROTEL_LEAF_OK);
            EXPECT_EQ(microtel_leaf_span_set_attribute(leaf, span, &kv), MICROTEL_LEAF_OK);
            EXPECT_EQ(microtel_leaf_span_end(leaf, span), MICROTEL_LEAF_OK);
            std::vector<std::uint8_t> out(kNanOutBytes);
            std::size_t written = 0;
            EXPECT_EQ(microtel_leaf_encode(leaf, out.data(), out.size(), &written),
                      MICROTEL_LEAF_OK);
            out.resize(written);
            return out;
        });
    EXPECT_EQ(payloads.at(0), payloads.at(1));
    EXPECT_TRUE(HasNanBits(payloads.at(0))) << "upb changed the double's bits";
    EXPECT_TRUE(HasNanBits(payloads.at(1))) << "wire changed the double's bits";
}

TEST(LeafBackendDoubleBitsTest, SignalingNanPointAttributeAndGauge_KeepTheirBits)
{
    static const microtel_leaf_instrument_desc_t kGauge = {"g",
                                                           1,
                                                           nullptr,
                                                           0,
                                                           MICROTEL_LEAF_METRIC_KIND_GAUGE,
                                                           MICROTEL_LEAF_VALUE_DOUBLE,
                                                           nullptr,
                                                           0};
    const auto payloads = EncodeOnEachBackend(
        [](microtel_leaf_t* leaf)
        {
            std::vector<std::uint8_t> series(kRecordBytes);
            microtel_leaf_metrics_config_t mc{};
            mc.struct_size = sizeof(mc);
            mc.instruments = &kGauge;
            mc.instrument_count = 1;
            EXPECT_EQ(microtel_leaf_metrics_attach(leaf, &mc, series.data(), series.size()),
                      MICROTEL_LEAF_OK);
            const microtel_leaf_kv_t kv = NanKv();
            double value = 0;
            std::memcpy(&value, &kSignalingNan, sizeof(value));
            EXPECT_EQ(microtel_leaf_gauge_set_f64(leaf, 0, value, &kv, 1), MICROTEL_LEAF_OK);
            std::vector<std::uint8_t> out(kNanOutBytes);
            std::size_t written = 0;
            EXPECT_EQ(microtel_leaf_metrics_encode(leaf, out.data(), out.size(), &written),
                      MICROTEL_LEAF_OK);
            out.resize(written);
            return out;
        });
    // The gauge value reaches the leaf by value, which an x87 caller may
    // already have quieted; it must still come out the same from both
    // backends. The attribute reaches it by pointer and keeps its bits.
    EXPECT_EQ(payloads.at(0), payloads.at(1));
    EXPECT_TRUE(HasNanBits(payloads.at(0))) << "upb changed the double's bits";
    EXPECT_TRUE(HasNanBits(payloads.at(1))) << "wire changed the double's bits";
}

}  // namespace
