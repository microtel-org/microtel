// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the unsampled span: its context, the static pool it lives in
// and SpanDeleter (ICP 0058, #644). Uses SdkTracer + AlwaysOff sampler, so
// StartSpan never touches the processor. unsampled_span_alloc_test.cpp counts
// allocations.

#include "sdk/noop_span.hpp"

#include "microtel/context.hpp"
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
#include <memory>
#include <set>
#include <thread>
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

// The slot must drop its share of the trace state when the handle goes.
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

// Past the pool's capacity a span has no context rather than an allocation,
// and StartAsCurrentSpan still installs the right one.
TEST(NoopSpanTest, UnsampledSpans_BeyondThePoolHaveNoContext)
{
    NoopFixture f;
    std::vector<mt::SpanHandle> live;
    live.reserve(mt::sdk::kUnsampledSpanCapacity);
    std::set<mt::SpanId::Bytes> ids;
    for (std::size_t i = 0; i < mt::sdk::kUnsampledSpanCapacity; ++i)
    {
        live.push_back(f.tracer.StartSpan("op"));
        ids.insert(live.back()->GetContext().span_id.AsBytes());
    }
    EXPECT_EQ(ids.size(), mt::sdk::kUnsampledSpanCapacity);
    EXPECT_TRUE(live.back()->GetContext().IsValid());

    {
        const auto over = f.tracer.StartAsCurrentSpan("over");
        ASSERT_NE(over.Get(), nullptr);
        EXPECT_FALSE(over->IsSampled());
        EXPECT_FALSE(over->GetContext().IsValid());
        EXPECT_TRUE(mt::CurrentContext().active_span_context.IsValid());
    }

    // Any slot that comes free is found again.
    live[live.size() / 2].reset();
    const auto reused = f.tracer.StartSpan("op");
    EXPECT_TRUE(reused->GetContext().IsValid());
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
// are claimed on one thread and released on another. TSAN checks the reuse;
// the ids check that no two spans share a slot.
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

TEST(NoopSpanTest, SpanDeleter_NullDeleter_IsNoOp)
{
    const mt::internal::SpanDeleter d{};
    EXPECT_NO_THROW(d(nullptr));
}
