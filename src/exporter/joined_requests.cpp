// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/joined_requests.hpp"

#include "microtel/error.hpp"
#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/wire_result.hpp"

#include "common/deadline.hpp"
#include "exporter/retry_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <span>
#include <vector>

namespace microtel::exporter
{

namespace
{

using SteadyClock = std::chrono::steady_clock;

/// @brief The batches `[first, first + count)` of one drain, as one request.
struct RequestRange
{
    std::size_t first = 0;
    std::size_t count = 0;
};

// A request not sent: lost as one whose retries ran out is.
[[nodiscard]] internal::WireResult NotSent() noexcept
{
    internal::WireResult result;
    result.retryable = true;
    return result;
}

/// @brief The time left until @p deadline, never negative.
[[nodiscard]] std::chrono::milliseconds Remaining(SteadyClock::time_point deadline) noexcept
{
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - SteadyClock::now());
    return std::max(left, std::chrono::milliseconds{0});
}

/// @brief Split one drain into requests by items and, when set, encoded size.
///        @p parts are the batches' encodings, index for index.
[[nodiscard]] std::vector<RequestRange> GroupIntoRequests(
    const JoinedRequestPolicy& policy,
    const std::vector<std::size_t>& items,
    const std::vector<internal::EncodedPayload>& parts)
{
    std::vector<RequestRange> requests;
    std::size_t items_in_request = 0;
    std::size_t bytes_in_request = 0;
    bool request_is_closed = true;
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        const std::size_t bytes = parts[i].Size();
        const bool alone = policy.isolate_empty_encodings && bytes == 0;
        const bool over_items = items_in_request + items.at(i) > policy.max_items;
        const bool over_bytes =
            policy.max_bytes != 0 && bytes_in_request + bytes > policy.max_bytes;
        if (request_is_closed || alone || over_items || over_bytes)
        {
            requests.push_back(RequestRange{.first = i, .count = 0});
            items_in_request = 0;
            bytes_in_request = 0;
        }
        ++requests.back().count;
        items_in_request += items.at(i);
        bytes_in_request += bytes;
        request_is_closed = alone;
    }
    return requests;
}

/// @brief One further attempt at @p request, from fresh encodings.
[[nodiscard]] internal::WireResult Resend(internal::IWireCodec& codec,
                                          const JoinedRequestPolicy& policy,
                                          const JoinedDrain& drain,
                                          const RequestRange& request)
{
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(request.count);
    bool lost_a_batch = false;
    for (std::size_t i = request.first; i < request.first + request.count; ++i)
    {
        parts.push_back(drain.encode(i));
        lost_a_batch = lost_a_batch || parts.back().Size() == 0;
    }
    if (policy.isolate_empty_encodings && request.count > 1 && lost_a_batch)
    {
        internal::WireResult result = NotSent();
        result.error = Error{.kind = Error::Kind::InternalFailure,
                             .message = "a batch of a joined request encoded to nothing",
                             .os_errno = 0};
        return result;
    }
    return codec.Send(policy.concatenate(parts), policy.export_deadline);
}

}  // namespace

void SendJoined(internal::IWireCodec& codec,
                RetryEngine& retry,
                const JoinedRequestPolicy& policy,
                const JoinedDrain& drain,
                std::vector<bool>& delivered)
{
    // Encode each batch once and split the drain into requests on those
    // encodings; a retry re-encodes its request (memory-model.md §3.1).
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(drain.items.size());
    for (std::size_t i = 0; i < drain.items.size(); ++i)
    {
        parts.push_back(drain.encode(i));
    }
    const std::vector<RequestRange> requests = GroupIntoRequests(policy, drain.items, parts);
    // Unless each request has its own, one deadline for the drain: a collector that does not answer
    // costs it one export_deadline, not one per request.
    //
    // A delivered request restarts it: a collector that answers, if late (a
    // retry after a restart), gets the rest of the drain, and only one that
    // has gone quiet for a whole export_deadline costs it.
    auto deadline = common::DeadlineAfter<SteadyClock>(policy.export_deadline);
    for (const RequestRange& request : requests)
    {
        const auto left =
            policy.deadline_per_request ? policy.export_deadline : Remaining(deadline);
        if (drain.stopped() || left <= std::chrono::milliseconds::zero())
        {
            retry.Abandon(NotSent(), policy.not_sent_stage, request.count);
            delivered.insert(delivered.end(), request.count, false);
            continue;
        }
        const internal::WireResult first = codec.Send(
            policy.concatenate(std::span{parts}.subspan(request.first, request.count)), left);
        // Resolved, retries included, before the next request is sent, so a
        // stream's items reach the collector in queue order.
        const bool sent = retry.Settle(
            first,
            [&codec, &policy, &drain, &request] { return Resend(codec, policy, drain, request); },
            policy.failure_stage,
            request.count);
        delivered.insert(delivered.end(), request.count, sent);
        if (sent)
        {
            deadline = common::DeadlineAfter<SteadyClock>(policy.export_deadline);
        }
    }
}

}  // namespace microtel::exporter
