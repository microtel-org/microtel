// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Every Span method is noexcept (docs/error-model.md §2.2, LOCKED) and every
// one of them grows a std::string or std::vector. An allocation failure inside
// a noexcept frame calls std::terminate -- so a telemetry library could take
// the host process down at exactly the moment the host was already out of
// memory. §2.2 requires dropping the field and returning silently instead.
//
// The only honest way to test that is to actually make allocation fail, so
// these tests replace global operator new with one that throws on demand. That
// is process-wide, hence a dedicated binary: enabling the failure switch while
// gtest itself allocates would abort the run.

#include "microtel/attribute.hpp"
#include "microtel/context.hpp"
#include "microtel/error.hpp"
#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_batch.hpp"
#include "microtel/internal/log_exporter.hpp"
#include "microtel/internal/metric_batch.hpp"
#include "microtel/internal/sampler.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sampler.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/span.hpp"
#include "microtel/status.hpp"
#include "microtel/trace.hpp"

#include "mocks/mock_exporter.hpp"
#include "mocks/mock_sampler.hpp"
#include "mocks/mock_span_processor.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/diagnostics_counters.hpp"
#ifdef MICROTEL_WITH_CONCENTRATOR
#include "sdk/leaf_metrics_queue.hpp"
#include "sdk/leaf_metrics_sink.hpp"
#include "sdk/leaf_receiver.hpp"
#include "wire/encoder/otlp_encoder.hpp"
#include "wire/encoder/otlp_logs_decoder.hpp"
#include "wire/encoder/otlp_metrics_decoder.hpp"
#include "wire/encoder/otlp_trace_decoder.hpp"
#endif
#include "sdk/noop_span.hpp"
#include "sdk/sdk_span.hpp"
#include "sdk/sdk_tracer.hpp"
#include "sdk/simple_span_processor.hpp"
#include "transport/epoll_reactor.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace
{

// Armed only around the exact call under test.
// A replaced global operator new has nowhere else to read its switch from.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> g_fail_allocations{false};

// Allocations left to succeed before exactly one fails; negative when off.
// For a call that makes several, to fail each in turn.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<int> g_allocations_before_failure{-1};

bool ShouldFailAllocation() noexcept
{
    return g_fail_allocations.load(std::memory_order_acquire) ||
           (g_allocations_before_failure.load(std::memory_order_acquire) >= 0 &&
            g_allocations_before_failure.fetch_sub(1, std::memory_order_acq_rel) == 0);
}

struct ScopedAllocFailure
{
    ScopedAllocFailure() noexcept
    {
        g_fail_allocations.store(true, std::memory_order_release);
    }
    ~ScopedAllocFailure() noexcept
    {
        g_fail_allocations.store(false, std::memory_order_release);
    }
    ScopedAllocFailure(const ScopedAllocFailure&) = delete;
    ScopedAllocFailure& operator=(const ScopedAllocFailure&) = delete;
    ScopedAllocFailure(ScopedAllocFailure&&) = delete;
    ScopedAllocFailure& operator=(ScopedAllocFailure&&) = delete;
};


}  // namespace

// Replacing global operator new is legal and is the only way to drive the
// allocation-failure path deterministically.
//
// The nothrow forms must be replaced too: SdkTracer::StartSpan allocates with
// `new (std::nothrow)`, so leaving it on the real allocator while delete goes
// through free() is an alloc/dealloc mismatch. ASan catches exactly that.
// NOLINTBEGIN(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)
void* operator new(std::size_t size)
{
    if (ShouldFailAllocation())
    {
        throw std::bad_alloc{};
    }
    // The pointee cannot be const: this is an allocator handing back
    // writable storage.
    // NOLINTNEXTLINE(misc-const-correctness)
    if (void* const allocated = std::malloc(size); allocated != nullptr)
    {
        return allocated;
    }
    throw std::bad_alloc{};
}

void* operator new(std::size_t size, const std::nothrow_t& /*tag*/) noexcept
{
    if (ShouldFailAllocation())
    {
        return nullptr;
    }
    return std::malloc(size);
}

void* operator new[](std::size_t size)
{
    return ::operator new(size);
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept
{
    return ::operator new(size, tag);
}

void operator delete(void* p) noexcept
{
    std::free(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}

void operator delete(void* p, const std::nothrow_t& /*tag*/) noexcept
{
    std::free(p);
}

void operator delete[](void* p) noexcept
{
    std::free(p);
}

void operator delete[](void* p, std::size_t /*size*/) noexcept
{
    std::free(p);
}

void operator delete[](void* p, const std::nothrow_t& /*tag*/) noexcept
{
    std::free(p);
}
// NOLINTEND(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)

namespace
{

namespace mt = microtel;
namespace mti = microtel::internal;
namespace mts = microtel::sdk;
namespace mtmk = microtel::testing;

// A long value forces a heap allocation rather than a small-string one.
std::string LongValue()
{
    // A braced list here selects initializer_list<char>, not the
    // (count, char) constructor.
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::string(512, 'x');
}

std::unique_ptr<mts::SdkSpan> MakeSpan(mtmk::MockSpanProcessor& processor)
{
    return std::make_unique<mts::SdkSpan>(mt::SpanContext{},
                                          mt::SpanContext{},
                                          "span",
                                          mt::SpanKind::Internal,
                                          std::chrono::system_clock::time_point{},
                                          &processor,
                                          std::make_shared<mt::Resource>(),
                                          mti::InstrumentationScope{.name = "s", .version = "1"},
                                          mt::SpanLimitOptions{});
}

// Each of these would have called std::terminate before the fix. Surviving the
// call *is* the assertion; the process being alive to run EXPECT is the proof.

TEST(NoexceptAllocFailureTest, SetAttributeSurvivesAllocationFailure)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    const std::string key = LongValue();

    {
        const ScopedAllocFailure fail;
        span->SetAttribute(key, mt::AttributeValue{true});
    }
    SUCCEED();
}

TEST(NoexceptAllocFailureTest, AddEventSurvivesAllocationFailure)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    const std::string name = LongValue();

    {
        const ScopedAllocFailure fail;
        span->AddEvent(name, {}, std::chrono::system_clock::time_point{});
    }
    SUCCEED();
}

TEST(NoexceptAllocFailureTest, AddLinkSurvivesAllocationFailure)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    const std::vector<mt::KeyValue> attrs{{.key = "k", .value = mt::AttributeValue{true}}};

    {
        const ScopedAllocFailure fail;
        span->AddLink(mt::SpanContext{}, mt::AttributeSpan{attrs});
    }
    SUCCEED();
}

TEST(NoexceptAllocFailureTest, SetStatusSurvivesAllocationFailure)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    const std::string description = LongValue();

    {
        const ScopedAllocFailure fail;
        span->SetStatus(mt::StatusCode::Error, description);
    }
    SUCCEED();
}

TEST(NoexceptAllocFailureTest, UpdateNameSurvivesAllocationFailure)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    const std::string name = LongValue();

    {
        const ScopedAllocFailure fail;
        span->UpdateName(name);
    }
    SUCCEED();
}

// The span stays usable afterwards: a dropped field must not corrupt it.
TEST(NoexceptAllocFailureTest, SpanRemainsUsableAfterADroppedField)
{
    mtmk::MockSpanProcessor processor;
    auto span = MakeSpan(processor);
    // Built before arming: constructing it inside the scope would throw in the
    // test body rather than inside the noexcept method under test.
    const std::string key = LongValue();

    {
        const ScopedAllocFailure fail;
        span->SetAttribute(key, mt::AttributeValue{true});
    }

    span->SetAttribute("recovered", mt::AttributeValue{true});
    span->End();
    EXPECT_EQ(processor.on_end_call_count, 1);
}


// The same defect in two more noexcept frames, found by the same audit.

TEST(NoexceptAllocFailureTest, SimpleSpanProcessorOnEndSurvivesAllocationFailure)
{
    mtmk::MockExporter exporter;
    mti::SimpleSpanProcessor processor{&exporter, std::make_shared<mt::Resource>()};
    mti::SpanRecord record;
    const mti::InstrumentationScope scope{.name = "s", .version = "1"};

    {
        const ScopedAllocFailure fail;
        processor.OnEnd(std::move(record), scope);
    }
    SUCCEED();
}

TEST(NoexceptAllocFailureTest, DiagnosticsSnapshotSurvivesAllocationFailure)
{
    mts::DiagnosticsCounters counters;
    // A long message so the stored string is heap-allocated and its copy in
    // Snapshot() has to allocate.
    counters.RecordBatchFailed(
        mt::Error{.kind = mt::Error::Kind::Network, .message = std::string(200, 'e')});

    {
        const ScopedAllocFailure fail;
        const auto snap = counters.Snapshot();
        // Counters still readable; only the message is sacrificed.
        EXPECT_EQ(snap.batches_failed, 1U);
    }
    SUCCEED();
}


// EpollReactor::Create is noexcept, returns Expected, and allocates with a
// bare `new`. Its guard used to catch only std::bad_alloc; the frame is
// noexcept, so anything else escaping terminated the process. This drives the
// allocation failure for real -- unlike the exporters' Export(), where a fresh
// deque already has a block and push_back does not allocate, so an
// alloc-failure test there passes without exercising the guard at all.
TEST(NoexceptAllocFailureTest, ReactorCreateReportsAllocationFailure)
{
    microtel::Expected<std::unique_ptr<microtel::transport::EpollReactor>, mt::Error> result =
        microtel::transport::EpollReactor::Create();
    ASSERT_TRUE(result.has_value()) << "unarmed Create must succeed";

    {
        const ScopedAllocFailure fail;
        result = microtel::transport::EpollReactor::Create();
    }

    // Reported as an error rather than terminating the process.
    EXPECT_FALSE(result.has_value());
}

// `ISampler::TrySetRatio` is noexcept and its last step allocates — a fresh
// rendering of the description, pushed onto the append-only store
// (`src/sdk/sampler_description.hpp`). An allocation failure there must not
// terminate the process, and must not be reported as a failed retune: the
// threshold has already moved, so the only thing lost is one revision of a
// diagnostic string (ICP 0026 §5).
TEST(NoexceptAllocFailureTest, SamplerRetuneSurvivesDescriptionAllocationFailure)
{
    const mt::SamplerHandle handle = mt::MakeTraceIdRatioSampler(0.0);
    ASSERT_NE(handle.Get(), nullptr);

    bool applied = false;
    {
        const ScopedAllocFailure fail;
        applied = handle.Get()->TrySetRatio(1.0);
    }

    // Reported as applied, because it was: the ratio is live even though its
    // rendering could not be allocated.
    EXPECT_TRUE(applied);
    EXPECT_EQ(handle.Get()->ShouldSample(mt::internal::SamplingContext{}).decision,
              mt::internal::SamplingDecision::RecordAndSample);
    // The previous description is still readable — the store never mutates or
    // frees what it has already handed out, failure or not.
    EXPECT_FALSE(handle.Get()->Description().empty());
}

TEST(NoexceptAllocFailureTest, CompositeSamplerRetuneSurvivesAllocationFailure)
{
    // The composite path allocates twice: the root's rendering and its own.
    const mt::SamplerHandle handle = mt::MakeParentBasedSampler(mt::MakeTraceIdRatioSampler(0.0));
    ASSERT_NE(handle.Get(), nullptr);

    bool applied = false;
    {
        const ScopedAllocFailure fail;
        applied = handle.Get()->TrySetRatio(1.0);
    }

    EXPECT_TRUE(applied);
    EXPECT_FALSE(handle.Get()->Description().empty());
}

// The span is lost, but its context is not: a child stays in the trace. The
// sampled flag is off, since nothing was recorded.
TEST(NoexceptAllocFailureTest, StartSpanThatCannotAllocateStillHasAContext)
{
    mtmk::MockSpanProcessor processor;
    const mt::SamplerHandle sampler = mt::MakeAlwaysOnSampler();
    mts::SdkTracer tracer{
        sampler.Get(), &processor, nullptr, {.name = "s", .version = "1"}, mt::SpanLimitOptions{}};
    mt::SpanHandle span;
    {
        const ScopedAllocFailure fail;
        span = tracer.StartSpan("op");
    }

    ASSERT_NE(span, nullptr);
    EXPECT_FALSE(span->IsSampled());
    EXPECT_TRUE(span->GetContext().IsValid());
    EXPECT_FALSE(span->GetContext().trace_flags.IsSampled());
}

TEST(NoexceptAllocFailureTest, StartAsCurrentSpanThatCannotAllocateInstallsAnUnsampledContext)
{
    mtmk::MockSpanProcessor processor;
    const mt::SamplerHandle sampler = mt::MakeAlwaysOnSampler();
    mts::SdkTracer tracer{
        sampler.Get(), &processor, nullptr, {.name = "s", .version = "1"}, mt::SpanLimitOptions{}};
    mt::SpanContext installed;
    mt::SpanContext own;
    {
        const ScopedAllocFailure fail;
        const auto scope = tracer.StartAsCurrentSpan("op");
        installed = mt::CurrentContext().active_span_context;
        own = scope->GetContext();
    }

    EXPECT_TRUE(installed.IsValid());
    EXPECT_FALSE(installed.trace_flags.IsSampled());
    EXPECT_FALSE(own.trace_flags.IsSampled());
    EXPECT_EQ(installed.span_id.AsBytes(), own.span_id.AsBytes());
}

/// Uses a span at process exit, after the SDK's own statics are gone: this file
/// is initialised before the SDK it links, so it is destroyed after it.
struct UseSpanAtExit
{
    mt::SpanHandle span;

    UseSpanAtExit() = default;
    ~UseSpanAtExit()
    {
        if (span != nullptr && !span->IsSampled() && !span->GetContext().IsValid())
        {
            span->End();
            std::ignore = std::fputs("used at exit\n", stderr);
        }
    }
    UseSpanAtExit(const UseSpanAtExit&) = delete;
    UseSpanAtExit& operator=(const UseSpanAtExit&) = delete;
    UseSpanAtExit(UseSpanAtExit&&) = delete;
    UseSpanAtExit& operator=(UseSpanAtExit&&) = delete;
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
UseSpanAtExit g_at_exit;

[[noreturn]] void ExitWithTheSharedEmptySpan()
{
    mtmk::MockSpanProcessor processor;
    const mt::SamplerHandle sampler = mt::MakeAlwaysOffSampler();
    mts::SdkTracer tracer{
        sampler.Get(), &processor, nullptr, {.name = "s", .version = "1"}, mt::SpanLimitOptions{}};
    std::vector<mt::SpanHandle> live(mts::kUnsampledSpanCapacity);
    for (mt::SpanHandle& span : live)
    {
        span = tracer.StartSpan("op");
    }
    {
        const ScopedAllocFailure fail;
        g_at_exit.span = tracer.StartSpan("over");
    }
    std::exit(0);
}

// The pool is full and an unsampled span cannot be allocated either (ICP 0058).
// What is left is one shared span without a context, which is never destroyed.
TEST(NoexceptAllocFailureDeathTest, AnUnsampledSpanWithNowhereToLiveIsEmptyButUsable)
{
    EXPECT_EXIT(ExitWithTheSharedEmptySpan(), testing::ExitedWithCode(0), "used at exit");
}

// The log processor. Its enqueue, on the caller's thread (docs/error-model.md
// §2.2), and its worker (§5.1) both allocate in noexcept frames. A record lost
// to it is counted once, as `queue_full`: there was no room for it.

// Counts what it is given and allocates nothing, so that a failure injected
// into a drain is the processor's.
class CountingLogExporter : public mti::ILogExporter
{
public:
    std::atomic<std::uint64_t> records{0};

    mti::ExportResult Export(mti::LogBatchHandle&& batch) noexcept override
    {
        const mti::LogBatchHandle taken = std::move(batch);
        records += taken.Records().size();
        return mti::ExportResult::Success;
    }
    [[nodiscard]] mt::Status ForceFlush(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return mt::Status::Completed;
    }
    [[nodiscard]] mt::Status Shutdown(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return mt::Status::Completed;
    }
};

constexpr auto kFlushTimeout = std::chrono::seconds(5);

mt::BatchOptions IdleWorkerOptions(std::uint32_t max_queue_size)
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_queue_size = max_queue_size;
    opts.drop_policy = mt::DropPolicy::DropOldest;
    return opts;
}

std::uint64_t QueueFullCount(const mts::DiagnosticsCounters& counters)
{
    return counters.Snapshot().drop_counters.at(
        static_cast<std::size_t>(mt::DropReason::QueueFull));
}

#ifdef MICROTEL_WITH_CONCENTRATOR

/// A logs request of one record under @p resource.
std::vector<std::byte> EncodedLog(std::vector<mt::KeyValue> resource)
{
    mt::LogRecord record;
    record.body = std::string{"x"};
    record.observed_time = std::chrono::system_clock::time_point{std::chrono::seconds{1}};
    // A scope name too long to be inline, so that queueing the record
    // allocates.
    mt::wire::OtlpEncoder encoder;
    const auto encoded = encoder.Encode(
        mti::LogBatchHandle{std::vector<mt::LogRecord>{record},
                            std::make_shared<const mt::Resource>(std::move(resource)),
                            mti::InstrumentationScope{.name = LongValue(), .version = "1"}});
    return {encoded.Bytes().begin(), encoded.Bytes().end()};
}

/// One leaf's logs payload of one record, over its Resource budget by one
/// attribute.
///
/// Every string value is short enough to be stored inline. Copying an
/// `AttributeValue` whose copy throws is undefined in libstdc++ (13 to 16):
/// its variant counts these alternatives as never valueless, so it destroys the
/// one it never built. That is the library's fault, and not what is tested.
std::vector<std::byte> OneLogPayload()
{
    return EncodedLog({{.key = "microtel.leaf.proto", .value = std::int64_t{2}},
                       {.key = "microtel.leaf.signal", .value = std::int64_t{2}},
                       {.key = "microtel.leaf.seq", .value = std::int64_t{1}},
                       {.key = "microtel.leaf.time_mode", .value = std::int64_t{0}},
                       {.key = "microtel.leaf.boot_id", .value = std::int64_t{1}},
                       {.key = "over", .value = std::string{"twelve bytes"}}});
}

/// A full node's: two ResourceLogs of one record, each over the budget and
/// declaring an id that is not the sender's.
std::vector<std::byte> TwoNodeLogsPayload()
{
    std::vector<std::byte> payload;
    for (const char* const id : {"other a", "other b"})
    {
        const auto one = EncodedLog({{.key = "device.id", .value = std::string{id}},
                                     {.key = "over", .value = std::string{"twelve bytes"}}});
        payload.insert(payload.end(), one.begin(), one.end());
    }
    return payload;
}

mts::LeafReceiverDeps LogsDeps(mts::BatchLogRecordProcessor& processor,
                               mts::DiagnosticsCounters& counters)
{
    mts::LeafReceiverDeps deps;
    deps.diagnostics = &counters;
    deps.logs_decoder = std::make_unique<mt::wire::OtlpLogsDecoder>();
    deps.log_processor = &processor;
    deps.batch_log_processor = &processor;
    return deps;
}

#endif

// The ring cannot grow: its first push allocates it, and a later one doubles it.
TEST(NoexceptAllocFailureTest, LogEnqueueCountsTheRecordTheQueueCannotGrowFor)
{
    constexpr std::uint64_t kFirstCapacity = 16;
    mts::DiagnosticsCounters counters;
    CountingLogExporter exporter;
    const auto leaf = std::make_shared<const mt::Resource>();
    mts::BatchLogRecordProcessor processor{
        &exporter, std::make_shared<const mt::Resource>(), IdleWorkerOptions(64), &counters};
    const mti::InstrumentationScope scope{.name = "s", .version = "1"};

    const auto enqueue_failing = [&]
    {
        const ScopedAllocFailure fail;
        return processor.Enqueue(mt::LogRecord{}, scope, leaf);
    };
    EXPECT_FALSE(enqueue_failing());
    EXPECT_EQ(leaf.use_count(), 1);
    EXPECT_EQ(QueueFullCount(counters), 1U);

    for (std::uint64_t i = 0; i < kFirstCapacity; ++i)
    {
        ASSERT_TRUE(processor.Enqueue(mt::LogRecord{}, scope, leaf));
    }
    EXPECT_FALSE(enqueue_failing());
    EXPECT_EQ(leaf.use_count(), 1 + static_cast<long>(kFirstCapacity));
    EXPECT_EQ(QueueFullCount(counters), 2U);

    // The queue is as it was, and still grows once there is memory.
    EXPECT_TRUE(processor.Enqueue(mt::LogRecord{}, scope, nullptr));
    EXPECT_EQ(processor.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.records, kFirstCapacity + 1);
    EXPECT_EQ(leaf.use_count(), 1);
}

#ifdef MICROTEL_WITH_CONCENTRATOR

// A leaf's logs payload, each of its allocations failed in turn. OutOfMemory
// means nothing was queued and the sequence number is still free: the same
// payload, handed in again, is accepted and not called a duplicate. A failure
// past that point costs the record at most, and never the Warn's payload.
TEST(NoexceptAllocFailureTest, ALogsPayloadThatRanOutOfMemoryMayBeHandedInAgain)
{
    const std::vector<std::byte> payload = OneLogPayload();
    const mt::IngestRequest request{.leaf_id = "can0:1",
                                    .payload = payload,
                                    .received_at = std::nullopt,
                                    .signal = mt::LeafSignal::Logs};
    mt::SetLogSink([](mt::LogLevel, std::string_view) {});
    int out_of_memory = 0;
    int record_lost = 0;
    int warned = 0;
    for (int n = 0;; ++n)
    {
        ASSERT_LT(n, 1000);
        mts::DiagnosticsCounters counters;
        CountingLogExporter exporter;
        mts::BatchLogRecordProcessor processor{
            &exporter, std::make_shared<const mt::Resource>(), IdleWorkerOptions(64), &counters};
        mt::LeafReceiverOptions options;
        options.max_leaf_resource_bytes = 48;  // so that the payload is warned about
        mts::SdkLeafReceiver receiver{options, LogsDeps(processor, counters)};

        g_allocations_before_failure.store(n, std::memory_order_release);
        const auto first = receiver.Ingest(request);
        const bool failed = g_allocations_before_failure.exchange(-1) < 0;
        if (!failed)
        {
            EXPECT_EQ(first.status, mt::IngestStatus::Accepted);
            break;
        }
        if (first.status == mt::IngestStatus::OutOfMemory)
        {
            ++out_of_memory;
            EXPECT_EQ(first.log_records_accepted + first.log_records_dropped, 0U) << n;
            EXPECT_EQ(receiver.Stats().payloads_out_of_memory, 1U) << n;
            const auto again = receiver.Ingest(request);
            EXPECT_EQ(again.status, mt::IngestStatus::Accepted) << n;
            EXPECT_EQ(again.log_records_accepted, 1U) << n;
        }
        else if (first.status == mt::IngestStatus::PartiallyAccepted)
        {
            ++record_lost;
            EXPECT_EQ(first.log_records_dropped, 1U) << n;
            EXPECT_EQ(QueueFullCount(counters), 1U) << n;
        }
        else
        {
            ++warned;
            EXPECT_EQ(first.status, mt::IngestStatus::Accepted) << n;
        }
        EXPECT_EQ(receiver.Stats().payloads_duplicate, 0U) << n;
    }
    mt::ResetLogSink();
    EXPECT_GT(out_of_memory, 0);
    EXPECT_GT(record_lost, 0);
    EXPECT_GT(warned, 0) << "the Warn's own line";
}

// A full node's, whose second Resource can fail after the first's: nothing of
// the payload is counted or queued.
TEST(NoexceptAllocFailureTest, AFullNodesLogsIngestOutOfMemoryCountsNothingElse)
{
    const std::vector<std::byte> payload = TwoNodeLogsPayload();
    const mt::IngestRequest request{.leaf_id = "node",
                                    .payload = payload,
                                    .received_at = std::nullopt,
                                    .signal = mt::LeafSignal::Logs};
    mt::SetLogSink([](mt::LogLevel, std::string_view) {});
    int out_of_memory = 0;
    bool failed = true;
    for (int n = 0; failed; ++n)
    {
        ASSERT_LT(n, 1000);
        mts::DiagnosticsCounters counters;
        CountingLogExporter exporter;
        mts::BatchLogRecordProcessor processor{
            &exporter, std::make_shared<const mt::Resource>(), IdleWorkerOptions(64), &counters};
        mt::LeafReceiverOptions options;
        options.default_time_mode = mt::LeafTimeMode::Unix;
        options.max_node_resource_bytes = 48;
        mts::SdkLeafReceiver receiver{options, LogsDeps(processor, counters)};

        g_allocations_before_failure.store(n, std::memory_order_release);
        const auto first = receiver.Ingest(request);
        failed = g_allocations_before_failure.exchange(-1) < 0;
        if (first.status != mt::IngestStatus::OutOfMemory)
        {
            continue;
        }
        ++out_of_memory;
        const auto stats = receiver.Stats();
        EXPECT_EQ(first.log_records_accepted + first.log_records_dropped +
                      stats.log_payloads_accepted + stats.leaf_id_conflicts +
                      stats.resource_attributes_dropped,
                  0U)
            << n;
        EXPECT_EQ(receiver.Ingest(request).log_records_accepted, 2U) << n;
        EXPECT_EQ(receiver.Stats().leaf_id_conflicts, 1U) << n;
        EXPECT_EQ(receiver.Stats().resource_attributes_dropped, 2U) << n;
    }
    mt::ResetLogSink();
    EXPECT_GT(out_of_memory, 10);
}

#endif

// The scope copy comes before the lock, so a record lost to it evicts nothing
// from a full DropOldest queue: one record lost, one counted.
TEST(NoexceptAllocFailureTest, LogEnqueueThatCannotCopyItsScopeEvictsNothing)
{
    mts::DiagnosticsCounters counters;
    CountingLogExporter exporter;
    const auto queued = std::make_shared<const mt::Resource>();
    const auto refused = std::make_shared<const mt::Resource>();
    mts::BatchLogRecordProcessor processor{
        &exporter, std::make_shared<const mt::Resource>(), IdleWorkerOptions(1), &counters};
    const mti::InstrumentationScope scope{.name = LongValue(), .version = "1"};
    ASSERT_TRUE(processor.Enqueue(mt::LogRecord{}, scope, queued));

    bool taken = true;
    {
        const ScopedAllocFailure fail;
        taken = processor.Enqueue(mt::LogRecord{}, scope, refused);
        processor.OnEmit(mt::LogRecord{}, scope);
    }

    EXPECT_FALSE(taken);
    EXPECT_EQ(refused.use_count(), 1);
    EXPECT_EQ(queued.use_count(), 2);
    EXPECT_EQ(QueueFullCount(counters), 2U);
    EXPECT_EQ(processor.ForceFlush(kFlushTimeout), mt::Status::Completed);
    EXPECT_EQ(exporter.records, 1U);
}

// Keeps the batches too, still without allocating.
class KeepingLogExporter final : public CountingLogExporter
{
public:
    static constexpr std::size_t kCapacity = 16;
    std::array<mti::LogBatchHandle, kCapacity> batches;
    std::size_t count = 0;

    mti::ExportResult Export(mti::LogBatchHandle&& batch) noexcept override
    {
        records += batch.Records().size();
        if (count < kCapacity)
        {
            batches.at(count) = std::move(batch);
        }
        ++count;
        return mti::ExportResult::Success;
    }
};

// A log processor with one drain's worth of leaf records to queue,
// each leaf under a scope of its own.
class LogDrain
{
public:
    // Past the group index's scan limit, so its hash map allocates too.
    static constexpr std::size_t kLeaves = 12;
    static constexpr std::uint64_t kRecords = 2 * kLeaves;

    LogDrain()
    {
        for (auto& leaf : m_leaves)
        {
            leaf = std::make_shared<const mt::Resource>();
        }
    }

    // Queue the records and flush, failing the drain's allocation number
    // `skip`, or none if negative.
    // Returns whether a failure was injected.
    bool Run(int skip)
    {
        for (std::uint64_t i = 0; i < kRecords; ++i)
        {
            const std::size_t leaf = i % kLeaves;
            EXPECT_TRUE(m_processor.Enqueue(mt::LogRecord{}, LeafScope(leaf), m_leaves.at(leaf)));
        }
        g_allocations_before_failure.store(skip, std::memory_order_release);
        const mt::Status flushed = m_processor.ForceFlush(kFlushTimeout);
        // Still armed if the drain made fewer allocations than that. Disarmed
        // before the check, which may allocate.
        const int left = g_allocations_before_failure.exchange(-1);
        EXPECT_EQ(flushed, mt::Status::Completed);
        return left < 0 && skip >= 0;
    }

    [[nodiscard]] std::uint64_t Exported() const
    {
        return m_exporter.records;
    }
    [[nodiscard]] std::uint64_t Dropped() const
    {
        return QueueFullCount(m_counters);
    }
    // Check that the drains so far exported one batch per leaf, in order, each
    // under its own Resource and scope: nothing of a failed drain is mixed in.
    void ExpectOneBatchPerLeaf() const
    {
        ASSERT_EQ(m_exporter.count, kLeaves);
        for (std::size_t i = 0; i < kLeaves; ++i)
        {
            const mti::LogBatchHandle& batch = m_exporter.batches.at(i);
            EXPECT_EQ(&batch.ResourceRef(), m_leaves.at(i).get()) << i;
            EXPECT_EQ(batch.Scope().name, LeafScope(i).name) << i;
            EXPECT_EQ(batch.Records().size(), kRecords / kLeaves) << i;
        }
    }
    // Whether every leaf's Resource is held by this object alone.
    [[nodiscard]] bool ResourcesReleased() const
    {
        return std::ranges::all_of(m_leaves,
                                   [](const auto& leaf) { return leaf.use_count() == 1; });
    }

private:
    // Past the small-string buffer, so a scope string left dangling by a
    // failed drain is freed memory, not a stale copy.
    static mti::InstrumentationScope LeafScope(std::size_t leaf)
    {
        return {.name = LongValue() + std::to_string(leaf), .version = "1"};
    }

    mts::DiagnosticsCounters m_counters;
    KeepingLogExporter m_exporter;
    std::array<std::shared_ptr<const mt::Resource>, kLeaves> m_leaves;
    mts::BatchLogRecordProcessor m_processor{
        &m_exporter, std::make_shared<const mt::Resource>(), IdleWorkerOptions(64), &m_counters};
};

// Fail each of a drain's allocations in turn. The drain's records are then
// counted, all of them and once, their Resources let go, and the worker goes
// on to the next drain.
TEST(NoexceptAllocFailureTest, LogWorkerSurvivesAnyAllocationFailureOfADrain)
{
    constexpr int kMaxAllocations = 1000;
    // The worker's first allocation is WaitAndCollect's batch, in the base it
    // shares with the span processor, which is not guarded: start past it.
    int skip = 1;
    for (; skip < kMaxAllocations; ++skip)
    {
        LogDrain drain;
        if (!drain.Run(skip))
        {
            break;  // past the last one
        }
        ASSERT_EQ(drain.Dropped(), LogDrain::kRecords) << skip;
        ASSERT_EQ(drain.Exported(), 0U) << skip;
        ASSERT_TRUE(drain.ResourcesReleased()) << skip;

        (void)drain.Run(-1);
        ASSERT_EQ(drain.Dropped(), LogDrain::kRecords) << skip;
        ASSERT_EQ(drain.Exported(), LogDrain::kRecords) << skip;
        drain.ExpectOneBatchPerLeaf();
    }
    // One vector per group at the least, so the loop did fail what it meant to.
    EXPECT_GT(skip, static_cast<int>(LogDrain::kLeaves));
    EXPECT_LT(skip, kMaxAllocations);
}

}  // namespace

#ifdef MICROTEL_WITH_CONCENTRATOR

// The leaf metrics queue's sink contract: a batch there is no memory for is
// not taken, its points counted as any other for which there was no room.
TEST(NoexceptAllocFailureTest, LeafMetricsQueueOfferCountsTheBatchItCannotHold)
{
    microtel::sdk::DiagnosticsCounters counters;
    microtel::sdk::LeafMetricsQueue queue{
        microtel::sdk::LeafMetricsQueueLimits{.max_points = 8, .max_leaves = 1}, &counters};
    microtel::sdk::LeafMetricsBatch batch;
    batch.leaf_id = "a";
    batch.points = 3;
    bool taken = true;
    {
        const ScopedAllocFailure fail;
        taken = queue.Offer(std::move(batch));
    }
    EXPECT_FALSE(taken);
    EXPECT_EQ(queue.Points(), 0U);
    EXPECT_EQ(counters.Snapshot().drop_counters.at(
                  static_cast<std::size_t>(microtel::DropReason::QueueFull)),
              3U);
}

// An eviction notice with no memory to remember the leaf still drops nothing
// it should not, and the queue keeps working.
TEST(NoexceptAllocFailureTest, LeafMetricsQueueDropLeafSurvivesAllocationFailure)
{
    microtel::sdk::LeafMetricsQueue queue{
        microtel::sdk::LeafMetricsQueueLimits{.max_points = 8, .max_leaves = 1}, nullptr};
    const microtel::sdk::EvictedLeaf evicted{.id = "a-leaf-id-too-long-for-sso", .incarnation = 1};
    {
        const ScopedAllocFailure fail;
        queue.DropLeaf(evicted);
    }
    microtel::sdk::LeafMetricsBatch batch;
    batch.leaf_id = "b";
    batch.incarnation = 1;
    batch.points = 1;
    EXPECT_TRUE(queue.Offer(std::move(batch)));
    EXPECT_EQ(queue.Points(), 1U);
}

// A drain with no memory for its handles takes nothing: the next one does.
TEST(NoexceptAllocFailureTest, LeafMetricsQueueDrainThatFailsLeavesTheQueueAsItWas)
{
    microtel::sdk::LeafMetricsQueue queue{
        microtel::sdk::LeafMetricsQueueLimits{.max_points = 8, .max_leaves = 1}, nullptr};
    microtel::sdk::LeafMetricsBatch batch;
    batch.leaf_id = "a";
    batch.points = 3;
    batch.scopes.resize(1);
    ASSERT_TRUE(queue.Offer(std::move(batch)));
    std::vector<microtel::internal::MetricBatchHandle> out;
    bool threw = false;
    {
        const ScopedAllocFailure fail;
        try
        {
            queue.DrainInto(out);
        }
        catch (const std::bad_alloc&)
        {
            threw = true;
        }
    }
    EXPECT_TRUE(threw);
    EXPECT_EQ(queue.Points(), 3U);
    queue.DrainInto(out);
    EXPECT_EQ(out.size(), 1U);
    EXPECT_EQ(queue.Points(), 0U);
}

/// Takes every batch and allocates nothing itself.
class CountingLeafSink : public mts::ILeafMetricsSink
{
public:
    std::uint32_t offers = 0;
    std::uint32_t points = 0;

    [[nodiscard]] bool Offer(mts::LeafMetricsBatch&& batch) noexcept override
    {
        const mts::LeafMetricsBatch taken = std::move(batch);
        ++offers;
        points += taken.points;
        return true;
    }

    void DropLeaf(const mts::EvictedLeaf& /*leaf*/) noexcept override {}
};

/// One ResourceMetrics with one point; @p header is a leaf's reserved keys.
std::vector<std::byte> OnePointRequest(const std::string& id, std::vector<mt::KeyValue> header)
{
    header.push_back({.key = "device.id", .value = id});
    header.push_back({.key = "long", .value = LongValue()});
    mti::MetricRecord metric{
        .name = "events",
        .description = "",
        .unit = "",
        .data = mti::SumData{.temporality = mti::AggregationTemporality::Cumulative,
                             .is_monotonic = true,
                             .points = {mti::NumberPoint{.value = std::int64_t{1}}}}};
    std::vector<mti::MetricRecord> metrics;
    metrics.push_back(std::move(metric));
    mt::wire::OtlpEncoder encoder;
    const auto payload = encoder.Encode(
        mti::MetricBatchHandle{std::move(metrics),
                               std::make_shared<const mt::Resource>(std::move(header)),
                               mti::InstrumentationScope{.name = "lib"}});
    return {payload.Bytes().begin(), payload.Bytes().end()};
}

/// A receiver with the real decoders. "node" is a full node.
struct LeafRig
{
    mtmk::MockSpanProcessor processor;
    mtmk::MockSampler sampler;
    mts::DiagnosticsCounters counters;
    CountingLeafSink sink;
    std::unique_ptr<mts::SdkLeafReceiver> receiver;

    LeafRig()
    {
        mt::LeafReceiverOptions options;
        options.leaves = {{"node", mt::LeafConfig{.time_mode = mt::LeafTimeMode::Unix}}};
        // Too small for the long attribute, so each resolution drops one.
        options.max_node_resource_bytes = 128;
        options.max_leaf_resource_bytes = 128;
        receiver = std::make_unique<mts::SdkLeafReceiver>(
            std::move(options),
            mts::LeafReceiverDeps{
                .owner = nullptr,
                .sampler = &sampler,
                .processor = &processor,
                .diagnostics = &counters,
                .decoder = std::make_unique<mt::wire::OtlpTraceDecoder>(),
                .metrics_decoder = std::make_unique<mt::wire::OtlpMetricsDecoder>(),
                .metrics_sink = &sink,
            });
    }

    mt::IngestResult Ingest(const char* id, const std::vector<std::byte>& payload) const
    {
        return receiver->Ingest(mt::IngestRequest{
            .leaf_id = id, .payload = payload, .signal = mt::LeafSignal::Metrics});
    }
};

/// Everything @p rig and @p r counted but `payloads_out_of_memory`, summed.
std::uint64_t CountedBesidesOutOfMemory(const LeafRig& rig, const mt::IngestResult& r)
{
    const auto stats = rig.receiver->Stats();
    return std::uint64_t{r.metric_points_accepted} + r.metric_points_dropped + rig.sink.offers +
           stats.payloads_accepted + stats.payloads_rejected + stats.leaf_reported_drops +
           stats.resource_attributes_dropped + stats.leaf_id_conflicts + stats.payloads_lost +
           stats.payloads_duplicate + stats.payloads_stale;
}

/// The payload was taken, and what the out-of-memory ones must not count is
/// counted.
void ExpectCounted(const LeafRig& rig, const mt::IngestResult& r, std::uint32_t points)
{
    EXPECT_EQ(r.metric_points_accepted, points);
    EXPECT_EQ(rig.receiver->Stats().leaf_id_conflicts, 1U);
    EXPECT_GT(rig.receiver->Stats().resource_attributes_dropped, 0U);
}

/// Hand @p payload in again after it ran out of memory: nothing of it was
/// kept, a leaf's seq included, so it is taken whole.
void ExpectTakenAgain(const LeafRig& rig,
                      const char* id,
                      const std::vector<std::byte>& payload,
                      std::uint32_t points)
{
    EXPECT_EQ(rig.Ingest(id, payload).status, mt::IngestStatus::Accepted);
    EXPECT_EQ(rig.sink.points, points);
}

/// Ingest @p payload with allocation number @p skip failing, then again.
/// @return false when the first made no such allocation.
bool FailOneAllocationOfIngest(int skip,
                               const char* id,
                               const std::vector<std::byte>& payload,
                               std::uint32_t points)
{
    const LeafRig rig;
    g_allocations_before_failure.store(skip, std::memory_order_release);
    const auto r = rig.Ingest(id, payload);
    const bool failed = g_allocations_before_failure.exchange(-1) < 0;
    if (!failed || r.status == mt::IngestStatus::Accepted)
    {
        // Accepted despite a failure: only the over-budget Warn was lost.
        ExpectCounted(rig, r, points);
        return failed;
    }
    EXPECT_EQ(r.status, mt::IngestStatus::OutOfMemory);
    EXPECT_EQ(rig.receiver->Stats().payloads_out_of_memory, 1U);
    EXPECT_EQ(CountedBesidesOutOfMemory(rig, r), 0U);
    ExpectTakenAgain(rig, id, payload, points);
    return true;
}

/// Every allocation is covered, the attribute copies of the Resource merge
/// included: none had to be skipped for a fault in the standard library's
/// `std::variant` copy. @return how many failed.
int FailEachAllocationOfIngest(const char* id,
                               const std::vector<std::byte>& payload,
                               std::uint32_t points)
{
    constexpr int kMost = 1000;
    int skip = 0;
    while (skip < kMost && FailOneAllocationOfIngest(skip, id, payload, points))
    {
        ++skip;
    }
    EXPECT_LT(skip, kMost);
    return skip;
}

TEST(NoexceptAllocFailureTest, AFullNodesMetricsIngestOutOfMemoryCountsNothingElse)
{
    // Two ResourceMetrics, so the second's Resource can fail after the first's.
    auto payload = OnePointRequest("a", {});
    const auto second = OnePointRequest("b", {});
    payload.insert(payload.end(), second.begin(), second.end());
    EXPECT_GT(FailEachAllocationOfIngest("node", payload, 2), 10);
}

TEST(NoexceptAllocFailureTest, ALeafsMetricsIngestOutOfMemoryCountsNothingElse)
{
    const auto payload =
        OnePointRequest("a",
                        {{.key = "microtel.leaf.proto", .value = std::int64_t{2}},
                         {.key = "microtel.leaf.signal", .value = std::int64_t{1}},
                         {.key = "microtel.leaf.time_mode", .value = std::int64_t{0}},
                         {.key = "microtel.leaf.seq", .value = std::int64_t{1}},
                         {.key = "microtel.leaf.dropped_measurements", .value = std::int64_t{4}}});
    EXPECT_GT(FailEachAllocationOfIngest("leaf", payload, 1), 10);
}

#endif
