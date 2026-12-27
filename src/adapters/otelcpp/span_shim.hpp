// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/span.hpp"

#include "adapters/otelcpp/abi_guard.hpp"
#include "adapters/otelcpp/attribute_conversion.hpp"
#include "adapters/otelcpp/context_conversion.hpp"
#include "adapters/otelcpp/shim_options.hpp"

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <opentelemetry/common/attribute_value.h>
#include <opentelemetry/common/key_value_iterable.h>
#include <opentelemetry/common/timestamp.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/trace/span.h>
#include <opentelemetry/trace/span_context.h>
#include <opentelemetry/trace/span_metadata.h>
#include <opentelemetry/trace/trace_state.h>

/// @file
/// `SpanShim` — implements `opentelemetry::trace::Span` (ABI v1) over a
/// `microtel::SpanHandle`. Every otel-cpp call forwards onto the underlying
/// microtel span; attribute values route through `ConvertAttributeValue`
/// (ICP 0015, with the byte-span limit of ICP 0033), identities through
/// `context_conversion.hpp`.

namespace microtel::adapters::otelcpp
{

namespace detail
{

/// @brief `a + b`, or the nearest representable value.
[[nodiscard]] constexpr std::int64_t SaturatingAdd(std::int64_t a, std::int64_t b) noexcept
{
    using Limits = std::numeric_limits<std::int64_t>;
    if (b > 0)
    {
        return a > Limits::max() - b ? Limits::max() : a + b;
    }
    return a < Limits::min() - b ? Limits::min() : a + b;
}

/// @brief `a - b`, or the nearest representable value.
[[nodiscard]] constexpr std::int64_t SaturatingSubtract(std::int64_t a, std::int64_t b) noexcept
{
    using Limits = std::numeric_limits<std::int64_t>;
    if (b < 0)
    {
        return a > Limits::max() + b ? Limits::max() : a - b;
    }
    return a < Limits::min() + b ? Limits::min() : a - b;
}

/// @brief @p from moved by the time between two steady timestamps, which come
///        from the application and can be anything. Saturates, and never
///        returns zero, which microtel's `End` takes for "now".
[[nodiscard]] constexpr std::chrono::system_clock::time_point ShiftedBySteadyTime(
    std::chrono::system_clock::time_point from,
    std::chrono::steady_clock::time_point steady_from,
    std::chrono::steady_clock::time_point steady_to) noexcept
{
    using SystemDuration = std::chrono::system_clock::duration;
    const std::chrono::steady_clock::duration elapsed{SaturatingSubtract(
        steady_to.time_since_epoch().count(), steady_from.time_since_epoch().count())};
    const SystemDuration shifted{
        SaturatingAdd(from.time_since_epoch().count(),
                      std::chrono::duration_cast<SystemDuration>(elapsed).count())};
    return std::chrono::system_clock::time_point{
        shifted == SystemDuration::zero() ? SystemDuration{1} : shifted};
}

}  // namespace detail

/// @brief When a span started, on both clocks. Set only for a span whose
///        `StartSpanOptions::start_steady_time` the application gave.
struct SteadyStart
{
    std::chrono::system_clock::time_point system;
    std::chrono::steady_clock::time_point steady;
};

/// @brief An otel-cpp span backed by a microtel span.
///
/// Owns the `SpanHandle`; the handle's RAII auto-end fires when the shim is
/// destroyed, satisfying otel-cpp's "destructor ends the span" contract
/// without a second `End` call. A span with a `SteadyStart` is the exception:
/// the handle would end it on the system clock, so the shim's destructor ends
/// it first, unless the application did.
///
/// `IsRecording` reports microtel's sampling decision: microtel has no
/// record-without-export state, so recording and sampled coincide.
///
/// @threadsafety Externally synchronized (per-span), matching the underlying
///               `microtel::Span` contract.
/// @noexcept All methods; failures inside the SDK drop and count per rule 14.
class SpanShim final : public opentelemetry::trace::Span
{
public:
    /// @param span    the microtel span to forward onto. Must be non-null,
    ///                which `Tracer::StartSpan` guarantees; a null handle is UB.
    /// @param options the shim options, normally the creating tracer's.
    /// @param start   what `End` measures the duration from, if the
    ///                application chose the steady start time.
    explicit SpanShim(microtel::SpanHandle span,
                      ShimOptions options = {},
                      std::optional<SteadyStart> start = std::nullopt) noexcept
        : m_span{std::move(span)},
          m_trace_state{ToOtelTraceState(m_span->GetContext().trace_state)},
          m_options{options},
          m_start{start}
    {
    }

    ~SpanShim() noexcept override
    {
        if (m_start.has_value())
        {
            End({});
        }
    }

    SpanShim(const SpanShim&) = delete;
    SpanShim& operator=(const SpanShim&) = delete;
    SpanShim(SpanShim&&) = delete;
    SpanShim& operator=(SpanShim&&) = delete;

    // The overrides below would otherwise hide the base class's non-virtual
    // convenience overloads (initializer-list and iterable-template forms).
    using opentelemetry::trace::Span::AddEvent;

    void SetAttribute(opentelemetry::nostd::string_view key,
                      const otel_common::AttributeValue& value) noexcept override
    {
        auto converted = ConvertAttributeValue(value, m_options);
        if (converted.has_value())
        {
            m_span->SetAttribute(ToStringView(key), *std::move(converted));
        }
    }

    void AddEvent(opentelemetry::nostd::string_view name) noexcept override
    {
        m_span->AddEvent(ToStringView(name));
    }

    void AddEvent(opentelemetry::nostd::string_view name,
                  otel_common::SystemTimestamp timestamp) noexcept override
    {
        m_span->AddEvent(
            ToStringView(name), {}, static_cast<std::chrono::system_clock::time_point>(timestamp));
    }

    void AddEvent(opentelemetry::nostd::string_view name,
                  otel_common::SystemTimestamp timestamp,
                  const otel_common::KeyValueIterable& attributes) noexcept override
    {
        const std::vector<microtel::KeyValue> converted = ConvertKeyValues(attributes, m_options);
        m_span->AddEvent(ToStringView(name),
                         microtel::AttributeSpan{converted},
                         static_cast<std::chrono::system_clock::time_point>(timestamp));
    }

    void SetStatus(opentelemetry::trace::StatusCode code,
                   opentelemetry::nostd::string_view description) noexcept override
    {
        m_span->SetStatus(ToMicrotelStatusCode(code), ToStringView(description));
    }

    void UpdateName(opentelemetry::nostd::string_view name) noexcept override
    {
        m_span->UpdateName(ToStringView(name));
    }

    /// @brief End the span.
    ///
    /// otel-cpp expresses an explicit end time on the steady clock; microtel's
    /// `End` takes system time. A set steady end time is mapped through the
    /// current steady→system offset — exact for "now", approximate in
    /// proportion to how far in the past the caller's timestamp lies. A
    /// zero-valued option forwards microtel's own "now" sentinel unchanged.
    ///
    /// A span with a `SteadyStart` ends at its start plus the time between the
    /// two steady timestamps instead, as in otel-cpp's SDK. Only its first `End`
    /// counts.
    void End(const opentelemetry::trace::EndSpanOptions& options = {}) noexcept override
    {
        const std::chrono::steady_clock::time_point end{options.end_steady_time.time_since_epoch()};
        const bool ends_now = end == std::chrono::steady_clock::time_point{};
        if (m_start.has_value())
        {
            if (!std::exchange(m_ended, true))
            {
                m_span->End(
                    detail::ShiftedBySteadyTime(m_start->system,
                                                m_start->steady,
                                                ends_now ? std::chrono::steady_clock::now() : end));
            }
            return;
        }
        if (ends_now)
        {
            m_span->End();
            return;
        }
        m_span->End(detail::ShiftedBySteadyTime(
            std::chrono::system_clock::now(), std::chrono::steady_clock::now(), end));
    }

    [[nodiscard]] opentelemetry::trace::SpanContext GetContext() const noexcept override
    {
        return ToOtelSpanContext(m_span->GetContext(), m_trace_state);
    }

    [[nodiscard]] bool IsRecording() const noexcept override
    {
        return m_span->IsSampled();
    }

private:
    [[nodiscard]] static std::string_view ToStringView(
        opentelemetry::nostd::string_view view) noexcept
    {
        return {view.data(), view.size()};
    }

    [[nodiscard]] static microtel::StatusCode ToMicrotelStatusCode(
        opentelemetry::trace::StatusCode code) noexcept
    {
        switch (code)
        {
            case opentelemetry::trace::StatusCode::kOk:
                return microtel::StatusCode::Ok;
            case opentelemetry::trace::StatusCode::kError:
                return microtel::StatusCode::Error;
            case opentelemetry::trace::StatusCode::kUnset:
                return microtel::StatusCode::Unset;
        }
        return microtel::StatusCode::Unset;
    }

    microtel::SpanHandle m_span;
    /// Converted once: a span's context never changes, and the conversion
    /// allocates when the trace state is not empty.
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::TraceState> m_trace_state;
    ShimOptions m_options;
    std::optional<SteadyStart> m_start;
    bool m_ended = false;  ///< kept only for a span with an `m_start`
};

}  // namespace microtel::adapters::otelcpp
