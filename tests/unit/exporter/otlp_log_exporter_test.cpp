// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for OtlpLogExporter — M14 L4.3 (docs/logs-design.md §3).
// Mirrors the OtlpMetricExporter tests: encode-and-send, lifecycle, queue cap.

#include "exporter/otlp_log_exporter.hpp"

#include "microtel/internal/exporter.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/wire_result.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/status.hpp"

#include "fakes/fake_diagnostics_sink.hpp"
#include "fakes/fake_steady_clock.hpp"
#include "fakes/fake_wire_codec.hpp"
#include "fakes/scripted_wire_codec.hpp"
#include "mocks/mock_log_encoder.hpp"
#include "mocks/mock_wire_codec.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mtmk = microtel::testing;
namespace mte = microtel::exporter;

namespace
{

mti::LogBatchHandle MakeBatchOf(std::size_t record_count)
{
    return mti::LogBatchHandle{
        std::vector<mt::LogRecord>(record_count),
        std::make_shared<mt::Resource>(),
        mti::InstrumentationScope{.name = "test", .version = "0.1"},
    };
}

mti::LogBatchHandle MakeBatch()
{
    return MakeBatchOf(0);
}

std::uint64_t DropCount(const mtmk::FakeDiagnosticsSink& sink, mt::DropReason reason)
{
    return sink.drop_counters.at(static_cast<std::size_t>(reason));
}

constexpr auto kFlushTimeout = std::chrono::milliseconds(500);

TEST(OtlpLogExporterTest, ExportCallsEncoderAndCodec)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    codec.result_to_return.success = true;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    EXPECT_EQ(exporter.Export(MakeBatch()), mti::ExportResult::Success);
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(encoder.encode_call_count.load(), 1);
    EXPECT_EQ(codec.send_call_count.load(), 1);
}

TEST(OtlpLogExporterTest, MultipleExportsAllProcessed)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    codec.result_to_return.success = true;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    (void)exporter.Export(MakeBatch());
    (void)exporter.Export(MakeBatch());
    (void)exporter.Export(MakeBatch());

    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(encoder.encode_call_count.load(), 3);
}

TEST(OtlpLogExporterTest, ExportAfterShutdownReturnsAlreadyShutDown)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    ASSERT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.Export(MakeBatch()), mti::ExportResult::AlreadyShutDown);
}

TEST(OtlpLogExporterTest, ShutdownIsIdempotent)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    EXPECT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::AlreadyShutDown);
}

TEST(OtlpLogExporterTest, ShutdownWaitsForPendingBatch)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    codec.result_to_return.success = true;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(encoder.encode_call_count.load(), 1);
}

TEST(OtlpLogExporterTest, ExportQueueFullReturnsDropped)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_queue_size = 0;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};

    EXPECT_EQ(exporter.Export(MakeBatch()), mti::ExportResult::Dropped);
}

TEST(OtlpLogExporterTest, ForceFlushEmptyQueueReturnsCompleted)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
}

// ---------------------------------------------------------------------------
// Diagnostics — issue #169. This exporter had no sink at all: a log pipeline
// could drop every batch it was given and GetExporterHealth() showed nothing.
// ---------------------------------------------------------------------------

TEST(OtlpLogExporterTest, DiagnosticsSuccessfulExportRecordsBatchSent)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.result_to_return.success = true;
    mte::OtlpLogExporter exporter{&encoder, &codec, {}, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);

    EXPECT_EQ(sink.batches_sent, 1U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

TEST(OtlpLogExporterTest, DiagnosticsFailedExportRecordsBatchFailedAndMessage)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.result_to_return = mti::WireResult{
        .success = false,
        .retryable = false,
        .error = mt::Error{.kind = mt::Error::Kind::Network, .message = "HTTP 401"},
    };
    mte::OtlpLogExporter exporter{&encoder, &codec, {}, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    EXPECT_EQ(sink.batches_failed, 1U);
    EXPECT_EQ(sink.last_error_message, "HTTP 401");
}

TEST(OtlpLogExporterTest, DiagnosticsQueueFullCountsEveryRecordInTheRejectedBatch)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_queue_size = 0;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    EXPECT_EQ(exporter.Export(MakeBatchOf(3)), mti::ExportResult::Dropped);

    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 3U);
}

TEST(OtlpLogExporterTest, DiagnosticsExportAfterShutdownCountsPostShutdown)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporter exporter{&encoder, &codec, {}, &sink};

    ASSERT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.Export(MakeBatchOf(2)), mti::ExportResult::AlreadyShutDown);

    EXPECT_EQ(DropCount(sink, mt::DropReason::PostShutdown), 2U);
}

TEST(OtlpLogExporterTest, DiagnosticsNullSinkIsNotDereferenced)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    codec.result_to_return.success = true;
    mte::OtlpLogExporter exporter{&encoder, &codec};  // no sink

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
}

// ---------------------------------------------------------------------------
// Drain-path exception accounting — issue #224, mirroring the metrics
// exporter. `DrainQueue`'s catch was empty behind a "diag hook deferred"
// comment, so a batch lost to a throwing encoder left `GetExporterHealth()`
// reporting a clean pipeline. The batch is still lost; the loss is countable.
// ---------------------------------------------------------------------------

/// An encoder that always throws — the only way to reach `DrainQueue`'s catch
/// from a test, every other collaborator on that path being `noexcept`.
class ThrowingLogEncoder final : public mti::ILogEncoder
{
public:
    [[nodiscard]] mti::EncodedPayload Encode(const mti::LogBatchHandle& /*batch*/) override
    {
        throw std::runtime_error("log encode blew up");
    }
};

TEST(OtlpLogExporterTest, DiagnosticsDrainThrowsRecordsBatchFailed)
{
    ThrowingLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporter exporter{&encoder, &codec, {}, &sink};

    EXPECT_EQ(exporter.Export(MakeBatchOf(2)), mti::ExportResult::Success);
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    EXPECT_EQ(sink.batches_failed, 1U) << "a swallowed drain failure must still be countable";
    EXPECT_EQ(sink.batches_sent, 0U);
    EXPECT_FALSE(sink.last_error_message.empty())
        << "GetExporterHealth() must be able to say why the batch was lost";
    EXPECT_TRUE(sink.last_error_time.has_value());
}

TEST(OtlpLogExporterTest, DiagnosticsDrainThrowsWithoutSinkStillDrains)
{
    ThrowingLogEncoder encoder;
    mtmk::MockWireCodec codec;
    mte::OtlpLogExporter exporter{&encoder, &codec};  // no sink

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
}

// ---------------------------------------------------------------------------
// Retry — issue #222. This exporter made one attempt per batch; it now runs
// the trace exporter's retry engine, so the error-model.md §7 classification,
// the backoff, the retry budget and the final-outcome drop counters (§3)
// behave the same for every signal.
// ---------------------------------------------------------------------------

// Zero-delay retry config: retries happen without sleeping, for fast tests.
mte::RetryPolicyConfig ZeroDelayRetry(std::uint32_t max_attempts)
{
    return mte::RetryPolicyConfig{
        .max_attempts = max_attempts,
        .initial_backoff = std::chrono::milliseconds{0},
        .max_backoff = std::chrono::milliseconds{0},
        .backoff_multiplier = 1.0,
        .jitter_fraction = 0.0,
        .retry_budget = std::chrono::minutes(5),
    };
}

mti::WireResult RetryableFailure()
{
    return mti::WireResult{.success = false, .retryable = true};
}

// Far longer than any bound asserted below, so a sleep that Shutdown cannot
// interrupt is unmistakable in the elapsed time.
constexpr auto kLongBackoff = std::chrono::seconds(10);
constexpr auto kShutdownTimeout = std::chrono::milliseconds(500);
// Generous for sanitizer builds, and still a fraction of kLongBackoff.
constexpr auto kShutdownReturnBound = std::chrono::seconds(3);
constexpr auto kWaitForSendBound = std::chrono::seconds(5);
constexpr auto kPollInterval = std::chrono::milliseconds(1);

// Block until the codec has seen `n` sends, or the bound passes.
bool WaitForSends(const mtmk::FakeWireCodec& codec, int n)
{
    const auto deadline = std::chrono::steady_clock::now() + kWaitForSendBound;
    while (codec.send_call_count.load() < n)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(kPollInterval);
    }
    return true;
}

TEST(OtlpLogExporterTest, Retry_RetryableThenSuccess_RecordsRecovered)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.scripted_results.push_back(RetryableFailure());
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);

    EXPECT_EQ(codec.send_call_count.load(), 2);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 1U);
    EXPECT_EQ(sink.batches_sent, 1U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

TEST(OtlpLogExporterTest, Retry_RetryableUntilMaxAttempts_RecordsBudgetExhaustedOnce)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.default_result = RetryableFailure();
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    EXPECT_EQ(codec.send_call_count.load(), 3);
    EXPECT_EQ(encoder.encode_call_count.load(), 3) << "each attempt re-encodes (memory-model §3.1)";
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 1U);
    EXPECT_EQ(sink.batches_failed, 1U);
    EXPECT_EQ(sink.batches_sent, 0U);
}

TEST(OtlpLogExporterTest, Retry_BudgetSpentOnEntry_NoRetryAndRecordsBudgetExhausted)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    mtmk::FakeSteadyClock clock;  // never advances: a 0 ms budget is spent on entry
    codec.default_result = RetryableFailure();
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    cfg.retry_policy.retry_budget = std::chrono::milliseconds{0};
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink, &clock};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    EXPECT_EQ(codec.send_call_count.load(), 1);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 1U);
    EXPECT_EQ(sink.batches_failed, 1U);
}

TEST(OtlpLogExporterTest, Retry_NonRetryable_SingleAttemptAndRecordsNonRetryable)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.default_result = mti::WireResult{.success = false, .retryable = false};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    EXPECT_EQ(codec.send_call_count.load(), 1);
    EXPECT_EQ(DropCount(sink, mt::DropReason::NonRetryableFailure), 1U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 0U);
    EXPECT_EQ(sink.batches_failed, 1U);
}

// The fan-out carries no `retry_after`, so the zero backoff lets the first
// retry through; its `retry_after` then governs the next sleep. A server
// asking for longer than the remaining budget ends the loop at once instead
// of being retried early.
TEST(OtlpLogExporterTest, Retry_RetryAfterBeyondBudget_StopsRetrying)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    mtmk::FakeSteadyClock clock;  // never advances
    codec.scripted_results.push_back(RetryableFailure());
    codec.scripted_results.push_back(mti::WireResult{
        .success = false, .retryable = true, .retry_after = std::chrono::seconds{10}});
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    cfg.retry_policy.retry_budget = std::chrono::seconds{1};
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink, &clock};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);

    // Zero-delay backoff alone would have made the third (successful) attempt.
    EXPECT_EQ(codec.send_call_count.load(), 2);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 1U);
}

TEST(OtlpLogExporterTest, Retry_RetryAfter_SleepsAtLeastThatLong)
{
    constexpr auto kRetryAfter = std::chrono::milliseconds{100};
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.scripted_results.push_back(RetryableFailure());
    codec.scripted_results.push_back(
        mti::WireResult{.success = false, .retryable = true, .retry_after = kRetryAfter});
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    const auto started = std::chrono::steady_clock::now();
    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(std::chrono::seconds{5}), mt::Status::Completed);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_EQ(codec.send_call_count.load(), 3);
    EXPECT_GE(elapsed, kRetryAfter) << "retry_after overrides a zero backoff";
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 1U);
}

TEST(OtlpLogExporterTest, Retry_PartialSuccess_NeverRetried)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.default_result = mti::WireResult{.success = true, .partial_success_rejected = 4};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);

    EXPECT_EQ(codec.send_call_count.load(), 1);
    EXPECT_EQ(DropCount(sink, mt::DropReason::PartialSuccessRejection), 4U);
    EXPECT_EQ(sink.batches_sent, 1U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

// docs/sequences/shutdown-drain.md: "Shutdown during active retry — backoff
// sleep wakes; worker exits the retry loop". The batch is lost, and counted.
TEST(OtlpLogExporterTest, Retry_ShutdownDuringBackoff_ReturnsWithinTimeout)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.default_result = RetryableFailure();
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = mte::RetryPolicyConfig{
        .max_attempts = 3,
        .initial_backoff = kLongBackoff,
        .max_backoff = kLongBackoff,
        .backoff_multiplier = 1.0,
        .jitter_fraction = 0.0,
        .retry_budget = std::chrono::minutes(5),
    };
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    (void)exporter.Export(MakeBatch());
    // The fan-out only; the worker then sleeps before the first retry
    // (issue #311).
    ASSERT_TRUE(WaitForSends(codec, 1));

    const auto started = std::chrono::steady_clock::now();
    const auto status = exporter.Shutdown(kShutdownTimeout);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_LT(elapsed, kShutdownReturnBound);
    EXPECT_EQ(status, mt::Status::Failed);
    EXPECT_EQ(codec.send_call_count.load(), 1) << "no retry after Shutdown";
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 1U);
    EXPECT_EQ(sink.batches_failed, 1U);
}

// Issue #311: the first retry backs off too. The fan-out's own `retry_after`
// (HTTP `Retry-After`, gRPC `RetryInfo`) is honoured before attempt 1 instead
// of the server being hit again at once.
TEST(OtlpLogExporterTest, Retry_FirstRetryWaitsForFanOutRetryAfter)
{
    constexpr auto kFanOutRetryAfter = std::chrono::milliseconds{60};
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    mtmk::FakeDiagnosticsSink sink;
    codec.scripted_results.push_back(
        mti::WireResult{.success = false, .retryable = true, .retry_after = kFanOutRetryAfter});
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};

    const auto started = std::chrono::steady_clock::now();
    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(std::chrono::seconds{5}), mt::Status::Completed);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_EQ(codec.send_call_count.load(), 2);
    EXPECT_GE(elapsed, kFanOutRetryAfter) << "the fan-out's retry_after is slept before attempt 1";
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 1U);
}

}  // namespace

// ---------------------------------------------------------------------------
// on_shutdown_timeout (ICP 0036 Decision 2)
// ---------------------------------------------------------------------------

namespace
{

/// A codec whose Send blocks until Release, as a transport ignoring its
/// deadline would.
class BlockingCodec final : public mti::IWireCodec
{
public:
    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    [[nodiscard]] mti::WireResult Send(mti::EncodedPayload&& /*payload*/,
                                       std::chrono::milliseconds /*deadline*/) override
    {
        std::unique_lock lock{m_mu};
        m_entered = true;
        m_cv.notify_all();
        m_cv.wait(lock, [this] { return m_released; });
        return mti::WireResult{.success = true};
    }

    void WaitUntilEntered()
    {
        std::unique_lock lock{m_mu};
        m_cv.wait(lock, [this] { return m_entered; });
    }

    void Release()
    {
        const std::scoped_lock lock{m_mu};
        m_released = true;
        m_cv.notify_all();
    }

private:
    std::mutex m_mu;
    std::condition_variable m_cv;
    bool m_entered = false;
    bool m_released = false;
};

}  // namespace

TEST(OtlpLogExporterTest, ShutdownTimeout_CallsTheHookBeforeJoiningTheWorker)
{
    mtmk::MockLogEncoder encoder;
    BlockingCodec codec;
    int hook_calls = 0;
    mte::OtlpLogExporterConfig cfg;
    cfg.on_shutdown_timeout = [&]
    {
        ++hook_calls;
        codec.Release();
    };
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};

    ASSERT_EQ(exporter.Export(MakeBatch()), mti::ExportResult::Success);
    codec.WaitUntilEntered();

    EXPECT_EQ(exporter.Shutdown(std::chrono::milliseconds(50)), mt::Status::TimedOut);
    EXPECT_EQ(hook_calls, 1);
}

TEST(OtlpLogExporterTest, ShutdownCompleted_DoesNotCallTheHook)
{
    mtmk::MockLogEncoder encoder;
    mtmk::MockWireCodec codec;
    codec.result_to_return.success = true;
    int hook_calls = 0;
    mte::OtlpLogExporterConfig cfg;
    cfg.on_shutdown_timeout = [&] { ++hook_calls; };
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.Shutdown(std::chrono::seconds(5)), mt::Status::Completed);
    EXPECT_EQ(hook_calls, 0);
}

// ---------------------------------------------------------------------------
// ForceFlush waits for the batches queued before the call, not for an empty
// queue (ICP 0041, #484)
// ---------------------------------------------------------------------------

namespace
{

constexpr auto kSustainedSendDelay = std::chrono::milliseconds{2};
constexpr auto kSustainedArrivalGap = std::chrono::microseconds{500};
constexpr auto kSustainedWarmup = std::chrono::milliseconds{50};
constexpr auto kSustainedFlushTimeout = std::chrono::seconds{5};
constexpr auto kRetryBackoff = std::chrono::milliseconds{100};

mti::WireResult NonRetryableFailure()
{
    return mti::WireResult{.success = false, .retryable = false};
}

}  // namespace

// Batches arrive four times faster than they are sent, so the queue never
// empties. A flush that waited for an empty queue timed out every time.
TEST(OtlpLogExporterTest, ForceFlush_UnderSustainedLoad_CompletesForWhatWasQueuedBeforeIt)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    codec.default_result = mti::WireResult{.success = true};
    codec.send_delay = kSustainedSendDelay;
    mte::OtlpLogExporter exporter{&encoder, &codec};

    std::atomic<bool> stop{false};
    std::thread producer{[&]
                         {
                             while (!stop.load())
                             {
                                 (void)exporter.Export(MakeBatch());
                                 std::this_thread::sleep_for(kSustainedArrivalGap);
                             }
                         }};
    std::this_thread::sleep_for(kSustainedWarmup);
    const mt::Status status = exporter.ForceFlush(kSustainedFlushTimeout);
    stop.store(true);
    producer.join();

    EXPECT_EQ(status, mt::Status::Completed);
}

TEST(OtlpLogExporterTest, ForceFlush_ABatchThatFailedAfterItsFinalAttempt_ReturnsFailed)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    codec.default_result = NonRetryableFailure();
    mte::OtlpLogExporter exporter{&encoder, &codec};

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
}

TEST(OtlpLogExporterTest, ForceFlush_AFailureBeforeTheCall_DoesNotFailALaterFlush)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    codec.scripted_results.push_back(NonRetryableFailure());
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporter exporter{&encoder, &codec};

    (void)exporter.Export(MakeBatch());
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
}

// A batch in retry backoff is still pending: the flush waits for its retry.
TEST(OtlpLogExporterTest, ForceFlush_ABatchInRetryBackoff_IsStillPending)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    codec.scripted_results.push_back(mti::WireResult{.success = false, .retryable = true});
    codec.default_result = mti::WireResult{.success = true};
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy.initial_backoff = kRetryBackoff;
    cfg.retry_policy.jitter_fraction = 0.0;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.ForceFlush(kSustainedFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.send_call_count.load(), 2);
}

TEST(OtlpLogExporterTest, Shutdown_ABatchThatFailed_ReturnsFailed)
{
    mtmk::MockLogEncoder encoder;
    mtmk::FakeWireCodec codec;
    codec.default_result = NonRetryableFailure();
    mte::OtlpLogExporter exporter{&encoder, &codec};

    (void)exporter.Export(MakeBatch());
    EXPECT_EQ(exporter.Shutdown(kFlushTimeout), mt::Status::Failed);
}

// ---------------------------------------------------------------------------
// One drain, joined into requests (ICP 0056), as the metric exporter's
// (ICP 0054). With leaf logs a processor drain is one batch per leaf: sent one
// request each they overrun the transport's request queue.
// ---------------------------------------------------------------------------

namespace
{

/// A batch of @p records records in the scope @p name, of a Resource of its own.
mti::LogBatchHandle NamedBatch(const std::string& name, std::size_t records = 1)
{
    return mti::LogBatchHandle{std::vector<mt::LogRecord>(records),
                               std::make_shared<mt::Resource>(),
                               mti::InstrumentationScope{.name = name, .version = "1"}};
}

/// Encodes a batch as its scope's name followed by ';', so a joined request
/// reads as the names of its batches, in order. The calls numbered in
/// `empty_calls` (from 1) return an empty payload, as an encoder that could
/// not allocate its arena does.
class NameEncoder final : public mti::ILogEncoder
{
public:
    std::set<std::size_t> empty_calls;

    [[nodiscard]] mti::EncodedPayload Encode(const mti::LogBatchHandle& batch) override
    {
        if (empty_calls.contains(++m_calls))
        {
            return {};
        }
        const std::string text = batch.Scope().name + ";";
        auto bytes = std::make_unique<std::byte[]>(text.size());
        std::memcpy(bytes.get(), text.data(), text.size());
        return mti::EncodedPayload{std::move(bytes), text.size()};
    }

private:
    std::size_t m_calls = 0;
};

using mtmk::ScriptedWireCodec;
using Names = std::vector<std::string>;

/// Hold the worker in a first request ("first;"), queue @p names behind it,
/// then let it go: they are drained together.
void QueueBehindAHeldRequest(mte::OtlpLogExporter& exporter,
                             ScriptedWireCodec& codec,
                             const Names& names,
                             std::size_t records = 1)
{
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    for (const auto& name : names)
    {
        ASSERT_EQ(exporter.Export(NamedBatch(name, records)), mti::ExportResult::Success);
    }
    codec.Release();
}

}  // namespace

TEST(OtlpLogExporterTest, OneDrainOfManyResourcesIsOneRequestInQueueOrder)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    cfg.max_request_bytes = 8;  // both caps met exactly, neither passed
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "a", "c"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;a;c;"}));
    EXPECT_EQ(sink.batches_sent, 5U) << "counted once per batch, as before joining";
}

TEST(OtlpLogExporterTest, ADrainOverTheRecordCapIsSeveralRequestsOneAfterAnother)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};
    // One stream's batches, spread over the requests, keep their order.
    QueueBehindAHeldRequest(exporter, codec, {"s1", "s2", "s3", "s4", "s5"}, 2);
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "s1;s2;", "s3;s4;", "s5;"}));
    EXPECT_EQ(codec.MaxInFlight(), 1U) << "never two requests at once";
}

TEST(OtlpLogExporterTest, ADrainOverTheByteCapIsSeveralRequests)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_request_bytes = 6;  // "aa;bb;" fits, a third does not
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};
    QueueBehindAHeldRequest(exporter, codec, {"aa", "bb", "cc"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "aa;bb;", "cc;"}));
}

TEST(OtlpLogExporterTest, ABatchOverEitherCapGoesAloneAndWhole)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 4;
    cfg.max_request_bytes = 6;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    ASSERT_EQ(exporter.Export(NamedBatch("a")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("over-the-bytes")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("b")), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("n", 5)), mti::ExportResult::Success);
    ASSERT_EQ(exporter.Export(NamedBatch("c")), mti::ExportResult::Success);
    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "over-the-bytes;", "b;", "n;", "c;"}));
}

// A retried request is resolved before the next is sent, so the order on the
// wire stays the queue's; and it is retried whole, counted once per batch.
TEST(OtlpLogExporterTest, ARetriedRequestIsResolvedWholeBeforeTheNextIsSent)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "a;b;", "c;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 2U);
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

// A request that fails for good is not sent again later, and the requests
// behind it, one stream's, still go in order.
TEST(OtlpLogExporterTest, AJoinedRequestWhoseRetriesRunOutLeavesTheRestInOrder)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure(), RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    cfg.retry_policy = ZeroDelayRetry(2);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"s1", "s2", "s3", "s4", "s5"});
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "s1;s2;", "s1;s2;", "s3;s4;", "s5;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 2U)
        << "counted once per batch";
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 2U);
}

TEST(OtlpLogExporterTest, AJoinedRequestRefusedIsNotRetriedAndTheRestOfTheDrainGoes)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, NonRetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 2;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    EXPECT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Failed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "c;"}));
    EXPECT_EQ(DropCount(sink, mt::DropReason::NonRetryableFailure), 2U);
    EXPECT_EQ(sink.batches_sent, 2U);
    EXPECT_EQ(sink.batches_failed, 2U);
}

// ---------------------------------------------------------------------------
// An encode that failed (an empty payload). Joined, the batch would vanish
// from the request and still be counted as delivered with it.
// ---------------------------------------------------------------------------

TEST(OtlpLogExporterTest, ABatchThatEncodedToNothingIsNotJoined)
{
    NameEncoder encoder;
    encoder.empty_calls = {3};  // "first", "a", then "b"
    ScriptedWireCodec codec;
    codec.hold_first = true;
    // As ExportTransportCodec answers an empty payload: retryable.
    codec.script = {
        mti::WireResult{.success = true}, mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c", "d"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "", "b;", "c;d;"}))
        << "alone, then re-encoded by its retry, in order";
    EXPECT_EQ(sink.batches_sent, 5U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryableFailureRecovered), 1U);
}

TEST(OtlpLogExporterTest, ARetryThatLosesABatchToTheEncoderIsNotSentWithoutIt)
{
    NameEncoder encoder;
    encoder.empty_calls = {5};  // "first", "a", "b", then the retry's "a", "b"
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b"});
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "a;b;"})) << "never \"a;\" alone";
    EXPECT_EQ(sink.batches_sent, 3U);
}

// ---------------------------------------------------------------------------
// The drain's deadline and Shutdown
// ---------------------------------------------------------------------------

namespace
{

/// A collector that is down until @p outage of fake time has passed, then
/// accepts. Every attempt made while it is down moves the clock on by
/// `kAttemptTakes`, and really takes longer than `kShortDeadline`, so requests
/// that shared a drain's deadline would run out of it.
class OutageCodec final : public mti::IWireCodec
{
public:
    static constexpr auto kAttemptTakes = std::chrono::seconds(2);
    static constexpr auto kShortDeadline = std::chrono::milliseconds(1);

    OutageCodec(mtmk::FakeSteadyClock& clock, std::chrono::seconds outage)
        : m_clock(&clock), m_up_at(clock.Now() + outage)
    {
    }

    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    [[nodiscard]] mti::WireResult Send(mti::EncodedPayload&& /*payload*/,
                                       std::chrono::milliseconds /*deadline*/) override
    {
        if (m_clock->Now() >= m_up_at)
        {
            return mti::WireResult{.success = true};
        }
        m_clock->Advance(kAttemptTakes);
        std::this_thread::sleep_for(2 * kShortDeadline);
        return RetryableFailure();
    }

private:
    mtmk::FakeSteadyClock* m_clock;
    mti::TimePointSteady m_up_at;
};

/// Full batches lost of 100 queued, one request each, when the collector
/// comes back after @p outage. Five attempts of 2 s are 10 s a request.
std::uint64_t BatchesLostToAnOutageOf(std::chrono::seconds outage)
{
    constexpr std::size_t kBatches = 100;
    NameEncoder encoder;
    mtmk::FakeSteadyClock clock;
    OutageCodec codec{clock, outage};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.export_deadline = OutageCodec::kShortDeadline;
    cfg.retry_policy = ZeroDelayRetry(5);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink, &clock};
    for (std::size_t i = 0; i < kBatches; ++i)
    {
        EXPECT_EQ(exporter.Export(NamedBatch("s", mte::kDefaultMaxRecordsPerRequest)),
                  mti::ExportResult::Success);
    }
    (void)exporter.ForceFlush(std::chrono::seconds(30));
    EXPECT_EQ(sink.batches_sent + sink.batches_failed, kBatches);
    return sink.batches_failed;
}

}  // namespace

// Every request has its own deadline and retries, so an outage costs only the
// requests whose retries it outlasted, not the backlog behind them (ICP 0056).
TEST(OtlpLogExporterTest, AnOutageCostsOnlyTheRequestsWhoseRetriesItOutlasted)
{
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(20)), 2U);
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(30)), 3U);
    EXPECT_EQ(BatchesLostToAnOutageOf(std::chrono::seconds(100)), 10U);
}

// A retry that got through after more than one export_deadline does not cost
// the rest of the drain.
TEST(OtlpLogExporterTest, ARequestDeliveredLateStillLetsTheRestOfTheDrainGo)
{
    constexpr auto kDeadline = std::chrono::milliseconds(200);
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.slow_send = 2;  // "a", attempt 0
    codec.slow_for = kDeadline + std::chrono::milliseconds(150);
    codec.script = {mti::WireResult{.success = true}, RetryableFailure()};
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.export_deadline = kDeadline;
    cfg.retry_policy = ZeroDelayRetry(3);
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
    EXPECT_EQ(exporter.ForceFlush(std::chrono::seconds(10)), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;", "a;", "b;", "c;"}));
    EXPECT_EQ(sink.batches_sent, 4U);
    EXPECT_EQ(sink.batches_failed, 0U);
}

// Shutdown against a never-answering collector, with many leaves queued: the
// request in flight is cancelled (the application transport's hook) and no
// further request of the drain is sent, so Shutdown keeps to its timeout.
TEST(OtlpLogExporterTest, ShutdownAgainstABlackholedCollectorKeepsToItsTimeout)
{
    constexpr auto kTimeout = std::chrono::milliseconds(300);
    constexpr std::size_t kLeaves = 1000;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.blackhole = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.export_deadline = std::chrono::seconds(5);
    cfg.retry_policy = ZeroDelayRetry(1);
    cfg.on_shutdown_timeout = [&codec] { codec.Cancel(); };
    {
        mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
        for (std::size_t i = 0; i < kLeaves; ++i)
        {
            (void)exporter.Export(NamedBatch("leaf" + std::to_string(i)));
        }
        ASSERT_TRUE(codec.WaitForSends(1));
        const auto start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.Shutdown(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - start,
                  kTimeout + std::chrono::milliseconds(500));
    }  // Join the late worker before reading its final accounting.
    EXPECT_EQ(codec.Sent().size(), 1U) << "nothing sent after the shutdown timeout";
    EXPECT_EQ(sink.batches_failed, kLeaves) << "and every batch accounted for";
}

// The same with no hook to cancel the request in flight (HTTP, gRPC): it ends
// as the collector answers, and the rest of the drain is not sent.
TEST(OtlpLogExporterTest, ShutdownMidDrainSendsNoFurtherRequestOfIt)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    codec.hold_send = 2;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    {
        mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
        QueueBehindAHeldRequest(exporter, codec, {"a", "b", "c"});
        ASSERT_TRUE(codec.WaitForSends(2));
        auto shutdown =
            std::async(std::launch::async,
                       [&exporter] { return exporter.Shutdown(std::chrono::milliseconds(50)); });
        const auto result = shutdown.wait_for(std::chrono::seconds(1));
        codec.ReleaseHeld();
        EXPECT_EQ(result, std::future_status::ready);
        EXPECT_EQ(shutdown.get(), mt::Status::TimedOut);
    }  // The remaining two batches are accounted for after the timeout.
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;"}));
    EXPECT_EQ(sink.batches_sent, 2U);
    EXPECT_EQ(sink.batches_failed, 2U);
    EXPECT_EQ(DropCount(sink, mt::DropReason::RetryBudgetExhausted), 2U);
}

// A collector that hangs, no hook to cancel (HTTP, gRPC), and a full queue:
// both waits end by their own timeouts, and once Shutdown's has, the request in
// flight is the last one sent.
TEST(OtlpLogExporterTest, AHangingCollectorAndAFullQueueHoldNeitherForceFlushNorShutdown)
{
    constexpr std::size_t kQueued = 1000;
    constexpr auto kTimeout = std::chrono::milliseconds(50);
    constexpr auto kBound = kTimeout + std::chrono::milliseconds(500);
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.blackhole = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_records_per_request = 1;
    cfg.max_queued_records = kQueued;
    cfg.export_deadline = std::chrono::seconds(2);
    {
        mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
        ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
        ASSERT_TRUE(codec.WaitForSends(1));
        for (std::size_t i = 0; i < kQueued; ++i)
        {
            ASSERT_EQ(exporter.Export(NamedBatch("leaf")), mti::ExportResult::Success);
        }
        ASSERT_EQ(exporter.Export(NamedBatch("over")), mti::ExportResult::Dropped);

        const auto flush_start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.ForceFlush(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - flush_start, kBound);

        const auto shutdown_start = std::chrono::steady_clock::now();
        EXPECT_EQ(exporter.Shutdown(kTimeout), mt::Status::TimedOut);
        EXPECT_LT(std::chrono::steady_clock::now() - shutdown_start, kBound);
    }  // Join the late worker before reading its final accounting.
    EXPECT_EQ(codec.Sent().size(), 1U) << "nothing sent after the shutdown timeout";
    EXPECT_EQ(sink.batches_failed, kQueued + 1);
}

// The same with a collector that refuses at once: Shutdown ends the backoff,
// each queued request gets its one attempt, and every batch is counted.
TEST(OtlpLogExporterTest, ShutdownWithAFullQueueAndAnUnreachableCollectorIsBounded)
{
    constexpr std::size_t kQueued = 1000;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.fallback = RetryableFailure();
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;  // the default policy: 1 s to the first retry
    cfg.max_records_per_request = 1;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));
    for (std::size_t i = 0; i < kQueued; ++i)
    {
        ASSERT_EQ(exporter.Export(NamedBatch("leaf")), mti::ExportResult::Success);
    }
    EXPECT_EQ(exporter.Shutdown(std::chrono::seconds(5)), mt::Status::Failed);
    EXPECT_EQ(codec.Sent().size(), kQueued + 1) << "one attempt each, no retry";
    EXPECT_EQ(sink.batches_failed, kQueued + 1);
}

// ---------------------------------------------------------------------------
// The queue's record budget (as #345 for spans)
// ---------------------------------------------------------------------------

TEST(OtlpLogExporterTest, TheQueueIsBoundedInRecordsAndLaterBatchesAreDroppedInRecords)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_queued_records = 10;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1)) << "drained, so its record no longer counts";

    EXPECT_EQ(exporter.Export(NamedBatch("a", 4)), mti::ExportResult::Success);
    EXPECT_EQ(exporter.Export(NamedBatch("b", 6)), mti::ExportResult::Success) << "the cap itself";
    EXPECT_EQ(exporter.Export(NamedBatch("c", 1)), mti::ExportResult::Dropped);
    EXPECT_EQ(exporter.Export(NamedBatch("d", 3)), mti::ExportResult::Dropped);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 4U);

    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.Export(NamedBatch("e", 10)), mti::ExportResult::Success)
        << "a drain frees the whole budget";
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(codec.Sent(), (Names{"first;", "a;b;", "e;"}));
}

// SetBatchOptions can raise the processor's batches past the budget, which is
// fixed at build time: they must not all be refused.
TEST(OtlpLogExporterTest, ABatchLargerThanTheBudgetIsAcceptedIntoAnEmptyQueue)
{
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporterConfig cfg;
    cfg.max_queued_records = 10;
    mte::OtlpLogExporter exporter{&encoder, &codec, cfg, &sink};
    ASSERT_EQ(exporter.Export(NamedBatch("first")), mti::ExportResult::Success);
    ASSERT_TRUE(codec.WaitForSends(1));

    EXPECT_EQ(exporter.Export(NamedBatch("huge", 11)), mti::ExportResult::Success);
    EXPECT_EQ(exporter.Export(NamedBatch("a", 1)), mti::ExportResult::Dropped);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 1U);
    codec.Release();
    ASSERT_EQ(exporter.ForceFlush(kFlushTimeout), mt::Status::Completed);
}

// The case leaf logs bring: one processor drain of 512 records from 512
// leaves, handed over while a request is in flight. The former bound of 256
// batches dropped half of it.
TEST(OtlpLogExporterTest, ADrainOf512SingleRecordBatchesIsQueuedWholeAndSentAsOneRequest)
{
    constexpr std::size_t kLeaves = 512;
    NameEncoder encoder;
    ScriptedWireCodec codec;
    codec.hold_first = true;
    mtmk::FakeDiagnosticsSink sink;
    mte::OtlpLogExporter exporter{&encoder, &codec, {}, &sink};
    Names names;
    std::string joined;
    for (std::size_t i = 0; i < kLeaves; ++i)
    {
        names.push_back("leaf" + std::to_string(i));
        joined += names.back() + ";";
    }
    QueueBehindAHeldRequest(exporter, codec, names);
    ASSERT_EQ(exporter.ForceFlush(kSustainedFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(DropCount(sink, mt::DropReason::QueueFull), 0U);
    EXPECT_EQ(sink.batches_sent, kLeaves + 1);
    EXPECT_EQ(codec.Sent(), (Names{"first;", joined}));
}

TEST(OtlpLogExporterTest, TheRecordBudgetIs256FullBatchesAndSaturates)
{
    EXPECT_EQ(mte::QueuedRecordBudget(512), 131072U);
    EXPECT_EQ(mte::QueuedRecordBudget(1), 256U);
    constexpr auto kMax = std::numeric_limits<std::size_t>::max();
    EXPECT_EQ(mte::QueuedRecordBudget(kMax), kMax);
}
