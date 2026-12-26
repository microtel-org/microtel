// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// A one-connection h2c server on 127.0.0.1 that answers every request with
// success, over OTLP/HTTP or OTLP/gRPC, and records its `:path`.
//
// Cut down from tests/integration/otelcpp_shim/wire_conformance_test.cpp's
// CapturingHttp2Server: it records paths only.

#pragma once

#include <nghttp2/nghttp2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace microtel::testing
{

/// How a `PathRecordingServer` behaves.
struct PathRecordingServerOptions
{
    /// Answer as an OTLP/gRPC receiver: an empty message and `grpc-status: 0`.
    /// Otherwise an empty 200.
    bool grpc = false;
    /// Accept the TCP connection, then say nothing for this long, so the
    /// client stays inside its HTTP/2 handshake.
    std::chrono::milliseconds handshake_delay{0};
    /// Start with a full accept queue, so that Linux drops the client's first
    /// SYN and its TCP connect takes the retransmission timeout, about 1 s.
    bool drop_first_syn = false;
};

/// See the file comment.
class PathRecordingServer
{
public:
    explicit PathRecordingServer(PathRecordingServerOptions options = {}) : m_options(options) {}
    ~PathRecordingServer()
    {
        Stop();
    }
    PathRecordingServer(const PathRecordingServer&) = delete;
    PathRecordingServer& operator=(const PathRecordingServer&) = delete;
    PathRecordingServer(PathRecordingServer&&) = delete;
    PathRecordingServer& operator=(PathRecordingServer&&) = delete;

    /// Bind, listen and start serving. Returns the port, or -1.
    int Start()
    {
        m_listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (m_listen_fd < 0)
        {
            return -1;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
        if (::bind(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
            ::listen(m_listen_fd, m_options.drop_first_syn ? 0 : 1) < 0 ||
            ::getsockname(m_listen_fd, reinterpret_cast<sockaddr*>(&addr), &len) < 0)
        // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
        {
            ::close(m_listen_fd);
            m_listen_fd = -1;
            return -1;
        }
        if (m_options.drop_first_syn)
        {
            m_filler_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
            (void)::connect(m_filler_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        }
        m_thread = std::thread([this, listen_fd = m_listen_fd] { Serve(listen_fd); });
        return ntohs(addr.sin_port);
    }

    /// Wait until @p count requests have arrived or @p timeout passes.
    [[nodiscard]] std::vector<std::string> WaitForPaths(std::size_t count,
                                                        std::chrono::milliseconds timeout) const
    {
        constexpr std::chrono::milliseconds kPoll{5};
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (Paths().size() < count && std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(kPoll);
        }
        return Paths();
    }

    void Stop()
    {
        m_stop.store(true, std::memory_order_release);
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        // After the join: the thread polls this descriptor, and its number can
        // be reused as soon as it is closed.
        if (m_listen_fd >= 0)
        {
            ::close(m_listen_fd);
            m_listen_fd = -1;
        }
    }

private:
    struct SessionCtx
    {
        int fd = -1;
        PathRecordingServer* server = nullptr;
        std::unordered_map<std::int32_t, std::string> paths;
    };

    [[nodiscard]] std::vector<std::string> Paths() const
    {
        const std::scoped_lock lock{m_mu};
        return m_paths;
    }

    /// Leave the filler queued until the client's first SYN is long gone, and
    /// take it out before the second.
    void DrainFiller(int listen_fd) const
    {
        constexpr std::chrono::milliseconds kQueueFull{500};
        std::this_thread::sleep_for(kQueueFull);
        ::close(::accept(listen_fd, nullptr, nullptr));
        ::close(m_filler_fd);
    }

    void Serve(int listen_fd)
    {
        if (m_options.drop_first_syn)
        {
            DrainFiller(listen_fd);
        }
        constexpr int kAcceptPollMs = 20;
        pollfd pfd{.fd = listen_fd, .events = POLLIN, .revents = 0};
        while (::poll(&pfd, 1, kAcceptPollMs) <= 0)
        {
            if (m_stop.load(std::memory_order_acquire))
            {
                return;
            }
        }
        const int fd = ::accept(listen_fd, nullptr, nullptr);
        if (fd < 0)
        {
            return;
        }
        if (HoldHandshake())
        {
            RunSession(fd);
        }
        ::close(fd);
    }

    /// Wait out `handshake_delay`. False if `Stop` was called meanwhile.
    [[nodiscard]] bool HoldHandshake() const
    {
        constexpr std::chrono::milliseconds kPoll{5};
        const auto deadline = std::chrono::steady_clock::now() + m_options.handshake_delay;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (m_stop.load(std::memory_order_acquire))
            {
                return false;
            }
            std::this_thread::sleep_for(kPoll);
        }
        return true;
    }

    void RunSession(int fd)
    {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg,hicpp-signed-bitwise)
        ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
        SessionCtx ctx{.fd = fd, .server = this, .paths = {}};

        nghttp2_session_callbacks* cbs = nullptr;
        ::nghttp2_session_callbacks_new(&cbs);
        ::nghttp2_session_callbacks_set_send_callback(cbs, SendCb);
        ::nghttp2_session_callbacks_set_recv_callback(cbs, RecvCb);
        ::nghttp2_session_callbacks_set_on_header_callback(cbs, OnHeaderCb);
        ::nghttp2_session_callbacks_set_on_frame_recv_callback(cbs, OnFrameRecvCb);
        nghttp2_session* session = nullptr;
        ::nghttp2_session_server_new(&session, cbs, &ctx);
        ::nghttp2_session_callbacks_del(cbs);
        ::nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, nullptr, 0);

        constexpr int kPollMs = 50;
        constexpr std::chrono::seconds kSessionLimit{10};
        const auto deadline = std::chrono::steady_clock::now() + kSessionLimit;
        while (!m_stop.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline && PumpOnce(session, fd, kPollMs))
        {
        }
        ::nghttp2_session_send(session);
        ::nghttp2_session_del(session);
    }

    [[nodiscard]] static bool PumpOnce(nghttp2_session* session, int fd, int poll_ms)
    {
        ::nghttp2_session_send(session);
        pollfd pfd{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, poll_ms) <= 0)
        {
            return true;
        }
        if (::nghttp2_session_recv(session) != 0)
        {
            return false;
        }
        ::nghttp2_session_send(session);
        return true;
    }

    static ssize_t SendCb(
        nghttp2_session* /*s*/, const std::uint8_t* data, std::size_t len, int /*flags*/, void* ud)
    {
        const int fd = static_cast<SessionCtx*>(ud)->fd;
        ssize_t n = ::write(fd, data, len);
        while (n < 0 && errno == EINTR)
        {
            n = ::write(fd, data, len);
        }
        if (n < 0)
        {
            return (errno == EAGAIN || errno == EWOULDBLOCK)
                       ? static_cast<ssize_t>(NGHTTP2_ERR_WOULDBLOCK)
                       : static_cast<ssize_t>(NGHTTP2_ERR_CALLBACK_FAILURE);
        }
        return n;
    }

    static ssize_t RecvCb(
        nghttp2_session* /*s*/, std::uint8_t* buf, std::size_t len, int /*flags*/, void* ud)
    {
        const int fd = static_cast<SessionCtx*>(ud)->fd;
        ssize_t n = ::read(fd, buf, len);
        while (n < 0 && errno == EINTR)
        {
            n = ::read(fd, buf, len);
        }
        if (n == 0)
        {
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        if (n < 0)
        {
            return (errno == EAGAIN || errno == EWOULDBLOCK) ? NGHTTP2_ERR_WOULDBLOCK
                                                             : NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        return n;
    }

    // nghttp2_on_header_callback's 8-parameter signature is the C API's.
    // NOLINTNEXTLINE(readability-function-size)
    static int OnHeaderCb(nghttp2_session* /*s*/,
                          const nghttp2_frame* frame,
                          const std::uint8_t* name,
                          std::size_t namelen,
                          const std::uint8_t* value,
                          std::size_t valuelen,
                          std::uint8_t /*flags*/,
                          void* ud)
    {
        if (frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
        {
            return 0;
        }
        // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
        if (std::string_view{reinterpret_cast<const char*>(name), namelen} == ":path")
        {
            static_cast<SessionCtx*>(ud)->paths[frame->hd.stream_id].assign(
                reinterpret_cast<const char*>(value), valuelen);
        }
        // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
        return 0;
    }

    static int OnFrameRecvCb(nghttp2_session* s, const nghttp2_frame* frame, void* ud)
    {
        auto* ctx = static_cast<SessionCtx*>(ud);
        const bool end_stream = (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0U;
        const auto it = ctx->paths.find(frame->hd.stream_id);
        if (!end_stream || it == ctx->paths.end())
        {
            return 0;
        }
        {
            const std::scoped_lock lock{ctx->server->m_mu};
            ctx->server->m_paths.push_back(it->second);
        }
        ctx->paths.erase(it);

        Respond(s, frame->hd.stream_id, ctx->server->m_options.grpc);
        return 0;
    }

    /// nghttp2_nv is not const-correct; nghttp2 only reads the two buffers.
    [[nodiscard]] static nghttp2_nv Field(std::string_view name, std::string_view value) noexcept
    {
        // NOLINTBEGIN(cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-reinterpret-cast)
        return nghttp2_nv{.name = reinterpret_cast<std::uint8_t*>(const_cast<char*>(name.data())),
                          .value = reinterpret_cast<std::uint8_t*>(const_cast<char*>(value.data())),
                          .namelen = name.size(),
                          .valuelen = value.size(),
                          .flags = NGHTTP2_NV_FLAG_NONE};
        // NOLINTEND(cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-reinterpret-cast)
    }

    static void Respond(nghttp2_session* s, std::int32_t stream_id, bool grpc)
    {
        const std::array<nghttp2_nv, 2> fields{Field(":status", "200"),
                                               Field("content-type", "application/grpc")};
        if (!grpc)
        {
            ::nghttp2_submit_response(s, stream_id, fields.data(), 1, nullptr);
            return;
        }
        nghttp2_data_provider body{};
        body.read_callback = GrpcBodyCb;
        ::nghttp2_submit_response(s, stream_id, fields.data(), fields.size(), &body);
    }

    /// One empty gRPC message, then the status in the trailers.
    static ssize_t GrpcBodyCb(nghttp2_session* s,
                              std::int32_t stream_id,
                              std::uint8_t* buf,
                              std::size_t length,
                              std::uint32_t* data_flags,
                              nghttp2_data_source* /*source*/,
                              void* /*ud*/)
    {
        constexpr std::size_t kGrpcPrefixBytes = 5;
        if (length < kGrpcPrefixBytes)
        {
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        }
        std::fill_n(buf, kGrpcPrefixBytes, std::uint8_t{0});
        // NOLINTNEXTLINE(hicpp-signed-bitwise)
        *data_flags |= NGHTTP2_DATA_FLAG_EOF | NGHTTP2_DATA_FLAG_NO_END_STREAM;
        const nghttp2_nv status = Field("grpc-status", "0");
        ::nghttp2_submit_trailer(s, stream_id, &status, 1);
        return static_cast<ssize_t>(kGrpcPrefixBytes);
    }

    PathRecordingServerOptions m_options;
    int m_listen_fd = -1;
    int m_filler_fd = -1;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    mutable std::mutex m_mu;
    std::vector<std::string> m_paths;
};

}  // namespace microtel::testing
