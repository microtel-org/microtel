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

/// How `RunInForkedChild` reports a child that ended as it should.
inline constexpr const char* kChildSucceeded = "exited with 0";

/// @brief Fork a child that runs @p body and leaves through `_exit` with the
///        code it returns. @p body may leave through `std::exit` itself.
/// @return how the child ended. One still running after @p limit is killed by
///         its own alarm: "killed by signal 14".
inline std::string RunInForkedChild(const std::function<int()>& body,
                                    std::chrono::seconds limit = std::chrono::seconds{10})
{
    const pid_t pid = ::fork();
    if (pid == 0)
    {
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

/// A child of a process with threads may start threads of its own. TSAN ends
/// such a child unless it is told not to. In the one source file of a test
/// binary that includes this header and needs it.
#define MICROTEL_TSAN_ALLOW_THREADS_AFTER_FORK()                                                   \
    extern "C" const char* __tsan_default_options()                                                \
    {                                                                                              \
        return "die_after_fork=0";                                                                 \
    }                                                                                              \
    static_assert(true)
