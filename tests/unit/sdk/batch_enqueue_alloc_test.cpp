// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// What one `Span::End` and one `Log::Emit` allocate on the caller thread once
// a batch processor takes the record (phase 2.3). The enqueue runs under the
// processor's `m_mu`, so an allocation there is one every other caller waits
// behind.
//
// Global operator new is replaced with a counting one and the count is read
// either side of the calls under test. That is process-wide, hence a
// dedicated binary, skipped under sanitizers as sampler_chain_alloc_test is.

#include "microtel/internal/batch.hpp"
#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"
#include "microtel/sampler.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/span.hpp"
#include "microtel/status.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_exporter.hpp"
#include "fakes/fake_log_exporter.hpp"
#include "sdk/batch_log_record_processor.hpp"
#include "sdk/batch_span_processor.hpp"
#include "sdk/sdk_tracer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace
{

// A replaced global operator new has nowhere else to keep its counter.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> g_allocation_count{0};

std::size_t AllocationCount() noexcept
{
    return g_allocation_count.load(std::memory_order_acquire);
}

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)
void* operator new(std::size_t size)
{
    g_allocation_count.fetch_add(1, std::memory_order_acq_rel);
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
    g_allocation_count.fetch_add(1, std::memory_order_acq_rel);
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
namespace mtfk = microtel::testing;

/// How many records each measurement enqueues; the count is averaged over
/// them. Below the batch size, so the worker sleeps throughout.
constexpr std::size_t kRecords = 64;

/// Rounds of `kRecords`, each drained by a flush; the last is the one
/// counted. The first grows the queue to its depth, which is the one
/// allocation a steady state does not repeat.
constexpr int kRounds = 3;

/// Longer than any small-string buffer, so a copy of it allocates.
constexpr const char* kLongScopeName = "io.opentelemetry.contrib.instrumentation.long-scope-name";

/// A schedule delay and batch size that keep the worker asleep while the
/// test enqueues: nothing is drained, so nothing the worker does is counted.
mt::BatchOptions IdleWorkerOptions()
{
    mt::BatchOptions opts;
    opts.schedule_delay = std::chrono::hours(1);
    opts.max_export_batch_size = 512;
    return opts;
}

/// Allocations per `Span::End` on a tracer whose scope is @p scope, in a
/// steady state.
double AllocationsPerSpanEnd(const mti::InstrumentationScope& scope)
{
    mtfk::FakeExporter exp;
    mt::sdk::BatchSpanProcessor bsp{&exp,
                                    std::make_shared<const mt::Resource>(),
                                    IdleWorkerOptions(),
                                    mt::MemoryLimitOptions{}.max_record_bytes,
                                    mt::MemoryLimitOptions{}.max_total_queue_bytes,
                                    nullptr};
    const mt::SamplerHandle sampler = mt::MakeAlwaysOnSampler();
    mt::sdk::SdkTracer tracer{sampler.Get(), &bsp, nullptr, scope, mt::SpanLimitOptions{}};

    std::size_t allocations = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        std::vector<mt::SpanHandle> spans;
        spans.reserve(kRecords);
        for (std::size_t i = 0; i < kRecords; ++i)
        {
            spans.push_back(tracer.StartSpan("op"));
        }

        const std::size_t before = AllocationCount();
        for (auto& span : spans)
        {
            span->End();
        }
        allocations = AllocationCount() - before;

        EXPECT_EQ(bsp.ForceFlush(std::chrono::seconds(5)), mt::Status::Completed);
    }

    (void)bsp.Shutdown(std::chrono::seconds(5));
    return static_cast<double>(allocations) / static_cast<double>(kRecords);
}

/// Emit @p records as the SDK does, or as a leaf's if @p resource is set.
void EmitAll(mt::sdk::BatchLogRecordProcessor& blp,
             std::vector<mt::LogRecord>& records,
             const mti::InstrumentationScope& scope,
             const std::shared_ptr<const mt::Resource>& resource)
{
    for (auto& record : records)
    {
        if (resource != nullptr)
        {
            blp.OnEmit(std::move(record), scope, resource);
        }
        else
        {
            blp.OnEmit(std::move(record), scope);
        }
    }
}

/// Allocations per `OnEmit` on a log processor, for records of scope
/// @p scope, in a steady state: an SDK record's, or a leaf record's if
/// @p resource is set.
double AllocationsPerLogEmit(const mti::InstrumentationScope& scope,
                             const std::shared_ptr<const mt::Resource>& resource = nullptr)
{
    mtfk::FakeLogExporter exp;
    mt::sdk::BatchLogRecordProcessor blp{
        &exp, std::make_shared<const mt::Resource>(), IdleWorkerOptions(), nullptr};

    std::size_t allocations = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        std::vector<mt::LogRecord> records(kRecords);

        const std::size_t before = AllocationCount();
        EmitAll(blp, records, scope, resource);
        allocations = AllocationCount() - before;

        EXPECT_EQ(blp.ForceFlush(std::chrono::seconds(5)), mt::Status::Completed);
    }

    (void)blp.Shutdown(std::chrono::seconds(5));
    return static_cast<double>(allocations) / static_cast<double>(kRecords);
}

}  // namespace

// A tracer whose scope fits std::string's small buffer, as the bench's
// "bench" does: the push must not allocate at all. Before phase 2.3 it made
// one, a std::deque node, under the processor's lock.
TEST(BatchEnqueueAllocTest, SpanEnd_ShortScope_AllocatesNothing)
{
    const double per_end = AllocationsPerSpanEnd({.name = "bench", .version = ""});
    RecordProperty("allocations_per_end", std::to_string(per_end));
    EXPECT_EQ(per_end, 0.0) << "allocations per Span::End: " << per_end;
}

// A scope name past the small buffer: the queued record's copy of it is the
// one allocation left, made before the lock is taken.
TEST(BatchEnqueueAllocTest, SpanEnd_LongScope_AllocatesOnlyTheScopeCopy)
{
    const double per_end = AllocationsPerSpanEnd({.name = kLongScopeName, .version = "1.2.3"});
    RecordProperty("allocations_per_end", std::to_string(per_end));
    EXPECT_LE(per_end, 1.0) << "allocations per Span::End: " << per_end;
}

TEST(BatchEnqueueAllocTest, LogEmit_ShortScope_AllocatesNothing)
{
    const double per_emit = AllocationsPerLogEmit({.name = "bench", .version = ""});
    RecordProperty("allocations_per_emit", std::to_string(per_emit));
    EXPECT_EQ(per_emit, 0.0) << "allocations per OnEmit: " << per_emit;
}

TEST(BatchEnqueueAllocTest, LogEmit_LongScope_AllocatesOnlyTheScopeCopy)
{
    const double per_emit = AllocationsPerLogEmit({.name = kLongScopeName, .version = "1.2.3"});
    RecordProperty("allocations_per_emit", std::to_string(per_emit));
    EXPECT_LE(per_emit, 1.0) << "allocations per OnEmit: " << per_emit;
}

// A leaf record shares its Resource: one more reference, no allocation.
TEST(BatchEnqueueAllocTest, LogEmit_LeafResource_AllocatesNothing)
{
    const double per_emit = AllocationsPerLogEmit({.name = "bench", .version = ""},
                                                  std::make_shared<const mt::Resource>());
    RecordProperty("allocations_per_emit", std::to_string(per_emit));
    EXPECT_EQ(per_emit, 0.0) << "allocations per OnEmit: " << per_emit;
}
