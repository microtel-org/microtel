// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <memory>
#include <utility>

#include <sys/types.h>

namespace microtel::sdk
{

/// @brief Remembers the process it was created in.
///
/// Compares both the count of fork child handler runs and the process id. The
/// count alone misses a child whose handler did not run (it could not be
/// installed, or the child came from a raw `clone()`); the id alone misses a
/// child that was given the id of an ancestor.
///
/// Not for a hot path: `Inherited` makes a system call.
///
/// @threadsafety Immutable; thread-safe.
class ProcessMark
{
public:
    ProcessMark() noexcept;

    /// @brief Whether this process is a fork of the one the mark was made in.
    [[nodiscard]] bool Inherited() const noexcept;

private:
    std::size_t m_fork_count;
    pid_t m_pid;
};

/// @brief Something the fork child handler closes in the child: a record queue
///        that spans and log records of the child would otherwise block on.
class ForkClosable
{
public:
    /// @brief Refuse everything from now on, without waiting for a lock that a
    ///        thread of the parent held at the fork.
    ///
    /// @pre Called in a forked child, before it has a second thread.
    /// @note Must be async-signal-safe: no lock, no allocation.
    virtual void CloseInForkedChild() noexcept = 0;

    ForkClosable(const ForkClosable&) = delete;
    ForkClosable& operator=(const ForkClosable&) = delete;
    ForkClosable(ForkClosable&&) = delete;
    ForkClosable& operator=(ForkClosable&&) = delete;

protected:
    ForkClosable() noexcept = default;
    ~ForkClosable() = default;
};

/// How many `ForkClosable`s can be registered at once. A Provider has two; one
/// that a tracer or logger keeps alive after its Provider counts as well.
inline constexpr std::size_t kMaxForkClosables = 64;

/// @brief Have the fork child handler close @p closable from now on.
///
/// A child also inherits the registrations, already closed, and nothing undoes
/// those of the objects it abandons. They stay registered while there is room,
/// because a child may go on using an inherited tracer and fork in turn. When
/// no slot is free, @p closable takes the place of one of them; so many
/// generations of processes do not use the slots up. With `kMaxForkClosables`
/// registered that this process created, this does nothing: a child may then
/// block on this one.
///
/// Not left to the provider registry: a tracer keeps the span processor alive
/// after its Provider has left that.
///
/// @param closable borrowed until `DeregisterForkClosable`. Fully constructed.
/// @threadsafety Thread-safe, lock-free, allocation-free.
void RegisterForkClosable(ForkClosable& closable) noexcept;

/// @brief Undo `RegisterForkClosable`, before @p closable begins to go away.
/// @threadsafety Thread-safe, lock-free, allocation-free.
void DeregisterForkClosable(ForkClosable& closable) noexcept;

/// @brief Close every registered `ForkClosable`, and mark its registration as
///        inherited. For the fork child handler.
/// @note Async-signal-safe.
void CloseForkClosables() noexcept;

/// @brief An object that a forked child gave up instead of destroying. Links
///        itself into a list, so that giving up needs no allocation.
class Abandonable
{
public:
    /// @brief Keep @p object for the rest of the process, reachable from a
    ///        global so that a leak checker does not report it.
    ///
    /// @param object its owner's last use of it; nothing destroys it any more.
    /// @threadsafety Thread-safe, lock-free, allocation-free.
    static void Abandon(Abandonable& object) noexcept;

protected:
    Abandonable() noexcept = default;
    ~Abandonable() = default;

public:
    Abandonable(const Abandonable&) = delete;
    Abandonable& operator=(const Abandonable&) = delete;
    Abandonable(Abandonable&&) = delete;
    Abandonable& operator=(Abandonable&&) = delete;

private:
    Abandonable* m_next = nullptr;
};

/// @brief What `MakeForkAware` allocates: the object, and the process it was
///        created in.
template <typename T>
struct ForkAwareHolder : Abandonable
{
    template <typename... Args>
    explicit ForkAwareHolder(std::in_place_t /*tag*/, Args&&... args)
        : value(std::forward<Args>(args)...)
    {
    }

    ProcessMark process;
    T value;
};

/// @brief `std::make_shared`, except that the last reference destroys the
///        object only in the process that created it. A forked child that lets
///        go of an inherited one abandons it (issue #666).
///
/// For whatever owns a thread, a lock or a connection, or may be changed under
/// a lock. In the child of a `fork()` none of these can be destroyed:
///
/// - The threads do not exist. Joining or detaching one is no way out either:
///   glibc's `fork` puts their stacks, and the thread descriptors in them, in
///   its stack cache, so a `pthread_t` from before the fork may by now name a
///   thread the child started itself. And `~thread` on a joinable one
///   terminates.
/// - `pthread_cond_destroy` waits for waiters that do not exist.
/// - A container, or an nghttp2 or OpenSSL session, that a missing thread was
///   changing at the fork is not in a state its destructor can handle.
///
/// So no destructor runs at all: not the object's, nor those of its members,
/// and the inherited references it holds stay taken. The kernel frees the
/// memory and closes the child's copies of the descriptors when the child
/// exits or execs.
///
/// @tparam T the object's type.
/// @param args forwarded to its constructor.
/// @return its first owner. Two pointers and an allocation more than
///         `make_shared`; copying and dereferencing cost the same.
template <typename T, typename... Args>
[[nodiscard]] std::shared_ptr<T> MakeForkAware(Args&&... args)
{
    using Holder = ForkAwareHolder<T>;
    struct Release
    {
        void operator()(Holder* holder) const noexcept
        {
            std::unique_ptr<Holder> owned{holder};
            if (owned->process.Inherited())
            {
                Abandonable::Abandon(*owned.release());
            }
        }
    };

    std::unique_ptr<Holder, Release> owned{
        std::make_unique<Holder>(std::in_place, std::forward<Args>(args)...).release()};
    std::shared_ptr<Holder> holder{std::move(owned)};
    T* const value = &holder->value;
    return std::shared_ptr<T>{std::move(holder), value};
}

}  // namespace microtel::sdk
