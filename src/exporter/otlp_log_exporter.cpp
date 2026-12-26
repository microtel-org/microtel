// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#include "exporter/otlp_log_exporter.hpp"

#include "microtel/internal/encoded_payload.hpp"

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

namespace microtel::exporter
{

// Named in the recorded error when a failed result carries no `Error`.
constexpr std::string_view kFailureStage = "log export failed at wire codec";

OtlpLogExporter::OtlpLogExporter(internal::ILogEncoder* encoder,
                                 internal::IWireCodec* codec,
                                 OtlpLogExporterConfig config,
                                 internal::IDiagnosticsSink* diag,
                                 internal::ISteadyClock* clock) noexcept
    : Base(config.retry_policy, diag, clock),
      m_encoder(encoder),
      m_codec(codec),
      m_config(std::move(config))
{
    StartWorker();
}

OtlpLogExporter::~OtlpLogExporter() noexcept
{
    ShutdownAndJoinWorker();
}

void OtlpLogExporter::ProcessBatches(std::vector<internal::LogBatchHandle>& batches,
                                     std::vector<bool>& delivered)
{
    std::vector<internal::EncodedPayload> payloads;
    payloads.reserve(batches.size());
    for (const auto& batch : batches)
    {
        payloads.push_back(m_encoder->Encode(batch));
    }
    const auto results = m_codec->SendAll(std::move(payloads), m_config.export_deadline);
    // The fan-out counts as attempt 0. Exactly one outcome per batch:
    // intermediate retryable failures are attempts, not failed batches.
    // `at()`: a codec returning more results than batches throws into
    // DrainQueue's catch rather than reading past the end.
    for (std::size_t i = 0; i < results.size(); ++i)
    {
        const auto& batch = batches.at(i);
        delivered.push_back(Retry().Settle(
            results.at(i),
            [this, &batch]
            { return m_codec->Send(m_encoder->Encode(batch), m_config.export_deadline); },
            kFailureStage));
    }
}

}  // namespace microtel::exporter
