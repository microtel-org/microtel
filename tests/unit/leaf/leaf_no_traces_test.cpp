// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The leaf core with traces compiled out (docs/leaf-metrics-logs-design.md
// §1.1 to §1.3), linked against the test-only `microtel_leaf_no_traces`
// (MICROTEL_LEAF_TRACES=0, MICROTEL_LEAF_METRICS=1), whose switches reach this
// file through the archive's compile definitions: no random source is
// required, the Resource and scope are the first allocation of the
// append-only region at the start of the record buffer, and the feature mask
// says what was built.

#include "microtel/leaf.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#if MICROTEL_LEAF_TRACES || !MICROTEL_LEAF_METRICS
#error "leaf_no_traces_test.cpp must see the switches of microtel_leaf_no_traces"
#endif

// With traces off, each trace function is a macro naming the switch.
#ifndef microtel_leaf_span_start
#error "microtel_leaf_span_start is not disabled with MICROTEL_LEAF_TRACES=0"
#endif
#ifndef microtel_leaf_encode_to
#error "microtel_leaf_encode_to is not disabled with MICROTEL_LEAF_TRACES=0"
#endif

namespace
{

constexpr std::size_t kRecordSize = 256;
constexpr std::uint8_t kCanary = 0xA5;
constexpr std::uint64_t kClockNow = 5000;
// The packed attribute header leaf_core.c writes before each key.
constexpr std::size_t kPackedKvHeader = 24;

constexpr char kKey[] = "device.id";
constexpr char kValue[] = "dev-1";
constexpr char kScope[] = "probe";
constexpr char kVersion[] = "1.0";

std::uint64_t ReadClock(void* /*ctx*/)
{
    return kClockNow;
}

constexpr std::size_t Len(const char* s)
{
    return std::char_traits<char>::length(s);
}

// What the Resource and scope take in the record buffer.
constexpr std::size_t kPersistent =
    kPackedKvHeader + Len(kKey) + Len(kValue) + Len(kScope) + Len(kVersion);

class LeafNoTracesTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_resource.key = kKey;
        m_resource.key_len = Len(kKey);
        m_resource.type = MICROTEL_LEAF_VALUE_STRING;
        m_resource.value.s.ptr = kValue;
        m_resource.value.s.len = Len(kValue);
        m_config.struct_size = sizeof(microtel_leaf_config_t);
        m_config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
        m_config.now_ns = &ReadClock;
        m_config.random_bytes = nullptr;
        m_config.resource = &m_resource;
        m_config.resource_count = 1;
        m_config.scope_name = kScope;
        m_config.scope_name_len = Len(kScope);
        m_config.scope_version = kVersion;
        m_config.scope_version_len = Len(kVersion);
        m_record.assign(kRecordSize, kCanary);
    }

    microtel_leaf_status_t Init(std::size_t record_size)
    {
        return microtel_leaf_init(&m_leaf, sizeof(m_leaf), &m_config, m_record.data(), record_size);
    }

    microtel_leaf_kv_t m_resource{};
    microtel_leaf_config_t m_config{};
    microtel_leaf_t m_leaf{};
    std::vector<std::uint8_t> m_record;
};

TEST(LeafNoTracesFeatures, MaskIsMetricsWithTheDefaultKinds)
{
    EXPECT_EQ(microtel_leaf_features(), static_cast<std::uint32_t>(MICROTEL_LEAF_FEATURES));
    EXPECT_EQ(microtel_leaf_features(),
              static_cast<std::uint32_t>(MICROTEL_LEAF_FEATURE_METRICS |
                                         MICROTEL_LEAF_FEATURE_METRIC_COUNTER |
                                         MICROTEL_LEAF_FEATURE_METRIC_UPDOWN_COUNTER |
                                         MICROTEL_LEAF_FEATURE_METRIC_GAUGE));
    EXPECT_EQ(microtel_leaf_features() & MICROTEL_LEAF_FEATURE_TRACES, 0U);
}

TEST_F(LeafNoTracesTest, Init_WithoutRandomSource_IsOk)
{
    microtel_leaf_counters_t counters{};
    ASSERT_EQ(Init(kRecordSize), MICROTEL_LEAF_OK);
    EXPECT_EQ(microtel_leaf_clock_sync(&m_leaf, 1, kClockNow), MICROTEL_LEAF_OK);
    std::memset(&counters, kCanary, sizeof(counters));
    microtel_leaf_get_counters(&m_leaf, &counters, sizeof(counters));
    EXPECT_EQ(counters.dropped_spans, 0U);
    EXPECT_EQ(counters.dropped_attributes, 0U);
    EXPECT_EQ(counters.dropped_events, 0U);
    microtel_leaf_free(&m_leaf);
    EXPECT_EQ(microtel_leaf_clock_sync(&m_leaf, 1, kClockNow), MICROTEL_LEAF_ERR_STATE);
}

TEST_F(LeafNoTracesTest, Init_StoresResourceAndScopeAtTheStartOfTheBuffer)
{
    ASSERT_EQ(Init(kRecordSize), MICROTEL_LEAF_OK);
    EXPECT_EQ(std::memcmp(m_record.data() + kPackedKvHeader, kKey, Len(kKey)), 0);
    EXPECT_EQ(std::memcmp(m_record.data() + kPackedKvHeader + Len(kKey), kValue, Len(kValue)), 0);
    EXPECT_EQ(std::memcmp(
                  m_record.data() + kPersistent - Len(kScope) - Len(kVersion), kScope, Len(kScope)),
              0);
    EXPECT_EQ(std::memcmp(m_record.data() + kPersistent - Len(kVersion), kVersion, Len(kVersion)),
              0);
    for (std::size_t i = kPersistent; i < kRecordSize; ++i)
    {
        ASSERT_EQ(m_record[i], kCanary) << "byte " << i << " past the Resource and scope";
    }
}

TEST_F(LeafNoTracesTest, Init_BufferExactlyTheResourceAndScope_IsOk)
{
    EXPECT_EQ(Init(kPersistent), MICROTEL_LEAF_OK);
}

TEST_F(LeafNoTracesTest, Init_BufferOneByteShort_IsNoSpaceAndTouchesNothing)
{
    EXPECT_EQ(Init(kPersistent - 1), MICROTEL_LEAF_ERR_NO_SPACE);
    for (std::size_t i = 0; i < kRecordSize; ++i)
    {
        ASSERT_EQ(m_record[i], kCanary) << "byte " << i;
    }
    EXPECT_EQ(microtel_leaf_clock_sync(&m_leaf, 1, kClockNow), MICROTEL_LEAF_ERR_STATE);
}

TEST_F(LeafNoTracesTest, Init_InvalidConfig_IsStillErrArg)
{
    m_config.now_ns = nullptr;
    EXPECT_EQ(Init(kRecordSize), MICROTEL_LEAF_ERR_ARG);
}

}  // namespace
