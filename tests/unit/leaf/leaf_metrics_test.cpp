// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Leaf metrics unit and golden-vector tests (docs/leaf-metrics-logs-design.md
// §2, §6): counter, up-down counter and gauge, run against the backend the
// binary is linked with. This source builds microtel_leaf_metrics_upb_test and
// microtel_leaf_metrics_wire_test (metrics only, MICROTEL_LEAF_TRACES=0) and
// microtel_leaf_metrics_dual_test (traces and metrics, for what the two
// signals share: the counters each encode resets). Every payload is decoded
// with upb and checked field by field.

#include "microtel/leaf.h"

#include "leaf/vectors/leaf_metrics_vectors.h"
#include "leaf_metrics_decode.hpp"

#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
#include "leaf_dual.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#if !MICROTEL_LEAF_METRICS || !MICROTEL_LEAF_METRIC_COUNTER ||                                     \
    !MICROTEL_LEAF_METRIC_UPDOWN_COUNTER || !MICROTEL_LEAF_METRIC_GAUGE
#error "leaf_metrics_test.cpp needs metrics with the counter, up-down counter and gauge kinds"
#endif

namespace
{

namespace lt = microtel::leaf_test;

constexpr std::size_t kRecordSize = 512;
constexpr std::size_t kSeriesSize = 2048;
constexpr std::size_t kOutSize = 8192;
constexpr std::uint64_t kClockStart = 1000000;
constexpr std::uint64_t kClockStep = 1000;
constexpr std::uint64_t kSyncUnix = 1700000000000000000ULL;
constexpr std::uint32_t kBootId = 0x1234;
constexpr std::uint8_t kCanary = 0xA5;
constexpr int kCumulative = 2;  // AGGREGATION_TEMPORALITY_CUMULATIVE
constexpr std::size_t kMisalign = 4;

// Indexes into kInstruments.
constexpr microtel_leaf_instrument_t kCounter = 0;
constexpr microtel_leaf_instrument_t kUpDown = 1;
constexpr microtel_leaf_instrument_t kGaugeDouble = 2;
constexpr microtel_leaf_instrument_t kGaugeInt = 3;

constexpr microtel_leaf_instrument_desc_t Desc(const char* name,
                                               const char* unit,
                                               microtel_leaf_metric_kind_t kind,
                                               microtel_leaf_value_type_t type)
{
    return {name,
            std::char_traits<char>::length(name),
            unit,
            unit == nullptr ? 0 : std::char_traits<char>::length(unit),
            kind,
            type,
            nullptr,
            0};
}

// A descriptor whose kind is past the last one. C allows any int in the
// enum's storage; C++ does not, so the value is copied in as bytes.
microtel_leaf_instrument_desc_t UnknownKind()
{
    constexpr int kPastTheLastKind = 4;
    static_assert(sizeof(microtel_leaf_metric_kind_t) == sizeof(int));
    microtel_leaf_instrument_desc_t d =
        Desc("x", nullptr, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64);
    std::memcpy(&d.kind, &kPastTheLastKind, sizeof(kPastTheLastKind));
    return d;
}

// The instrument table: borrowed by the leaf, so it lives for the program.
constexpr std::array<microtel_leaf_instrument_desc_t, 5> kInstruments = {
    Desc("requests", "1", MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64),
    Desc("queue.depth",
         nullptr,
         MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER,
         MICROTEL_LEAF_VALUE_INT64),
    Desc("temp", "Cel", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_DOUBLE),
    Desc("rssi", "dBm", MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_INT64),
    Desc("never.recorded", nullptr, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64),
};

struct FakeClock
{
    std::uint64_t now = kClockStart;
};

std::uint64_t ReadClock(void* ctx)
{
    auto* clock = static_cast<FakeClock*>(ctx);
    const std::uint64_t t = clock->now;
    clock->now += kClockStep;
    return t;
}

void FillZero(void* /*ctx*/, std::uint8_t* out, std::size_t len)
{
    std::memset(out, 0, len);
}

microtel_leaf_kv_t StrKv(const char* key, const char* value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key;
    kv.key_len = std::strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_STRING;
    kv.value.s.ptr = value;
    kv.value.s.len = std::strlen(value);
    return kv;
}

microtel_leaf_kv_t IntKv(const char* key, std::int64_t value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key;
    kv.key_len = std::strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_INT64;
    kv.value.i = value;
    return kv;
}

microtel_leaf_kv_t DoubleKv(const char* key, double value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key;
    kv.key_len = std::strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_DOUBLE;
    kv.value.d = value;
    return kv;
}

microtel_leaf_kv_t BoolKv(const char* key, int value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key;
    kv.key_len = std::strlen(key);
    kv.type = MICROTEL_LEAF_VALUE_BOOL;
    kv.value.b = value;
    return kv;
}

struct Collector
{
    std::vector<std::uint8_t> bytes;
    bool fail = false;
};

int Collect(void* ctx, const std::uint8_t* bytes, std::size_t len)
{
    auto* c = static_cast<Collector*>(ctx);
    if (c->fail)
    {
        return 1;
    }
    c->bytes.insert(c->bytes.end(), bytes, bytes + len);
    return 0;
}

// A leaf with a fake clock and one Resource attribute, with metrics attached
// to a series buffer of kSeriesSize bytes at a chosen byte offset.
class LeafMetricsTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_resource = {StrKv("device.id", "dev-1")};
        m_config.struct_size = sizeof(microtel_leaf_config_t);
        m_config.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
        m_config.now_ns = &ReadClock;
        m_config.clock_ctx = &m_clock;
        m_config.random_bytes = &FillZero;
        m_config.resource = m_resource.data();
        m_config.resource_count = m_resource.size();
        m_config.scope_name = "fw";
        m_config.scope_name_len = 2;
        m_config.scope_version = "1.0";
        m_config.scope_version_len = 3;
        m_metrics.struct_size = sizeof(microtel_leaf_metrics_config_t);
        m_metrics.instruments = kInstruments.data();
        m_metrics.instrument_count = kInstruments.size();
        m_record.assign(kRecordSize, 0);
        m_series.assign(kSeriesSize + kMisalign, kCanary);
    }

    void TearDown() override
    {
        microtel_leaf_free(&m_leaf);
    }

    microtel_leaf_status_t Init()
    {
        return microtel_leaf_init(
            &m_leaf, sizeof(m_leaf), &m_config, m_record.data(), m_record.size());
    }

    microtel_leaf_status_t Attach(std::size_t size = kSeriesSize, std::size_t offset = 0)
    {
        return microtel_leaf_metrics_attach(&m_leaf, &m_metrics, m_series.data() + offset, size);
    }

    void InitAndAttach(std::size_t size = kSeriesSize, std::size_t offset = 0)
    {
        ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
        ASSERT_EQ(Attach(size, offset), MICROTEL_LEAF_OK);
    }

    microtel_leaf_status_t Add(microtel_leaf_instrument_t inst,
                               std::int64_t v,
                               const std::vector<microtel_leaf_kv_t>& attrs = {})
    {
        return microtel_leaf_counter_add(&m_leaf, inst, v, attrs.data(), attrs.size());
    }

    microtel_leaf_status_t UpDown(microtel_leaf_instrument_t inst,
                                  std::int64_t v,
                                  const std::vector<microtel_leaf_kv_t>& attrs = {})
    {
        return microtel_leaf_updown_counter_add(&m_leaf, inst, v, attrs.data(), attrs.size());
    }

    microtel_leaf_status_t SetI64(microtel_leaf_instrument_t inst,
                                  std::int64_t v,
                                  const std::vector<microtel_leaf_kv_t>& attrs = {})
    {
        return microtel_leaf_gauge_set_i64(&m_leaf, inst, v, attrs.data(), attrs.size());
    }

    microtel_leaf_status_t SetF64(microtel_leaf_instrument_t inst,
                                  double v,
                                  const std::vector<microtel_leaf_kv_t>& attrs = {})
    {
        return microtel_leaf_gauge_set_f64(&m_leaf, inst, v, attrs.data(), attrs.size());
    }

    std::vector<std::uint8_t> EncodeBytes()
    {
        std::vector<std::uint8_t> out(kOutSize);
        std::size_t written = 0;
        EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), out.size(), &written),
                  MICROTEL_LEAF_OK);
        out.resize(written);
        return out;
    }

    lt::DecodedMetricsPayload EncodeAndDecode()
    {
        const auto bytes = EncodeBytes();
        return lt::DecodeMetricsOrFail(bytes.data(), bytes.size());
    }

    microtel_leaf_counters_t Counters()
    {
        microtel_leaf_counters_t c{};
        microtel_leaf_get_counters(&m_leaf, &c, sizeof(c));
        return c;
    }

    bool SeriesUntouched() const
    {
        return std::ranges::all_of(m_series, [](std::uint8_t b) { return b == kCanary; });
    }

    FakeClock m_clock;
    microtel_leaf_t m_leaf{};
    microtel_leaf_config_t m_config{};
    microtel_leaf_metrics_config_t m_metrics{};
    std::vector<microtel_leaf_kv_t> m_resource;
    std::vector<std::uint8_t> m_record;
    std::vector<std::uint8_t> m_series;
};

// ---------------------------------------------------------------------------
// The API
// ---------------------------------------------------------------------------

TEST(LeafMetricsApi, FeatureMaskHasMetricsAndTheThreeKinds)
{
    EXPECT_EQ(microtel_leaf_features(), static_cast<std::uint32_t>(MICROTEL_LEAF_FEATURES));
    const std::uint32_t want =
        MICROTEL_LEAF_FEATURE_METRICS | MICROTEL_LEAF_FEATURE_METRIC_COUNTER |
        MICROTEL_LEAF_FEATURE_METRIC_UPDOWN_COUNTER | MICROTEL_LEAF_FEATURE_METRIC_GAUGE;
    EXPECT_EQ(microtel_leaf_features() & want, want);
}

TEST(LeafMetricsApi, CountersAppendDroppedMeasurements)
{
    // Fields are appended only (design §2.1): the three trace counters keep
    // their offsets.
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, dropped_spans), 0U);
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, dropped_events), 2 * sizeof(std::uint32_t));
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, dropped_measurements), 3 * sizeof(std::uint32_t));
}

// ---------------------------------------------------------------------------
// Attach
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, Attach_Once_IsOk_AndASecondIsErrState)
{
    InitAndAttach();
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_STATE);
}

TEST_F(LeafMetricsTest, Attach_BeforeInit_IsErrState_AndNullLeafIsErrArg)
{
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_metrics_attach(nullptr, &m_metrics, m_series.data(), kSeriesSize),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_TRUE(SeriesUntouched());
}

TEST_F(LeafMetricsTest, Attach_BadArguments_AreErrArg_AndTouchNothing)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    EXPECT_EQ(microtel_leaf_metrics_attach(&m_leaf, nullptr, m_series.data(), kSeriesSize),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_attach(&m_leaf, &m_metrics, nullptr, kSeriesSize),
              MICROTEL_LEAF_ERR_ARG);
    m_metrics.struct_size = sizeof(m_metrics) - 1;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    m_metrics.struct_size = sizeof(m_metrics);
    m_metrics.instrument_count = 0;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    m_metrics.instrument_count = static_cast<std::size_t>(UINT16_MAX) + 1;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    m_metrics.instruments = nullptr;
    m_metrics.instrument_count = 1;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    EXPECT_TRUE(SeriesUntouched());
    // None of these attached: a valid attach still succeeds.
    m_metrics.instruments = kInstruments.data();
    m_metrics.instrument_count = kInstruments.size();
    EXPECT_EQ(Attach(), MICROTEL_LEAF_OK);
}

TEST_F(LeafMetricsTest, Attach_InvalidDescriptor_IsErrArg)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    const std::vector<microtel_leaf_instrument_desc_t> bad = {
        Desc("", nullptr, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_INT64),
        // a double counter and up-down counter: only a gauge may be DOUBLE
        Desc("c", nullptr, MICROTEL_LEAF_METRIC_KIND_COUNTER, MICROTEL_LEAF_VALUE_DOUBLE),
        Desc("u", nullptr, MICROTEL_LEAF_METRIC_KIND_UPDOWN_COUNTER, MICROTEL_LEAF_VALUE_DOUBLE),
        Desc("g", nullptr, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_STRING),
        Desc("g", nullptr, MICROTEL_LEAF_METRIC_KIND_GAUGE, MICROTEL_LEAF_VALUE_BOOL),
        // the histogram arrives with #567
        Desc("h", nullptr, MICROTEL_LEAF_METRIC_KIND_HISTOGRAM, MICROTEL_LEAF_VALUE_INT64),
        UnknownKind(),
    };
    for (std::size_t i = 0; i < bad.size(); ++i)
    {
        // The bad descriptor last, after a valid one.
        std::vector<microtel_leaf_instrument_desc_t> table = {kInstruments.at(0), bad.at(i)};
        m_metrics.instruments = table.data();
        m_metrics.instrument_count = table.size();
        EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG) << "descriptor " << i;
    }
    microtel_leaf_instrument_desc_t no_name = kInstruments.at(0);
    no_name.name = nullptr;
    microtel_leaf_instrument_desc_t unit_without_pointer = kInstruments.at(0);
    unit_without_pointer.unit = nullptr;
    unit_without_pointer.unit_len = 1;
    for (const auto& d : {no_name, unit_without_pointer})
    {
        m_metrics.instruments = &d;
        m_metrics.instrument_count = 1;
        EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    }
    EXPECT_TRUE(SeriesUntouched());
}

TEST_F(LeafMetricsTest, Attach_BufferTooSmallForTheHeader_IsNoSpace_AndTouchesNothing)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    EXPECT_EQ(Attach(8), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_TRUE(SeriesUntouched());
    EXPECT_EQ(Attach(), MICROTEL_LEAF_OK);
}

TEST_F(LeafMetricsTest, RecordAndEncode_BeforeAttach_AreErrState)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    std::vector<std::uint8_t> out(kOutSize);
    std::size_t written = 0;
    EXPECT_EQ(Add(kCounter, 1), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(UpDown(kUpDown, 1), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(SetI64(kGaugeInt, 1), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(SetF64(kGaugeDouble, 1.0), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_STATE);
    Collector c;
    EXPECT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &c, &written),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_metrics_encoded_size(&m_leaf), 0U);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
}

TEST_F(LeafMetricsTest, AfterFree_EverythingIsErrState)
{
    InitAndAttach();
    microtel_leaf_free(&m_leaf);
    std::size_t written = 0;
    EXPECT_EQ(Add(kCounter, 1), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, nullptr, 0, &written), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_metrics_encoded_size(&m_leaf), 0U);
    // The leaf can be initialised and attached again.
    InitAndAttach();
}

// ---------------------------------------------------------------------------
// Record calls
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, Record_WrongInstrumentOrKind_IsErrArg_AndNotCounted)
{
    InitAndAttach();
    EXPECT_EQ(Add(static_cast<microtel_leaf_instrument_t>(kInstruments.size()), 1),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Add(kUpDown, 1), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(UpDown(kCounter, 1), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(SetI64(kCounter, 1), MICROTEL_LEAF_ERR_ARG);
    // A gauge's value type is fixed by its descriptor.
    EXPECT_EQ(SetI64(kGaugeDouble, 1), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(SetF64(kGaugeInt, 1.0), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_counter_add(&m_leaf, kCounter, 1, nullptr, 1), MICROTEL_LEAF_ERR_ARG);
    const microtel_leaf_kv_t empty_key = IntKv("", 1);
    EXPECT_EQ(Add(kCounter, 1, {empty_key}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    EXPECT_TRUE(EncodeAndDecode().metrics.empty());
}

TEST_F(LeafMetricsTest, Counter_AggregatesIntoOneCumulativeMonotonicSum)
{
    InitAndAttach();
    EXPECT_EQ(Add(kCounter, 1), MICROTEL_LEAF_OK);
    EXPECT_EQ(Add(kCounter, 2), MICROTEL_LEAF_OK);
    EXPECT_EQ(Add(kCounter, 0), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    const auto& m = p.metrics.front();
    EXPECT_EQ(m.name, "requests");
    EXPECT_EQ(m.unit, "1");
    EXPECT_TRUE(m.description.empty());
    EXPECT_TRUE(m.is_sum);
    EXPECT_TRUE(m.is_monotonic);
    EXPECT_EQ(m.temporality, kCumulative);
    ASSERT_EQ(m.points.size(), 1U);
    EXPECT_TRUE(m.points.front().has_int);
    EXPECT_EQ(m.points.front().i, 3);
    EXPECT_TRUE(m.points.front().attrs.empty());
}

TEST_F(LeafMetricsTest, Counter_NegativeIncrement_IsRejectedAndCounted)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 4), MICROTEL_LEAF_OK);
    EXPECT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Add(kCounter, INT64_MIN), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_measurements, 2U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    ASSERT_EQ(p.metrics.front().points.size(), 1U);
    EXPECT_EQ(p.metrics.front().points.front().i, 4);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 2);
}

TEST_F(LeafMetricsTest, UpDownCounter_AddsEitherSign_AsANonMonotonicSum)
{
    InitAndAttach();
    EXPECT_EQ(UpDown(kUpDown, 5), MICROTEL_LEAF_OK);
    EXPECT_EQ(UpDown(kUpDown, -7), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    const auto& m = p.metrics.front();
    EXPECT_EQ(m.name, "queue.depth");
    EXPECT_TRUE(m.unit.empty());
    EXPECT_TRUE(m.is_sum);
    EXPECT_FALSE(m.is_monotonic);
    EXPECT_EQ(m.temporality, kCumulative);
    ASSERT_EQ(m.points.size(), 1U);
    EXPECT_EQ(m.points.front().i, -2);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
}

TEST_F(LeafMetricsTest, Gauge_KeepsTheLastValue_IntAndDouble)
{
    InitAndAttach();
    EXPECT_EQ(SetI64(kGaugeInt, 3), MICROTEL_LEAF_OK);
    EXPECT_EQ(SetI64(kGaugeInt, -9), MICROTEL_LEAF_OK);
    EXPECT_EQ(SetF64(kGaugeDouble, 2.5), MICROTEL_LEAF_OK);
    EXPECT_EQ(SetF64(kGaugeDouble, -1.25), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    // Table order, not record order: temp (2) before rssi (3).
    ASSERT_EQ(p.metrics.size(), 2U);
    const auto& temp = p.metrics.at(0);
    const auto& rssi = p.metrics.at(1);
    EXPECT_EQ(temp.name, "temp");
    EXPECT_EQ(temp.unit, "Cel");
    EXPECT_TRUE(temp.is_gauge);
    EXPECT_FALSE(temp.is_sum);
    ASSERT_EQ(temp.points.size(), 1U);
    EXPECT_TRUE(temp.points.front().has_double);
    EXPECT_FALSE(temp.points.front().has_int);
    EXPECT_DOUBLE_EQ(temp.points.front().d, -1.25);
    EXPECT_EQ(rssi.name, "rssi");
    EXPECT_TRUE(rssi.is_gauge);
    ASSERT_EQ(rssi.points.size(), 1U);
    EXPECT_TRUE(rssi.points.front().has_int);
    EXPECT_EQ(rssi.points.front().i, -9);
}

TEST_F(LeafMetricsTest, ZeroValues_AreStillWritten)
{
    InitAndAttach();
    ASSERT_EQ(SetI64(kGaugeInt, 0), MICROTEL_LEAF_OK);
    ASSERT_EQ(SetF64(kGaugeDouble, 0.0), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 2U);
    // The value is a oneof: present even when zero.
    EXPECT_TRUE(p.metrics.at(0).points.at(0).has_double);
    EXPECT_TRUE(p.metrics.at(1).points.at(0).has_int);
}

TEST_F(LeafMetricsTest, MetricsInTableOrder_PointsInCreationOrder_UnrecordedAbsent)
{
    InitAndAttach();
    ASSERT_EQ(SetI64(kGaugeInt, 1), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {StrKv("path", "/b")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(UpDown(kUpDown, 1), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {StrKv("path", "/a")}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 3U);
    EXPECT_EQ(p.metrics.at(0).name, "requests");
    EXPECT_EQ(p.metrics.at(1).name, "queue.depth");
    EXPECT_EQ(p.metrics.at(2).name, "rssi");
    EXPECT_EQ(p.Metric("never.recorded"), nullptr);
    const auto& points = p.metrics.at(0).points;
    ASSERT_EQ(points.size(), 2U);
    EXPECT_EQ(points.at(0).attrs.at(0).s, "/b");
    EXPECT_EQ(points.at(1).attrs.at(0).s, "/a");
}

// ---------------------------------------------------------------------------
// Series identity (design §2.1)
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, Attributes_AreOrderInsensitive)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 1, {IntKv("a", 1), StrKv("b", "x")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 2, {StrKv("b", "x"), IntKv("a", 1)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    ASSERT_EQ(p.metrics.front().points.size(), 1U);
    const auto& point = p.metrics.front().points.front();
    EXPECT_EQ(point.i, 3);
    // Stored in the order of the call that created the series.
    ASSERT_EQ(point.attrs.size(), 2U);
    EXPECT_EQ(point.attrs.at(0).key, "a");
    EXPECT_EQ(point.attrs.at(1).key, "b");
}

TEST_F(LeafMetricsTest, DuplicateKeys_KeepTheLastValue_AndAreStoredOnce)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 1, {IntKv("a", 1), StrKv("b", "x"), IntKv("a", 2)}), MICROTEL_LEAF_OK);
    // {a=2, b=x} is the same series; {a=1, b=x} is not.
    ASSERT_EQ(Add(kCounter, 10, {StrKv("b", "x"), IntKv("a", 2)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 100, {StrKv("b", "x"), IntKv("a", 1)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    const auto& points = p.metrics.front().points;
    ASSERT_EQ(points.size(), 2U);
    EXPECT_EQ(points.at(0).i, 11);
    ASSERT_EQ(points.at(0).attrs.size(), 2U);
    EXPECT_EQ(points.at(0).attrs.at(0).key, "b");
    EXPECT_EQ(points.at(0).attrs.at(1).key, "a");
    EXPECT_EQ(points.at(0).attrs.at(1).i, 2);
    EXPECT_EQ(points.at(1).i, 100);
}

TEST_F(LeafMetricsTest, RepeatedKey_NeverMatchesTwoDistinctKeys)
{
    InitAndAttach();
    // {a, a} is {a} after deduplication: one attribute, never {a, b}.
    ASSERT_EQ(Add(kCounter, 1, {IntKv("a", 1), IntKv("b", 1)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 2, {IntKv("a", 1), IntKv("a", 1)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 4, {IntKv("a", 1)}), MICROTEL_LEAF_OK);
    // And {a, b} never matches the stored {a}.
    ASSERT_EQ(Add(kCounter, 8, {IntKv("b", 1), IntKv("a", 1)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    const auto& points = p.metrics.front().points;
    ASSERT_EQ(points.size(), 2U);
    EXPECT_EQ(points.at(0).i, 9);
    EXPECT_EQ(points.at(0).attrs.size(), 2U);
    EXPECT_EQ(points.at(1).i, 6);
    EXPECT_EQ(points.at(1).attrs.size(), 1U);
}

TEST_F(LeafMetricsTest, Values_CompareByTypeAndBits)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 1, {IntKv("v", 1)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {DoubleKv("v", 1.0)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {StrKv("v", "1")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {StrKv("v", "10")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {BoolKv("v", 1)}), MICROTEL_LEAF_OK);
    // Any non-zero bool is true: the same series.
    ASSERT_EQ(Add(kCounter, 1, {BoolKv("v", 7)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 1, {DoubleKv("v", -0.0)}), MICROTEL_LEAF_OK);
    // A different key of the same value.
    ASSERT_EQ(Add(kCounter, 1, {IntKv("w", 1)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    const auto& points = p.metrics.front().points;
    ASSERT_EQ(points.size(), 7U);
    EXPECT_EQ(points.at(4).attrs.at(0).type, MICROTEL_LEAF_VALUE_BOOL);
    EXPECT_EQ(points.at(4).i, 2);
    EXPECT_TRUE(std::signbit(points.at(5).attrs.at(0).d));
}

TEST_F(LeafMetricsTest, AttributeCap_DropsAndCounts_AfterDeduplication)
{
    m_metrics.max_attributes_per_point = 2;
    InitAndAttach();
    // Two distinct keys after deduplication: within the cap.
    EXPECT_EQ(Add(kCounter, 1, {IntKv("a", 1), IntKv("b", 1), IntKv("a", 2)}), MICROTEL_LEAF_OK);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    // Three: over it, even for a series that would update.
    EXPECT_EQ(Add(kCounter, 1, {IntKv("a", 1), IntKv("b", 1), IntKv("c", 1)}),
              MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_EQ(Add(kCounter, 1, {IntKv("a", 1), IntKv("b", 1), IntKv("c", 1), IntKv("a", 2)}),
              MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_EQ(Counters().dropped_measurements, 2U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.front().points.size(), 1U);
}

TEST_F(LeafMetricsTest, AttributeCap_DefaultsToFour)
{
    InitAndAttach();
    const std::vector<microtel_leaf_kv_t> four = {
        IntKv("a", 1), IntKv("b", 1), IntKv("c", 1), IntKv("d", 1)};
    std::vector<microtel_leaf_kv_t> five = four;
    five.push_back(IntKv("e", 1));
    EXPECT_EQ(Add(kCounter, 1, four), MICROTEL_LEAF_OK);
    EXPECT_EQ(Add(kCounter, 1, five), MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_EQ(Counters().dropped_measurements, 1U);
}

// ---------------------------------------------------------------------------
// Argument checks and edge values
// ---------------------------------------------------------------------------

// A key pointer that is NULL with a length: invalid, not dereferenced.
microtel_leaf_kv_t NullKey(std::size_t key_len)
{
    microtel_leaf_kv_t kv{};
    kv.key = nullptr;
    kv.key_len = key_len;
    kv.type = MICROTEL_LEAF_VALUE_INT64;
    return kv;
}

TEST_F(LeafMetricsTest, Record_InvalidLaterAttribute_IsErrArg_AndNotRead)
{
    InitAndAttach();
    // The valid first key has the invalid second one's length: comparing
    // them for duplicates would read the NULL key.
    EXPECT_EQ(Add(kCounter, 1, {IntKv("ab", 1), NullKey(2)}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(UpDown(kUpDown, 1, {IntKv("ab", 1), NullKey(2)}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(SetI64(kGaugeInt, 1, {IntKv("ab", 1), NullKey(2)}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(SetF64(kGaugeDouble, 1.0, {IntKv("ab", 1), NullKey(2)}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    EXPECT_TRUE(EncodeAndDecode().metrics.empty());
}

TEST_F(LeafMetricsTest, Record_InvalidAttributeSupersededByAValidOne_IsStillErrArg)
{
    InitAndAttach();
    // A string value with a length and no bytes is invalid even though a later
    // attribute of the same key would supersede it: every attribute of a call
    // is validated before duplicates are removed (design §2.1).
    microtel_leaf_kv_t bad = StrKv("a", "");
    bad.value.s.ptr = nullptr;
    bad.value.s.len = 3;
    EXPECT_EQ(Add(kCounter, 1, {bad, IntKv("a", 1)}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    EXPECT_TRUE(EncodeAndDecode().metrics.empty());
}

TEST_F(LeafMetricsTest, DuplicateKey_LaterValueOfAnotherType_Wins)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 1, {IntKv("v", 1), StrKv("v", "x")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 2, {StrKv("v", "x")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 4, {IntKv("v", 1)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    const auto& points = p.metrics.at(0).points;
    ASSERT_EQ(points.size(), 2U);
    EXPECT_EQ(points.at(0).i, 3);
    ASSERT_EQ(points.at(0).attrs.size(), 1U);
    EXPECT_EQ(points.at(0).attrs.at(0).type, MICROTEL_LEAF_VALUE_STRING);
    EXPECT_EQ(points.at(0).attrs.at(0).s, "x");
    EXPECT_EQ(points.at(1).i, 4);
    EXPECT_EQ(points.at(1).attrs.at(0).type, MICROTEL_LEAF_VALUE_INT64);
}

TEST_F(LeafMetricsTest, Sums_WrapAcrossTheInt64Limits)
{
    InitAndAttach();
    // Two's complement, with no undefined behaviour (run under UBSan).
    ASSERT_EQ(Add(kCounter, INT64_MAX), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, 2), MICROTEL_LEAF_OK);
    ASSERT_EQ(UpDown(kUpDown, INT64_MIN), MICROTEL_LEAF_OK);
    ASSERT_EQ(UpDown(kUpDown, -1), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 2U);
    EXPECT_EQ(p.metrics.at(0).points.at(0).i, INT64_MIN + 1);
    EXPECT_EQ(p.metrics.at(1).points.at(0).i, INT64_MAX);
}

TEST_F(LeafMetricsTest, NullArguments_AreErrArg)
{
    InitAndAttach();
    std::vector<std::uint8_t> out(kOutSize);
    std::size_t written = 0;
    Collector c;
    EXPECT_EQ(microtel_leaf_counter_add(nullptr, kCounter, 1, nullptr, 0), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_updown_counter_add(nullptr, kUpDown, 1, nullptr, 0),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_gauge_set_i64(nullptr, kGaugeInt, 1, nullptr, 0),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_gauge_set_f64(nullptr, kGaugeDouble, 1.0, nullptr, 0),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_updown_counter_add(&m_leaf, kUpDown, 1, nullptr, 1),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_gauge_set_i64(&m_leaf, kGaugeInt, 1, nullptr, 1),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_gauge_set_f64(&m_leaf, kGaugeDouble, 1.0, nullptr, 1),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode(nullptr, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, nullptr, out.size(), &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), out.size(), nullptr),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode_to(nullptr, &Collect, &c, &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, nullptr, &c, &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &c, nullptr),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_metrics_encoded_size(nullptr), 0U);
    EXPECT_TRUE(c.bytes.empty());
    // None of these consumed anything: the first payload is still seq 1.
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.seq"), 1);
}

TEST_F(LeafMetricsTest, SyncRelative_BeforeTheSync_IsSentConcentratorStamped)
{
    m_config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
    InitAndAttach();  // attach at kClockStart
    ASSERT_EQ(Add(kCounter, 1), MICROTEL_LEAF_OK);
    // Unsynced: mode 0, no sync age, both times on the leaf clock.
    const auto before = EncodeAndDecode();  // E = start + 1 step
    EXPECT_EQ(before.ResourceInt("microtel.leaf.time_mode"), 0);
    EXPECT_FALSE(before.ResourceAttr("microtel.leaf.sync_age").has_value());
    EXPECT_EQ(before.ResourceInt("microtel.leaf.encode_time"),
              static_cast<std::int64_t>(kClockStart + kClockStep));
    EXPECT_EQ(before.metrics.at(0).points.at(0).start, kClockStart);
    EXPECT_EQ(before.metrics.at(0).points.at(0).time, kClockStart + kClockStep);
    // Synced (the sync reads the clock once): mode 1, both times made Unix,
    // the start from the same attach time.
    ASSERT_EQ(microtel_leaf_clock_sync(&m_leaf, kSyncUnix, kClockStart), MICROTEL_LEAF_OK);
    const auto after = EncodeAndDecode();  // E = start + 3 steps
    const std::uint64_t encode = kClockStart + (3 * kClockStep);
    EXPECT_EQ(after.ResourceInt("microtel.leaf.time_mode"), 1);
    EXPECT_EQ(after.ResourceInt("microtel.leaf.sync_age"),
              static_cast<std::int64_t>(encode - kClockStart));
    EXPECT_EQ(after.metrics.at(0).points.at(0).start, kSyncUnix);
    EXPECT_EQ(after.metrics.at(0).points.at(0).time, kSyncUnix + (encode - kClockStart));
    EXPECT_EQ(after.ResourceInt("microtel.leaf.seq"), 2);
}

#if defined(MICROTEL_LEAF_TEST_BACKEND_UPB) || defined(MICROTEL_LEAF_TEST_BACKEND_DUAL)
TEST_F(LeafMetricsTest, UpbScratchExhausted_IsErrEncode_AndConsumesNothing)
{
    constexpr std::size_t kTinyScratch = 512;
    std::vector<std::uint64_t> scratch(kTinyScratch / sizeof(std::uint64_t));
    m_config.scratch = scratch.data();
    m_config.scratch_size = kTinyScratch;
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    for (int i = 0; i < 8; ++i)
    {
        ASSERT_EQ(UpDown(kUpDown, 1, {IntKv("i", i), StrKv("s", "a string value")}),
                  MICROTEL_LEAF_OK);
    }
#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_UPB);
#endif
    std::vector<std::uint8_t> out(kOutSize);
    std::size_t written = 0;
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_ENCODE);
    Collector c;
    EXPECT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &c, &written),
              MICROTEL_LEAF_ERR_ENCODE);
    EXPECT_TRUE(c.bytes.empty());
    EXPECT_EQ(Counters().dropped_measurements, 1U);
#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
    // The wire backend needs no scratch: the same leaf then encodes, as the
    // first payload, with the drop still counted.
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_WIRE);
    const auto p = EncodeAndDecode();
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_UPB);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 1);
    EXPECT_EQ(p.metrics.at(0).points.size(), 8U);
#endif
}
#endif

TEST_F(LeafMetricsTest, CreatingCall_CopiesKeysAndStrings)
{
    InitAndAttach();
    std::string key = "zone";
    std::string value = "kitchen";
    microtel_leaf_kv_t kv{};
    kv.key = key.data();
    kv.key_len = key.size();
    kv.type = MICROTEL_LEAF_VALUE_STRING;
    kv.value.s.ptr = value.data();
    kv.value.s.len = value.size();
    ASSERT_EQ(microtel_leaf_gauge_set_f64(&m_leaf, kGaugeDouble, 21.5, &kv, 1), MICROTEL_LEAF_OK);
    key.assign(key.size(), '#');
    value.assign(value.size(), '#');
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    ASSERT_EQ(p.metrics.front().points.front().attrs.size(), 1U);
    EXPECT_EQ(p.metrics.front().points.front().attrs.front().key, "zone");
    EXPECT_EQ(p.metrics.front().points.front().attrs.front().s, "kitchen");
}

// ---------------------------------------------------------------------------
// A full table
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, FullTable_DropsNewSeries_AndExistingOnesKeepAggregating)
{
    constexpr std::size_t kSmall = 160;
    InitAndAttach(kSmall);
    std::size_t created = 0;
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    while (st == MICROTEL_LEAF_OK && created < kSmall)
    {
        st = Add(kCounter, 1, {IntKv("n", static_cast<std::int64_t>(created))});
        created += st == MICROTEL_LEAF_OK ? 1 : 0;
    }
    ASSERT_EQ(st, MICROTEL_LEAF_ERR_NO_SPACE);
    ASSERT_GT(created, 0U);
    EXPECT_EQ(Counters().dropped_measurements, 1U);
    EXPECT_EQ(SetI64(kGaugeInt, 1, {IntKv("n", 0)}), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_EQ(Counters().dropped_measurements, 2U);
    // Series that exist still take measurements.
    EXPECT_EQ(Add(kCounter, 5, {IntKv("n", 0)}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.metrics.size(), 1U);
    ASSERT_EQ(p.metrics.front().points.size(), created);
    EXPECT_EQ(p.metrics.front().points.front().i, 6);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 2);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    // The table stays full: series are never released during a boot.
    EXPECT_EQ(Add(kCounter, 1, {IntKv("n", -1)}), MICROTEL_LEAF_ERR_NO_SPACE);
}

TEST_F(LeafMetricsTest, SeriesBuffer_WritesStayInsideIt)
{
    constexpr std::size_t kSmall = 200;
    InitAndAttach(kSmall, 1);
    microtel_leaf_status_t st = MICROTEL_LEAF_OK;
    for (int i = 0; st == MICROTEL_LEAF_OK; ++i)
    {
        st = UpDown(kUpDown, 1, {StrKv("odd", "abc"), IntKv("i", i)});
    }
    EXPECT_EQ(m_series.at(0), kCanary);
    for (std::size_t i = kSmall + 1; i < m_series.size(); ++i)
    {
        ASSERT_EQ(m_series.at(i), kCanary) << "byte " << i << " past the series buffer";
    }
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, Values_AreCumulativeAcrossEncodes_FromTheAttachTime)
{
    InitAndAttach();  // the attach reads the clock: kClockStart
    ASSERT_EQ(Add(kCounter, 2), MICROTEL_LEAF_OK);
    const auto first = EncodeAndDecode();
    ASSERT_EQ(Add(kCounter, 3), MICROTEL_LEAF_OK);
    const auto second = EncodeAndDecode();
    const auto& p1 = first.metrics.at(0).points.at(0);
    const auto& p2 = second.metrics.at(0).points.at(0);
    EXPECT_EQ(p1.i, 2);
    EXPECT_EQ(p2.i, 5);
    EXPECT_EQ(p1.start, kClockStart);
    EXPECT_EQ(p2.start, kClockStart);
    EXPECT_EQ(p1.time, kClockStart + kClockStep);
    EXPECT_EQ(p2.time, kClockStart + (2 * kClockStep));
    EXPECT_EQ(first.ResourceInt("microtel.leaf.encode_time"), static_cast<std::int64_t>(p1.time));
}

TEST_F(LeafMetricsTest, ReservedAttributes_ProtoTwo_SignalOne_Seq)
{
    InitAndAttach();
    const auto p = EncodeAndDecode();
    EXPECT_EQ(p.resource_metrics_count, 1U);
    EXPECT_EQ(p.scope_metrics_count, 1U);
    EXPECT_TRUE(p.has_resource);
    EXPECT_TRUE(p.has_scope);
    EXPECT_EQ(p.scope_name, "fw");
    EXPECT_EQ(p.scope_version, "1.0");
    EXPECT_TRUE(p.metrics.empty());
    const std::vector<std::string> keys = {"device.id",
                                           "microtel.leaf.proto",
                                           "microtel.leaf.signal",
                                           "microtel.leaf.seq",
                                           "microtel.leaf.time_mode",
                                           "microtel.leaf.encode_time"};
    ASSERT_EQ(p.resource.size(), keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        EXPECT_EQ(p.resource.at(i).key, keys.at(i));
    }
    EXPECT_EQ(p.ResourceInt("microtel.leaf.proto"), 2);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.signal"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), 0);
}

TEST_F(LeafMetricsTest, ReservedAttributes_AllEight_SyncRelativeWithBootIdAndDrops)
{
    m_config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
    m_config.boot_id = kBootId;
    InitAndAttach();  // attach at kClockStart
    ASSERT_EQ(microtel_leaf_clock_sync(&m_leaf, kSyncUnix, kClockStart), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    ASSERT_EQ(Add(kCounter, 1), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();  // clock_sync read once: E = start + 2 steps
    const std::vector<std::string> keys = {"device.id",
                                           "microtel.leaf.proto",
                                           "microtel.leaf.signal",
                                           "microtel.leaf.seq",
                                           "microtel.leaf.time_mode",
                                           "microtel.leaf.encode_time",
                                           "microtel.leaf.sync_age",
                                           "microtel.leaf.boot_id",
                                           "microtel.leaf.dropped_measurements"};
    ASSERT_EQ(p.resource.size(), keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i)
    {
        EXPECT_EQ(p.resource.at(i).key, keys.at(i));
    }
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.boot_id"), kBootId);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 1);
    const std::uint64_t encode = kClockStart + (2 * kClockStep);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.sync_age"),
              static_cast<std::int64_t>(encode - kClockStart));
    EXPECT_EQ(p.ResourceInt("microtel.leaf.encode_time"),
              static_cast<std::int64_t>(kSyncUnix + (encode - kClockStart)));
    // Both point times in the payload's frame: attach and E, made Unix.
    const auto& point = p.metrics.at(0).points.at(0);
    EXPECT_EQ(point.start, kSyncUnix);
    EXPECT_EQ(point.time, kSyncUnix + (encode - kClockStart));
}

TEST_F(LeafMetricsTest, BootId_IsSentInEveryModeWhenNonZero_AndNeverWhenZero)
{
    m_config.boot_id = kBootId;
    InitAndAttach();
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.boot_id"), kBootId);
    microtel_leaf_free(&m_leaf);
    m_config.boot_id = 0;
    m_config.time_mode = MICROTEL_LEAF_TIME_BOOT_RELATIVE;
    InitAndAttach();
    const auto p = EncodeAndDecode();
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), 2);
    EXPECT_FALSE(p.ResourceAttr("microtel.leaf.boot_id").has_value());
}

TEST_F(LeafMetricsTest, NoClock_OmitsTheTimes)
{
    m_config.now_ns = nullptr;
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, 1), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    const auto& point = p.metrics.at(0).points.at(0);
    EXPECT_EQ(point.start, 0U);
    EXPECT_EQ(point.time, 0U);
    EXPECT_FALSE(p.ResourceAttr("microtel.leaf.encode_time").has_value());
}

TEST_F(LeafMetricsTest, Seq_AdvancesOnlyOnSuccess)
{
    InitAndAttach();
    std::size_t needed = 0;
    ASSERT_EQ(microtel_leaf_metrics_encode(&m_leaf, nullptr, 0, &needed),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    Collector failing;
    failing.fail = true;
    std::size_t written = 0;
    ASSERT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &failing, &written),
              MICROTEL_LEAF_ERR_ENCODE);
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.seq"), 1);
    Collector ok;
    ASSERT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &ok, &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(
        lt::DecodeMetricsOrFail(ok.bytes.data(), ok.bytes.size()).ResourceInt("microtel.leaf.seq"),
        2);
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.seq"), 3);
}

TEST_F(LeafMetricsTest, BufferSmall_ConsumesNothing_AndReportsTheExactSize)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    ASSERT_EQ(Add(kCounter, 7, {StrKv("k", "v")}), MICROTEL_LEAF_OK);
    std::size_t needed = 0;
    ASSERT_EQ(microtel_leaf_metrics_encode(&m_leaf, nullptr, 0, &needed),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    ASSERT_GT(needed, 0U);
    EXPECT_LE(needed, microtel_leaf_metrics_encoded_size(&m_leaf));
    std::vector<std::uint8_t> out(needed, kCanary);
    std::size_t written = 0;
    EXPECT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), needed - 1, &written),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    EXPECT_EQ(written, needed);
#ifdef MICROTEL_LEAF_TEST_BACKEND_WIRE
    // The wire backend sizes before it writes (ICP 0051 Decision 4).
    for (const auto b : out)
    {
        ASSERT_EQ(b, kCanary);
    }
#endif
    EXPECT_EQ(Counters().dropped_measurements, 1U);
    ASSERT_EQ(microtel_leaf_metrics_encode(&m_leaf, out.data(), needed, &written),
              MICROTEL_LEAF_OK);
    EXPECT_EQ(written, needed);
    const auto p = lt::DecodeMetricsOrFail(out.data(), written);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 1);
    EXPECT_EQ(p.metrics.at(0).points.at(0).i, 7);
    EXPECT_EQ(Counters().dropped_measurements, 0U);
}

TEST_F(LeafMetricsTest, FailedStream_ResetsNothing_AndStreamsTheBufferBytes)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    ASSERT_EQ(SetF64(kGaugeDouble, 1.5, {StrKv("room", "a")}), MICROTEL_LEAF_OK);
    Collector failing;
    failing.fail = true;
    std::size_t written = 0;
    const std::uint64_t clock = m_clock.now;
    ASSERT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &failing, &written),
              MICROTEL_LEAF_ERR_ENCODE);
    EXPECT_EQ(Counters().dropped_measurements, 1U);
    m_clock.now = clock;
    Collector ok;
    ASSERT_EQ(microtel_leaf_metrics_encode_to(&m_leaf, &Collect, &ok, &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(written, ok.bytes.size());
    EXPECT_EQ(Counters().dropped_measurements, 0U);
    // The same state, encoded into a buffer, gives the same bytes: rewind the
    // clock and the counter the stream consumed.
    microtel_leaf_free(&m_leaf);
    m_clock.now = kClockStart;
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    ASSERT_EQ(SetF64(kGaugeDouble, 1.5, {StrKv("room", "a")}), MICROTEL_LEAF_OK);
    EXPECT_EQ(EncodeBytes(), ok.bytes);
}

TEST_F(LeafMetricsTest, EncodedSize_BoundsEveryEncode)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, INT64_MAX, {StrKv("a", std::string(300, 'x').c_str())}),
              MICROTEL_LEAF_OK);
    ASSERT_EQ(UpDown(kUpDown, INT64_MIN), MICROTEL_LEAF_OK);
    ASSERT_EQ(SetF64(kGaugeDouble, 1e300, {BoolKv("b", 1), DoubleKv("d", 2.0)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(SetI64(kGaugeInt, -1, {IntKv("i", INT64_MIN)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    const std::size_t bound = microtel_leaf_metrics_encoded_size(&m_leaf);
    EXPECT_GE(bound, EncodeBytes().size());
}

TEST_F(LeafMetricsTest, OddOffsetSeriesBuffer_GivesTheSameBytes)
{
    std::vector<std::vector<std::uint8_t>> payloads;
    for (std::size_t offset = 0; offset < kMisalign; ++offset)
    {
        m_clock.now = kClockStart;
        InitAndAttach(kSeriesSize, offset);
        // Odd-length keys and string values, so packed fields after them are
        // misaligned whatever the buffer's own alignment.
        ASSERT_EQ(Add(kCounter, 3, {StrKv("k", "abc"), StrKv("key", "abcde")}), MICROTEL_LEAF_OK);
        ASSERT_EQ(UpDown(kUpDown, -5, {StrKv("keyke", "a"), IntKv("i", -1)}), MICROTEL_LEAF_OK);
        ASSERT_EQ(SetF64(kGaugeDouble, 0.5, {StrKv("kkkkkkk", "abcdefg")}), MICROTEL_LEAF_OK);
        ASSERT_EQ(SetI64(kGaugeInt, 42, {DoubleKv("d", 1.5)}), MICROTEL_LEAF_OK);
        ASSERT_EQ(Add(kCounter, 4, {StrKv("key", "abcde"), StrKv("k", "abc")}), MICROTEL_LEAF_OK);
        payloads.push_back(EncodeBytes());
        microtel_leaf_free(&m_leaf);
    }
    for (std::size_t offset = 1; offset < kMisalign; ++offset)
    {
        EXPECT_EQ(payloads.at(offset), payloads.at(0)) << "offset " << offset;
    }
    const auto p = lt::DecodeMetricsOrFail(payloads.at(0).data(), payloads.at(0).size());
    ASSERT_EQ(p.metrics.size(), 4U);
    EXPECT_EQ(p.metrics.at(0).points.at(0).i, 7);
}

#if MICROTEL_LEAF_TRACES
// ---------------------------------------------------------------------------
// Two signals in one leaf: each encode resets its own counters only
// ---------------------------------------------------------------------------

TEST_F(LeafMetricsTest, EachSignalsEncode_ResetsOnlyItsOwnCounters)
{
    // A record buffer that holds the Resource and scope and no span.
    m_record.assign(48, 0);
    InitAndAttach();
    microtel_leaf_span_t span = 0;
    ASSERT_EQ(
        microtel_leaf_span_start(&m_leaf, &span, "s", 1, MICROTEL_LEAF_SPAN_KIND_INTERNAL, nullptr),
        MICROTEL_LEAF_ERR_NO_SPACE);
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    ASSERT_EQ(Counters().dropped_spans, 1U);
    ASSERT_EQ(Counters().dropped_measurements, 1U);

    (void)EncodeBytes();
    EXPECT_EQ(Counters().dropped_spans, 1U);
    EXPECT_EQ(Counters().dropped_measurements, 0U);

    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    std::vector<std::uint8_t> out(kOutSize);
    std::size_t written = 0;
    ASSERT_EQ(microtel_leaf_encode(&m_leaf, out.data(), out.size(), &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(Counters().dropped_spans, 0U);
    EXPECT_EQ(Counters().dropped_measurements, 1U);
    // The trace payload keeps version 1 and no metrics key.
    const auto trace = lt::DecodeOrFail(out.data(), written);
    EXPECT_EQ(trace.ResourceInt("microtel.leaf.proto"), 1);
    EXPECT_FALSE(trace.ResourceAttr("microtel.leaf.seq").has_value());
    EXPECT_FALSE(trace.ResourceAttr("microtel.leaf.signal").has_value());
    EXPECT_FALSE(trace.ResourceAttr("microtel.leaf.dropped_measurements").has_value());
    EXPECT_EQ(trace.ResourceInt("microtel.leaf.dropped_spans"), 1);
}
#endif

TEST_F(LeafMetricsTest, GetCounters_WithTheOlderSize_CopiesTheTraceFieldsOnly)
{
    InitAndAttach();
    ASSERT_EQ(Add(kCounter, -1), MICROTEL_LEAF_ERR_ARG);
    std::array<std::uint32_t, 4> out = {7, 7, 7, 7};
    microtel_leaf_get_counters(&m_leaf,
                               reinterpret_cast<microtel_leaf_counters_t*>(out.data()),
                               3 * sizeof(std::uint32_t));
    EXPECT_EQ(out.at(0), 0U);
    EXPECT_EQ(out.at(2), 0U);
    EXPECT_EQ(out.at(3), 7U);
}

// ---------------------------------------------------------------------------
// Golden vectors (tests/leaf/vectors/leaf_metrics_vectors.c)
// ---------------------------------------------------------------------------

std::string GoldenPath(const std::string& name)
{
    return std::string(MICROTEL_LEAF_VECTORS_DIR) + "/" + name + ".bin";
}

std::vector<std::uint8_t> ReadFile(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<std::uint8_t> EncodeVector(std::size_t index)
{
    std::vector<std::uint8_t> out(kOutSize);
    std::size_t written = 0;
    EXPECT_EQ(microtel_leaf_test_metrics_vector_encode(index, out.data(), out.size(), &written),
              MICROTEL_LEAF_OK);
    out.resize(written);
    return out;
}

// The Resource and scope every vector shares, and the reserved keys every
// metrics payload carries.
// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckCommon(const lt::DecodedMetricsPayload& p, std::int64_t time_mode, std::int64_t seq)
{
    EXPECT_EQ(p.resource_metrics_count, 1U);
    EXPECT_EQ(p.scope_metrics_count, 1U);
    EXPECT_EQ(p.scope_name, "firmware");
    EXPECT_EQ(p.scope_version, "2.3.1");
    ASSERT_GE(p.resource.size(), 2U);
    EXPECT_EQ(p.resource.at(0).s, "leaf-0042");
    EXPECT_EQ(p.resource.at(1).s, "thermostat");
    EXPECT_EQ(p.ResourceInt("microtel.leaf.proto"), 2);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.signal"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), seq);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), time_mode);
}

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckCounter(const lt::DecodedMetricsPayload& p)
{
    CheckCommon(p, 0, 1);
    ASSERT_EQ(p.metrics.size(), 1U);
    const auto& m = p.metrics.front();
    EXPECT_EQ(m.name, "http.requests");
    EXPECT_EQ(m.unit, "{request}");
    EXPECT_TRUE(m.is_sum && m.is_monotonic);
    ASSERT_EQ(m.points.size(), 2U);
    EXPECT_EQ(m.points.at(0).i, 5);
    ASSERT_EQ(m.points.at(0).attrs.size(), 2U);
    EXPECT_EQ(m.points.at(0).attrs.at(0).key, "method");
    EXPECT_EQ(m.points.at(1).i, 1);
    ASSERT_EQ(m.points.at(1).attrs.size(), 1U);
    EXPECT_EQ(m.points.at(1).attrs.at(0).s, "POST");
}

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckUpDown(const lt::DecodedMetricsPayload& p)
{
    CheckCommon(p, 0, 1);
    ASSERT_EQ(p.metrics.size(), 1U);
    const auto& m = p.metrics.front();
    EXPECT_EQ(m.name, "queue.depth");
    EXPECT_TRUE(m.unit.empty());
    EXPECT_TRUE(m.is_sum && !m.is_monotonic);
    ASSERT_EQ(m.points.size(), 2U);
    EXPECT_EQ(m.points.at(0).i, -3);
    EXPECT_TRUE(m.points.at(0).attrs.empty());
    EXPECT_EQ(m.points.at(1).i, 0);
}

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckGauge(const lt::DecodedMetricsPayload& p)
{
    CheckCommon(p, 0, 1);
    ASSERT_EQ(p.metrics.size(), 2U);
    const auto& temp = p.metrics.at(0);
    const auto& rssi = p.metrics.at(1);
    EXPECT_TRUE(temp.is_gauge);
    EXPECT_EQ(temp.unit, "Cel");
    ASSERT_EQ(temp.points.size(), 2U);
    EXPECT_DOUBLE_EQ(temp.points.at(0).d, 21.25);
    EXPECT_TRUE(std::signbit(temp.points.at(1).d));
    EXPECT_TRUE(rssi.is_gauge);
    ASSERT_EQ(rssi.points.size(), 1U);
    EXPECT_EQ(rssi.points.at(0).i, -71);
}

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckReserved(const lt::DecodedMetricsPayload& p)
{
    CheckCommon(p, 1, 2);
    EXPECT_EQ(p.resource.size(), 2U + 8U);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.boot_id"), 77);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_measurements"), 2);
    ASSERT_EQ(p.metrics.size(), 1U);
    EXPECT_EQ(p.metrics.at(0).points.at(0).i, 12);
    EXPECT_LT(p.metrics.at(0).points.at(0).start, p.metrics.at(0).points.at(0).time);
}

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckNoClock(const lt::DecodedMetricsPayload& p)
{
    CheckCommon(p, 0, 1);
    EXPECT_FALSE(p.ResourceAttr("microtel.leaf.encode_time").has_value());
    ASSERT_EQ(p.metrics.size(), 3U);
    for (const auto& m : p.metrics)
    {
        ASSERT_EQ(m.points.size(), 1U);
        EXPECT_EQ(m.points.at(0).start, 0U);
        EXPECT_EQ(m.points.at(0).time, 0U);
    }
}

using Check = void (*)(const lt::DecodedMetricsPayload&);

const std::map<std::string, Check>& Checks()
{
    static const std::map<std::string, Check> kChecks = {
        {"metrics_counter", &CheckCounter},
        {"metrics_updown_counter", &CheckUpDown},
        {"metrics_gauge", &CheckGauge},
        {"metrics_reserved", &CheckReserved},
        {"metrics_no_clock", &CheckNoClock},
    };
    return kChecks;
}

TEST(LeafMetricsGoldenTest, EveryVectorHasAStructuralCheck)
{
    EXPECT_EQ(Checks().size(), microtel_leaf_test_metrics_vector_count());
    for (std::size_t i = 0; i < microtel_leaf_test_metrics_vector_count(); ++i)
    {
        EXPECT_EQ(Checks().count(microtel_leaf_test_metrics_vector_name(i)), 1U)
            << microtel_leaf_test_metrics_vector_name(i);
    }
    EXPECT_EQ(microtel_leaf_test_metrics_vector_name(microtel_leaf_test_metrics_vector_count()),
              nullptr);
}

TEST(LeafMetricsGoldenTest, MatchesCommittedGoldenFiles)
{
    const char* const write = std::getenv("MICROTEL_LEAF_WRITE_VECTORS");
    for (std::size_t i = 0; i < microtel_leaf_test_metrics_vector_count(); ++i)
    {
        const std::string name = microtel_leaf_test_metrics_vector_name(i);
        const auto bytes = EncodeVector(i);
        EXPECT_EQ(bytes, EncodeVector(i)) << name << " is not deterministic";
        if (write != nullptr)
        {
            std::ofstream out(GoldenPath(name), std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size()));
            continue;
        }
        const auto golden = ReadFile(GoldenPath(name));
        ASSERT_FALSE(golden.empty()) << "missing golden file " << GoldenPath(name);
        EXPECT_EQ(bytes, golden) << name;
    }
    if (write != nullptr)
    {
        GTEST_SKIP() << "golden files written to " << MICROTEL_LEAF_VECTORS_DIR;
    }
}

TEST(LeafMetricsGoldenTest, GoldenFilesDecodeToTheirScenario)
{
    for (std::size_t i = 0; i < microtel_leaf_test_metrics_vector_count(); ++i)
    {
        const std::string name = microtel_leaf_test_metrics_vector_name(i);
        SCOPED_TRACE(name);
        const auto golden = ReadFile(GoldenPath(name));
        ASSERT_FALSE(golden.empty());
        Checks().at(name)(lt::DecodeMetricsOrFail(golden.data(), golden.size()));
    }
}

}  // namespace
