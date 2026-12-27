// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Issue #655. A forked child inherited the forking thread's id generator with
// its state, so every child of one parent repeated the same trace and span ids.
//
// These tests fork. Every process of a test writes the ids it generated to one
// pipe, and the test process checks that no id came twice. A child leaves
// through `_exit`, so it never runs the parent's gtest teardown, and sets
// itself an alarm, so a hung child ends the test instead of hanging it.

#include "microtel/provider.hpp"
#include "microtel/resource.hpp"
#include "microtel/sampler.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/span.hpp"
#include "microtel/trace.hpp"
#include "microtel/tracer.hpp"

#include "common/raii/unique_fd.hpp"
#include "mocks/mock_exporter.hpp"
#include "mocks/mock_span_processor.hpp"
#include "mocks/mock_transport.hpp"
#include "sdk/diagnostics_counters.hpp"
#include "sdk/sdk_provider.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace mt = microtel;
namespace mts = microtel::sdk;
namespace mtm = microtel::testing;

namespace
{

constexpr std::size_t kSpansPerProcess = 8;
constexpr std::size_t kChildren = 4;
constexpr unsigned kChildBudgetSeconds = 20;
constexpr auto kShutdownTimeout = std::chrono::milliseconds(50);

struct IdPair
{
    mt::TraceId::Bytes trace{};
    mt::SpanId::Bytes span{};
};
using IdBatch = std::array<IdPair, kSpansPerProcess>;

/// The pipe every process of one test writes its ids to.
class IdPipe
{
public:
    IdPipe()
    {
        std::array<int, 2> fds{-1, -1};
        EXPECT_EQ(::pipe(fds.data()), 0);
        m_read = microtel::common::raii::UniqueFd{fds[0]};
        m_write = microtel::common::raii::UniqueFd{fds[1]};
    }

    /// One batch is smaller than PIPE_BUF, so writers never interleave.
    [[nodiscard]] bool Write(const IdBatch& ids) const
    {
        return ::write(m_write.Get(), ids.data(), sizeof(ids)) == static_cast<ssize_t>(sizeof(ids));
    }

    /// Read until every other process has closed its end.
    [[nodiscard]] std::vector<IdPair> ReadAll()
    {
        m_write = microtel::common::raii::UniqueFd{};
        std::vector<IdPair> all;
        IdBatch batch{};
        while (::read(m_read.Get(), batch.data(), sizeof(batch)) ==
               static_cast<ssize_t>(sizeof(batch)))
        {
            all.insert(all.end(), batch.begin(), batch.end());
        }
        return all;
    }

private:
    microtel::common::raii::UniqueFd m_read;
    microtel::common::raii::UniqueFd m_write;
};

/// Start @p tracer's next root spans and return their ids.
IdBatch StartSpans(mt::Tracer& tracer)
{
    IdBatch ids{};
    for (IdPair& id : ids)
    {
        const auto span = tracer.StartSpan("span");
        const mt::SpanContext context = span->GetContext();
        id = {.trace = context.trace_id.AsBytes(), .span = context.span_id.AsBytes()};
    }
    return ids;
}

/// A Provider with no threads. TSAN refuses to start a thread in the child of a
/// multi-threaded process, so only `ChildrenOfOneParent` uses the builder.
std::unique_ptr<mts::SdkProvider> MakeThreadlessProvider()
{
    return std::make_unique<mts::SdkProvider>(mts::SdkProviderArgs{
        .diagnostics = std::make_unique<mts::DiagnosticsCounters>(),
        .encoder = nullptr,
        .auth = nullptr,
        .transport = std::make_unique<mtm::MockTransport>(),
        .codec = nullptr,
        .exporter = std::make_unique<mtm::MockExporter>(),
        .processor = std::make_unique<mtm::MockSpanProcessor>(),
        .resource = std::make_shared<mt::Resource>(),
        .sampler = mt::MakeAlwaysOnSampler(),
        .span_limits = {},
        .connect_opts = {},
        .log_exporter = nullptr,
        .profile_name = "fork-ids",
    });
}

/// Build a threadless Provider and send the ids of its first spans.
bool SendIds(const IdPipe& pipe)
{
    const auto provider = MakeThreadlessProvider();
    return pipe.Write(StartSpans(*provider->GetTracer("t", "1")));
}

/// The same with a real Provider from the public builder.
bool SendIdsFromBuiltProvider(const IdPipe& pipe)
{
    const auto provider = mt::SdkBuilder().WithEndpoint("http://127.0.0.1:9").Build();
    if (!provider.has_value())
    {
        return false;
    }
    const bool sent = pipe.Write(StartSpans(*(*provider)->GetTracer("t", "1")));
    (void)(*provider)->Shutdown(kShutdownTimeout);
    return sent;
}

/// Fork a child that runs @p body and exits, 0 if it returned true.
pid_t ForkChild(const std::function<bool()>& body)
{
    const pid_t pid = ::fork();
    if (pid == 0)
    {
        ::alarm(kChildBudgetSeconds);
        ::_exit(body() ? 0 : 1);
    }
    return pid;
}

bool ExitedCleanly(pid_t pid)
{
    int status = 0;
    return pid > 0 && ::waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
           WEXITSTATUS(status) == 0;
}

/// Fork `kChildren` children that all run @p body, then wait for them.
bool RunChildren(const std::function<bool()>& body)
{
    std::array<pid_t, kChildren> pids{};
    std::ranges::generate(pids, [&body] { return ForkChild(body); });
    // Not `all_of`: every child has to be reaped.
    return std::ranges::count_if(pids, ExitedCleanly) == std::ssize(pids);
}

void ExpectUniqueIds(const std::vector<IdPair>& ids, std::size_t processes)
{
    EXPECT_EQ(ids.size(), processes * kSpansPerProcess);
    std::set<mt::TraceId::Bytes> traces;
    std::set<mt::SpanId::Bytes> spans;
    for (const IdPair& id : ids)
    {
        traces.insert(id.trace);
        spans.insert(id.span);
    }
    // An all-zero id is not an id, so it does not count.
    traces.erase(mt::TraceId::Bytes{});
    spans.erase(mt::SpanId::Bytes{});
    EXPECT_EQ(traces.size(), ids.size()) << "trace ids repeat";
    EXPECT_EQ(spans.size(), ids.size()) << "span ids repeat";
}

}  // namespace

// The issue's reproduction: a pre-fork server whose parent traced its startup.
TEST(ForkIdsTest, ChildrenOfOneParent)
{
    IdPipe pipe;
    ASSERT_TRUE(SendIdsFromBuiltProvider(pipe));

    EXPECT_TRUE(RunChildren([&pipe] { return SendIdsFromBuiltProvider(pipe); }));

    ExpectUniqueIds(pipe.ReadAll(), 1 + kChildren);
}

// The child generates before and after it forks, so a grandchild inherits a
// generator that was already reseeded once.
TEST(ForkIdsTest, Grandchildren)
{
    IdPipe pipe;
    ASSERT_TRUE(SendIds(pipe));

    EXPECT_TRUE(RunChildren(
        [&pipe]
        {
            const bool before = SendIds(pipe);
            const bool grandchildren = RunChildren([&pipe] { return SendIds(pipe); });
            return SendIds(pipe) && before && grandchildren;
        }));

    ExpectUniqueIds(pipe.ReadAll(), 1 + (kChildren * (2 + kChildren)));
}

// The child's generator is still the parent's, untouched, when it forks.
TEST(ForkIdsTest, ChildForksBeforeItsFirstSpan)
{
    IdPipe pipe;
    ASSERT_TRUE(SendIds(pipe));

    EXPECT_TRUE(RunChildren(
        [&pipe]
        {
            const bool grandchildren = RunChildren([&pipe] { return SendIds(pipe); });
            return SendIds(pipe) && grandchildren;
        }));

    ExpectUniqueIds(pipe.ReadAll(), 1 + (kChildren * (1 + kChildren)));
}

// The generator is per thread, and the child inherits the forking thread's.
TEST(ForkIdsTest, ForkFromASecondThread)
{
    IdPipe pipe;
    ASSERT_TRUE(SendIds(pipe));

    bool sent = false;
    bool children = false;
    std::thread forker{[&pipe, &sent, &children]
                       {
                           sent = SendIds(pipe);
                           children = RunChildren([&pipe] { return SendIds(pipe); });
                       }};
    forker.join();
    EXPECT_TRUE(sent);
    EXPECT_TRUE(children);

    ExpectUniqueIds(pipe.ReadAll(), 2 + kChildren);
}

// A child that keeps the parent's tracer records nothing, but the ids it hands
// out still travel to other services. The parent goes on generating as well.
TEST(ForkIdsTest, InheritedTracer)
{
    IdPipe pipe;
    const auto provider = MakeThreadlessProvider();
    const auto tracer = provider->GetTracer("t", "1");
    ASSERT_TRUE(pipe.Write(StartSpans(*tracer)));

    EXPECT_TRUE(RunChildren([&pipe, &tracer] { return pipe.Write(StartSpans(*tracer)); }));
    ASSERT_TRUE(pipe.Write(StartSpans(*tracer)));

    ExpectUniqueIds(pipe.ReadAll(), 2 + kChildren);
}
