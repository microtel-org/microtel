// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Integration test: several callers of one transport's Connect (issue #629,
// ICP 0057), and a Connect that is cut short by an exception or by Close.

#include "microtel/error.hpp"
#include "microtel/expected.hpp"
#include "microtel/internal/reactor.hpp"
#include "microtel/internal/transport.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/status.hpp"

#include "helpers/fake_http1_peer.hpp"
#include "helpers/path_recording_server.hpp"
#include "helpers/thread_ids.hpp"
#include "transport/epoll_reactor.hpp"
#include "transport/fallback_transport.hpp"
#include "transport/http2_transport.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtt = microtel::transport;

using mt::testing::After;
using mt::testing::FakeHttp1Peer;
using mt::testing::Http1Reply;
using mt::testing::Http1Request;
using mt::testing::Http1Response;
using mt::testing::PathRecordingServer;
using mt::testing::PeerTls;

namespace
{

using Clock = std::chrono::steady_clock;
using ConnectResult = mt::Expected<void, mt::Error>;
using ReactorResult = mt::Expected<std::unique_ptr<mti::IReactor>, mt::Error>;

constexpr std::chrono::seconds kPatience{20};
/// Long enough for every caller past the start barrier to reach Connect.
constexpr std::chrono::milliseconds kHeldHandshake{300};
constexpr std::size_t kCallers = 4;

mti::ConnectOptions Options(int port, const std::string& scheme = "http")
{
    mti::ConnectOptions opts;
    opts.endpoint = scheme + "://127.0.0.1:" + std::to_string(port);
    opts.protocol = mt::Protocol::Http;
    opts.insecure = true;
    opts.connect_timeout = kPatience;
    return opts;
}

ReactorResult MakeEpoll()
{
    auto reactor = mtt::EpollReactor::Create();
    if (!reactor)
    {
        return mt::make_unexpected(reactor.error());
    }
    return std::unique_ptr<mti::IReactor>{std::move(*reactor)};
}

std::unique_ptr<mtt::Http2Transport> MakeHttp2(std::unique_ptr<mti::IReactor> reactor)
{
    auto t = mtt::Http2Transport::Create(std::move(reactor));
    return t ? std::move(*t) : nullptr;
}

std::unique_ptr<mtt::Http2Transport> MakeHttp2()
{
    auto reactor = MakeEpoll();
    return reactor ? MakeHttp2(std::move(*reactor)) : nullptr;
}

std::unique_ptr<mtt::FallbackTransport> MakeFallback(
    mtt::FallbackTransport::ReactorFactory factory = MakeEpoll)
{
    auto t = mtt::FallbackTransport::Create(std::move(factory));
    return t ? std::move(*t) : nullptr;
}

/// An HTTP/1.1-only receiver.
Http1Reply Http1Only(const Http1Request& request, std::size_t /*index*/)
{
    if (request.method == "PRI")
    {
        return Http1Reply{.bytes = Http1Response(400), .after = After::Close};
    }
    return Http1Reply{.bytes = Http1Response(200)};
}

/// Poll until @p t is in state @p want.
bool ReachesState(const mti::ITransport& t, mt::ConnectionState want)
{
    const auto deadline = Clock::now() + kPatience;
    while (t.GetState() != want && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return t.GetState() == want;
}

/// `kCallers` threads call Connect together, against a peer that is holding
/// the handshake; every one must succeed.
void ExpectEveryCallerConnects(mti::ITransport& t, const mti::ConnectOptions& opts)
{
    std::barrier start{static_cast<std::ptrdiff_t>(kCallers)};
    std::array<std::thread, kCallers> callers;
    for (auto& caller : callers)
    {
        caller = std::thread(
            [&]
            {
                start.arrive_and_wait();
                const auto r = t.Connect(opts);
                EXPECT_TRUE(r.has_value()) << r.error().message;
            });
    }
    for (auto& caller : callers)
    {
        caller.join();
    }
}

/// One caller connects and a second waits for it, both with @p opts. Both must
/// succeed, and the attempt must take longer than one connect plus one TLS
/// timeout: the bound a waiter had when it lost #629's data again.
void ExpectWaiterOutlastsASlowAttempt(mti::ITransport& t, const mti::ConnectOptions& opts)
{
    const auto start = Clock::now();
    auto connector = std::async(std::launch::async, [&] { return t.Connect(opts); });
    EXPECT_TRUE(ReachesState(t, mt::ConnectionState::Connecting));
    const auto waited = t.Connect(opts);
    const auto connected = connector.get();
    EXPECT_TRUE(connected.has_value()) << connected.error().message;
    EXPECT_TRUE(waited.has_value()) << waited.error().message;
    EXPECT_GT(Clock::now() - start, opts.connect_timeout + opts.tls_handshake_timeout)
        << "the attempt was too quick to test anything";
}

/// An `EpollReactor` whose first `Register` throws.
class ThrowOnceReactor final : public mti::IReactor
{
public:
    explicit ThrowOnceReactor(std::unique_ptr<mti::IReactor> inner) : m_inner(std::move(inner)) {}

    [[nodiscard]] ConnectResult Register(int fd,
                                         mti::EventMask mask,
                                         mti::EventCallback cb) override
    {
        if (!std::exchange(m_thrown, true))
        {
            throw std::bad_alloc{};
        }
        return m_inner->Register(fd, mask, std::move(cb));
    }
    void Modify(int fd, mti::EventMask mask) override
    {
        m_inner->Modify(fd, mask);
    }
    void Unregister(int fd) noexcept override
    {
        m_inner->Unregister(fd);
    }
    std::size_t WaitAndDispatch(mti::TimePointSteady deadline) override
    {
        return m_inner->WaitAndDispatch(deadline);
    }
    void Wake() noexcept override
    {
        m_inner->Wake();
    }

private:
    std::unique_ptr<mti::IReactor> m_inner;
    bool m_thrown = false;
};

}  // namespace

TEST(ConcurrentConnectTest, Http2_EveryCallerSucceedsOnOneConnection)
{
    PathRecordingServer server{{.handshake_delay = kHeldHandshake}};  // takes one connection
    const int port = server.Start();
    ASSERT_GT(port, 0);
    const auto t = MakeHttp2();
    ASSERT_NE(t, nullptr);

    ExpectEveryCallerConnects(*t, Options(port));
    EXPECT_TRUE(t->Connect(Options(port)).has_value()) << "already connected is success";
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

TEST(ConcurrentConnectTest, Http2_AfterADroppedConnection_EveryCallerReconnects)
{
    const auto t = MakeHttp2();
    ASSERT_NE(t, nullptr);
    {
        PathRecordingServer first;
        const int port = first.Start();
        ASSERT_GT(port, 0);
        ASSERT_TRUE(t->Connect(Options(port)).has_value());
    }
    ASSERT_TRUE(ReachesState(*t, mt::ConnectionState::Reconnecting));

    PathRecordingServer second{{.handshake_delay = kHeldHandshake}};
    const int port = second.Start();
    ASSERT_GT(port, 0);
    ExpectEveryCallerConnects(*t, Options(port));
    EXPECT_EQ(t->GetState(), mt::ConnectionState::Connected);
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

// ---------------------------------------------------------------------------
// The waiter's bound covers the longest attempt that can still succeed
// ---------------------------------------------------------------------------

// connect_timeout applies twice: to the TCP connect, which takes about 1 s
// here, and to the SETTINGS exchange, which takes 1.3 s.
TEST(ConcurrentConnectTest, Http2_WaiterOutlastsASlowTcpConnectAndSettings)
{
    PathRecordingServer server{
        {.handshake_delay = std::chrono::milliseconds{1300}, .drop_first_syn = true}};
    const int port = server.Start();
    ASSERT_GT(port, 0);
    const auto t = MakeHttp2();
    ASSERT_NE(t, nullptr);

    auto opts = Options(port);
    opts.connect_timeout = std::chrono::seconds{2};
    opts.tls_handshake_timeout = std::chrono::milliseconds{0};  // plaintext
    ExpectWaiterOutlastsASlowAttempt(*t, opts);
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

// Two TLS handshakes of 1.5 s: one that offers h2, then one for HTTP/1.1.
TEST(ConcurrentConnectTest, Fallback_WaiterOutlastsBothTransportsAttempts)
{
    FakeHttp1Peer peer{Http1Only, PeerTls::AlpnHttp11};
    peer.DelayTlsHandshakes(std::chrono::milliseconds{1500});
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    const auto t = MakeFallback();
    ASSERT_NE(t, nullptr);

    auto opts = Options(port, "https");
    opts.connect_timeout = std::chrono::milliseconds{250};
    opts.tls_handshake_timeout = std::chrono::milliseconds{2500};
    ExpectWaiterOutlastsASlowAttempt(*t, opts);
    EXPECT_TRUE(t->IsHttp1());
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

// ---------------------------------------------------------------------------
// An attempt that throws leaves the transport able to connect
// ---------------------------------------------------------------------------

TEST(ConnectThrowsTest, Http2_TheNextConnectSucceeds)
{
    // Two servers, because each takes one connection.
    PathRecordingServer first;
    PathRecordingServer second;
    const int first_port = first.Start();
    const int second_port = second.Start();
    ASSERT_GT(first_port, 0);
    ASSERT_GT(second_port, 0);
    auto reactor = MakeEpoll();
    ASSERT_TRUE(reactor.has_value());
    const auto t = MakeHttp2(std::make_unique<ThrowOnceReactor>(std::move(*reactor)));
    ASSERT_NE(t, nullptr);

    EXPECT_THROW((void)t->Connect(Options(first_port)), std::bad_alloc);
    EXPECT_EQ(t->GetState(), mt::ConnectionState::Disconnected);
    const auto r = t->Connect(Options(second_port));
    EXPECT_TRUE(r.has_value()) << r.error().message;
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

TEST(ConnectThrowsTest, Fallback_ReactorFactoryThrowsInTheSwitch_TheNextConnectSucceeds)
{
    FakeHttp1Peer peer{Http1Only};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    int calls = 0;
    const auto t = MakeFallback(
        [&calls]() -> ReactorResult
        {
            if (++calls == 2)
            {
                throw std::bad_alloc{};
            }
            return MakeEpoll();
        });
    ASSERT_NE(t, nullptr);

    EXPECT_THROW((void)t->Connect(Options(port)), std::bad_alloc);
    EXPECT_EQ(t->GetState(), mt::ConnectionState::Disconnected);
    const auto r = t->Connect(Options(port));
    EXPECT_TRUE(r.has_value()) << r.error().message;
    EXPECT_EQ(t->Close(kPatience), mt::Status::Completed);
}

// ---------------------------------------------------------------------------
// Close during the switch to HTTP/1.1. SdkProvider never does this
// (TransportShutdown); FallbackTransport still must not come back to life.
// ---------------------------------------------------------------------------

TEST(ConnectClosedTest, Fallback_CloseDuringTheSwitch_StaysClosedWithoutANewIoThread)
{
    FakeHttp1Peer peer{Http1Only};
    const int port = peer.Start();
    ASSERT_GT(port, 0);
    mtt::FallbackTransport* self = nullptr;
    int calls = 0;
    mt::ConnectionState during = mt::ConnectionState::Disconnected;
    std::size_t threads_at_close = 0;
    const auto t = MakeFallback(
        [&]() -> ReactorResult
        {
            if (++calls == 2)
            {
                (void)self->Close(kPatience);
                during = self->GetState();
                threads_at_close = mt::testing::ThreadIds().size();
            }
            return MakeEpoll();
        });
    ASSERT_NE(t, nullptr);
    self = t.get();

    const auto r = t->Connect(Options(port));
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().message, "transport is closed");
    EXPECT_EQ(during, mt::ConnectionState::Closed);
    EXPECT_EQ(t->GetState(), mt::ConnectionState::Closed);
    EXPECT_LE(mt::testing::ThreadIds().size(), threads_at_close);
    EXPECT_FALSE(t->Connect(Options(port)).has_value());
}
