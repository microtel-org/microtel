// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"  // InstrumentationScope
#include "microtel/internal/diagnostics_sink.hpp"
#include "microtel/internal/icurrent_span_source.hpp"
#include "microtel/internal/log_record_processor.hpp"
#include "microtel/log_record.hpp"
#include "microtel/logger.hpp"

#include "sdk/log_limits.hpp"

#include <memory>

namespace microtel::sdk
{

/// @brief Production `Logger` implementation for one instrumentation scope.
///
/// `Emit` stamps `observed_time` when unset, fills trace context from the active
/// span when `trace_id` is the invalid default, enforces the per-record
/// attribute limit, and hands the record to the processor tagged with this
/// logger's scope. The processor, current-span source and diagnostics sink are
/// reached through raw pointers, kept alive by `owner`, which the logger holds.
/// `SdkProvider` passes its `LogPipeline`, which is what lets a logger outlive
/// the provider: its records then drop as `PostShutdown` (issue #417). A test
/// fixture that keeps the pointees alive itself may pass `nullptr`. The
/// current-span source and diagnostics sink may be null (correlation / drop
/// accounting disabled respectively).
///
/// @threadsafety Thread-safe when the processor, span source, and sink are.
/// @noexcept `Emit` never throws (failures are counted, not reported).
/// @see docs/logs-design.md §1, §4, §5
class SdkLogger final : public microtel::Logger
{
public:
    /// @param processor, current_span_source, diagnostics borrowed; kept
    ///        alive by @p owner.
    /// @param owner shared owner of what the three pointers point at, or
    ///        `nullptr` when the caller guarantees they outlive the logger.
    ///        Type-erased: the logger only holds it. Touched once, here — the
    ///        `Emit` path pays no reference-count traffic.
    SdkLogger(internal::ILogRecordProcessor* processor,
              internal::InstrumentationScope scope,
              const internal::ICurrentSpanSource* current_span_source,
              internal::IDiagnosticsSink* diagnostics,
              LogLimitOptions limits,
              std::shared_ptr<const void> owner = nullptr) noexcept;

    ~SdkLogger() noexcept override = default;

    SdkLogger(const SdkLogger&) = delete;
    SdkLogger& operator=(const SdkLogger&) = delete;
    SdkLogger(SdkLogger&&) noexcept = default;
    SdkLogger& operator=(SdkLogger&&) noexcept = default;

    void Emit(LogRecord record) noexcept override;

private:
    void FillTraceContext(LogRecord& record) const noexcept;

    internal::ILogRecordProcessor* m_processor;
    internal::InstrumentationScope m_scope;
    const internal::ICurrentSpanSource* m_current_span_source;
    internal::IDiagnosticsSink* m_diagnostics;
    LogLimitOptions m_limits;
    std::shared_ptr<const void> m_owner;
};

}  // namespace microtel::sdk
