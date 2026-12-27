// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/encoded_payload.hpp"
#include "microtel/internal/wire_codec.hpp"

#include "exporter/retry_engine.hpp"

#include <chrono>
#include <cstddef>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace microtel::exporter
{

/// @brief How one signal's drain is joined into requests: what the metric and
///        leaf log exporters give `SendJoined`.
struct JoinedRequestPolicy
{
    /// @brief Most items (data points, log records) in one request. A batch is
    ///        never split: one larger than this goes as a request of its own.
    std::size_t max_items = 0;
    /// @brief Most encoded bytes in one request; 0 for no cap. A batch over it
    ///        alone still goes alone and whole.
    std::size_t max_bytes = 0;
    /// @brief The deadline of each attempt, and, unless
    ///        `deadline_per_request`, the drain's.
    std::chrono::milliseconds export_deadline{0};
    /// @brief Give every request its own `export_deadline`, so that one that
    ///        fails, however long that takes, does not cost the rest of the
    ///        drain (leaf logs, ICP 0056). When false, the requests share one,
    ///        restarted by each request delivered (metrics, ICP 0054).
    bool deadline_per_request = false;
    /// @brief The signal's `wire::Concatenate*Requests`.
    internal::EncodedPayload (*concatenate)(std::span<internal::EncodedPayload>) = nullptr;
    /// @brief The error recorded when a failed result carries none. Borrowed.
    std::string_view failure_stage;
    /// @brief The error recorded for a request that was not sent. Borrowed.
    std::string_view not_sent_stage;
    /// @brief Never join a batch whose encoding is empty, as one whose encoder
    ///        ran out of memory is: it would vanish from the request and yet
    ///        be counted as delivered with it. It goes alone, so the codec
    ///        decides; a joined request whose re-encoding loses a batch is
    ///        not sent, and stays retryable.
    bool isolate_empty_encodings = false;
};

/// @brief One drain of an exporter's queue. The batches themselves stay with
///        the exporter, which `encode` reads by index.
struct JoinedDrain
{
    /// @brief The items of each batch, in queue order.
    std::vector<std::size_t> items;
    /// @brief Encode the batch of this index. May throw.
    std::function<internal::EncodedPayload(std::size_t)> encode;
    /// @brief Whether `Shutdown` has stopped waiting, so nothing more is sent.
    std::function<bool()> stopped;
};

/// @brief Join one drain's batches into requests and send them one after
///        another, in queue order
///        (`docs/leaf-concentrator-design.md` §3.6.1; ICP 0054, ICP 0056).
///
/// Each request is resolved, retries included, before the next is sent, so the
/// order of one stream's items on the wire is the queue's. Once `stopped` says
/// so, or, unless the policy sets `deadline_per_request`, once the drain's
/// deadline has passed, the rest are not sent, and each of their batches is
/// counted as failed (`retry_budget_exhausted`).
///
/// The split into requests is fixed for the drain, and a retry re-encodes its
/// request (`docs/memory-model.md` §3.1).
///
/// @param delivered appended to, one entry per batch in order: whether it was
///        exported. What was appended stays if this throws part-way.
/// @throws whatever `encode` or `codec.Send` throws.
/// @threadsafety The exporter's worker thread only.
void SendJoined(internal::IWireCodec& codec,
                RetryEngine& retry,
                const JoinedRequestPolicy& policy,
                const JoinedDrain& drain,
                std::vector<bool>& delivered);

}  // namespace microtel::exporter
