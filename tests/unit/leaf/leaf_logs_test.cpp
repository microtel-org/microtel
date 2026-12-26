// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Leaf logs unit and golden-vector tests (docs/leaf-metrics-logs-design.md §3,
// §6), run against the backend the binary is linked with. This source builds
// microtel_leaf_logs_upb_test and microtel_leaf_logs_wire_test (logs only,
// MICROTEL_LEAF_TRACES=0) and microtel_leaf_logs_dual_test (every signal, for
// microtel_leaf_log_emit_in_span and what the signals share). Every payload is
// decoded with upb and checked field by field.

#include "microtel/leaf.h"

#include "leaf/vectors/leaf_logs_vectors.h"
#include "leaf_logs_decode.hpp"

#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
#include "leaf_dual.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#if !MICROTEL_LEAF_LOGS
#error "leaf_logs_test.cpp needs logs"
#endif

namespace
{

namespace lt = microtel::leaf_test;

constexpr std::size_t kRecordSize = 1024;
constexpr std::size_t kLogSize = 2048;
constexpr std::size_t kOutSize = 8192;
constexpr std::uint64_t kClockStart = 1000000;
constexpr std::uint64_t kClockStep = 1000;
constexpr std::uint64_t kSyncUnix = 1700000000000000000ULL;
constexpr std::uint32_t kBootId = 0x1234;
constexpr std::uint8_t kCanary = 0xA5;
constexpr std::size_t kMisalign = 4;
constexpr std::size_t kDefaultBody = 128;

// The sizes leaf.h documents for sizing a log buffer, on every target.
constexpr std::size_t kHeaderBytes = 20;
constexpr std::size_t kRecordBytes = 24;
constexpr std::size_t kIdBytes = 24;
constexpr std::size_t kAttributeBytes = 24;
constexpr std::size_t kMinimum =
    kHeaderBytes + kRecordBytes + (MICROTEL_LEAF_TRACES != 0 ? kIdBytes : 0);

constexpr auto kAboveFatal4 = static_cast<microtel_leaf_severity_t>(25);
constexpr auto kFatal4 = static_cast<microtel_leaf_severity_t>(24);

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

void FillCounting(void* ctx, std::uint8_t* out, std::size_t len)
{
    auto* next = static_cast<std::uint8_t*>(ctx);
    for (std::size_t i = 0; i < len; ++i)
    {
        out[i] = ++*next;
    }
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

struct Collector
{
    std::vector<std::uint8_t> bytes;
    int calls_before_failure = -1;  // -1: never fail
};

int Collect(void* ctx, const std::uint8_t* bytes, std::size_t len)
{
    auto* c = static_cast<Collector*>(ctx);
    if (c->calls_before_failure == 0)
    {
        return 1;
    }
    c->calls_before_failure -= c->calls_before_failure > 0 ? 1 : 0;
    c->bytes.insert(c->bytes.end(), bytes, bytes + len);
    return 0;
}

// A leaf with a fake clock and one Resource attribute, with logs attached to a
// buffer at a chosen byte offset.
class LeafLogsTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_resource = {StrKv("device.id", "dev-1")};
        m_config.struct_size = sizeof(microtel_leaf_config_t);
        m_config.time_mode = MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED;
        m_config.now_ns = &ReadClock;
        m_config.clock_ctx = &m_clock;
        m_config.random_bytes = &FillCounting;
        m_config.random_ctx = &m_random;
        m_config.resource = m_resource.data();
        m_config.resource_count = m_resource.size();
        m_config.scope_name = "fw";
        m_config.scope_name_len = 2;
        m_config.scope_version = "1.0";
        m_config.scope_version_len = 3;
        m_logs.struct_size = sizeof(microtel_leaf_logs_config_t);
        m_record.assign(kRecordSize, 0);
        m_buffer.assign(kLogSize + kMisalign, kCanary);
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

    microtel_leaf_status_t Attach(std::size_t size = kLogSize, std::size_t offset = 0)
    {
        return microtel_leaf_logs_attach(&m_leaf, &m_logs, m_buffer.data() + offset, size);
    }

    void InitAndAttach(std::size_t size = kLogSize, std::size_t offset = 0)
    {
        ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
        ASSERT_EQ(Attach(size, offset), MICROTEL_LEAF_OK);
    }

    microtel_leaf_status_t Emit(const std::string& body,
                                const std::vector<microtel_leaf_kv_t>& attrs = {},
                                microtel_leaf_severity_t severity = MICROTEL_LEAF_SEVERITY_INFO)
    {
        return microtel_leaf_log_emit(
            &m_leaf, severity, body.data(), body.size(), attrs.data(), attrs.size());
    }

    std::vector<std::uint8_t> EncodeBytes()
    {
        std::vector<std::uint8_t> out(kOutSize);
        std::size_t written = 0;
        EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
                  MICROTEL_LEAF_OK);
        out.resize(written);
        return out;
    }

    lt::DecodedLogsPayload EncodeAndDecode()
    {
        const auto bytes = EncodeBytes();
        return lt::DecodeLogsOrFail(bytes.data(), bytes.size());
    }

    // Emits `body` alone and returns what was sent of it.
    std::string Sent(const std::string& body)
    {
        EXPECT_EQ(Emit(body), MICROTEL_LEAF_OK);
        const auto p = EncodeAndDecode();
        EXPECT_EQ(p.logs.size(), 1U);
        return p.logs.empty() ? std::string("<none>") : p.logs.front().body;
    }

    microtel_leaf_counters_t Counters()
    {
        microtel_leaf_counters_t c{};
        microtel_leaf_get_counters(&m_leaf, &c, sizeof(c));
        return c;
    }

    bool BufferUntouched() const
    {
        return std::ranges::all_of(m_buffer, [](std::uint8_t b) { return b == kCanary; });
    }

    FakeClock m_clock;
    std::uint8_t m_random = 0;
    microtel_leaf_t m_leaf{};
    microtel_leaf_config_t m_config{};
    microtel_leaf_logs_config_t m_logs{};
    std::vector<microtel_leaf_kv_t> m_resource;
    std::vector<std::uint8_t> m_record;
    std::vector<std::uint8_t> m_buffer;
};

// ---------------------------------------------------------------------------
// The API and the attach
// ---------------------------------------------------------------------------

TEST(LeafLogsApi, FeatureMaskHasLogs)
{
    EXPECT_EQ(microtel_leaf_features(), static_cast<std::uint32_t>(MICROTEL_LEAF_FEATURES));
    EXPECT_NE(microtel_leaf_features() & MICROTEL_LEAF_FEATURE_LOGS, 0U);
}

TEST(LeafLogsApi, CountersAppendTheTwoLogFields)
{
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, dropped_measurements), 3 * sizeof(std::uint32_t));
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, dropped_logs), 4 * sizeof(std::uint32_t));
    EXPECT_EQ(offsetof(microtel_leaf_counters_t, truncated_bodies), 5 * sizeof(std::uint32_t));
}

TEST_F(LeafLogsTest, Attach_Once_IsOk_AndASecondIsErrState)
{
    InitAndAttach();
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_STATE);
}

TEST_F(LeafLogsTest, Attach_BeforeInit_IsErrState_AndNullLeafIsErrArg)
{
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_attach(nullptr, &m_logs, m_buffer.data(), kLogSize),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_TRUE(BufferUntouched());
}

TEST_F(LeafLogsTest, Attach_BadArguments_AreErrArg_AndTouchNothing)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    EXPECT_EQ(microtel_leaf_logs_attach(&m_leaf, nullptr, m_buffer.data(), kLogSize),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_attach(&m_leaf, &m_logs, nullptr, kLogSize),
              MICROTEL_LEAF_ERR_ARG);
    m_logs.struct_size = sizeof(m_logs) - 1;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    m_logs.struct_size = sizeof(m_logs);
    m_logs.min_severity = 25;  // would discard every record
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_ARG);
    EXPECT_TRUE(BufferUntouched());
    m_logs.min_severity = 24;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_OK);
}

TEST_F(LeafLogsTest, Attach_NeedsRoomForOneFullBody_WhateverTheAttributeCap)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    // The attribute cap is not part of the minimum: attributes are optional.
    m_logs.max_attributes_per_log = UINT16_MAX;
    EXPECT_EQ(Attach(kMinimum + kDefaultBody - 1), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_EQ(Attach(0), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_TRUE(BufferUntouched());
    ASSERT_EQ(Attach(kMinimum + kDefaultBody), MICROTEL_LEAF_OK);
    // A record with a full body does fit.
    const std::string body(kDefaultBody, 'b');
    EXPECT_EQ(Sent(body), body);
}

TEST_F(LeafLogsTest, Attach_MinimumFollowsMaxBodyBytes)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    m_logs.max_body_bytes = UINT16_MAX;
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_NO_SPACE);
    m_logs.max_body_bytes = 1;
    EXPECT_EQ(Attach(kMinimum), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_EQ(Attach(kMinimum + 1), MICROTEL_LEAF_OK);
}

TEST_F(LeafLogsTest, EmitAndEncode_BeforeAttach_AreErrState)
{
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    std::array<std::uint8_t, 64> out{};
    std::size_t written = 0;
    Collector c;
    EXPECT_EQ(Emit("x"), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &c, &written),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), 0U);
    EXPECT_EQ(Counters().dropped_logs, 0U);
}

TEST_F(LeafLogsTest, FreeInitAndAttachAgain_StartsAfresh)
{
    InitAndAttach();
    ASSERT_EQ(Emit("old"), MICROTEL_LEAF_OK);
    (void)EncodeBytes();
    ASSERT_EQ(Emit("older"), MICROTEL_LEAF_OK);
    microtel_leaf_free(&m_leaf);
    EXPECT_EQ(Emit("freed"), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(Attach(), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), 0U);

    InitAndAttach();
    ASSERT_EQ(Emit("new"), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.logs.at(0).body, "new");
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
}

TEST_F(LeafLogsTest, NullArguments_AreErrArg)
{
    InitAndAttach();
    std::array<std::uint8_t, 8> out{};
    std::size_t written = 0;
    const auto info = MICROTEL_LEAF_SEVERITY_INFO;
    EXPECT_EQ(microtel_leaf_log_emit(nullptr, info, "x", 1, nullptr, 0), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_log_emit(&m_leaf, info, nullptr, 1, nullptr, 0), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_log_emit(&m_leaf, info, "x", 1, nullptr, 1), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode(nullptr, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, nullptr, 1, &written), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), nullptr),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, nullptr, nullptr, &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encoded_size(nullptr), 0U);
    EXPECT_EQ(Counters().dropped_logs, 0U);
}

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
TEST_F(LeafLogsTest, Records_CarryTimeSeverityBodyAndAttributes_InEmitOrder)
{
    InitAndAttach();
    ASSERT_EQ(Emit("one", {StrKv("k", "v"), IntKv("n", -7)}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("two", {}, MICROTEL_LEAF_SEVERITY_ERROR), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    EXPECT_EQ(p.resource_logs_count, 1U);
    EXPECT_EQ(p.scope_logs_count, 1U);
    EXPECT_EQ(p.scope_name, "fw");
    EXPECT_EQ(p.scope_version, "1.0");
    ASSERT_EQ(p.logs.size(), 2U);
    const auto& one = p.logs.at(0);
    EXPECT_EQ(one.time, kClockStart);
    EXPECT_EQ(one.severity, 9);
    EXPECT_EQ(one.body, "one");
    ASSERT_EQ(one.attrs.size(), 2U);
    EXPECT_EQ(one.attrs.at(0).s, "v");
    EXPECT_EQ(one.attrs.at(1).i, -7);
    // Left to the concentrator, or never sent (design §3.1).
    EXPECT_EQ(one.observed_time, 0U);
    EXPECT_TRUE(one.severity_text.empty());
    EXPECT_TRUE(one.event_name.empty());
    EXPECT_EQ(one.dropped_attributes, 0U);
    EXPECT_EQ(one.flags, 0U);
    EXPECT_TRUE(one.trace_id.empty());
    EXPECT_TRUE(one.span_id.empty());
    EXPECT_EQ(p.logs.at(1).time, kClockStart + kClockStep);
    EXPECT_EQ(p.logs.at(1).severity, 17);
    EXPECT_EQ(p.logs.at(1).body, "two");
}

TEST_F(LeafLogsTest, Emit_CopiesBodyKeysAndStrings)
{
    InitAndAttach();
    std::string body = "body";
    std::string key = "key";
    std::string value = "value";
    const microtel_leaf_kv_t kv = StrKv(key.c_str(), value.c_str());
    ASSERT_EQ(microtel_leaf_log_emit(
                  &m_leaf, MICROTEL_LEAF_SEVERITY_INFO, body.data(), body.size(), &kv, 1),
              MICROTEL_LEAF_OK);
    body.assign(body.size(), 'x');
    key.assign(key.size(), 'x');
    value.assign(value.size(), 'x');
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.logs.at(0).body, "body");
    EXPECT_EQ(p.logs.at(0).attrs.at(0).key, "key");
    EXPECT_EQ(p.logs.at(0).attrs.at(0).s, "value");
}

TEST_F(LeafLogsTest, EmptyBody_NullOrNot_GivesIdenticalBytes_AndIsSentAsAnEmptyString)
{
    std::vector<std::vector<std::uint8_t>> payloads;
    for (const char* body : {static_cast<const char*>(nullptr), ""})
    {
        m_clock.now = kClockStart;
        InitAndAttach();
        ASSERT_EQ(microtel_leaf_log_emit(&m_leaf, MICROTEL_LEAF_SEVERITY_INFO, body, 0, nullptr, 0),
                  MICROTEL_LEAF_OK);
        payloads.push_back(EncodeBytes());
        microtel_leaf_free(&m_leaf);
    }
    EXPECT_EQ(payloads.at(0), payloads.at(1));
    const auto p = lt::DecodeLogsOrFail(payloads.at(0).data(), payloads.at(0).size());
    ASSERT_EQ(p.logs.size(), 1U);
    EXPECT_TRUE(p.logs.at(0).has_body);
    EXPECT_TRUE(p.logs.at(0).has_string_body);
    EXPECT_TRUE(p.logs.at(0).body.empty());
}

TEST_F(LeafLogsTest, DuplicateKeys_KeepTheLastValue_AndTheCapCountsDistinctKeys)
{
    m_logs.max_attributes_per_log = 2;
    InitAndAttach();
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2), StrKv("a", "last")}), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 1U);
    ASSERT_EQ(p.logs.at(0).attrs.size(), 2U);
    EXPECT_EQ(p.logs.at(0).attrs.at(0).key, "b");
    EXPECT_EQ(p.logs.at(0).attrs.at(1).key, "a");
    EXPECT_EQ(p.logs.at(0).attrs.at(1).s, "last");
}

TEST_F(LeafLogsTest, AttributeCap_DefaultsToFour_AndDropsTheWholeRecord)
{
    InitAndAttach();
    std::vector<microtel_leaf_kv_t> kvs = {
        IntKv("a", 1), IntKv("b", 2), IntKv("c", 3), IntKv("d", 4)};
    EXPECT_EQ(Emit("four", kvs), MICROTEL_LEAF_OK);
    kvs.push_back(IntKv("e", 5));
    EXPECT_EQ(Emit("five", kvs), MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_EQ(Counters().dropped_logs, 1U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.logs.at(0).body, "four");
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_logs"), 1);
}

TEST_F(LeafLogsTest, InvalidAttribute_IsErrArg_AndNotCounted)
{
    InitAndAttach();
    microtel_leaf_kv_t no_key = IntKv("k", 1);
    no_key.key = nullptr;
    microtel_leaf_kv_t no_string = StrKv("k", "v");
    no_string.value.s.ptr = nullptr;
    // An invalid one after a valid one, which a duplicate check must not read.
    EXPECT_EQ(Emit("x", {IntKv("k", 1), no_key}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Emit("x", {no_string}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_logs, 0U);
}

// ---------------------------------------------------------------------------
// Severity
// ---------------------------------------------------------------------------

TEST_F(LeafLogsTest, Severity_ZeroToTwentyFour_AreSent_AndAboveIsErrArg)
{
    InitAndAttach();
    for (int s = 0; s <= 24; ++s)
    {
        ASSERT_EQ(Emit("", {}, static_cast<microtel_leaf_severity_t>(s)), MICROTEL_LEAF_OK) << s;
    }
    EXPECT_EQ(Emit("", {}, kAboveFatal4), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 25U);
    for (int s = 0; s <= 24; ++s)
    {
        EXPECT_EQ(p.logs.at(static_cast<std::size_t>(s)).severity, s);
    }
}

TEST_F(LeafLogsTest, MinSeverity_DiscardsBelowIt_UnspecifiedIncluded_Uncounted)
{
    m_logs.min_severity = MICROTEL_LEAF_SEVERITY_WARN;
    InitAndAttach();
    const auto info4 = static_cast<microtel_leaf_severity_t>(12);
    EXPECT_EQ(Emit("no", {}, info4), MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("no", {}, MICROTEL_LEAF_SEVERITY_UNSPECIFIED), MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("yes", {}, MICROTEL_LEAF_SEVERITY_WARN), MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("yes too", {}, kFatal4), MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("bad", {}, kAboveFatal4), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 2U);
    EXPECT_EQ(p.logs.at(0).body, "yes");
    EXPECT_FALSE(p.ResourceInt("microtel.leaf.dropped_logs").has_value());
}

TEST_F(LeafLogsTest, FilteredRecord_IsNotLookedAt)
{
    m_logs.min_severity = MICROTEL_LEAF_SEVERITY_INFO;
    m_logs.max_body_bytes = 4;
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    const std::uint64_t before = m_clock.now;
    EXPECT_EQ(microtel_leaf_log_emit(&m_leaf, MICROTEL_LEAF_SEVERITY_DEBUG, nullptr, 1, nullptr, 1),
              MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("too long", {IntKv("a", 1), IntKv("b", 2)}, MICROTEL_LEAF_SEVERITY_DEBUG),
              MICROTEL_LEAF_OK);
    EXPECT_EQ(m_clock.now, before);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    EXPECT_EQ(Counters().truncated_bodies, 0U);
}

// ---------------------------------------------------------------------------
// Truncation
// ---------------------------------------------------------------------------

// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
TEST_F(LeafLogsTest, Truncation_NeverSplitsACharacter_AtAnyOffsetOfAnyLength)
{
    const std::array<std::string, 4> characters = {
        "a", "\xc3\xa9", "\xe6\x97\xa5", "\xf0\x9f\x98\x80"};
    // Caps from 1, below a character's length, up.
    for (std::uint16_t cap = 1; cap <= 9; ++cap)
    {
        m_logs.max_body_bytes = cap;
        InitAndAttach();
        for (const auto& c : characters)
        {
            for (std::size_t lead = 0; lead <= cap; ++lead)
            {
                SCOPED_TRACE("cap " + std::to_string(cap) + ", " + std::to_string(c.size()) +
                             "-byte character at " + std::to_string(lead));
                const std::string body = std::string(lead, '.') + c + "zzzzzzzzz";
                // Whole characters that fit: '.'s, then c, then 'z's.
                const std::string want =
                    lead + c.size() > cap ? body.substr(0, lead) : body.substr(0, cap);
                EXPECT_EQ(Sent(body), want);
            }
        }
        microtel_leaf_free(&m_leaf);
    }
}

TEST_F(LeafLogsTest, Truncation_OnlyAboveTheCap_AndCounted)
{
    InitAndAttach();
    const std::string exact(kDefaultBody, 'e');
    ASSERT_EQ(Emit(exact), MICROTEL_LEAF_OK);
    EXPECT_EQ(Counters().truncated_bodies, 0U);
    ASSERT_EQ(Emit(exact + "!"), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit(exact + exact), MICROTEL_LEAF_OK);
    EXPECT_EQ(Counters().truncated_bodies, 2U);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 3U);
    EXPECT_EQ(p.logs.at(0).body, exact);
    EXPECT_EQ(p.logs.at(1).body, exact);
    EXPECT_EQ(p.logs.at(2).body, exact);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.truncated_bodies"), 2);
}

// What is kept of a body that is not valid UTF-8. Read from the payload's
// bytes: upb refuses to decode a string that is not valid UTF-8.
TEST_F(LeafLogsTest, Truncation_InvalidUtf8)
{
    struct Case
    {
        const char* what;
        std::string body;
        std::string kept;
    };
    const std::vector<Case> cases = {
        // A stray continuation byte after a complete character that ends at the
        // cap: the character is kept whole, not split by the step back.
        {"4-byte character, stray", "ab\xf0\x9f\x98\x80\x80yy", "ab\xf0\x9f\x98\x80"},
        {"only continuation bytes", "\x80\x80\x80\x80\x80\x80\x80\x80", "\x80\x80\x80\x80\x80\x80"},
        {"ASCII, stray at the cap", "abcdef\x80yy", "abcdef"},
        {"stray before the cap", "abcde\x80\x80yy", "abcde\x80"},
        // A lead byte is where the character that did not fit would start.
        {"lead byte with a missing tail", "abcde\xf0yyy", "abcde\xf0"},
        {"lead byte, one continuation",
         "abcde\xf0\x9f"
         "yy",
         "abcde"},
    };
    m_logs.max_body_bytes = 6;
    for (const auto& c : cases)
    {
        SCOPED_TRACE(c.what);
        InitAndAttach();
        ASSERT_EQ(Emit(c.body), MICROTEL_LEAF_OK);
        EXPECT_EQ(Counters().truncated_bodies, 1U);
        // LogRecord.body, its length, AnyValue.string_value, its length.
        const auto kept = static_cast<char>(c.kept.size());
        const auto outer = static_cast<char>(c.kept.size() + 2);
        const std::string field = std::string{0x2a, outer, 0x0a, kept} + c.kept;
        const auto bytes = EncodeBytes();
        const std::string payload(bytes.begin(), bytes.end());
        EXPECT_NE(payload.find(field), std::string::npos);
        microtel_leaf_free(&m_leaf);
    }
}

TEST_F(LeafLogsTest, RefusedOversizedRecord_LeavesTruncatedBodiesAlone)
{
    m_logs.max_body_bytes = 8;
    m_logs.max_attributes_per_log = 1;
    InitAndAttach(kMinimum + 8);
    const std::string body(64, 'x');
    microtel_leaf_kv_t bad = IntKv("k", 1);
    bad.key = nullptr;
    EXPECT_EQ(Emit(body, {bad}), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Emit(body, {}, kAboveFatal4), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(Emit(body, {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_EQ(Emit(body, {StrKv("a", "a value that does not fit in this buffer")}),
              MICROTEL_LEAF_ERR_NO_SPACE);
#if MICROTEL_LEAF_TRACES
    EXPECT_EQ(microtel_leaf_log_emit_in_span(
                  &m_leaf, 0, MICROTEL_LEAF_SEVERITY_INFO, body.data(), body.size(), nullptr, 0),
              MICROTEL_LEAF_ERR_STATE);
#endif
    EXPECT_EQ(Counters().truncated_bodies, 0U);
    EXPECT_EQ(Counters().dropped_logs, 2U);
}

// ---------------------------------------------------------------------------
// The buffer
// ---------------------------------------------------------------------------

TEST_F(LeafLogsTest, FullBuffer_DropsTheNewestRecord_AndIsEmptiedByAnEncode)
{
    // Room for exactly two records with a 4-byte body.
    m_logs.max_body_bytes = 4;
    constexpr std::size_t kTwo = kHeaderBytes + (2 * (kRecordBytes + 4));
    InitAndAttach(std::max(kTwo, kMinimum + 4));
    ASSERT_EQ(Emit("aaaa"), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("bbbb"), MICROTEL_LEAF_OK);
    EXPECT_EQ(Emit("c"), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_EQ(Emit("d"), MICROTEL_LEAF_ERR_NO_SPACE);
    EXPECT_EQ(Counters().dropped_logs, 2U);
    const auto first = EncodeAndDecode();
    ASSERT_EQ(first.logs.size(), 2U);
    EXPECT_EQ(first.logs.at(0).body, "aaaa");
    EXPECT_EQ(first.logs.at(1).body, "bbbb");
    EXPECT_EQ(first.ResourceInt("microtel.leaf.dropped_logs"), 2);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    ASSERT_EQ(Emit("eeee"), MICROTEL_LEAF_OK);
    const auto second = EncodeAndDecode();
    ASSERT_EQ(second.logs.size(), 1U);
    EXPECT_EQ(second.logs.at(0).body, "eeee");
    EXPECT_FALSE(second.ResourceInt("microtel.leaf.dropped_logs").has_value());
}

TEST_F(LeafLogsTest, RecordSize_IsTheDocumentedOne)
{
    // One attribute with a 3-byte key and a 5-byte value, after a 7-byte body.
    m_logs.max_body_bytes = 7;
    constexpr std::size_t kNeeded = kHeaderBytes + kRecordBytes + 7 + kAttributeBytes + 3 + 5;
    static_assert(kNeeded > kMinimum + 7);
    InitAndAttach(kNeeded - 1);
    EXPECT_EQ(Emit("1234567", {StrKv("key", "value")}), MICROTEL_LEAF_ERR_NO_SPACE);
    microtel_leaf_free(&m_leaf);
    InitAndAttach(kNeeded);
    EXPECT_EQ(Emit("1234567", {StrKv("key", "value")}), MICROTEL_LEAF_OK);
}

TEST_F(LeafLogsTest, LogBuffer_WritesStayInsideIt)
{
    constexpr std::size_t kSize = 300;
    InitAndAttach(kSize, 1);
    while (Emit("some body", {StrKv("k", "abc")}) == MICROTEL_LEAF_OK)
    {
    }
    EXPECT_EQ(m_buffer.at(0), kCanary);
    EXPECT_TRUE(std::all_of(
        m_buffer.begin() + 1 + kSize, m_buffer.end(), [](std::uint8_t b) { return b == kCanary; }));
}

TEST_F(LeafLogsTest, OddOffsetLogBuffer_GivesTheSameBytes)
{
    std::vector<std::vector<std::uint8_t>> payloads;
    for (std::size_t offset = 0; offset < kMisalign; ++offset)
    {
        m_clock.now = kClockStart;
        InitAndAttach(kLogSize, offset);
        ASSERT_EQ(Emit("abc", {StrKv("k", "abcde"), IntKv("key", -1)}), MICROTEL_LEAF_OK);
        ASSERT_EQ(Emit("abcdefg", {StrKv("kkkkk", "a")}), MICROTEL_LEAF_OK);
        payloads.push_back(EncodeBytes());
        microtel_leaf_free(&m_leaf);
    }
    for (std::size_t offset = 1; offset < kMisalign; ++offset)
    {
        EXPECT_EQ(payloads.at(offset), payloads.at(0)) << "offset " << offset;
    }
}

// ---------------------------------------------------------------------------
// Encoding
// ---------------------------------------------------------------------------

TEST_F(LeafLogsTest, ReservedAttributes_ProtoTwo_SignalTwo_SeqFromOne)
{
    InitAndAttach();
    for (std::int64_t seq = 1; seq <= 3; ++seq)
    {
        ASSERT_EQ(Emit("x"), MICROTEL_LEAF_OK);
        const auto p = EncodeAndDecode();
        std::vector<std::string> keys;
        keys.reserve(p.resource.size());
        for (const auto& kv : p.resource)
        {
            keys.push_back(kv.key);
        }
        EXPECT_EQ(keys,
                  (std::vector<std::string>{"device.id",
                                            "microtel.leaf.proto",
                                            "microtel.leaf.signal",
                                            "microtel.leaf.seq",
                                            "microtel.leaf.time_mode",
                                            "microtel.leaf.encode_time"}));
        EXPECT_EQ(p.ResourceInt("microtel.leaf.proto"), 2);
        EXPECT_EQ(p.ResourceInt("microtel.leaf.signal"), 2);
        EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), seq);
    }
}

TEST_F(LeafLogsTest, BootId_IsSentInEveryModeWhenNonZero)
{
    m_config.boot_id = kBootId;
    for (const auto mode : {MICROTEL_LEAF_TIME_CONCENTRATOR_STAMPED,
                            MICROTEL_LEAF_TIME_SYNC_RELATIVE,
                            MICROTEL_LEAF_TIME_BOOT_RELATIVE})
    {
        m_config.time_mode = mode;
        InitAndAttach();
        ASSERT_EQ(Emit("x"), MICROTEL_LEAF_OK);
        EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.boot_id"), kBootId);
        microtel_leaf_free(&m_leaf);
    }
}

TEST_F(LeafLogsTest, SyncAfterTheEmit_StillConvertsTheTimestamp)
{
    m_config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
    InitAndAttach();
    ASSERT_EQ(Emit("x"), MICROTEL_LEAF_OK);  // at kClockStart
    ASSERT_EQ(microtel_leaf_clock_sync(&m_leaf, kSyncUnix, kClockStart), MICROTEL_LEAF_OK);
    const auto p = EncodeAndDecode();
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), 1);
    ASSERT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.logs.at(0).time, kSyncUnix);
}

// Nothing to report: no record, and none dropped (design §3.1). The payload
// would be a header only, which a concentrator rejects, so there is none.
class LeafLogsEmptyTest : public LeafLogsTest
{
protected:
    // Every form of the encode succeeds, writes nothing and changes nothing.
    // NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
    void ExpectNothingToSend()
    {
        const microtel_leaf_counters_t before = Counters();
        const std::uint64_t now = m_clock.now;
        std::array<std::uint8_t, 16> out{};
        out.fill(kCanary);
        std::size_t written = 99;
        EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
                  MICROTEL_LEAF_OK);
        EXPECT_EQ(written, 0U);
        EXPECT_TRUE(std::ranges::all_of(out, [](std::uint8_t b) { return b == kCanary; }));
        // An empty buffer is large enough for nothing.
        for (std::uint8_t* empty : {static_cast<std::uint8_t*>(nullptr), out.data()})
        {
            written = 99;
            EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, empty, 0, &written), MICROTEL_LEAF_OK);
            EXPECT_EQ(written, 0U);
        }
        // A sink that refuses every write: it is never called.
        Collector refuses;
        refuses.calls_before_failure = 0;
        written = 99;
        EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &refuses, &written),
                  MICROTEL_LEAF_OK);
        EXPECT_EQ(written, 0U);
        EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), 0U);
        EXPECT_EQ(m_clock.now, now);
        const microtel_leaf_counters_t after = Counters();
        EXPECT_EQ(std::memcmp(&before, &after, sizeof(before)), 0);
    }
};

TEST_F(LeafLogsEmptyTest, NothingEmitted_WritesNothing)
{
    InitAndAttach();
    ExpectNothingToSend();
}

TEST_F(LeafLogsEmptyTest, OnlyFilteredRecords_WriteNothing)
{
    m_logs.min_severity = MICROTEL_LEAF_SEVERITY_WARN;
    InitAndAttach();
    ASSERT_EQ(Emit("quiet"), MICROTEL_LEAF_OK);
    ExpectNothingToSend();
}

TEST_F(LeafLogsEmptyTest, SeqIsContiguousAcrossAnEmptyEncode)
{
    InitAndAttach();
    ExpectNothingToSend();
    ASSERT_EQ(Emit("one"), MICROTEL_LEAF_OK);
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.seq"), 1);
    ExpectNothingToSend();
    ExpectNothingToSend();
    ASSERT_EQ(Emit("two"), MICROTEL_LEAF_OK);
    EXPECT_EQ(EncodeAndDecode().ResourceInt("microtel.leaf.seq"), 2);
}

TEST_F(LeafLogsEmptyTest, DropsAlone_AreSent_ThenNothing)
{
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    EXPECT_GT(microtel_leaf_logs_encoded_size(&m_leaf), 0U);
    std::size_t needed = 0;
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, nullptr, 0, &needed),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    EXPECT_GT(needed, 0U);
    const auto p = EncodeAndDecode();
    EXPECT_TRUE(p.logs.empty());
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_logs"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    ExpectNothingToSend();
}

TEST_F(LeafLogsEmptyTest, ArgumentAndStateErrors_ComeFirst)
{
    std::array<std::uint8_t, 8> out{};
    std::size_t written = 0;
    Collector c;
    ASSERT_EQ(Init(), MICROTEL_LEAF_OK);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_STATE);
    ASSERT_EQ(Attach(), MICROTEL_LEAF_OK);
    EXPECT_EQ(microtel_leaf_logs_encode(nullptr, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, nullptr, 1, &written), MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), nullptr),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, nullptr, nullptr, &written),
              MICROTEL_LEAF_ERR_ARG);
    EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &c, nullptr), MICROTEL_LEAF_ERR_ARG);
    microtel_leaf_free(&m_leaf);
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &c, &written),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_TRUE(c.bytes.empty());
}

TEST_F(LeafLogsTest, BufferSmall_ConsumesNothing_AndReportsTheExactSize)
{
    m_logs.max_body_bytes = 4;
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    ASSERT_EQ(Emit("truncated"), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    std::size_t needed = 0;
    ASSERT_EQ(microtel_leaf_logs_encode(&m_leaf, nullptr, 0, &needed),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    EXPECT_LE(needed, microtel_leaf_logs_encoded_size(&m_leaf));
    std::vector<std::uint8_t> out(needed, kCanary);
    std::size_t written = 0;
    EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), needed - 1, &written),
              MICROTEL_LEAF_ERR_BUFFER_SMALL);
    EXPECT_EQ(written, needed);
#ifdef MICROTEL_LEAF_TEST_BACKEND_WIRE
    EXPECT_TRUE(std::ranges::all_of(out, [](std::uint8_t b) { return b == kCanary; }));
#endif
    EXPECT_EQ(Counters().dropped_logs, 1U);
    EXPECT_EQ(Counters().truncated_bodies, 1U);
    ASSERT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), needed, &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(written, needed);
    const auto p = lt::DecodeLogsOrFail(out.data(), written);
    EXPECT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    EXPECT_EQ(Counters().truncated_bodies, 0U);
}

TEST_F(LeafLogsTest, FailedStream_ConsumesNothing_AndStreamsTheBufferBytes)
{
    m_logs.max_body_bytes = 4;
    InitAndAttach();
    ASSERT_EQ(Emit("abcdef", {StrKv("k", "v")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("gh"), MICROTEL_LEAF_OK);
    const std::uint64_t now = m_clock.now;
    std::size_t written = 0;
    // The first write fails, then one in the middle of a record: with the wire
    // backend only, since upb writes once.
#ifdef MICROTEL_LEAF_TEST_BACKEND_WIRE
    const std::vector<int> calls_before_failure = {0, 40};
#else
    const std::vector<int> calls_before_failure = {0};
#endif
    for (const int calls : calls_before_failure)
    {
        Collector c;
        c.calls_before_failure = calls;
        EXPECT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &c, &written),
                  MICROTEL_LEAF_ERR_ENCODE);
        EXPECT_EQ(Counters().truncated_bodies, 1U);
        m_clock.now = now;
    }
    Collector good;
    ASSERT_EQ(microtel_leaf_logs_encode_to(&m_leaf, &Collect, &good, &written), MICROTEL_LEAF_OK);
    EXPECT_EQ(written, good.bytes.size());
    const auto p = lt::DecodeLogsOrFail(good.bytes.data(), good.bytes.size());
    EXPECT_EQ(p.logs.size(), 2U);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
    EXPECT_EQ(Counters().truncated_bodies, 0U);
    // The same leaf again, into a buffer.
    microtel_leaf_free(&m_leaf);
    m_clock.now = kClockStart;
    InitAndAttach();
    ASSERT_EQ(Emit("abcdef", {StrKv("k", "v")}), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("gh"), MICROTEL_LEAF_OK);
    EXPECT_EQ(EncodeBytes(), good.bytes);
}

TEST_F(LeafLogsTest, EncodedSize_BoundsEveryEncode)
{
    m_config.boot_id = kBootId;
    m_config.time_mode = MICROTEL_LEAF_TIME_SYNC_RELATIVE;
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    ASSERT_EQ(microtel_leaf_clock_sync(&m_leaf, kSyncUnix, 0), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    // Each bound is read before its encode: the encode empties the buffer, and
    // a call's arguments may be evaluated in either order.
    const auto drops_bound = microtel_leaf_logs_encoded_size(&m_leaf);
    EXPECT_GE(drops_bound, EncodeBytes().size());
    ASSERT_EQ(Emit(""), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit(std::string(200, 'x'), {IntKv("n", -1)}, kFatal4), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    const auto bound = microtel_leaf_logs_encoded_size(&m_leaf);
    const auto bytes = EncodeBytes();
    EXPECT_GE(bound, bytes.size());
    const auto p = lt::DecodeLogsOrFail(bytes.data(), bytes.size());
    // All nine reserved keys beside the configured one.
    EXPECT_EQ(p.resource.size(), 10U);
    EXPECT_EQ(p.logs.size(), 2U);
}

TEST_F(LeafLogsTest, EncodedSize_HoldsForManySmallRecords)
{
    // Per-record overhead dominates: the bound must count the body's nested
    // AnyValue for each.
    InitAndAttach();
    while (Emit("") == MICROTEL_LEAF_OK)
    {
    }
    const auto bound = microtel_leaf_logs_encoded_size(&m_leaf);
    EXPECT_GE(bound, EncodeBytes().size());
}

#if defined(MICROTEL_LEAF_TEST_BACKEND_UPB) || defined(MICROTEL_LEAF_TEST_BACKEND_DUAL)
TEST_F(LeafLogsTest, UpbScratchExhausted_IsErrEncode_AndConsumesNothing)
{
    std::array<std::uint64_t, 32> scratch{};
    m_config.scratch = scratch.data();
    m_config.scratch_size = sizeof(scratch);
#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_UPB);
#endif
    InitAndAttach();
    ASSERT_EQ(Emit("kept"), MICROTEL_LEAF_OK);
    const std::size_t pending = microtel_leaf_logs_encoded_size(&m_leaf);
    std::vector<std::uint8_t> out(kOutSize);
    // Twice: had the first emptied the buffer, the second would have nothing
    // to report and succeed.
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        std::size_t written = 99;
        EXPECT_EQ(microtel_leaf_logs_encode(&m_leaf, out.data(), out.size(), &written),
                  MICROTEL_LEAF_ERR_ENCODE);
        EXPECT_EQ(written, 0U);
        EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), pending);
    }
#ifdef MICROTEL_LEAF_TEST_BACKEND_DUAL
    // The wire backend needs no scratch: the record is still there, seq 1.
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_WIRE);
    const auto p = EncodeAndDecode();
    microtel_leaf_dual_select(MICROTEL_LEAF_DUAL_UPB);
    EXPECT_EQ(p.logs.size(), 1U);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), 1);
#endif
}
#endif

#if MICROTEL_LEAF_TRACES
// ---------------------------------------------------------------------------
// Trace correlation, and two signals in one leaf
// ---------------------------------------------------------------------------

class LeafLogsInSpanTest : public LeafLogsTest
{
protected:
    microtel_leaf_span_t Start()
    {
        microtel_leaf_span_t span = 0;
        EXPECT_EQ(microtel_leaf_span_start(
                      &m_leaf, &span, "s", 1, MICROTEL_LEAF_SPAN_KIND_INTERNAL, nullptr),
                  MICROTEL_LEAF_OK);
        return span;
    }

    microtel_leaf_status_t EmitIn(microtel_leaf_span_t span,
                                  const std::string& body,
                                  microtel_leaf_severity_t severity = MICROTEL_LEAF_SEVERITY_INFO)
    {
        return microtel_leaf_log_emit_in_span(
            &m_leaf, span, severity, body.data(), body.size(), nullptr, 0);
    }

    lt::DecodedPayload EncodeTraces()
    {
        std::vector<std::uint8_t> out(kOutSize);
        std::size_t written = 0;
        EXPECT_EQ(microtel_leaf_encode(&m_leaf, out.data(), out.size(), &written),
                  MICROTEL_LEAF_OK);
        return lt::DecodeOrFail(out.data(), written);
    }
};

TEST_F(LeafLogsInSpanTest, OpenAndEndedSpan_CopyTheIds_WhichOutliveTheSpan)
{
    InitAndAttach();
    const auto span = Start();
    ASSERT_EQ(EmitIn(span, "open"), MICROTEL_LEAF_OK);
    ASSERT_EQ(microtel_leaf_span_end(&m_leaf, span), MICROTEL_LEAF_OK);
    ASSERT_EQ(EmitIn(span, "ended"), MICROTEL_LEAF_OK);
    // The trace encode releases the span and its record.
    const auto traces = EncodeTraces();
    ASSERT_EQ(traces.spans.size(), 1U);
    (void)Start();  // reuses the slot, with other ids
    const auto p = EncodeAndDecode();
    ASSERT_EQ(p.logs.size(), 2U);
    for (const auto& log : p.logs)
    {
        EXPECT_EQ(log.trace_id.size(), 16U);
        EXPECT_EQ(log.trace_id, traces.spans.at(0).trace_id);
        EXPECT_EQ(log.span_id.size(), 8U);
        EXPECT_EQ(log.span_id, traces.spans.at(0).span_id);
        EXPECT_EQ(log.flags, 0U);
    }
}

TEST_F(LeafLogsInSpanTest, InvalidOrEncodedSpan_IsErrState_AndNothingIsStoredOrCounted)
{
    InitAndAttach();
    const auto span = Start();
    ASSERT_EQ(microtel_leaf_span_end(&m_leaf, span), MICROTEL_LEAF_OK);
    (void)EncodeTraces();
    const std::size_t before = microtel_leaf_logs_encoded_size(&m_leaf);
    EXPECT_EQ(EmitIn(span, "encoded"), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(EmitIn(0, "zero"), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(EmitIn(0xFFFFFFFFU, "no such slot"), MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), before);
}

TEST_F(LeafLogsInSpanTest, FilteredCallWithAStaleSpan_IsOk_AndCountsNothing)
{
    m_logs.min_severity = MICROTEL_LEAF_SEVERITY_INFO;
    InitAndAttach();
    const std::size_t before = microtel_leaf_logs_encoded_size(&m_leaf);
    EXPECT_EQ(EmitIn(0, "x", MICROTEL_LEAF_SEVERITY_DEBUG), MICROTEL_LEAF_OK);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    EXPECT_EQ(microtel_leaf_logs_encoded_size(&m_leaf), before);
}

TEST_F(LeafLogsInSpanTest, StaleSpanWithTooManyAttributes_IsErrState_Uncounted)
{
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    const std::array<microtel_leaf_kv_t, 2> kvs = {IntKv("a", 1), IntKv("b", 2)};
    EXPECT_EQ(microtel_leaf_log_emit_in_span(
                  &m_leaf, 0, MICROTEL_LEAF_SEVERITY_INFO, "x", 1, kvs.data(), kvs.size()),
              MICROTEL_LEAF_ERR_STATE);
    EXPECT_EQ(Counters().dropped_logs, 0U);
}

TEST_F(LeafLogsInSpanTest, EachSignalsEncode_ResetsOnlyItsOwnCounters)
{
    m_record.assign(48, 0);  // the Resource and scope, and no span
    m_logs.max_attributes_per_log = 1;
    m_logs.max_body_bytes = 1;
    InitAndAttach();
    microtel_leaf_span_t span = 0;
    ASSERT_EQ(
        microtel_leaf_span_start(&m_leaf, &span, "s", 1, MICROTEL_LEAF_SPAN_KIND_INTERNAL, nullptr),
        MICROTEL_LEAF_ERR_NO_SPACE);
    ASSERT_EQ(Emit("ab"), MICROTEL_LEAF_OK);
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    const auto traces = EncodeTraces();
    EXPECT_FALSE(traces.ResourceAttr("microtel.leaf.dropped_logs").has_value());
    EXPECT_EQ(Counters().dropped_spans, 0U);
    EXPECT_EQ(Counters().dropped_logs, 1U);
    EXPECT_EQ(Counters().truncated_bodies, 1U);
    ASSERT_EQ(
        microtel_leaf_span_start(&m_leaf, &span, "s", 1, MICROTEL_LEAF_SPAN_KIND_INTERNAL, nullptr),
        MICROTEL_LEAF_ERR_NO_SPACE);
    (void)EncodeBytes();
    EXPECT_EQ(Counters().dropped_spans, 1U);
    EXPECT_EQ(Counters().dropped_logs, 0U);
    EXPECT_EQ(Counters().truncated_bodies, 0U);
}
#endif /* MICROTEL_LEAF_TRACES */

TEST_F(LeafLogsTest, GetCounters_WithAnOlderSize_CopiesTheFieldsItKnows)
{
    m_logs.max_attributes_per_log = 1;
    InitAndAttach();
    ASSERT_EQ(Emit("x", {IntKv("a", 1), IntKv("b", 2)}), MICROTEL_LEAF_ERR_LIMIT);
    std::array<std::uint32_t, 6> out = {7, 7, 7, 7, 7, 7};
    microtel_leaf_get_counters(&m_leaf,
                               reinterpret_cast<microtel_leaf_counters_t*>(out.data()),
                               4 * sizeof(std::uint32_t));
    EXPECT_EQ(out, (std::array<std::uint32_t, 6>{0, 0, 0, 0, 7, 7}));
}

// ---------------------------------------------------------------------------
// Golden vectors (tests/leaf/vectors/leaf_logs_vectors.c)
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
    EXPECT_EQ(microtel_leaf_test_logs_vector_encode(index, out.data(), out.size(), &written),
              MICROTEL_LEAF_OK);
    out.resize(written);
    return out;
}

// The Resource and scope every vector shares, and the reserved keys every logs
// payload carries.
// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckCommon(const lt::DecodedLogsPayload& p, std::int64_t time_mode, std::int64_t seq)
{
    EXPECT_EQ(p.scope_name, "firmware");
    EXPECT_EQ(p.scope_version, "2.3.1");
    ASSERT_GE(p.resource.size(), 2U);
    EXPECT_EQ(p.resource.at(0).s, "leaf-0042");
    EXPECT_EQ(p.ResourceInt("microtel.leaf.proto"), 2);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.signal"), 2);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.seq"), seq);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.time_mode"), time_mode);
}

std::vector<std::string> Bodies(const lt::DecodedLogsPayload& p)
{
    std::vector<std::string> out;
    out.reserve(p.logs.size());
    for (const auto& log : p.logs)
    {
        out.push_back(log.body);
    }
    return out;
}

void CheckBasic(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 0, 1);
    EXPECT_EQ(Bodies(p), (std::vector<std::string>{"sensor ready", "i2c timeout", ""}));
    ASSERT_EQ(p.logs.size(), 3U);
    EXPECT_EQ(p.logs.at(1).severity, 20);
    EXPECT_EQ(p.logs.at(2).severity, 0);
    EXPECT_GT(p.logs.at(0).time, 0U);
}

void CheckAttributes(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 0, 1);
    ASSERT_EQ(p.logs.size(), 2U);
    EXPECT_EQ(p.logs.at(0).attrs.size(), 4U);
    ASSERT_EQ(p.logs.at(1).attrs.size(), 2U);
    EXPECT_EQ(p.logs.at(1).attrs.at(0).key, "dev");
    EXPECT_EQ(p.logs.at(1).attrs.at(1).i, 2);
}

void CheckTruncated(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 2, 1);
    EXPECT_EQ(Bodies(p),
              (std::vector<std::string>{
                  "01234567", "0123456", "012345", "01234", "0123\xf0\x9f\x98\x80"}));
    EXPECT_EQ(p.ResourceInt("microtel.leaf.truncated_bodies"), 4);
}

void CheckReserved(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 1, 2);
    EXPECT_EQ(p.resource.size(), 2U + 9U);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.boot_id"), 77);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_logs"), 1);
    EXPECT_EQ(p.ResourceInt("microtel.leaf.truncated_bodies"), 1);
    EXPECT_EQ(Bodies(p), (std::vector<std::string>{"the seco"}));
}

void CheckNoClock(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 0, 1);
    EXPECT_FALSE(p.ResourceInt("microtel.leaf.encode_time").has_value());
    ASSERT_EQ(p.logs.size(), 3U);
    EXPECT_EQ(p.logs.at(0).time, 0U);
}

void CheckDropsOnly(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 0, 1);
    EXPECT_TRUE(p.logs.empty());
    EXPECT_EQ(p.ResourceInt("microtel.leaf.dropped_logs"), 1);
}

#if MICROTEL_LEAF_TRACES
// NOLINTNEXTLINE(readability-function-size): each gtest assertion counts as a branch.
void CheckInSpan(const lt::DecodedLogsPayload& p)
{
    CheckCommon(p, 0, 1);
    ASSERT_EQ(p.logs.size(), 3U);
    EXPECT_EQ(p.logs.at(0).trace_id.size(), 16U);
    EXPECT_EQ(p.logs.at(0).span_id.size(), 8U);
    EXPECT_EQ(p.logs.at(0).trace_id, p.logs.at(1).trace_id);
    EXPECT_EQ(p.logs.at(0).span_id, p.logs.at(1).span_id);
    EXPECT_TRUE(p.logs.at(2).trace_id.empty());
}
#endif

using Check = void (*)(const lt::DecodedLogsPayload&);

const std::map<std::string, Check>& Checks()
{
    static const std::map<std::string, Check> kChecks = {
        {"logs_basic", &CheckBasic},
        {"logs_attributes", &CheckAttributes},
        {"logs_truncated", &CheckTruncated},
        {"logs_reserved", &CheckReserved},
        {"logs_no_clock", &CheckNoClock},
        {"logs_drops_only", &CheckDropsOnly},
#if MICROTEL_LEAF_TRACES
        {"logs_in_span", &CheckInSpan},
#endif
    };
    return kChecks;
}

TEST(LeafLogsGoldenTest, EveryVectorHasAStructuralCheck)
{
    EXPECT_EQ(Checks().size(), microtel_leaf_test_logs_vector_count());
    for (std::size_t i = 0; i < microtel_leaf_test_logs_vector_count(); ++i)
    {
        EXPECT_EQ(Checks().count(microtel_leaf_test_logs_vector_name(i)), 1U)
            << microtel_leaf_test_logs_vector_name(i);
    }
    EXPECT_EQ(microtel_leaf_test_logs_vector_name(microtel_leaf_test_logs_vector_count()), nullptr);
}

TEST(LeafLogsGoldenTest, MatchesCommittedGoldenFiles)
{
    const char* const write = std::getenv("MICROTEL_LEAF_WRITE_VECTORS");
    for (std::size_t i = 0; i < microtel_leaf_test_logs_vector_count(); ++i)
    {
        const std::string name = microtel_leaf_test_logs_vector_name(i);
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

TEST(LeafLogsGoldenTest, GoldenFilesDecodeToTheirScenario)
{
    for (std::size_t i = 0; i < microtel_leaf_test_logs_vector_count(); ++i)
    {
        const std::string name = microtel_leaf_test_logs_vector_name(i);
        SCOPED_TRACE(name);
        const auto golden = ReadFile(GoldenPath(name));
        ASSERT_FALSE(golden.empty());
        Checks().at(name)(lt::DecodeLogsOrFail(golden.data(), golden.size()));
    }
}

}  // namespace
