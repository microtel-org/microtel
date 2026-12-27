// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Run code in a forked child with a time limit, and say how the child ended.

#pragma once

#include <cerrno>
#include <chrono>
#include <csignal>
#include <functional>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

namespace microtel::testing
{

/// 1 in a child that `RunInForkedChild` made, and in its descendants.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
inline int g_in_forked_child = 0;

/// How `RunInForkedChild` reports a child that ended as it should.
inline constexpr const char* kChildSucceeded = "exited with 0";

/// @brief Fork a child that runs @p body and leaves through `_exit` with the
///        code it returns. @p body may leave through `std::exit` itself.
/// @param fork_child makes the child: `fork`, or `_Fork`, which runs no
///        `pthread_atfork` handler.
/// @return how the child ended. One still running after @p limit is killed by
///         its own alarm: "killed by signal 14".
inline std::string RunInForkedChild(const std::function<int()>& body,
                                    std::chrono::seconds limit = std::chrono::seconds{10},
                                    pid_t (*fork_child)() = &::fork)
{
    const pid_t pid = fork_child();
    if (pid == 0)
    {
        g_in_forked_child = 1;
        (void)::signal(SIGALRM, SIG_DFL);
        ::alarm(static_cast<unsigned>(limit.count()));
        ::_exit(body());
    }
    if (pid < 0)
    {
        return "fork failed";
    }
    int status = 0;
    pid_t waited = ::waitpid(pid, &status, 0);
    while (waited < 0 && errno == EINTR)
    {
        waited = ::waitpid(pid, &status, 0);
    }
    if (WIFSIGNALED(status))
    {
        return "killed by signal " + std::to_string(WTERMSIG(status));
    }
    return "exited with " + std::to_string(WEXITSTATUS(status));
}

}  // namespace microtel::testing

/// What the sanitizers have to be told about children of a process with
/// threads. In the one source file of a test binary that needs it.
///
/// - Such a child may start threads of its own; TSAN would end it.
/// - What was reachable only from the stacks of the threads the child does not
///   have is lost, whoever wrote them; LSan would report it as the child exits.
///   The parent is still checked.
#define MICROTEL_SANITIZERS_AFTER_THREADED_FORK()                                                  \
    extern "C" const char* __tsan_default_options()                                                \
    {                                                                                              \
        return "die_after_fork=0";                                                                 \
    }                                                                                              \
    extern "C" int __lsan_is_turned_off()                                                          \
    {                                                                                              \
        return microtel::testing::g_in_forked_child;                                               \
    }                                                                                              \
    static_assert(true)
