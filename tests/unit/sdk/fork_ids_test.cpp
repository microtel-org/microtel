// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Issue #655. A forked child inherited the forking thread's id generator with
// its state, so every child of one parent repeated the same trace and span ids.
//
// These tests fork. Every child writes the ids it generated to one pipe, which
// the test process reads while they run, and checks that no id came twice. A child leaves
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
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstring>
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

/// Repeat a system call that a signal interrupted.
template <typename Call>
auto Retry(const Call& call)
{
    auto result = call();
    while (result == -1 && errno == EINTR)
    {
        result = call();
    }
    return result;
}

/// The pipe a family of processes writes its ids to.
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

    /// Whole or not at all: a blocking write of no more than PIPE_BUF bytes is
    /// atomic, so batches never interleave.
    [[nodiscard]] bool Write(const IdBatch& ids) const
    {
        static_assert(sizeof(ids) <= PIPE_BUF);
        return Retry([this, &ids] { return ::write(m_write.Get(), ids.data(), sizeof(ids)); }) ==
               static_cast<ssize_t>(sizeof(ids));
    }

    /// Read until every other process has closed its end.
    [[nodiscard]] std::vector<IdPair> ReadAll()
    {
        m_write = microtel::common::raii::UniqueFd{};
        std::vector<std::byte> bytes;
        std::array<std::byte, PIPE_BUF> chunk{};
        ssize_t count = 0;
        while ((count = Retry([&] { return ::read(m_read.Get(), chunk.data(), chunk.size()); })) >
               0)
        {
            bytes.insert(bytes.end(), chunk.begin(), chunk.begin() + count);
        }
        EXPECT_EQ(count, 0);
        EXPECT_EQ(bytes.size() % sizeof(IdPair), 0U);
        std::vector<IdPair> all(bytes.size() / sizeof(IdPair));
        std::memcpy(all.data(), bytes.data(), all.size() * sizeof(IdPair));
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

/// Build a threadless Provider and return the ids of its first spans.
IdBatch NewIds()
{
    const auto provider = MakeThreadlessProvider();
    return StartSpans(*provider->GetTracer("t", "1"));
}

/// The same with a real Provider from the public builder. The ids are all zero,
/// which fails the test, if it cannot be built.
IdBatch NewIdsFromBuiltProvider()
{
    const auto provider = mt::SdkBuilder().WithEndpoint("http://127.0.0.1:9").Build();
    if (!provider.has_value())
    {
        return {};
    }
    const IdBatch ids = StartSpans(*(*provider)->GetTracer("t", "1"));
    (void)(*provider)->Shutdown(kShutdownTimeout);
    return ids;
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
    return pid > 0 && Retry([&] { return ::waitpid(pid, &status, 0); }) == pid &&
           WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

using ChildPids = std::array<pid_t, kChildren>;

/// Fork `kChildren` children that all run @p body.
ChildPids ForkChildren(const std::function<bool()>& body)
{
    ChildPids pids{};
    std::ranges::generate(pids, [&body] { return ForkChild(body); });
    return pids;
}

/// Wait for every one of @p pids, even after a failure.
bool AllExitedCleanly(const ChildPids& pids)
{
    return std::ranges::count_if(pids, ExitedCleanly) == std::ssize(pids);
}

/// Fork `kChildren` children that all run @p body, and add the ids they and
/// their descendants write to @p ids.
///
/// Reads while they run, so no child ever waits for room in the pipe.
void AddIdsOfChildren(std::vector<IdPair>& ids, const std::function<bool(const IdPipe&)>& body)
{
    IdPipe pipe;
    const ChildPids pids = ForkChildren([&pipe, &body] { return body(pipe); });
    std::ranges::copy(pipe.ReadAll(), std::back_inserter(ids));
    EXPECT_TRUE(AllExitedCleanly(pids));
}

void Add(std::vector<IdPair>& ids, const IdBatch& batch)
{
    ids.insert(ids.end(), batch.begin(), batch.end());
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
    std::vector<IdPair> ids;
    Add(ids, NewIdsFromBuiltProvider());

    AddIdsOfChildren(ids, [](const IdPipe& pipe) { return pipe.Write(NewIdsFromBuiltProvider()); });

    ExpectUniqueIds(ids, 1 + kChildren);
}

// The child generates before and after it forks, so a grandchild inherits a
// generator that was already reseeded once.
TEST(ForkIdsTest, Grandchildren)
{
    std::vector<IdPair> ids;
    Add(ids, NewIds());

    AddIdsOfChildren(ids,
                     [](const IdPipe& pipe)
                     {
                         const bool before = pipe.Write(NewIds());
                         const ChildPids grandchildren =
                             ForkChildren([&pipe] { return pipe.Write(NewIds()); });
                         const bool after = pipe.Write(NewIds());
                         return AllExitedCleanly(grandchildren) && before && after;
                     });

    ExpectUniqueIds(ids, 1 + (kChildren * (2 + kChildren)));
}

// The child's generator is still the parent's, untouched, when it forks.
TEST(ForkIdsTest, ChildForksBeforeItsFirstSpan)
{
    std::vector<IdPair> ids;
    Add(ids, NewIds());

    AddIdsOfChildren(ids,
                     [](const IdPipe& pipe)
                     {
                         const ChildPids grandchildren =
                             ForkChildren([&pipe] { return pipe.Write(NewIds()); });
                         const bool sent = pipe.Write(NewIds());
                         return AllExitedCleanly(grandchildren) && sent;
                     });

    ExpectUniqueIds(ids, 1 + (kChildren * (1 + kChildren)));
}

// The generator is per thread, and the child inherits the forking thread's.
TEST(ForkIdsTest, ForkFromASecondThread)
{
    std::vector<IdPair> ids;
    Add(ids, NewIds());

    std::thread{[&ids]
                {
                    Add(ids, NewIds());
                    AddIdsOfChildren(ids, [](const IdPipe& pipe) { return pipe.Write(NewIds()); });
                }}
        .join();

    ExpectUniqueIds(ids, 2 + kChildren);
}

// A child that keeps the parent's tracer exports nothing, but the ids it hands
// out still travel to other services. The parent goes on generating as well.
TEST(ForkIdsTest, InheritedTracer)
{
    const auto provider = MakeThreadlessProvider();
    const auto tracer = provider->GetTracer("t", "1");
    std::vector<IdPair> ids;
    Add(ids, StartSpans(*tracer));

    AddIdsOfChildren(ids,
                     [&tracer](const IdPipe& pipe) { return pipe.Write(StartSpans(*tracer)); });
    Add(ids, StartSpans(*tracer));

    ExpectUniqueIds(ids, 2 + kChildren);
}
