// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Issue #666. In a forked child the threads of an inherited Provider do not
// exist, and whatever they held or were changing stays as it was. Letting go
// of the Provider, or of anything obtained from it, has to finish promptly all
// the same, whatever those threads were doing.
//
// Real Providers, real fork(), and a time limit on every child.

#include "microtel/export_transport.hpp"
#include "microtel/leaf_receiver.hpp"
#include "microtel/log_record.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/logger.hpp"
#include "microtel/meter.hpp"
#include "microtel/protocol.hpp"
#include "microtel/provider.hpp"
#include "microtel/sdk_builder.hpp"
#include "microtel/span.hpp"
#include "microtel/status.hpp"
#include "microtel/tracer.hpp"

#include "fakes/fake_export_transport.hpp"
#include "helpers/forked_child.hpp"
#include "helpers/path_recording_server.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace mt = microtel;

using mt::testing::FakeExportTransport;
using mt::testing::kChildSucceeded;
using mt::testing::PathRecordingServer;
using mt::testing::RunInForkedChild;

MICROTEL_SANITIZERS_AFTER_THREADED_FORK();

namespace
{

using Clock = std::chrono::steady_clock;

constexpr std::chrono::seconds kGenerous{20};
/// More than the old code ever returned in: `Shutdown` waited its timeout out.
constexpr std::chrono::seconds kLongShutdown{5};
constexpr std::chrono::seconds kPrompt{2};
constexpr std::size_t kSignals = 3;

/// The static that `ExitNormally` leaves the inherited Provider in.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::shared_ptr<mt::Provider> g_static_provider;

/// A loopback socket that lets clients connect and never says anything.
class SilentServer
{
public:
    SilentServer() : m_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0))
    {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
        const bool ok = ::bind(m_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                        ::listen(m_fd, 1) == 0 &&
                        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
        // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
        EXPECT_TRUE(ok);
        m_port = ntohs(addr.sin_port);
    }
    ~SilentServer()
    {
        ::close(m_fd);
    }
    SilentServer(const SilentServer&) = delete;
    SilentServer& operator=(const SilentServer&) = delete;
    SilentServer(SilentServer&&) = delete;
    SilentServer& operator=(SilentServer&&) = delete;

    [[nodiscard]] int Port() const
    {
        return m_port;
    }

private:
    int m_fd;
    int m_port = -1;
};

void ConfigurePipelines(mt::SdkBuilder& builder)
{
    builder.WithServiceName("fork-destroy-test")
        .WithTimeouts({.connect = std::chrono::seconds{3}, .per_export = std::chrono::seconds{3}})
        .WithBatch({.schedule_delay = std::chrono::minutes{5}})
        .WithMetricInterval(std::chrono::minutes{5});
#ifdef MICROTEL_WITH_CONCENTRATOR
    // `Unix`: payloads need no leaf header.
    builder.WithLeafReceiver({.enabled = true, .default_time_mode = mt::LeafTimeMode::Unix});
#endif
}

void Configure(mt::SdkBuilder& builder, int port, mt::Protocol protocol)
{
    ConfigurePipelines(builder);
    builder.WithEndpoint("http://127.0.0.1:" + std::to_string(port)).WithProtocol(protocol);
}

std::shared_ptr<mt::Provider> Build(mt::SdkBuilder& builder)
{
    auto provider = builder.Build();
    EXPECT_TRUE(provider.has_value()) << provider.error().message;
    return provider ? std::move(*provider) : nullptr;
}

/// Everything an application may hold. Whatever is still set is released last.
struct Handles
{
    std::shared_ptr<mt::Provider> provider;
    std::shared_ptr<mt::Tracer> tracer;
    std::optional<mt::SpanHandle> span;
    std::shared_ptr<mt::Logger> logger;
    std::shared_ptr<mt::Meter> meter;
    std::shared_ptr<mt::Counter<std::int64_t>> counter;
    std::shared_ptr<mt::LeafReceiver> receiver;
};

/// Take one of everything from @p provider. All three pipelines then run.
Handles TakeAll(std::shared_ptr<mt::Provider> provider)
{
    Handles handles;
    handles.tracer = provider->GetTracer("t");
    handles.span.emplace(handles.tracer->StartSpan("open"));
    handles.logger = provider->GetLogger("l");
    handles.meter = provider->GetMeter("m");
    handles.counter = handles.meter->CreateCounter<std::int64_t>("c", "", "1");
    handles.receiver = provider->GetLeafReceiver();
    handles.provider = std::move(provider);
    return handles;
}

/// @p bytes as protobuf field @p number of wire type 2, shorter than 128 bytes.
std::string Nested(int number, const std::string& bytes)
{
    constexpr int kLengthDelimited = 2;
    return std::string{static_cast<char>(number * 8 + kLengthDelimited),
                       static_cast<char>(bytes.size())} +
           bytes;
}

/// Some 64-bit value as protobuf field @p number of wire type 1.
std::string Fixed64(int number)
{
    constexpr int kFixed64 = 1;
    return std::string{static_cast<char>((number * 8) + kFixed64)} + std::string(8, '\1');
}

/// Hand the receiver one span, as an OTLP trace request, from @p leaf.
mt::IngestStatus IngestOneSpan(mt::LeafReceiver& receiver, const std::string& leaf)
{
    // Span: trace_id 1, span_id 2, name 5, and the times 7 and 8, which are
    // fixed64. ScopeSpans: spans 2. ResourceSpans:
    // scope_spans 2. ExportTraceServiceRequest: resource_spans 1.
    const std::string span = Nested(1, std::string(16, 't')) + Nested(2, std::string(8, 's')) +
                             Nested(5, "leaf") + Fixed64(7) + Fixed64(8);
    const std::string request = Nested(1, Nested(2, Nested(2, span)));
    return receiver.Ingest({.leaf_id = leaf, .payload = std::as_bytes(std::span{request})}).status;
}

#ifdef MICROTEL_WITH_CONCENTRATOR
constexpr mt::IngestStatus kLiveIngest = mt::IngestStatus::Accepted;
constexpr mt::IngestStatus kIngestInChild = mt::IngestStatus::ShutDown;
#else
constexpr mt::IngestStatus kLiveIngest = mt::IngestStatus::Disabled;
constexpr mt::IngestStatus kIngestInChild = mt::IngestStatus::Disabled;
#endif

/// Something for each pipeline to export.
void RecordOneOfEach(const Handles& handles)
{
    handles.tracer->StartSpan("op")->End();
    handles.counter->Add(1, {});
    mt::LogRecord record;
    record.body = std::string{"hello"};
    handles.logger->Emit(std::move(record));
}

// ── What the parent is doing when it forks ───────────────────────────────────

enum class Parent : std::uint8_t
{
    ConnectedHttp,
    ConnectedGrpc,
    MidExportHttp,
    MidExportGrpc,
    MidExportCustomTransport,
};

/// A Provider in the state `Parent` names, and the server that keeps it there.
class ParentState
{
public:
    explicit ParentState(Parent kind)
        : m_answering({.grpc = kind == Parent::ConnectedGrpc}),
          m_connected(kind < Parent::MidExportHttp)
    {
        mt::SdkBuilder builder;
        if (kind == Parent::MidExportCustomTransport)
        {
            auto transport = std::make_unique<FakeExportTransport>();
            transport->Hold();
            m_transport = transport.get();
            ConfigurePipelines(builder);
            builder.WithExportTransport(std::move(transport), {.metrics = true, .logs = true});
        }
        else
        {
            const bool grpc = kind == Parent::ConnectedGrpc || kind == Parent::MidExportGrpc;
            Configure(builder,
                      m_connected ? m_answering.Start() : m_silent.Port(),
                      grpc ? mt::Protocol::Grpc : mt::Protocol::Http);
        }
        handles = TakeAll(Build(builder));
        RecordOneOfEach(handles);
        // A flush that cannot finish leaves its exports in flight.
        const auto flushed = handles.provider->ForceFlush(m_connected ? kGenerous : kBriefFlush);
        EXPECT_EQ(flushed, m_connected ? mt::Status::Completed : mt::Status::TimedOut);
        if (m_transport != nullptr)
        {
            EXPECT_TRUE(m_transport->WaitForSends(1, kGenerous));
        }
    }

    ~ParentState()
    {
        if (m_transport != nullptr)
        {
            m_transport->Release();
        }
    }
    ParentState(const ParentState&) = delete;
    ParentState& operator=(const ParentState&) = delete;
    ParentState(ParentState&&) = delete;
    ParentState& operator=(ParentState&&) = delete;

    Handles handles;

private:
    static constexpr std::chrono::milliseconds kBriefFlush{100};

    PathRecordingServer m_answering;
    SilentServer m_silent;
    bool m_connected;
    /// The Provider's, which every test using this state keeps.
    FakeExportTransport* m_transport = nullptr;
};

// ── What the child does ──────────────────────────────────────────────────────

int Destroy(Handles& handles)
{
    handles = {};
    return 0;
}

int Replace(Handles& handles)
{
    const SilentServer server;
    mt::SdkBuilder builder;
    Configure(builder, server.Port(), mt::Protocol::Http);
    // The same profile name as the inherited one's.
    handles.provider = Build(builder);
    return handles.provider != nullptr ? 0 : 1;
}

int ExitNormally(Handles& handles)
{
    g_static_provider = std::move(handles.provider);
    handles = {};
    std::exit(0);  // NOLINT(concurrency-mt-unsafe) — running static destructors is the test
}

int ShutDown(Handles& handles)
{
    const auto start = Clock::now();
    const bool first = handles.provider->Shutdown(kLongShutdown) == mt::Status::AlreadyShutDown;
    const bool again = handles.provider->Shutdown(kLongShutdown) == mt::Status::AlreadyShutDown;
    return first && again && Clock::now() - start < kPrompt ? 0 : 1;
}

/// Release everything but @p last, and then that.
template <auto Last>
int ReleaseLast(Handles& handles)
{
    Handles rest;
    rest.*Last = std::move(handles.*Last);
    handles = {};
    rest = {};
    return 0;
}

struct ChildAction
{
    const char* name;
    int (*run)(Handles&);
};

constexpr std::array kActions{
    ChildAction{.name = "Destroy", .run = &Destroy},
    ChildAction{.name = "Replace", .run = &Replace},
    ChildAction{.name = "ExitNormally", .run = &ExitNormally},
    ChildAction{.name = "ShutDown", .run = &ShutDown},
    ChildAction{.name = "TracerLast", .run = &ReleaseLast<&Handles::tracer>},
    ChildAction{.name = "SpanLast", .run = &ReleaseLast<&Handles::span>},
    ChildAction{.name = "LoggerLast", .run = &ReleaseLast<&Handles::logger>},
    ChildAction{.name = "MeterLast", .run = &ReleaseLast<&Handles::meter>},
    ChildAction{.name = "CounterLast", .run = &ReleaseLast<&Handles::counter>},
    ChildAction{.name = "LeafReceiverLast", .run = &ReleaseLast<&Handles::receiver>},
};

class ForkDestroyTest : public ::testing::TestWithParam<std::tuple<Parent, ChildAction>>
{
};

std::string CaseName(const ::testing::TestParamInfo<ForkDestroyTest::ParamType>& info)
{
    static constexpr std::array<const char*, 5> kParents{
        "ConnectedHttp", "ConnectedGrpc", "MidExportHttp", "MidExportGrpc", "MidExportCustom"};
    return std::string{kParents.at(static_cast<std::size_t>(std::get<0>(info.param)))} + "_" +
           std::get<1>(info.param).name;
}

}  // namespace

TEST_P(ForkDestroyTest, ChildFinishesPromptly)
{
    const auto& [parent, action] = GetParam();
    ParentState state{parent};

    EXPECT_EQ(RunInForkedChild([&] { return action.run(state.handles); }), kChildSucceeded);
}

INSTANTIATE_TEST_SUITE_P(All,
                         ForkDestroyTest,
                         ::testing::Combine(::testing::Values(Parent::ConnectedHttp,
                                                              Parent::ConnectedGrpc,
                                                              Parent::MidExportHttp,
                                                              Parent::MidExportGrpc,
                                                              Parent::MidExportCustomTransport),
                                            ::testing::ValuesIn(kActions)),
                         CaseName);

namespace
{

/// Threads that record on every handle until this is destroyed.
class Recorders
{
public:
    explicit Recorders(const Handles& handles)
    {
        for (int i = 0; i < kThreads; ++i)
        {
            m_threads.emplace_back([&handles, this] { Run(handles); });
        }
    }
    ~Recorders()
    {
        m_stop.store(true);
        for (auto& thread : m_threads)
        {
            thread.join();
        }
    }
    Recorders(const Recorders&) = delete;
    Recorders& operator=(const Recorders&) = delete;
    Recorders(Recorders&&) = delete;
    Recorders& operator=(Recorders&&) = delete;

private:
    static constexpr int kThreads = 3;

    void Run(const Handles& handles) const
    {
        // Several series, so that a fork can catch the map changing.
        for (std::int64_t n = 0; !m_stop.load(); ++n)
        {
            RecordOneOfEach(handles);
            const mt::KeyValue series{.key = "n", .value = n};
            handles.counter->Add(1, {&series, 1});
            // Several leaves, for the same reason.
            (void)IngestOneSpan(*handles.receiver, "leaf-" + std::to_string(n));
        }
    }

    std::atomic<bool> m_stop{false};
    std::vector<std::thread> m_threads;
};

constexpr int kForksWhileRecording = 40;

/// End spans and emit records in the child, which take the locks the parent's
/// other threads were taking at the fork, and then release everything.
int RecordAndDestroy(Handles& handles)
{
    handles.tracer->StartSpan("child")->End();
    handles.logger->Emit({});
    const bool refused = IngestOneSpan(*handles.receiver, "child") == kIngestInChild;
    return Destroy(handles) + (refused ? 0 : 1);
}

}  // namespace

// The fork catches the queues' mutexes held, and the queues and the metric
// maps half changed. The open span ends in the child as it is released.
TEST(ForkDestroyWhileRecordingTest, ProviderAlive)
{
    ParentState state{Parent::ConnectedHttp};
    const Recorders recorders{state.handles};
    for (int i = 0; i < kForksWhileRecording; ++i)
    {
        ASSERT_EQ(RunInForkedChild([&] { return RecordAndDestroy(state.handles); }),
                  kChildSucceeded);
        ASSERT_EQ(RunInForkedChild([&] { return ExitNormally(state.handles); }), kChildSucceeded);
    }
}

// The Provider is gone before the fork; what it handed out is still in use, so
// the child releases the last references to the pipelines themselves.
TEST(ForkDestroyWhileRecordingTest, ProviderAlreadyDestroyed)
{
    ParentState state{Parent::ConnectedHttp};
    state.handles.provider.reset();
    const Recorders recorders{state.handles};
    for (int i = 0; i < kForksWhileRecording; ++i)
    {
        ASSERT_EQ(RunInForkedChild([&] { return RecordAndDestroy(state.handles); }),
                  kChildSucceeded);
    }
}

TEST(ForkDestroyTest, ReceiverTakesTheTestsPayload)
{
    const ParentState state{Parent::ConnectedHttp};
    EXPECT_EQ(IngestOneSpan(*state.handles.receiver, "leaf"), kLiveIngest);
}

TEST(ForkDestroyTest, ChildCountsTheSpanAndTheRecordItDrops)
{
    const ParentState state{Parent::ConnectedHttp};
    const auto dropped = [&]
    {
        return state.handles.provider->GetExporterHealth().drop_counters.at(
            static_cast<std::size_t>(mt::DropReason::PostShutdown));
    };

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      const std::uint64_t before = dropped();
                      state.handles.tracer->StartSpan("child")->End();
                      const bool span = dropped() == before + 1;
                      state.handles.logger->Emit({});
                      const bool record = dropped() == before + 2;
                      return span && record ? 0 : 1;
                  }),
              kChildSucceeded);
}

// The warning that a signal is off goes to the log sink, whose lock another
// thread may have held at the fork. The child does not log it.
TEST(ForkDestroyTest, AskingForASignalThatIsOffLogsNothingInTheChild)
{
    mt::SdkBuilder builder;
    ConfigurePipelines(builder);
    builder.WithExportTransport(std::make_unique<FakeExportTransport>(), {});
    const auto provider = Build(builder);

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      int logged = 0;
                      mt::SetLogSink([&](mt::LogLevel, std::string_view) { ++logged; });
                      (void)provider->GetLogger("off");
                      (void)provider->GetMeter("off");
                      return logged;
                  }),
              kChildSucceeded);
}

#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
// `_Fork` runs no `pthread_atfork` handler, so nothing marked the Provider. The
// parent's threads are idle, as the child may not rely on more after `_Fork`.
TEST(ForkDestroyTest, ChildOfUnderscoreForkLetsGo)
{
    ParentState state{Parent::ConnectedHttp};
    state.handles.span.reset();

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      const int shut_down = ShutDown(state.handles);
                      return shut_down + Destroy(state.handles);
                  },
                  std::chrono::seconds{10},
                  &::_Fork),
              kChildSucceeded);
}
#endif

TEST(ForkDestroyTest, ForkWhileAnotherThreadShutsDown)
{
    ParentState state{Parent::MidExportHttp};
    auto shutdown = std::async(std::launch::async,
                               [&] { return state.handles.provider->Shutdown(kLongShutdown); });
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      const int shut_down = ShutDown(state.handles);
                      return shut_down + Destroy(state.handles);
                  }),
              kChildSucceeded);
    EXPECT_NE(shutdown.get(), mt::Status::AlreadyShutDown);
}

TEST(ForkDestroyTest, ForkWhileAnotherThreadDestroysTheProvider)
{
    ParentState state{Parent::MidExportHttp};
    std::thread destroyer{[provider = std::move(state.handles.provider)]() mutable
                          { provider.reset(); }};
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    EXPECT_EQ(RunInForkedChild([&] { return RecordAndDestroy(state.handles); }), kChildSucceeded);
    destroyer.join();
}

TEST(ForkDestroyTest, Grandchild)
{
    ParentState state{Parent::MidExportHttp};

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      const bool grandchild =
                          RunInForkedChild([&] { return Destroy(state.handles); }) ==
                          kChildSucceeded;
                      return grandchild ? Destroy(state.handles) : 1;
                  }),
              kChildSucceeded);
}

TEST(ForkDestroyTest, ChildsOwnProviderInheritedByItsChild)
{
    ParentState state{Parent::ConnectedHttp};

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      state.handles = {};
                      ParentState own{Parent::MidExportHttp};
                      return RunInForkedChild([&] { return Destroy(own.handles); }) ==
                                     kChildSucceeded
                                 ? 0
                                 : 1;
                  }),
              kChildSucceeded);
}

namespace
{

/// The number of threads of this process.
std::size_t ThreadCount()
{
    const std::filesystem::directory_iterator tasks{"/proc/self/task"};
    return static_cast<std::size_t>(std::distance(begin(tasks), end(tasks)));
}

/// Whether it falls to @p count: a joined thread's entry can stay in /proc for
/// a moment.
bool ThreadCountFallsTo(std::size_t count)
{
    const auto deadline = Clock::now() + kPrompt;
    while (ThreadCount() > count && Clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return ThreadCount() == count;
}

}  // namespace

// The Provider a child builds exports, shuts down and joins its threads, also
// while the inherited one is still there and after it has gone.
TEST(ForkDestroyTest, ChildsOwnProviderWorks)
{
    ParentState state{Parent::MidExportHttp};
    PathRecordingServer server;
    const int port = server.Start();

    EXPECT_EQ(RunInForkedChild(
                  [&]
                  {
                      const std::size_t threads = ThreadCount();
                      mt::SdkBuilder builder;
                      Configure(builder, port, mt::Protocol::Http);
                      Handles own = TakeAll(Build(builder));
                      state.handles = {};
                      RecordOneOfEach(own);
                      if (own.provider->ForceFlush(kLongShutdown) != mt::Status::Completed)
                      {
                          return 1;
                      }
                      if (ThreadCount() <= threads)
                      {
                          return 2;
                      }
                      if (own.provider->Shutdown(kLongShutdown) != mt::Status::Completed)
                      {
                          return 3;
                      }
                      own = {};
                      return ThreadCountFallsTo(threads) ? 0 : 4;
                  }),
              kChildSucceeded);
    // The final metric collection may add one more.
    EXPECT_GE(server.WaitForPaths(kSignals, kGenerous).size(), kSignals);
}

// A child that closed its copy of the connection must not have ended or
// written to the parent's. The server accepts one connection only.
TEST(ForkDestroyTest, ParentsConnectionStillExports)
{
    for (const mt::Protocol protocol : {mt::Protocol::Http, mt::Protocol::Grpc})
    {
        PathRecordingServer server{{.grpc = protocol == mt::Protocol::Grpc}};
        mt::SdkBuilder builder;
        Configure(builder, server.Start(), protocol);
        Handles handles = TakeAll(Build(builder));
        RecordOneOfEach(handles);
        ASSERT_EQ(handles.provider->ForceFlush(kGenerous), mt::Status::Completed);

        ASSERT_EQ(RunInForkedChild([&] { return ExitNormally(handles); }), kChildSucceeded);

        const std::size_t before = server.WaitForPaths(kSignals, kGenerous).size();
        RecordOneOfEach(handles);
        EXPECT_EQ(handles.provider->ForceFlush(kGenerous), mt::Status::Completed);
        EXPECT_EQ(server.WaitForPaths(before + kSignals, kGenerous).size(), before + kSignals);
        EXPECT_EQ(handles.provider->Shutdown(kGenerous), mt::Status::Completed);
    }
}
