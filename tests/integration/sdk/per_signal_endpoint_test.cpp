// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Integration test: the per-signal OTLP endpoint variables on the wire
// (`docs/configuration.md` §3.3). A real SdkBuilder-built Provider exports all
// three signals over its one loopback HTTP/2 connection to an in-process
// server that records each request's `:path`.

#include "microtel/log_record.hpp"
#include "microtel/logger.hpp"
#include "microtel/meter.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "helpers/path_recording_server.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using microtel::testing::PathRecordingServer;

namespace
{

constexpr std::chrono::seconds kFlushTimeout{5};
constexpr std::chrono::seconds kShutdownTimeout{2};
constexpr std::size_t kThreeSignals = 3;

/// Sets an environment variable for the scope's lifetime, then unsets it.
class EnvVar
{
public:
    EnvVar(const char* name, const std::string& value) : m_name(name)
    {
        (void)::setenv(name, value.c_str(), 1);
    }
    ~EnvVar()
    {
        (void)::unsetenv(m_name);
    }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    EnvVar(EnvVar&&) = delete;
    EnvVar& operator=(EnvVar&&) = delete;

private:
    const char* m_name;
};

/// Emit one span, one counter point and one log record, then flush all three.
void EmitOneOfEachAndFlush(microtel::Provider& provider)
{
    provider.GetTracer("per-signal")->StartSpan("op")->End();
    provider.GetMeter("per-signal")->CreateCounter<std::int64_t>("ops", "", "1")->Add(1, {});
    microtel::LogRecord record;
    record.body = std::string{"hello"};
    provider.GetLogger("per-signal")->Emit(std::move(record));
    ASSERT_EQ(provider.ForceFlush(kFlushTimeout), microtel::Status::Completed)
        << "last_error: " << provider.GetExporterHealth().last_error_message;
}

[[nodiscard]] std::vector<std::string> Sorted(std::vector<std::string> v)
{
    std::ranges::sort(v);
    return v;
}

}  // namespace

// The Helm / OTel Operator shape: only OTEL_EXPORTER_OTLP_TRACES_ENDPOINT is
// set. It picks the connection's origin, traces go to its path as-is, and
// metrics and logs use their default paths on the same origin.
TEST(PerSignalEndpointIntegrationTest, LoneTracesEndpoint_TracesUseItsPathOthersTheDefaults)
{
    PathRecordingServer server;
    const int port = server.Start();
    ASSERT_GT(port, 0);
    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    const EnvVar traces{"OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", origin + "/custom/traces"};

    auto result = microtel::SdkBuilder{}.WithServiceName("per-signal-test").Build();
    ASSERT_TRUE(result.has_value()) << result.error().message;
    const auto& provider = *result;
    EmitOneOfEachAndFlush(*provider);

    const auto paths = server.WaitForPaths(kThreeSignals, kFlushTimeout);
    std::ignore = provider->Shutdown(kShutdownTimeout);
    EXPECT_EQ(Sorted(paths),
              (std::vector<std::string>{"/custom/traces", "/v1/logs", "/v1/metrics"}));
}

// A base endpoint with a path prefix plus a metrics endpoint on the same
// origin: traces and logs get the prefix, metrics its own path unchanged.
TEST(PerSignalEndpointIntegrationTest, BaseWithPrefixPlusMetricsEndpoint_OnOneConnection)
{
    PathRecordingServer server;
    const int port = server.Start();
    ASSERT_GT(port, 0);
    const std::string origin = "http://127.0.0.1:" + std::to_string(port);
    const EnvVar base{"OTEL_EXPORTER_OTLP_ENDPOINT", origin + "/gw"};
    const EnvVar metrics{"OTEL_EXPORTER_OTLP_METRICS_ENDPOINT", origin + "/m/ingest"};

    auto result = microtel::SdkBuilder{}.WithServiceName("per-signal-test").Build();
    ASSERT_TRUE(result.has_value()) << result.error().message;
    const auto& provider = *result;
    EmitOneOfEachAndFlush(*provider);

    const auto paths = server.WaitForPaths(kThreeSignals, kFlushTimeout);
    std::ignore = provider->Shutdown(kShutdownTimeout);
    EXPECT_EQ(Sorted(paths),
              (std::vector<std::string>{"/gw/v1/logs", "/gw/v1/traces", "/m/ingest"}));
}
