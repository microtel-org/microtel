// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// What the leaf / concentrator end-to-end tests share, whatever signal they
// send (tests/conformance/leaf/): the leaf's scripted clock and random source,
// the in-memory link, ingest, and the fixture that builds the concentrator
// aimed at the collector's leaf receiver.
//
// Only public headers: microtel/leaf.h on the leaf side, the C++ API on the
// concentrator side.

#pragma once

#include "microtel/leaf.h"
#include "microtel/leaf_receiver.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "conformance/support/collector_output.hpp"
#include "conformance/support/conformance_env.hpp"
#include "conformance/support/provider_builder.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace microtel::testing::leaf
{

inline constexpr const char* kHttpEndpointEnv = "MICROTEL_CONFORMANCE_LEAF_HTTP_ENDPOINT";
inline constexpr const char* kGrpcEndpointEnv = "MICROTEL_CONFORMANCE_LEAF_GRPC_ENDPOINT";
inline constexpr const char* kCaEnv = "MICROTEL_CONFORMANCE_CA";
inline constexpr const char* kOutputFileEnv = "MICROTEL_CONFORMANCE_LEAF_OUTPUT_FILE";
inline constexpr const char* kMetricsOutputFileEnv =
    "MICROTEL_CONFORMANCE_LEAF_METRICS_OUTPUT_FILE";
inline constexpr const char* kLogsOutputFileEnv = "MICROTEL_CONFORMANCE_LEAF_LOGS_OUTPUT_FILE";

inline constexpr const char* kSkipReason =
    "no conformance collector configured — run ci/scripts/conformance.sh";

// ConformanceEnabled records a failure and returns false when the runner set
// MICROTEL_CONFORMANCE_REQUIRE but not a variable; gtest then runs the body
// after SetUp's skip, so each body checks that SetUp got as far as a receiver.
inline constexpr const char* kNoConcentrator = "SetUp did not build a concentrator";

#if defined(MICROTEL_LEAF_E2E_BACKEND_UPB)
inline constexpr std::string_view kBackend = "upb";
#elif defined(MICROTEL_LEAF_E2E_BACKEND_WIRE)
inline constexpr std::string_view kBackend = "wire";
#else
#error "define MICROTEL_LEAF_E2E_BACKEND_UPB or _WIRE (tests/conformance/leaf/CMakeLists.txt)"
#endif

inline constexpr auto kFlushTimeout = std::chrono::seconds(30);
inline constexpr auto kCollectorPollTimeout = std::chrono::seconds(15);
inline constexpr auto kRereadInterval = std::chrono::milliseconds(100);
/// Long enough that only ForceFlush moves a batch, so every payload a test
/// ingests is in the queue when the flush drains it into one request.
inline constexpr auto kScheduleDelay = std::chrono::seconds(60);

/// Long enough that only ForceFlush collects metrics.
inline constexpr auto kMetricInterval = std::chrono::milliseconds(3'600'000);

/// The receive time every payload is stamped with, so each corrected timestamp
/// is an exact number: 2026-09-26T00:00:00Z.
inline constexpr std::int64_t kReceivedAtNs = 1'790'380'800'000'000'000;

/// The leaf's scripted clock: returns whatever the test last set.
struct LeafClock
{
    std::uint64_t now_ns = 0;
};

inline std::uint64_t ReadLeafClock(void* ctx)
{
    return static_cast<const LeafClock*>(ctx)->now_ns;
}

/// Random bytes for ids, from a per-leaf engine seeded by std::random_device,
/// so ids differ between runs (the collector's file outlives a run).
inline void FillRandom(void* ctx, std::uint8_t* out, std::size_t len)
{
    auto* const engine = static_cast<std::mt19937_64*>(ctx);
    for (std::size_t i = 0; i < len; ++i)
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) — C callback contract
        out[i] = static_cast<std::uint8_t>((*engine)());
    }
}

inline microtel_leaf_kv_t StringKv(const std::string& key, const std::string& value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key.data();
    kv.key_len = key.size();
    kv.type = MICROTEL_LEAF_VALUE_STRING;
    kv.value.s.ptr = value.data();
    kv.value.s.len = value.size();
    return kv;
}

inline microtel_leaf_kv_t IntKv(const std::string& key, std::int64_t value)
{
    microtel_leaf_kv_t kv{};
    kv.key = key.data();
    kv.key_len = key.size();
    kv.type = MICROTEL_LEAF_VALUE_INT64;
    kv.value.i = value;
    return kv;
}

inline constexpr std::size_t kRecordBufferBytes = 2048;

/// @brief One C leaf in caller-owned memory, as a device would hold it.
///
/// Neither copyable nor movable: the leaf keeps a pointer to its record buffer.
class TestLeaf
{
public:
    /// @param boot_id the leaf's `microtel.leaf.boot_id`; 0 for a random one.
    TestLeaf(microtel_leaf_time_mode_t mode,
             const std::string& service,
             std::int64_t index,
             std::uint32_t boot_id = 0)
        : m_engine(std::random_device{}())
    {
        const std::string service_key = "service.name";
        const std::string index_key = "sensor.index";
        const std::array<microtel_leaf_kv_t, 2> resource{StringKv(service_key, service),
                                                         IntKv(index_key, index)};
        const std::string scope = "leaf.e2e";
        microtel_leaf_config_t config{};
        config.struct_size = sizeof(config);
        config.time_mode = mode;
        config.now_ns = &ReadLeafClock;
        config.clock_ctx = &m_clock;
        config.random_bytes = &FillRandom;
        config.random_ctx = &m_engine;
        config.resource = resource.data();
        config.resource_count = resource.size();
        config.scope_name = scope.data();
        config.scope_name_len = scope.size();
        config.boot_id = boot_id != 0 ? boot_id : static_cast<std::uint32_t>(m_engine()) | 1U;
        m_status = microtel_leaf_init(
            &m_leaf, sizeof(m_leaf), &config, m_records.data(), m_records.size());
    }

    ~TestLeaf()
    {
        microtel_leaf_free(&m_leaf);
    }

    TestLeaf(const TestLeaf&) = delete;
    TestLeaf& operator=(const TestLeaf&) = delete;
    TestLeaf(TestLeaf&&) = delete;
    TestLeaf& operator=(TestLeaf&&) = delete;

    [[nodiscard]] microtel_leaf_status_t InitStatus() const
    {
        return m_status;
    }
    microtel_leaf_t* Leaf()
    {
        return &m_leaf;
    }
    void SetClock(std::uint64_t now_ns)
    {
        m_clock.now_ns = now_ns;
    }

private:
    microtel_leaf_t m_leaf{};
    std::array<std::uint8_t, kRecordBufferBytes> m_records{};
    LeafClock m_clock{};
    std::mt19937_64 m_engine;
    microtel_leaf_status_t m_status = MICROTEL_LEAF_ERR_STATE;
};

/// One payload in flight on the link, with the id the transport gives it.
struct Frame
{
    std::string leaf_id;
    std::vector<std::byte> bytes;
    std::size_t write_calls = 0;
};

inline int AppendToFrame(void* ctx, const std::uint8_t* bytes, std::size_t len)
{
    auto* const frame = static_cast<Frame*>(ctx);
    const auto* const first = reinterpret_cast<const std::byte*>(bytes);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) — C callback contract
    frame->bytes.insert(frame->bytes.end(), first, first + len);
    ++frame->write_calls;
    return 0;
}

inline microtel::IngestResult Ingest(microtel::LeafReceiver& receiver,
                                     const Frame& frame,
                                     std::int64_t received_at_ns,
                                     microtel::LeafSignal signal = microtel::LeafSignal::Traces)
{
    const microtel::IngestRequest request{
        .leaf_id = frame.leaf_id,
        .payload = std::span<const std::byte>(frame.bytes),
        .received_at =
            std::chrono::system_clock::time_point{
                std::chrono::duration_cast<std::chrono::system_clock::duration>(
                    std::chrono::nanoseconds{received_at_ns})},
        .signal = signal,
    };
    return receiver.Ingest(request);
}

inline std::string TimeJson(const char* field, std::int64_t ns)
{
    return std::string{"\""} + field + "\":\"" + std::to_string(ns) + "\"";
}

inline std::string DeviceIdJson(const std::string& leaf_id)
{
    return R"({"key":"device.id","value":{"stringValue":")" + leaf_id + R"("}})";
}

inline void ExpectContains(const std::string& text, const std::string& fragment)
{
    EXPECT_NE(text.find(fragment), std::string::npos)
        << "collector output is missing " << fragment << "\n  in: " << text;
}

inline std::chrono::system_clock::time_point UnixNs(std::int64_t ns)
{
    return std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds{ns})};
}

inline std::size_t CountIn(const std::string& text, const std::string& needle)
{
    std::size_t count = 0;
    for (std::size_t pos = text.find(needle); pos != std::string::npos;
         pos = text.find(needle, pos + needle.size()))
    {
        ++count;
    }
    return count;
}

/// The full node's leaf id is the UDP source address:port the concentrator
/// reads it from, and the concentrator's resolver trusts every such id as
/// holding Unix time; the C leaves' ids never look like this.
inline constexpr std::string_view kNodeIdPrefix = "127.0.0.1:";

/// The receiver's options: defaults, plus a resolver that names every
/// "127.0.0.1:<port>" sender, i.e. the full node, as trusted Unix time.
inline microtel::LeafReceiverOptions NodeTrustingOptions()
{
    microtel::LeafReceiverOptions opts;
    opts.resolver = [](std::string_view leaf_id) -> std::optional<microtel::LeafConfig>
    {
        if (!leaf_id.starts_with(kNodeIdPrefix))
        {
            return std::nullopt;
        }
        return microtel::LeafConfig{.time_mode = microtel::LeafTimeMode::Unix, .resource = {}};
    };
    return opts;
}

/// A Provider in the concentrator role, aimed at the collector's leaf receiver.
class LeafE2e : public ::testing::TestWithParam<microtel::Protocol>
{
protected:
    void SetUp() override
    {
        const bool http = GetParam() == microtel::Protocol::Http;
        std::string endpoint;
        if (!microtel::testing::ConformanceEnabled(http ? kHttpEndpointEnv : kGrpcEndpointEnv,
                                                   endpoint) ||
            !microtel::testing::ConformanceEnabled(kOutputFileEnv, m_output_file) ||
            !microtel::testing::ConformanceEnabled(kMetricsOutputFileEnv, m_metrics_file) ||
            !microtel::testing::ConformanceEnabled(kLogsOutputFileEnv, m_logs_file))
        {
            GTEST_SKIP() << kSkipReason;
        }

        microtel::SdkBuilder builder;
        microtel::testing::ConfigureConformanceBuilder(builder, endpoint, GetParam())
            .WithServiceName("microtel-leaf-concentrator")
            .WithBatch(microtel::BatchOptions{
                .max_queue_size = microtel::BatchOptions{}.max_queue_size,
                .max_export_batch_size = microtel::BatchOptions{}.max_export_batch_size,
                .schedule_delay = kScheduleDelay,
                .drop_policy = microtel::BatchOptions{}.drop_policy,
            })
            .WithMetricInterval(kMetricInterval)
            .WithLeafReceiver(NodeTrustingOptions());
        if (http)
        {
            // The HTTP leaf port serves TLS, so this stays on HTTP/2: the
            // collector's plaintext OTLP/HTTP receiver is HTTP/1.1-only (#166).
            builder.WithTls(microtel::TlsOptions{
                .ca_bundle = microtel::testing::GetEnv(kCaEnv).value_or(""),
                .client_cert = {},
                .client_key = {},
                .sni_override = {},
            });
        }
        auto result = builder.Build();
        ASSERT_TRUE(result.has_value()) << result.error().message;
        m_provider = std::move(*result);
        m_receiver = m_provider->GetLeafReceiver();
        ASSERT_NE(m_receiver, nullptr);
    }

    void TearDown() override
    {
        if (m_provider)
        {
            EXPECT_EQ(m_provider->Shutdown(kFlushTimeout), microtel::Status::Completed);
        }
    }

    /// @brief Flushes, then waits for the collector's line holding @p needle
    ///        to be complete: the file exporter may still be writing it when
    ///        the needle first appears, so a line is taken only once it is one
    ///        whole JSON object.
    std::string FlushAndRead(const std::string& needle)
    {
        Flush();
        return ReadLine(m_output_file, needle);
    }

    void Flush()
    {
        EXPECT_EQ(m_provider->ForceFlush(kFlushTimeout), microtel::Status::Completed);
        const microtel::HealthSnapshot health = m_provider->GetExporterHealth();
        EXPECT_EQ(health.batches_failed, 0U) << health.last_error_message;
    }

    /// The whole line of @p file holding @p needle, once it has arrived.
    static std::string ReadLine(const std::string& file, const std::string& needle)
    {
        const auto deadline = std::chrono::steady_clock::now() + kCollectorPollTimeout;
        std::string line;
        while (std::chrono::steady_clock::now() < deadline)
        {
            line = microtel::testing::PollForLineContaining(file, needle, kCollectorPollTimeout)
                       .value_or(std::string{});
            if (!line.empty() && microtel::testing::detail::ObjectEnd(line, 0) == line.size())
            {
                return line;
            }
            std::this_thread::sleep_for(kRereadInterval);
        }
        ADD_FAILURE() << "collector never wrote a whole line containing '" << needle << "' to "
                      << file << "; last read: " << line;
        return {};
    }

    std::string m_output_file;   ///< the collector's traces
    std::string m_metrics_file;  ///< the collector's metrics
    std::string m_logs_file;     ///< the collector's logs
    std::shared_ptr<microtel::Provider> m_provider;
    std::shared_ptr<microtel::LeafReceiver> m_receiver;
};

inline std::string ProtocolName(const ::testing::TestParamInfo<microtel::Protocol>& info)
{
    return info.param == microtel::Protocol::Http ? "Http" : "Grpc";
}

}  // namespace microtel::testing::leaf
