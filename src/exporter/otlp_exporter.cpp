// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/otlp_exporter.hpp"

#include "microtel/internal/batch.hpp"

#include "exporter/retry_engine.hpp"
#include "wire/encoder/trace_request_concat.hpp"

#include <cstddef>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace microtel::exporter
{

OtlpExporter::OtlpExporter(internal::IOtlpEncoder* encoder,
                           internal::IWireCodec* codec,
                           OtlpExporterConfig config,
                           internal::IDiagnosticsSink* diag,
                           internal::ISteadyClock* clock) noexcept
    : Base(config.retry_policy, diag, clock),
      m_encoder(encoder),
      m_codec(codec),
      m_config(std::move(config))
{
    StartWorker();
}

// Named in the recorded error when a failed result carries no `Error`.
constexpr std::string_view kFailureStage = "export failed at wire codec";

OtlpExporter::~OtlpExporter() noexcept
{
    ShutdownAndJoinWorker();
}

void OtlpExporter::ExportGroup(std::vector<internal::BatchHandle>&& batches) noexcept
{
    EnqueueGroup(std::move(batches));
}

void OtlpExporter::ProcessBatches(std::vector<internal::BatchHandle>& batches,
                                  std::vector<bool>& delivered)
{
    FanOutAndProcess(batches, delivered);
}

internal::EncodedPayload OtlpExporter::EncodeRequest(
    const std::vector<internal::BatchHandle>& batches, std::size_t first, std::size_t count)
{
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(count);
    for (std::size_t i = first; i < first + count; ++i)
    {
        parts.push_back(m_encoder->Encode(batches.at(i)));
    }
    return wire::ConcatenateTraceRequests(parts);
}

std::vector<OtlpExporter::RequestRange> OtlpExporter::GroupIntoRequests(
    const std::vector<internal::BatchHandle>& batches,
    const std::vector<internal::EncodedPayload>& parts) const
{
    std::vector<RequestRange> requests;
    std::size_t spans_in_request = 0;
    std::size_t bytes_in_request = 0;
    for (std::size_t i = 0; i < batches.size(); ++i)
    {
        const std::size_t spans = batches[i].Spans().size();
        const std::size_t bytes = parts.at(i).Size();
        const bool over_spans = spans_in_request + spans > m_config.max_spans_per_request;
        const bool over_bytes = m_config.max_request_bytes != 0 &&
                                bytes_in_request + bytes > m_config.max_request_bytes;
        if (requests.empty() || over_spans || over_bytes)
        {
            requests.push_back(RequestRange{.first = i, .count = 0});
            spans_in_request = 0;
            bytes_in_request = 0;
        }
        ++requests.back().count;
        spans_in_request += spans;
        bytes_in_request += bytes;
    }
    return requests;
}

void OtlpExporter::FanOutAndProcess(const std::vector<internal::BatchHandle>& batches,
                                    std::vector<bool>& delivered)
{
    if (batches.empty())
    {
        return;
    }

    // Encode each batch once, then split the drain into requests on those
    // encodings: consecutive batches while the running span count stays
    // within max_spans_per_request and, when set, the running encoded size
    // within max_request_bytes (ICP 0036). A request holds at least one
    // batch, so a batch over either limit goes alone and whole. The grouping
    // is fixed here for the whole drain, so a retry below re-encodes exactly
    // the group its first attempt carried.
    std::vector<internal::EncodedPayload> parts;
    parts.reserve(batches.size());
    for (const auto& batch : batches)
    {
        parts.push_back(m_encoder->Encode(batch));
    }
    const std::vector<RequestRange> requests = GroupIntoRequests(batches, parts);

    std::vector<internal::EncodedPayload> payloads;
    payloads.reserve(requests.size());
    // Each request consumes its run of `parts`; nothing reads `parts` after.
    for (const auto& request : requests)
    {
        payloads.push_back(
            wire::ConcatenateTraceRequests(std::span{parts}.subspan(request.first, request.count)));
    }

    // Fan-out: all requests submitted concurrently; SendAll collapses N
    // sequential round trips into one (see ICP 0007).
    const auto results = m_codec->SendAll(std::move(payloads), m_config.export_deadline);

    // The fan-out counts as attempt 0. Exactly one outcome per request, and
    // intermediate retryable failures are attempts, not failed batches. A
    // retry re-encodes the whole request: bytes do not survive an attempt
    // (memory-model.md §3.1). `at()`: a codec returning more results than
    // requests throws into DrainQueue's catch rather than reading past the end.
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        const RequestRange& request = requests.at(i);
        const bool sent = Retry().Settle(
            results.at(i),
            [this, &batches, &request]
            {
                return m_codec->Send(EncodeRequest(batches, request.first, request.count),
                                     m_config.export_deadline);
            },
            kFailureStage,
            request.count);
        // Every batch in the request shares its outcome. Requests are
        // consecutive runs of `batches`, so this stays in batch order.
        delivered.insert(delivered.end(), request.count, sent);
    }
}

}  // namespace microtel::exporter
