// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/otlp_leaf_log_exporter.hpp"

#include "microtel/internal/log_batch.hpp"

#include "exporter/joined_requests.hpp"
#include "wire/encoder/trace_request_concat.hpp"

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace microtel::exporter
{

// Named in the recorded error when a failed result carries no `Error`.
constexpr std::string_view kFailureStage = "leaf log export failed at wire codec";
constexpr std::string_view kNotSentStage = "leaf log export: not sent, Shutdown had timed out";

OtlpLeafLogExporter::OtlpLeafLogExporter(internal::ILogEncoder* encoder,
                                         internal::IWireCodec* codec,
                                         OtlpLeafLogExporterConfig config,
                                         internal::IDiagnosticsSink* diag,
                                         internal::ISteadyClock* clock) noexcept
    : Base(config.retry_policy, diag, clock),
      m_encoder(encoder),
      m_codec(codec),
      m_config(std::move(config))
{
    StartWorker();
}

OtlpLeafLogExporter::~OtlpLeafLogExporter() noexcept
{
    ShutdownAndJoinWorker();
}

void OtlpLeafLogExporter::ProcessBatches(std::vector<internal::LogBatchHandle>& batches,
                                         std::vector<bool>& delivered)
{
    std::vector<std::size_t> records;
    records.reserve(batches.size());
    for (const auto& batch : batches)
    {
        records.push_back(batch.Records().size());
    }
    SendJoined(*m_codec,
               Retry(),
               JoinedRequestPolicy{.max_items = m_config.max_records_per_request,
                                   .max_bytes = m_config.max_request_bytes,
                                   .export_deadline = m_config.export_deadline,
                                   .deadline_per_request = true,
                                   .concatenate = &wire::ConcatenateLogsRequests,
                                   .failure_stage = kFailureStage,
                                   .not_sent_stage = kNotSentStage,
                                   .isolate_empty_encodings = true},
               JoinedDrain{.items = std::move(records),
                           .encode = [this, &batches](std::size_t i)
                           { return m_encoder->Encode(batches.at(i)); },
                           .stopped = [this] { return ShutdownTimedOut(); }},
               delivered);
}

}  // namespace microtel::exporter
