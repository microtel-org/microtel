// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Integration test: the first connection, opened by Shutdown or ForceFlush
// (issue #629, ICP 0057).
//
// The three exporters share one transport, so their first sends race to
// connect it. The peers here hold the handshake open long enough that the
// losers always arrive during it. Each must wait for the connection and then
// deliver: Shutdown has already turned retries off.

#include "microtel/log_record.hpp"
#include "microtel/logger.hpp"
#include "microtel/meter.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/status.hpp"

#include "helpers/fake_http1_peer.hpp"
#include "helpers/path_recording_server.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace mt = microtel;

using mt::testing::After;
using mt::testing::FakeHttp1Peer;
using mt::testing::Http1Reply;
using mt::testing::Http1Request;
using mt::testing::Http1Response;
using mt::testing::PathRecordingServer;

namespace
{

using Clock = std::chrono::steady_clock;

/// Far longer than the three workers need to reach Connect.
constexpr std::chrono::milliseconds kHandshakeDelay{200};
/// A peer that never finishes the handshake, as far as a test can tell.
constexpr std::chrono::minutes kHang{5};
constexpr std::chrono::seconds kGenerous{20};
constexpr std::uint64_t kThreeSignals = 3;

enum class Wire : std::uint8_t
{
    Http2,
    Http1Fallback,
    Grpc,
};

/// A receiver for each `Wire`, slow to complete its handshake.
class SlowReceiver
{
public:
    explicit SlowReceiver(Wire wire)
        : m_wire(wire),
          m_h2({.grpc = wire == Wire::Grpc, .handshake_delay = kHandshakeDelay}),
          m_http1(
              [](const Http1Request& request, std::size_t)
              {
                  if (request.method == "PRI")
                  {
                      return Http1Reply{.bytes = Http1Response(400),
                                        .after = After::Close,
                                        .delay = kHandshakeDelay};
                  }
                  return Http1Reply{.bytes = Http1Response(200)};
              })
    {
    }

    int Start()
    {
        return m_wire == Wire::Http1Fallback ? m_http1.Start() : m_h2.Start();
    }

    /// The path of every export received, sorted.
    [[nodiscard]] std::vector<std::string> Paths() const
    {
        auto paths = m_wire == Wire::Http1Fallback
                         ? Http1Paths()
                         : m_h2.WaitForPaths(0, std::chrono::milliseconds{0});
        std::ranges::sort(paths);
        return paths;
    }

    [[nodiscard]] std::vector<std::string> ExpectedPaths() const
    {
        if (m_wire == Wire::Grpc)
        {
            return {"/opentelemetry.proto.collector.logs.v1.LogsService/Export",
                    "/opentelemetry.proto.collector.metrics.v1.MetricsService/Export",
                    "/opentelemetry.proto.collector.trace.v1.TraceService/Export"};
        }
        return {"/v1/logs", "/v1/metrics", "/v1/traces"};
    }

private:
    /// Without the HTTP/2 preface that the fallback starts with.
    [[nodiscard]] std::vector<std::string> Http1Paths() const
    {
        std::vector<std::string> paths;
        for (const auto& request : m_http1.Requests())
        {
            if (request.method == "POST")
            {
                paths.push_back(request.target);
            }
        }
        return paths;
    }

    Wire m_wire;
    PathRecordingServer m_h2;
    FakeHttp1Peer m_http1;
};

/// A loopback port with nothing listening on it.
int UnusedPort()
{
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    const bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    ::close(fd);
    return ok ? ntohs(addr.sin_port) : -1;
}

/// @param schedule How long each pipeline waits before it exports on its own.
std::shared_ptr<mt::Provider> BuildProvider(
    int port,
    mt::Protocol protocol,
    std::chrono::milliseconds connect_timeout,
    std::chrono::milliseconds schedule = std::chrono::minutes{5})
{
    auto provider = mt::SdkBuilder{}
                        .WithServiceName("first-connect-test")
                        .WithEndpoint("http://127.0.0.1:" + std::to_string(port))
                        .WithProtocol(protocol)
                        .WithTimeouts({.connect = connect_timeout})
                        .WithBatch({.schedule_delay = schedule})
                        .WithMetricInterval(schedule)
                        .Build();
    EXPECT_TRUE(provider.has_value()) << provider.error().message;
    return provider ? std::move(*provider) : nullptr;
}

/// One span, one counter point and one log record: one batch per signal.
void EmitOneOfEach(mt::Provider& provider)
{
    provider.GetTracer("first-connect")->StartSpan("op")->End();
    provider.GetMeter("first-connect")->CreateCounter<std::int64_t>("ops", "", "1")->Add(1, {});
    mt::LogRecord record;
    record.body = std::string{"hello"};
    provider.GetLogger("first-connect")->Emit(std::move(record));
}

std::uint64_t Drops(const mt::HealthSnapshot& health, mt::DropReason reason)
{
    return health.drop_counters.at(static_cast<std::size_t>(reason));
}

std::string WireName(const ::testing::TestParamInfo<Wire>& info)
{
    static constexpr std::array<const char*, 3> kNames{"Http2", "Http1Fallback", "Grpc"};
    return kNames.at(static_cast<std::size_t>(info.param));
}

mt::Protocol ProtocolOf(Wire wire)
{
    return wire == Wire::Grpc ? mt::Protocol::Grpc : mt::Protocol::Http;
}

class FirstConnectTest : public ::testing::TestWithParam<Wire>
{
protected:
    /// Start the receiver, and a provider that exports to it.
    void Start(std::chrono::milliseconds schedule = std::chrono::minutes{5})
    {
        const int port = m_receiver.Start();
        ASSERT_GT(port, 0);
        m_provider = BuildProvider(port, ProtocolOf(GetParam()), kGenerous, schedule);
        ASSERT_NE(m_provider, nullptr);
    }

    /// All three signals arrived, each on its first attempt.
    void ExpectAllDeliveredFirstTime() const
    {
        const auto health = m_provider->GetExporterHealth();
        EXPECT_EQ(m_receiver.Paths(), m_receiver.ExpectedPaths());
        EXPECT_EQ(health.batches_sent, kThreeSignals);
        EXPECT_EQ(health.batches_failed, 0U) << health.last_error_message;
        EXPECT_EQ(Drops(health, mt::DropReason::ConnectFailure), 0U);
        EXPECT_EQ(Drops(health, mt::DropReason::RetryableFailureRecovered), 0U);
    }

    SlowReceiver m_receiver{GetParam()};
    std::shared_ptr<mt::Provider> m_provider;
};

}  // namespace

TEST_P(FirstConnectTest, ShutdownAsFirstExport_DeliversEverySignal)
{
    ASSERT_NO_FATAL_FAILURE(Start());
    EmitOneOfEach(*m_provider);
    EXPECT_EQ(m_provider->Shutdown(kGenerous), mt::Status::Completed);
    ExpectAllDeliveredFirstTime();
}

// Passed before ICP 0057 too: ForceFlush runs its stages one after another, so
// the traces have connected before the metrics and logs are sent. It guards the
// acceptance criterion, not the wait.
TEST_P(FirstConnectTest, ForceFlushAsFirstExport_DeliversEverySignalWithoutARetry)
{
    ASSERT_NO_FATAL_FAILURE(Start());
    EmitOneOfEach(*m_provider);
    EXPECT_EQ(m_provider->ForceFlush(kGenerous), mt::Status::Completed);
    ExpectAllDeliveredFirstTime();
    EXPECT_EQ(m_provider->Shutdown(kGenerous), mt::Status::Completed);
}

// No flush and no shutdown: the pipelines' own schedules start all three first
// sends while the handshake is still held open.
TEST_P(FirstConnectTest, BackgroundExports_NoneIsTurnedAway)
{
    constexpr std::chrono::milliseconds kSchedule{20};
    ASSERT_NO_FATAL_FAILURE(Start(kSchedule));
    EmitOneOfEach(*m_provider);

    const auto all_arrived = [this]
    { return std::ranges::includes(m_receiver.Paths(), m_receiver.ExpectedPaths()); };
    const auto deadline = Clock::now() + kGenerous;
    while (!all_arrived() && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    EXPECT_TRUE(all_arrived());
    EXPECT_EQ(Drops(m_provider->GetExporterHealth(), mt::DropReason::ConnectFailure), 0U);
}

INSTANTIATE_TEST_SUITE_P(Wires,
                         FirstConnectTest,
                         ::testing::Values(Wire::Http2, Wire::Http1Fallback, Wire::Grpc),
                         WireName);

// ---------------------------------------------------------------------------
// A connection that never comes up. Shutdown stays bounded (ICP 0055).
// ---------------------------------------------------------------------------

TEST(FirstConnectFailureTest, RefusedConnect_ShutdownFailsPromptlyAndLosesEachBatchOnce)
{
    const int port = UnusedPort();
    ASSERT_GT(port, 0);
    const auto provider = BuildProvider(port, mt::Protocol::Grpc, kGenerous);
    ASSERT_NE(provider, nullptr);
    EmitOneOfEach(*provider);

    const auto start = Clock::now();
    EXPECT_EQ(provider->Shutdown(kGenerous), mt::Status::Failed);
    EXPECT_LT(Clock::now() - start, kGenerous);

    const auto health = provider->GetExporterHealth();
    EXPECT_EQ(health.batches_failed, kThreeSignals);
    EXPECT_EQ(health.last_error_message, "connection refused");
}

TEST(FirstConnectFailureTest, ConnectTimesOutWithinShutdown_EverySignalReportsIt)
{
    PathRecordingServer peer{{.handshake_delay = kHang}};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    const auto provider = BuildProvider(port, mt::Protocol::Grpc, kHandshakeDelay);
    ASSERT_NE(provider, nullptr);
    EmitOneOfEach(*provider);

    const auto start = Clock::now();
    EXPECT_EQ(provider->Shutdown(kGenerous), mt::Status::Failed);
    EXPECT_LT(Clock::now() - start, kGenerous);

    const auto health = provider->GetExporterHealth();
    EXPECT_EQ(health.batches_failed, kThreeSignals);
    EXPECT_EQ(health.last_error_message, "SETTINGS ACK timeout");
}

TEST(FirstConnectFailureTest, HangingConnect_ShutdownReturnsAtItsOwnDeadline)
{
    constexpr std::chrono::milliseconds kShutdown{300};
    constexpr std::chrono::seconds kConnect{3};
    PathRecordingServer peer{{.handshake_delay = kHang}};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    auto provider = BuildProvider(port, mt::Protocol::Http, kConnect);
    ASSERT_NE(provider, nullptr);
    EmitOneOfEach(*provider);

    const auto start = Clock::now();
    EXPECT_EQ(provider->Shutdown(kShutdown), mt::Status::TimedOut);
    EXPECT_LT(Clock::now() - start, kConnect) << "Shutdown waited for the connect";

    // The destructor joins the workers: the one connecting, and those waiting
    // for it. How long that takes is not asserted: a worker that is scheduled
    // only after the attempt has failed makes one of its own.
    provider.reset();
}

// ---------------------------------------------------------------------------
// Provider::Connect alongside an export's lazy connect, and alongside Shutdown
// ---------------------------------------------------------------------------

namespace
{

bool IsConnecting(const mt::Provider& provider)
{
    return provider.GetExporterHealth().connection_state == mt::ConnectionState::Connecting;
}

/// Wait for some thread to be inside a connect attempt.
bool WaitUntilConnecting(const mt::Provider& provider)
{
    const auto deadline = Clock::now() + kGenerous;
    while (!IsConnecting(provider) && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return IsConnecting(provider);
}

}  // namespace

TEST_P(FirstConnectTest, ProviderConnectDuringALazyConnect_SharesItsSuccess)
{
    ASSERT_NO_FATAL_FAILURE(Start());
    m_provider->GetTracer("first-connect")->StartSpan("op")->End();
    auto flushed =
        std::async(std::launch::async, [this] { return m_provider->ForceFlush(kGenerous); });
    ASSERT_TRUE(WaitUntilConnecting(*m_provider));

    EXPECT_TRUE(m_provider->Connect().has_value());
    EXPECT_EQ(flushed.get(), mt::Status::Completed);
    EXPECT_EQ(Drops(m_provider->GetExporterHealth(), mt::DropReason::ConnectFailure), 0U);
}

// One failed attempt, two callers that needed it: two connect_failure.
TEST(ProviderConnectTest, DuringALazyConnectThatFails_EachCallerCountsIt)
{
    PathRecordingServer peer{{.handshake_delay = kHang}};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    // A retry budget too small for any backoff, so the export does not retry.
    auto built = mt::SdkBuilder{}
                     .WithServiceName("first-connect-test")
                     .WithEndpoint("http://127.0.0.1:" + std::to_string(port))
                     .WithProtocol(mt::Protocol::Grpc)
                     .WithTimeouts({.connect = std::chrono::milliseconds{500},
                                    .retry_budget = std::chrono::milliseconds{1}})
                     .Build();
    ASSERT_TRUE(built.has_value()) << built.error().message;
    const auto& provider = *built;
    provider->GetTracer("first-connect")->StartSpan("op")->End();
    auto flushed = std::async(std::launch::async, [&] { return provider->ForceFlush(kGenerous); });
    ASSERT_TRUE(WaitUntilConnecting(*provider));

    const auto connected = provider->Connect();
    ASSERT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error().message, "SETTINGS ACK timeout");
    EXPECT_EQ(flushed.get(), mt::Status::Failed);
    EXPECT_EQ(Drops(provider->GetExporterHealth(), mt::DropReason::ConnectFailure), 2U);
}

// No worker is using the transport, so before ICP 0057 Shutdown closed it, and
// freed its socket and session, while Connect was still using them.
TEST(ProviderConnectTest, ShutdownDuringConnect_LeavesTheCloseToConnect)
{
    PathRecordingServer peer{{.handshake_delay = kHang}};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    const auto provider = BuildProvider(port, mt::Protocol::Http, std::chrono::seconds{2});
    ASSERT_NE(provider, nullptr);
    auto connected = std::async(std::launch::async, [&] { return provider->Connect(); });
    ASSERT_TRUE(WaitUntilConnecting(*provider));

    EXPECT_EQ(provider->Shutdown(std::chrono::milliseconds{50}), mt::Status::TimedOut);
    EXPECT_TRUE(IsConnecting(*provider)) << "the transport was closed under Connect";
    const auto late = provider->Connect();
    ASSERT_FALSE(late.has_value());
    EXPECT_EQ(late.error().message, "transport is closed");

    const auto result = connected.get();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().message, "SETTINGS ACK timeout");
    EXPECT_EQ(provider->GetExporterHealth().connection_state, mt::ConnectionState::Closed);
}

TEST_P(FirstConnectTest, ShutdownDuringConnect_WaitsForItWithinItsDeadline)
{
    ASSERT_NO_FATAL_FAILURE(Start());
    auto connected = std::async(std::launch::async, [this] { return m_provider->Connect(); });
    ASSERT_TRUE(WaitUntilConnecting(*m_provider));

    EXPECT_EQ(m_provider->Shutdown(kGenerous), mt::Status::Completed);
    EXPECT_TRUE(connected.get().has_value());
    EXPECT_EQ(m_provider->GetExporterHealth().connection_state, mt::ConnectionState::Closed);
}
