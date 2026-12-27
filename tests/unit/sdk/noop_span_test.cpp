// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the unsampled span: its context, the static pool it lives in
// and SpanDeleter (ICP 0058, #644). Uses SdkTracer + AlwaysOff sampler, so
// StartSpan never touches the processor. unsampled_span_alloc_test.cpp counts
// allocations.

#include "sdk/noop_span.hpp"

#include "microtel/context.hpp"
#include "microtel/propagator.hpp"
#include "microtel/sampler.hpp"
#include "microtel/span.hpp"
#include "microtel/trace.hpp"

#include "fakes/fake_span_processor.hpp"
#include "sdk/sdk_tracer.hpp"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace mt = microtel;
namespace mtfk = microtel::testing;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

struct NoopFixture
{
    std::shared_ptr<const mt::Resource> resource = std::make_shared<const mt::Resource>();
    mt::SamplerHandle sampler = mt::MakeAlwaysOffSampler();
    mtfk::FakeSpanProcessor proc;
    mt::sdk::SdkTracer tracer{
        sampler.Get(), &proc, resource, {.name = "test", .version = ""}, mt::SpanLimitOptions{}};
};

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST(NoopSpanTest, NoopSpan_IsNotSampled)
{
    NoopFixture f;
    const auto handle = f.tracer.StartSpan("op");
    ASSERT_NE(handle, nullptr);
    EXPECT_FALSE(handle->IsSampled());
}

TEST(NoopSpanTest, UnsampledSpan_HasAValidUnsampledContext)
{
    NoopFixture f;
    const auto handle = f.tracer.StartSpan("op");
    ASSERT_NE(handle, nullptr);
    const mt::SpanContext context = handle->GetContext();
    EXPECT_TRUE(context.IsValid());
    EXPECT_FALSE(context.trace_flags.IsSampled());
    EXPECT_FALSE(context.remote);
}

TEST(NoopSpanTest, UnsampledSpan_KeepsItsContextAfterEnd)
{
    NoopFixture f;
    const auto handle = f.tracer.StartSpan("op");
    const mt::SpanId::Bytes id = handle->GetContext().span_id.AsBytes();
    handle->End();
    EXPECT_EQ(handle->GetContext().span_id.AsBytes(), id);
}

TEST(NoopSpanTest, NoopSpan_SetAttribute_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    EXPECT_NO_THROW(handle->SetAttribute("k", std::int64_t{1}));
}

TEST(NoopSpanTest, NoopSpan_AddEvent_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    EXPECT_NO_THROW(handle->AddEvent("evt"));
}

TEST(NoopSpanTest, NoopSpan_AddLink_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    const mt::SpanContext linked;
    EXPECT_NO_THROW(handle->AddLink(linked));
}

TEST(NoopSpanTest, NoopSpan_SetStatus_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    EXPECT_NO_THROW(handle->SetStatus(mt::StatusCode::Error));
}

TEST(NoopSpanTest, NoopSpan_UpdateName_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    EXPECT_NO_THROW(handle->UpdateName("new"));
}

TEST(NoopSpanTest, NoopSpan_End_IsNoOp)
{
    NoopFixture f;
    auto handle = f.tracer.StartSpan("op");
    EXPECT_NO_THROW(handle->End());
    EXPECT_NO_THROW(handle->End());
}

TEST(NoopSpanTest, NoopSpan_OnEndNotCalled_WhenDropped)
{
    NoopFixture f;
    {
        auto handle = f.tracer.StartSpan("op");
        handle->End();
    }
    EXPECT_TRUE(f.proc.received_spans.empty());
}

TEST(NoopSpanTest, UnsampledSpans_AliveTogetherHaveTheirOwnIds)
{
    NoopFixture f;
    const auto h1 = f.tracer.StartSpan("a");
    const auto h2 = f.tracer.StartSpan("b");
    EXPECT_NE(h1.get(), h2.get());
    EXPECT_NE(h1->GetContext().trace_id.AsBytes(), h2->GetContext().trace_id.AsBytes());
    EXPECT_NE(h1->GetContext().span_id.AsBytes(), h2->GetContext().span_id.AsBytes());
}

// A span borrowed through `get()` stays put when its handle moves.
TEST(NoopSpanTest, UnsampledSpan_MovedHandleKeepsTheSpan)
{
    NoopFixture f;
    auto original = f.tracer.StartSpan("op");
    const mt::Span* const span = original.get();
    const mt::SpanId::Bytes id = original->GetContext().span_id.AsBytes();

    const auto moved = std::move(original);

    EXPECT_EQ(moved.get(), span);
    EXPECT_EQ(moved->GetContext().span_id.AsBytes(), id);
}

TEST(NoopSpanTest, UnsampledSpan_CarriesTheParentsTraceState)
{
    NoopFixture f;
    mt::TraceId::Bytes trace{};
    trace[0] = 1;
    mt::SpanId::Bytes parent_id{};
    parent_id[0] = 2;
    mt::StartSpanOptions opts;
    opts.parent = mt::SpanContext{.trace_id = mt::TraceId{trace},
                                  .span_id = mt::SpanId{parent_id},
                                  .trace_flags = {},
                                  .trace_state = mt::TraceState::FromHeader("vendor=parent"),
                                  .remote = true};
    const auto handle = f.tracer.StartSpan("op", opts);
    EXPECT_EQ(handle->GetContext().trace_id.AsBytes(), trace);
    EXPECT_NE(handle->GetContext().span_id.AsBytes(), parent_id);
    EXPECT_EQ(handle->GetContext().trace_state.ToHeader(), "vendor=parent");
    EXPECT_FALSE(handle->GetContext().remote);
}

TEST(NoopSpanTest, UnsampledSpan_OutlivesItsThread)
{
    NoopFixture f;
    mt::SpanHandle handle;
    mt::SpanId::Bytes id{};
    std::thread worker{[&]
                       {
                           handle = f.tracer.StartSpan("op");
                           id = handle->GetContext().span_id.AsBytes();
                       }};
    worker.join();
    ASSERT_NE(handle, nullptr);
    EXPECT_EQ(handle->GetContext().span_id.AsBytes(), id);
}

/// Take every slot. The last ones claimed share a bitmap word.
std::vector<mt::SpanHandle> FillPool(mt::Tracer& tracer)
{
    std::vector<mt::SpanHandle> live;
    live.reserve(mt::sdk::kUnsampledSpanCapacity);
    while (live.size() < mt::sdk::kUnsampledSpanCapacity)
    {
        live.push_back(tracer.StartSpan("op"));
    }
    return live;
}

// Past the pool's capacity a span is allocated, so its context is still right
// (ICP 0058).
TEST(NoopSpanTest, UnsampledSpans_BeyondThePoolKeepTheirContext)
{
    constexpr std::size_t kOver = 200;
    NoopFixture f;
    std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    for (std::size_t i = 0; i < kOver; ++i)
    {
        live.push_back(f.tracer.StartSpan("over"));
    }

    std::set<mt::SpanId::Bytes> ids;
    for (const mt::SpanHandle& span : live)
    {
        EXPECT_FALSE(span->GetContext().trace_flags.IsSampled());
        ids.insert(span->GetContext().span_id.AsBytes());
    }
    EXPECT_EQ(ids.size(), mt::sdk::kUnsampledSpanCapacity + kOver);
    EXPECT_FALSE(ids.contains(mt::SpanId::Bytes{}));
}

TEST(NoopSpanTest, UnsampledSpans_BeyondThePoolPropagateAndHaveChildren)
{
    NoopFixture f;
    const std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    // An always-on root would sample the child if it were ever asked.
    const mt::SamplerHandle sampler = mt::MakeParentBasedSampler(mt::MakeAlwaysOnSampler());
    mt::sdk::SdkTracer parent_based{
        sampler.Get(), &f.proc, nullptr, {.name = "test", .version = ""}, mt::SpanLimitOptions{}};

    const auto parent = f.tracer.StartSpan("over");
    mt::StartSpanOptions opts;
    opts.parent = parent->GetContext();
    const auto child = parent_based.StartSpan("child", opts);

    std::string traceparent;
    mt::W3CTraceContextPropagator{}.Inject(
        child->GetContext(),
        [&traceparent](std::string_view key, std::string_view value)
        {
            if (key == "traceparent")
            {
                traceparent = value;
            }
        });
    EXPECT_FALSE(child->IsSampled());
    EXPECT_EQ(child->GetContext().trace_id.AsBytes(), parent->GetContext().trace_id.AsBytes());
    EXPECT_EQ(traceparent,
              "00-" + parent->GetContext().trace_id.ToHex() + "-" +
                  child->GetContext().span_id.ToHex() + "-00");
}

TEST(NoopSpanTest, UnsampledSpans_BeyondThePoolReleaseOnAnotherThread)
{
    NoopFixture f;
    const std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    auto over = f.tracer.StartSpan("over");
    const mt::SpanId::Bytes id = over->GetContext().span_id.AsBytes();
    std::thread worker{[&id, span = std::move(over)]() mutable
                       {
                           EXPECT_EQ(span->GetContext().span_id.AsBytes(), id);
                           span.reset();
                       }};
    worker.join();
}

// One free slot, away from where this thread looks first, is found again even
// after the pool was full.
TEST(NoopSpanTest, UnsampledSpans_UseThePoolAgainOnceASlotIsFree)
{
    constexpr int kSpans = 1000;
    NoopFixture f;
    std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    const auto over = f.tracer.StartSpan("over");
    const mt::Span* const slot = live.back().get();
    live.pop_back();

    int pooled = 0;
    for (int i = 0; i < kSpans; ++i)
    {
        const auto span = f.tracer.StartSpan("op");
        pooled += span.get() == slot ? 1 : 0;
    }
    EXPECT_GT(pooled, kSpans / 2);
}

struct StartedSpan
{
    mt::SpanHandle handle;
    mt::SpanId::Bytes id{};
};

/// Start @p count spans into @p mailbox, each with the id it was given.
void StartSpans(mt::Tracer& tracer, std::vector<StartedSpan>& mailbox, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i)
    {
        auto handle = tracer.StartSpan("op");
        const auto id = handle->GetContext().span_id.AsBytes();
        mailbox.push_back({.handle = std::move(handle), .id = id});
    }
}

/// Destroy the spans in @p mailbox.
/// @return how many no longer had the id they started with.
std::size_t ReleaseSpans(std::vector<StartedSpan>& mailbox)
{
    std::size_t wrong = 0;
    for (const StartedSpan& started : mailbox)
    {
        wrong += started.handle->GetContext().span_id.AsBytes() == started.id ? 0U : 1U;
    }
    mailbox.clear();
    return wrong;
}

// Every round, each thread starts spans and releases its neighbour's, so slots
// are claimed on one thread and released on another. The ids check that no two
// spans share a slot. The barriers order the reuse, so this says nothing about
// the pool's own ordering: see the churn test below.
TEST(NoopSpanTest, UnsampledSpans_StartedAndReleasedOnDifferentThreads)
{
    constexpr std::size_t kThreads = 4;
    constexpr std::size_t kSpans = 200;
    constexpr int kRounds = 50;

    NoopFixture f;
    std::array<std::vector<StartedSpan>, kThreads> mailboxes;
    std::array<std::size_t, kThreads> wrong{};
    std::barrier sync{static_cast<std::ptrdiff_t>(kThreads)};
    const auto run = [&](std::size_t self)
    {
        for (int round = 0; round < kRounds; ++round)
        {
            StartSpans(f.tracer, mailboxes.at(self), kSpans);
            sync.arrive_and_wait();
            wrong.at(self) += ReleaseSpans(mailboxes.at((self + 1) % kThreads));
            // The neighbour's mailbox is empty before its owner refills it.
            sync.arrive_and_wait();
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (std::size_t t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(run, t);
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }
    EXPECT_EQ(wrong, (std::array<std::size_t, kThreads>{}));
}

// A burst spills onto the words where other threads start. The thread must come
// back to its own afterwards, not go on sharing theirs.
TEST(NoopSpanTest, UnsampledSpans_AThreadReturnsToItsOwnSlotsAfterABurst)
{
    constexpr std::size_t kBurst = 1000;
    NoopFixture f;
    auto first = f.tracer.StartSpan("op");
    const mt::Span* const usual = first.get();
    first.reset();
    {
        std::vector<mt::SpanHandle> burst(kBurst);
        for (mt::SpanHandle& span : burst)
        {
            span = f.tracer.StartSpan("op");
        }
    }
    const auto after = f.tracer.StartSpan("op");
    EXPECT_EQ(after.get(), usual);
}

/// Start and release @p count spans.
/// @return how many of them were in one of @p slots.
int Churn(mt::Tracer& tracer, int count, const std::set<const mt::Span*>& slots)
{
    int pooled = 0;
    for (int i = 0; i < count; ++i)
    {
        const auto span = tracer.StartSpan("op");
        pooled += slots.contains(span.get()) ? 1 : 0;
    }
    return pooled;
}

// Threads fight over one free slot each, all in one bitmap word, with nothing
// but the pool to order one thread's release before the next one's claim. TSAN
// reports a race here if either side of that pair is weaker than
// acquire/release.
TEST(NoopSpanTest, UnsampledSpans_ChurnOnSharedSlots)
{
    constexpr std::size_t kThreads = 4;
    constexpr int kSpans = 5000;
    NoopFixture f;
    std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    std::set<const mt::Span*> slots;
    while (slots.size() < kThreads)
    {
        slots.insert(live.back().get());
        live.pop_back();
    }

    std::array<int, kThreads> pooled{};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int& count : pooled)
    {
        threads.emplace_back([&f, &count, &slots] { count = Churn(f.tracer, kSpans, slots); });
    }
    for (std::thread& thread : threads)
    {
        thread.join();
    }
    for (const int count : pooled)
    {
        EXPECT_GT(count, 0);
    }
}

/// Holds spans until after the SDK's own statics are gone: this file is
/// initialised before the SDK it links, so it is destroyed after it.
struct SpansAtExit
{
    mt::SpanHandle pooled;
    mt::SpanHandle allocated;

    SpansAtExit() = default;
    ~SpansAtExit()
    {
        if (pooled != nullptr && pooled->GetContext().IsValid() &&
            allocated->GetContext().IsValid())
        {
            pooled.reset();
            allocated.reset();
            std::ignore = std::fputs("released at exit\n", stderr);
        }
    }
    SpansAtExit(const SpansAtExit&) = delete;
    SpansAtExit& operator=(const SpansAtExit&) = delete;
    SpansAtExit(SpansAtExit&&) = delete;
    SpansAtExit& operator=(SpansAtExit&&) = delete;
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
SpansAtExit g_at_exit;

[[noreturn]] void ExitWithSpansAlive()
{
    NoopFixture f;
    g_at_exit.pooled = f.tracer.StartSpan("pooled");
    const std::vector<mt::SpanHandle> live = FillPool(f.tracer);
    g_at_exit.allocated = f.tracer.StartSpan("over");
    std::exit(0);
}

TEST(NoopSpanDeathTest, SpansAreReleasedAtProcessExit)
{
    EXPECT_EXIT(ExitWithSpansAlive(), testing::ExitedWithCode(0), "released at exit");
}

TEST(NoopSpanTest, SpanDeleter_NullDeleter_IsNoOp)
{
    const mt::internal::SpanDeleter d{};
    EXPECT_NO_THROW(d(nullptr));
}
