// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// ExportTransportCodec / ExportTransportChannel (ICP 0036): the SendResult →
// WireResult mapping, exception containment, the deadline and its shutdown
// clamp, Cancel, the connection state, and the oversized-request Warn.

#include "wire/custom/export_transport_codec.hpp"

#include "microtel/error.hpp"
#include "microtel/export_transport.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/provider.hpp"

#include "fakes/fake_export_transport.hpp"
#include "fakes/fake_steady_clock.hpp"
#include "mocks/mock_export_transport.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtw = microtel::wire;
namespace mtt = microtel::testing;

using namespace std::chrono_literals;

constexpr auto kPerExport = 10s;

mti::EncodedPayload PayloadOf(std::size_t n)
{
    auto buf = std::make_unique<std::byte[]>(n == 0 ? 1 : n);
    for (std::size_t i = 0; i < n; ++i)
    {
        buf[i] = static_cast<std::byte>(i & 0xFFU);
    }
    return mti::EncodedPayload{std::move(buf), n};
}

/// A channel over a transport the test keeps a borrowed pointer to.
template <typename Transport>
struct Rig
{
    Rig()
        : transport_ptr(std::make_unique<Transport>()),
          transport(transport_ptr.get()),
          channel(std::make_unique<mtw::ExportTransportChannel>(std::move(transport_ptr), &clock))
    {
    }

    mtt::FakeSteadyClock clock;
    std::unique_ptr<Transport> transport_ptr;
    Transport* transport = nullptr;
    std::unique_ptr<mtw::ExportTransportChannel> channel;
};

class LogCapture
{
public:
    LogCapture()
    {
        mt::SetLogSink(
            [this](mt::LogLevel level, std::string_view message)
            {
                if (level == mt::LogLevel::Warn)
                {
                    m_warns.emplace_back(message);
                }
            });
    }
    ~LogCapture()
    {
        mt::ResetLogSink();
    }
    LogCapture(const LogCapture&) = delete;
    LogCapture& operator=(const LogCapture&) = delete;
    LogCapture(LogCapture&&) = delete;
    LogCapture& operator=(LogCapture&&) = delete;

    [[nodiscard]] const std::vector<std::string>& Warns() const
    {
        return m_warns;
    }

private:
    std::vector<std::string> m_warns;
};

/// Records the most `Send` calls it ever saw at once.
class OverlapTransport final : public mt::ExportTransport
{
public:
    std::atomic<int> sends{0};
    std::atomic<int> max_overlap{0};

    [[nodiscard]] mt::SendResult Send(const mt::ExportRequest& /*request*/) override
    {
        const int now = ++m_inside;
        int seen = max_overlap.load();
        while (seen < now && !max_overlap.compare_exchange_weak(seen, now))
        {
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
        --m_inside;
        ++sends;
        return mt::SendResult{.outcome = mt::SendOutcome::Success};
    }
    void Cancel() noexcept override {}

private:
    std::atomic<int> m_inside{0};
};

}  // namespace

// Every optional read below follows an ASSERT_TRUE(...has_value()), which
// returns from the test; the check cannot see through the gtest macro.
// NOLINTBEGIN(bugprone-unchecked-optional-access)

// ---------------------------------------------------------------------------
// SendResult → WireResult
// ---------------------------------------------------------------------------

TEST(ExportTransportCodecTest, Success_MapsToSuccessWithPartialRejectedCount)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return =
        mt::SendResult{.outcome = mt::SendOutcome::Success, .rejected = 3};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(8), kPerExport);

    EXPECT_TRUE(r.success);
    EXPECT_FALSE(r.retryable);
    EXPECT_EQ(r.partial_success_rejected, 3U);
    EXPECT_FALSE(r.error.has_value());
    EXPECT_EQ(rig.transport->send_call_count.load(), 1);
}

TEST(ExportTransportCodecTest, Retryable_MapsToRetryableWithRetryAfterAndNetworkError)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return = mt::SendResult{
        .outcome = mt::SendOutcome::Retryable, .retry_after = 250ms, .message = "link busy"};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(8), kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_TRUE(r.retryable);
    ASSERT_TRUE(r.retry_after.has_value());
    EXPECT_EQ(r.retry_after.value(), 250ms);
    ASSERT_TRUE(r.error.has_value());
    EXPECT_EQ(r.error.value().kind, mt::Error::Kind::Network);
    EXPECT_EQ(r.error.value().message, "link busy");
}

TEST(ExportTransportCodecTest, Retryable_WithoutRetryAfter_LeavesItUnset)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return = mt::SendResult{.outcome = mt::SendOutcome::Retryable};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(8), kPerExport);

    EXPECT_TRUE(r.retryable);
    EXPECT_FALSE(r.retry_after.has_value());
    ASSERT_TRUE(r.error.has_value());
    EXPECT_FALSE(r.error.value().message.empty()) << "a failure with no message still names itself";
}

TEST(ExportTransportCodecTest, NonRetryable_MapsToNonRetryableFailure)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return =
        mt::SendResult{.outcome = mt::SendOutcome::NonRetryable, .message = "too large"};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(8), kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_FALSE(r.retryable);
    ASSERT_TRUE(r.error.has_value());
    EXPECT_EQ(r.error.value().kind, mt::Error::Kind::Network);
    EXPECT_EQ(r.error.value().message, "too large");
}

TEST(ExportTransportCodecTest, Request_CarriesSignalBytesAndDeadline)
{
    Rig<mtt::FakeExportTransport> rig;
    rig.clock.now = mti::TimePointSteady{} + 100s;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Metrics};

    (void)codec.Send(PayloadOf(5), kPerExport);

    const auto sent = rig.transport->Sent();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent[0].signal, mt::ExportSignal::Metrics);
    const auto expected = PayloadOf(5);
    EXPECT_EQ(sent[0].bytes,
              std::vector<std::byte>(expected.Bytes().begin(), expected.Bytes().end()));
    EXPECT_EQ(sent[0].deadline, rig.clock.now + kPerExport);
}

TEST(ExportTransportCodecTest, EmptyPayload_IsRetryableAndNeverReachesTheTransport)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return = mt::SendResult{.outcome = mt::SendOutcome::Success};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(mti::EncodedPayload{}, kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_TRUE(r.retryable);
    EXPECT_EQ(rig.transport->send_call_count.load(), 0);
}

// ---------------------------------------------------------------------------
// Exceptions
// ---------------------------------------------------------------------------

TEST(ExportTransportCodecTest, StdThrow_IsContainedAsNonRetryableInternalFailure)
{
    const Rig<mtt::FakeExportTransport> rig;
    rig.transport->throw_std = true;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(4), kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_FALSE(r.retryable);
    ASSERT_TRUE(r.error.has_value());
    EXPECT_EQ(r.error.value().kind, mt::Error::Kind::InternalFailure);
    EXPECT_NE(r.error.value().message.find("link exploded"), std::string::npos);
}

TEST(ExportTransportCodecTest, NonStdThrow_IsContainedAsNonRetryableInternalFailure)
{
    const Rig<mtt::FakeExportTransport> rig;
    rig.transport->throw_non_std = true;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    const auto r = codec.Send(PayloadOf(4), kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_FALSE(r.retryable);
    ASSERT_TRUE(r.error.has_value());
    EXPECT_EQ(r.error.value().kind, mt::Error::Kind::InternalFailure);
    EXPECT_NE(r.error.value().message.find("non-std"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Deadline and shutdown
// ---------------------------------------------------------------------------

TEST(ExportTransportCodecTest, Deadline_IsClampedToTheShutdownDeadline)
{
    Rig<mtt::FakeExportTransport> rig;
    rig.clock.now = mti::TimePointSteady{} + 100s;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->BeginShutdown(2s);
    (void)codec.Send(PayloadOf(4), kPerExport);

    const auto sent = rig.transport->Sent();
    ASSERT_EQ(sent.size(), 1U);
    EXPECT_EQ(sent[0].deadline, rig.clock.now + 2s);
}

TEST(ExportTransportCodecTest, Deadline_ShorterPerExportIsNotLengthenedByTheClamp)
{
    Rig<mtt::FakeExportTransport> rig;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->BeginShutdown(60s);
    (void)codec.Send(PayloadOf(4), 1s);

    ASSERT_EQ(rig.transport->Sent().size(), 1U);
    EXPECT_EQ(rig.transport->Sent()[0].deadline, rig.clock.now + 1s);
}

TEST(ExportTransportCodecTest, BeginShutdown_FirstCallFixesTheDeadline)
{
    Rig<mtt::FakeExportTransport> rig;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->BeginShutdown(2s);
    rig.channel->BeginShutdown(9s);
    (void)codec.Send(PayloadOf(4), kPerExport);

    ASSERT_EQ(rig.transport->Sent().size(), 1U);
    EXPECT_EQ(rig.transport->Sent()[0].deadline, rig.clock.now + 2s);
}

TEST(ExportTransportCodecTest, PastTheShutdownDeadline_TheTransportIsNotCalled)
{
    Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return = mt::SendResult{.outcome = mt::SendOutcome::Success};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->BeginShutdown(1s);
    rig.clock.Advance(1s);
    const auto r = codec.Send(PayloadOf(4), kPerExport);

    EXPECT_FALSE(r.success);
    EXPECT_FALSE(r.retryable);
    EXPECT_EQ(rig.transport->send_call_count.load(), 0);
}

// A caller's "wait forever" (issue #572). `now + milliseconds::max()` used to
// overflow and wrap into the past: the request carried a deadline already
// gone, and a shutdown deadline refused every later Send.
TEST(ExportTransportCodecTest, Deadline_UnboundedPerExportIsTheClocksMax)
{
    Rig<mtt::FakeExportTransport> rig;
    rig.clock.now = mti::TimePointSteady{} + 100s;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    (void)codec.Send(PayloadOf(4), std::chrono::milliseconds::max());

    ASSERT_EQ(rig.transport->Sent().size(), 1U);
    EXPECT_EQ(rig.transport->Sent()[0].deadline, mti::TimePointSteady::max());
}

TEST(ExportTransportCodecTest, BeginShutdown_UnboundedTimeoutDoesNotClampOrRefuse)
{
    Rig<mtt::FakeExportTransport> rig;
    rig.clock.now = mti::TimePointSteady{} + 100s;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->BeginShutdown(std::chrono::milliseconds::max());
    (void)codec.Send(PayloadOf(4), kPerExport);

    ASSERT_EQ(rig.transport->Sent().size(), 1U);
    EXPECT_EQ(rig.transport->Sent()[0].deadline, rig.clock.now + kPerExport);
}

TEST(ExportTransportCodecTest, CancelInFlight_WithNothingInFlight_DoesNotCallCancel)
{
    const Rig<mtt::MockExportTransport> rig;
    rig.transport->result_to_return = mt::SendResult{.outcome = mt::SendOutcome::Success};
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    rig.channel->CancelInFlight();
    const auto r = codec.Send(PayloadOf(4), kPerExport);

    EXPECT_EQ(rig.transport->cancel_call_count.load(), 0);
    EXPECT_FALSE(r.success) << "a Send after the cancel point is refused";
    EXPECT_FALSE(r.retryable);
    EXPECT_EQ(rig.transport->send_call_count.load(), 0);
}

TEST(ExportTransportCodecTest, CancelInFlight_WakesABlockedSendExactlyOnce)
{
    const Rig<mtt::FakeExportTransport> rig;
    rig.transport->block_until_cancel = true;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    mti::WireResult result;
    std::thread worker{[&] { result = codec.Send(PayloadOf(4), kPerExport); }};
    ASSERT_TRUE(rig.transport->WaitForSends(1, 5s));

    rig.channel->CancelInFlight();
    rig.channel->CancelInFlight();
    worker.join();

    EXPECT_EQ(rig.transport->CancelCalls(), 1) << "Cancel is called at most once";
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.retryable);
}

// ---------------------------------------------------------------------------
// Connection state
// ---------------------------------------------------------------------------

TEST(ExportTransportCodecTest, ConnectionState_FollowsSendOutcomes)
{
    const Rig<mtt::FakeExportTransport> rig;
    auto& script = rig.transport->scripted_results;
    script.push_back(mt::SendResult{.outcome = mt::SendOutcome::Retryable});
    script.push_back(mt::SendResult{.outcome = mt::SendOutcome::Success});
    script.push_back(mt::SendResult{.outcome = mt::SendOutcome::NonRetryable});
    script.push_back(mt::SendResult{.outcome = mt::SendOutcome::Success});
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces};

    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Disconnected);
    (void)codec.Send(PayloadOf(4), kPerExport);
    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Disconnected)
        << "a failure before any success is still configuration or first contact";
    (void)codec.Send(PayloadOf(4), kPerExport);
    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Connected);
    (void)codec.Send(PayloadOf(4), kPerExport);
    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Reconnecting);
    (void)codec.Send(PayloadOf(4), kPerExport);
    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Connected);
    rig.channel->MarkClosed();
    EXPECT_EQ(rig.channel->State(), mt::ConnectionState::Closed);
}

// Two workers send logs when there is a leaf receiver (ICP 0056).
// ExportTransport promises its implementer one Send per signal at a time.
TEST(ExportTransportChannelTest, SendsOfOneSignalTakeTurns)
{
    constexpr int kSendsPerThread = 50;
    auto owner = std::make_unique<OverlapTransport>();
    const OverlapTransport* const transport = owner.get();
    mtw::ExportTransportChannel channel{std::move(owner)};
    const auto send_many = [&channel](mt::ExportSignal signal)
    {
        mtw::ExportTransportCodec codec{&channel, signal};
        for (int i = 0; i < kSendsPerThread; ++i)
        {
            EXPECT_TRUE(codec.Send(PayloadOf(4), kPerExport).success);
        }
    };
    std::thread first{send_many, mt::ExportSignal::Logs};
    std::thread second{send_many, mt::ExportSignal::Logs};
    first.join();
    second.join();
    EXPECT_EQ(transport->sends.load(), 2 * kSendsPerThread);
    EXPECT_EQ(transport->max_overlap.load(), 1);
}

namespace
{

/// Holds every logs `Send` until `Open` or `Cancel`; answers the other signals
/// at once. Records the size of each logs request, in order.
class GatedLogsTransport final : public mt::ExportTransport
{
public:
    [[nodiscard]] mt::SendResult Send(const mt::ExportRequest& request) override
    {
        if (request.signal != mt::ExportSignal::Logs)
        {
            return mt::SendResult{.outcome = mt::SendOutcome::Success};
        }
        std::unique_lock lock{m_mu};
        m_log_sizes.push_back(request.bytes.size());
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return m_open || m_cancelled; });
        return mt::SendResult{.outcome = m_cancelled ? mt::SendOutcome::NonRetryable
                                                     : mt::SendOutcome::Success};
    }
    void Cancel() noexcept override
    {
        const std::scoped_lock lock{m_mu};
        m_cancelled = true;
        m_cv.notify_all();
    }
    void Open()
    {
        const std::scoped_lock lock{m_mu};
        m_open = true;
        m_cv.notify_all();
    }
    [[nodiscard]] bool WaitForALogsSend()
    {
        std::unique_lock lock{m_mu};
        return m_cv.wait_for(lock, 10s, [this] { return !m_log_sizes.empty(); });
    }
    [[nodiscard]] std::vector<std::size_t> LogSizes()
    {
        const std::scoped_lock lock{m_mu};
        return m_log_sizes;
    }

private:
    std::mutex m_mu;
    std::condition_variable m_cv;
    std::vector<std::size_t> m_log_sizes;
    bool m_open = false;
    bool m_cancelled = false;
};

/// A channel over a gated transport, and `Send`s on threads of their own.
struct GatedRig
{
    GatedRig() : owner(std::make_unique<GatedLogsTransport>()), transport(owner.get()) {}

    [[nodiscard]] std::future<bool> SendAsync(mt::ExportSignal signal, std::size_t size)
    {
        return std::async(std::launch::async,
                          [this, signal, size]
                          {
                              mtw::ExportTransportCodec codec{&channel, signal};
                              return codec.Send(PayloadOf(size), kPerExport).success;
                          });
    }

    /// Whether @p n logs sends are in progress or waiting, within a bound.
    [[nodiscard]] bool WaitForLogsSends(std::uint64_t n) const
    {
        const auto give_up = std::chrono::steady_clock::now() + 10s;
        while (channel.SendsForTesting(mt::ExportSignal::Logs) != n)
        {
            if (std::chrono::steady_clock::now() > give_up)
            {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    std::unique_ptr<GatedLogsTransport> owner;
    GatedLogsTransport* transport;
    mtw::ExportTransportChannel channel{std::move(owner)};
};

}  // namespace

TEST(ExportTransportChannelTest, ABlockedLogsSendDoesNotBlockTheOtherSignals)
{
    GatedRig rig;
    auto logs = rig.SendAsync(mt::ExportSignal::Logs, 1);
    ASSERT_TRUE(rig.transport->WaitForALogsSend());

    auto traces = rig.SendAsync(mt::ExportSignal::Traces, 1);
    auto metrics = rig.SendAsync(mt::ExportSignal::Metrics, 1);
    EXPECT_EQ(traces.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(metrics.wait_for(5s), std::future_status::ready);
    EXPECT_EQ(logs.wait_for(0s), std::future_status::timeout) << "still held";

    rig.transport->Open();
    EXPECT_TRUE(logs.get());
    EXPECT_TRUE(traces.get());
    EXPECT_TRUE(metrics.get());
}

TEST(ExportTransportChannelTest, SendsOfOneSignalAreServedInTheOrderTheyCame)
{
    constexpr std::size_t kSends = 8;
    GatedRig rig;
    std::vector<std::future<bool>> sends;
    std::vector<std::size_t> expected;
    for (std::size_t i = 1; i <= kSends; ++i)
    {
        sends.push_back(rig.SendAsync(mt::ExportSignal::Logs, i));
        expected.push_back(i);
        // In the queue before the next one starts.
        EXPECT_TRUE(rig.WaitForLogsSends(i));
    }
    rig.transport->Open();
    for (auto& send : sends)
    {
        EXPECT_TRUE(send.get());
    }
    EXPECT_EQ(rig.transport->LogSizes(), expected);
}

TEST(ExportTransportChannelTest, CancelLetsTheSendInFlightAndTheOneWaitingReturn)
{
    GatedRig rig;
    auto in_flight = rig.SendAsync(mt::ExportSignal::Logs, 1);
    ASSERT_TRUE(rig.transport->WaitForALogsSend());
    auto waiting = rig.SendAsync(mt::ExportSignal::Logs, 2);
    EXPECT_TRUE(rig.WaitForLogsSends(2));

    rig.channel.CancelInFlight();
    EXPECT_FALSE(in_flight.get());
    EXPECT_FALSE(waiting.get());
    EXPECT_EQ(rig.transport->LogSizes(), (std::vector<std::size_t>{1}))
        << "the one waiting never reached the transport";
}

// ---------------------------------------------------------------------------
// max_request_bytes
// ---------------------------------------------------------------------------

TEST(ExportTransportCodecTest, OversizedRequest_IsSentWholeWithOneRateLimitedWarn)
{
    const LogCapture capture;
    Rig<mtt::FakeExportTransport> rig;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces, 16, &rig.clock};

    (void)codec.Send(PayloadOf(16), kPerExport);
    EXPECT_TRUE(capture.Warns().empty()) << "a request at the cap is not over it";
    (void)codec.Send(PayloadOf(17), kPerExport);
    (void)codec.Send(PayloadOf(40), kPerExport);

    const auto sent = rig.transport->Sent();
    ASSERT_EQ(sent.size(), 3U);
    EXPECT_EQ(sent[1].bytes.size(), 17U) << "sent whole";
    EXPECT_EQ(sent[2].bytes.size(), 40U);
    ASSERT_EQ(capture.Warns().size(), 1U) << "rate-limited";
    EXPECT_NE(capture.Warns()[0].find("17"), std::string::npos) << "names the size";
    EXPECT_NE(capture.Warns()[0].find("16"), std::string::npos) << "names the cap";

    rig.clock.Advance(61s);
    (void)codec.Send(PayloadOf(40), kPerExport);
    EXPECT_EQ(capture.Warns().size(), 2U) << "the next interval warns again";
}

// Metric and log requests are joined under the same cap (ICP 0054, ICP 0056): the Warn names
// the signal it is about, so an operator can tell which exporter it was.
TEST(ExportTransportCodecTest, OversizedRequest_TheWarnNamesItsSignal)
{
    const LogCapture capture;
    Rig<mtt::FakeExportTransport> rig;
    mtw::ExportTransportCodec metrics{rig.channel.get(), mt::ExportSignal::Metrics, 16, &rig.clock};
    mtw::ExportTransportCodec traces{rig.channel.get(), mt::ExportSignal::Traces, 16, &rig.clock};

    (void)metrics.Send(PayloadOf(17), kPerExport);
    (void)traces.Send(PayloadOf(17), kPerExport);
    mtw::ExportTransportCodec logs{rig.channel.get(), mt::ExportSignal::Logs, 16, &rig.clock};
    (void)logs.Send(PayloadOf(17), kPerExport);

    ASSERT_EQ(capture.Warns().size(), 3U) << "one rate limit per codec";
    EXPECT_NE(capture.Warns()[0].find("metrics request"), std::string::npos) << capture.Warns()[0];
    EXPECT_EQ(capture.Warns()[0].find("trace"), std::string::npos) << capture.Warns()[0];
    EXPECT_NE(capture.Warns()[1].find("trace request"), std::string::npos) << capture.Warns()[1];
    EXPECT_NE(capture.Warns()[2].find("logs request"), std::string::npos) << capture.Warns()[2];
    EXPECT_EQ(capture.Warns()[0].find("max_export_batch_size"), std::string::npos)
        << "the batch options do not cut metric batches";
    EXPECT_NE(capture.Warns()[2].find("max_export_batch_size"), std::string::npos);
}

TEST(ExportTransportCodecTest, NoCap_NeverWarns)
{
    const LogCapture capture;
    Rig<mtt::FakeExportTransport> rig;
    mtw::ExportTransportCodec codec{rig.channel.get(), mt::ExportSignal::Traces, 0, &rig.clock};

    (void)codec.Send(PayloadOf(100000), kPerExport);

    EXPECT_TRUE(capture.Warns().empty());
}

// NOLINTEND(bugprone-unchecked-optional-access)
