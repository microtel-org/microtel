// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// An unsampled span must not allocate while the static pool has room for it
// (LOCKED -- docs/memory-model.md 8.1, ICP 0058). Counts calls to a
// replaced global operator new, so it is its own binary and skipped under
// sanitizers, as sampler_chain_alloc_test is.

#include "microtel/context.hpp"
#include "microtel/sampler.hpp"
#include "microtel/span.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_span_processor.hpp"
#include "sdk/noop_span.hpp"
#include "sdk/sdk_tracer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <thread>
#include <vector>

namespace
{

// A replaced global operator new has nowhere else to keep its counter.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> g_allocation_count{0};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> g_free_count{0};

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
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}

void operator delete(void* p, std::size_t /*size*/) noexcept
{
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}

void operator delete(void* p, const std::nothrow_t& /*tag*/) noexcept
{
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}

void operator delete[](void* p) noexcept
{
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}

void operator delete[](void* p, std::size_t /*size*/) noexcept
{
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}

void operator delete[](void* p, const std::nothrow_t& /*tag*/) noexcept
{
    g_free_count.fetch_add(1, std::memory_order_acq_rel);
    std::free(p);
}
// NOLINTEND(cppcoreguidelines-owning-memory,cppcoreguidelines-no-malloc)

namespace
{

namespace mt = microtel;

struct Fixture
{
    mt::SamplerHandle sampler = mt::MakeParentBasedSampler(mt::MakeAlwaysOffSampler());
    mt::testing::FakeSpanProcessor processor;
    mt::sdk::SdkTracer tracer{sampler.Get(),
                              &processor,
                              nullptr,
                              {.name = "test", .version = ""},
                              mt::SpanLimitOptions{}};
};

mt::StartSpanOptions UnsampledParentWithTraceState()
{
    mt::TraceId::Bytes trace{};
    trace[0] = 1;
    mt::SpanId::Bytes span{};
    span[0] = 1;
    mt::StartSpanOptions opts;
    opts.parent = mt::SpanContext{.trace_id = mt::TraceId{trace},
                                  .span_id = mt::SpanId{span},
                                  .trace_flags = {},
                                  .trace_state = mt::TraceState::FromHeader("vendor=value"),
                                  .remote = true};
    return opts;
}

/// @return how many of the @p count spans had no valid context.
std::size_t RunSpans(mt::Tracer& tracer, const mt::StartSpanOptions& opts, std::size_t count)
{
    std::size_t invalid = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto span = tracer.StartSpan("op", opts);
        span->SetAttribute("k", std::int64_t{1});
        span->AddEvent("e");
        invalid += span->GetContext().IsValid() ? 0U : 1U;
        span->End();
    }
    return invalid;
}

TEST(UnsampledSpanAlloc, StartUseAndEndAllocateNothing)
{
    constexpr std::size_t kSpans = 1000;
    Fixture f;
    const mt::StartSpanOptions child = UnsampledParentWithTraceState();

    // From the first span on: nothing is set up lazily on the heap.
    const std::size_t before = AllocationCount();
    const std::size_t invalid = RunSpans(f.tracer, {}, kSpans) + RunSpans(f.tracer, child, kSpans);
    const std::size_t after = AllocationCount();

    EXPECT_EQ(after - before, 0U);
    EXPECT_EQ(invalid, 0U);
}

TEST(UnsampledSpanAlloc, ANewThreadsFirstSpanAllocatesNothing)
{
    Fixture f;
    std::size_t allocations = 1;
    std::thread worker{[&]
                       {
                           const std::size_t before = AllocationCount();
                           const std::size_t invalid = RunSpans(f.tracer, {}, 1);
                           allocations = AllocationCount() - before + invalid;
                       }};
    worker.join();
    EXPECT_EQ(allocations, 0U);
}

TEST(UnsampledSpanAlloc, AsCurrentSpanAllocatesNothing)
{
    Fixture f;
    const std::size_t before = AllocationCount();
    {
        const auto outer = f.tracer.StartAsCurrentSpan("outer");
        const auto inner = f.tracer.StartAsCurrentSpan("inner");
    }
    EXPECT_EQ(AllocationCount() - before, 0U);
}

// The slot outlives the span, so nothing else would notice a share of the
// trace state left in it.
TEST(UnsampledSpanAlloc, ReleasingASpanReleasesItsTraceState)
{
    Fixture f;
    mt::StartSpanOptions opts = UnsampledParentWithTraceState();
    mt::SpanHandle span = f.tracer.StartSpan("op", opts);
    opts.parent.reset();
    ASSERT_EQ(span->GetContext().trace_state.ToHeader(), "vendor=value");

    const std::size_t before = g_free_count.load();
    span.reset();
    EXPECT_GT(g_free_count.load(), before);
}

TEST(UnsampledSpanAlloc, OnlySpansBeyondThePoolAllocate)
{
    constexpr std::size_t kOver = 200;
    Fixture f;
    std::vector<mt::SpanHandle> live;
    live.reserve(mt::sdk::kUnsampledSpanCapacity + kOver);

    const std::size_t empty = AllocationCount();
    while (live.size() < mt::sdk::kUnsampledSpanCapacity)
    {
        live.push_back(f.tracer.StartSpan("op"));
    }
    const std::size_t full = AllocationCount();
    while (live.size() < live.capacity())
    {
        live.push_back(f.tracer.StartSpan("over"));
    }
    const std::size_t over = AllocationCount();
    const std::size_t freed = g_free_count.load();
    live.clear();

    EXPECT_EQ(full - empty, 0U);
    EXPECT_EQ(over - full, kOver);
    EXPECT_EQ(g_free_count.load() - freed, kOver);

    const std::size_t again = AllocationCount();
    EXPECT_EQ(RunSpans(f.tracer, {}, kOver), 0U);
    EXPECT_EQ(AllocationCount() - again, 0U);
}

}  // namespace
