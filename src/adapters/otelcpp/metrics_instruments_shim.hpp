// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/meter.hpp"

#include "adapters/otelcpp/abi_guard.hpp"
#include "adapters/otelcpp/attribute_conversion.hpp"
#include "adapters/otelcpp/shim_diagnostics.hpp"
#include "adapters/otelcpp/shim_options.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <opentelemetry/context/context.h>
#include <opentelemetry/metrics/async_instruments.h>
#include <opentelemetry/metrics/observer_result.h>
#include <opentelemetry/metrics/sync_instruments.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <sys/types.h>
#include <unistd.h>

/// @file
/// Instrument shims: otel-cpp sync and observable metric instruments (ABI v1)
/// over microtel's.
///
/// **Value mapping.** otel-cpp's Counter and Histogram measure in `uint64_t`;
/// microtel's in `int64_t`. Values up to `INT64_MAX` cast exactly; above it
/// the measurement is **dropped** — per ICP 0015's principle, preserve or
/// omit, never invent, and unlike attributes a measurement has no degraded
/// type to preserve into. (A single increment above 9.2 × 10¹⁸ does not occur
/// in practice.) `int64_t` / `double` instruments map exactly. Omissions —
/// and observer-callback exceptions caught below — are counted via
/// `shim_diagnostics.hpp` (ICP 0016), not through `microtel::Provider`'s own
/// diagnostics: that path is unreachable from here, since the conversion
/// fails above the SDK.
///
/// **Attributes** convert through `ConvertKeyValues` under the instrument's
/// `ShimOptions`: a byte-span attribute over the limit is left out and the
/// measurement kept. On a metric the attribute set is the series identity, so
/// that measurement lands in a different series (ICP 0033 §5; see README).
///
/// **Context parameters** on `Add`/`Record` carry exemplar correlation in
/// otel-cpp; microtel has no exemplar surface in v1, so they are ignored.

namespace microtel::adapters::otelcpp
{

namespace detail
{

/// @brief True when a `uint64_t` measurement is representable as `int64_t`.
[[nodiscard]] constexpr bool FitsInt64(std::uint64_t value) noexcept
{
    return value <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
}

/// @brief otel `Counter<OtelT>` over `microtel::Counter<MicroT>`.
template <typename OtelT, typename MicroT>
class CounterShim final : public opentelemetry::metrics::Counter<OtelT>
{
public:
    explicit CounterShim(std::shared_ptr<microtel::Counter<MicroT>> counter,
                         ShimOptions options = {}) noexcept
        : m_counter{std::move(counter)}, m_options{options}
    {
    }

    void Add(OtelT value) noexcept override
    {
        Forward(value, {});
    }

    void Add(OtelT value, const opentelemetry::context::Context& /*context*/) noexcept override
    {
        Forward(value, {});
    }

    void Add(OtelT value, const otel_common::KeyValueIterable& attributes) noexcept override
    {
        const std::vector<microtel::KeyValue> converted = ConvertKeyValues(attributes, m_options);
        Forward(value, microtel::AttributeSpan{converted});
    }

    void Add(OtelT value,
             const otel_common::KeyValueIterable& attributes,
             const opentelemetry::context::Context& /*context*/) noexcept override
    {
        Add(value, attributes);
    }

private:
    void Forward(OtelT value, microtel::AttributeSpan attrs) noexcept
    {
        if constexpr (std::is_same_v<OtelT, std::uint64_t> && std::is_same_v<MicroT, std::int64_t>)
        {
            if (!FitsInt64(value))
            {
                RecordUnrepresentableMeasurementOmitted();
                return;  // omit, never invent (see @file)
            }
        }
        m_counter->Add(static_cast<MicroT>(value), attrs);
    }

    std::shared_ptr<microtel::Counter<MicroT>> m_counter;
    ShimOptions m_options;
};

/// @brief otel `UpDownCounter<OtelT>` over `microtel::UpDownCounter<MicroT>`.
///
/// Both sides are signed (`int64_t` / `double`), so values map exactly.
template <typename OtelT, typename MicroT>
class UpDownCounterShim final : public opentelemetry::metrics::UpDownCounter<OtelT>
{
public:
    explicit UpDownCounterShim(std::shared_ptr<microtel::UpDownCounter<MicroT>> counter,
                               ShimOptions options = {}) noexcept
        : m_counter{std::move(counter)}, m_options{options}
    {
    }

    void Add(OtelT value) noexcept override
    {
        m_counter->Add(static_cast<MicroT>(value), {});
    }

    void Add(OtelT value, const opentelemetry::context::Context& /*context*/) noexcept override
    {
        m_counter->Add(static_cast<MicroT>(value), {});
    }

    void Add(OtelT value, const otel_common::KeyValueIterable& attributes) noexcept override
    {
        const std::vector<microtel::KeyValue> converted = ConvertKeyValues(attributes, m_options);
        m_counter->Add(static_cast<MicroT>(value), microtel::AttributeSpan{converted});
    }

    void Add(OtelT value,
             const otel_common::KeyValueIterable& attributes,
             const opentelemetry::context::Context& /*context*/) noexcept override
    {
        Add(value, attributes);
    }

private:
    std::shared_ptr<microtel::UpDownCounter<MicroT>> m_counter;
    ShimOptions m_options;
};

/// @brief otel `Histogram<OtelT>` over `microtel::Histogram<MicroT>`.
template <typename OtelT, typename MicroT>
class HistogramShim final : public opentelemetry::metrics::Histogram<OtelT>
{
public:
    explicit HistogramShim(std::shared_ptr<microtel::Histogram<MicroT>> histogram,
                           ShimOptions options = {}) noexcept
        : m_histogram{std::move(histogram)}, m_options{options}
    {
    }

    void Record(OtelT value, const opentelemetry::context::Context& /*context*/) noexcept override
    {
        Forward(value, {});
    }

    void Record(OtelT value,
                const otel_common::KeyValueIterable& attributes,
                const opentelemetry::context::Context& /*context*/) noexcept override
    {
        const std::vector<microtel::KeyValue> converted = ConvertKeyValues(attributes, m_options);
        Forward(value, microtel::AttributeSpan{converted});
    }

private:
    void Forward(OtelT value, microtel::AttributeSpan attrs) noexcept
    {
        if constexpr (std::is_same_v<OtelT, std::uint64_t> && std::is_same_v<MicroT, std::int64_t>)
        {
            if (!FitsInt64(value))
            {
                RecordUnrepresentableMeasurementOmitted();
                return;  // omit, never invent (see @file)
            }
        }
        m_histogram->Record(static_cast<MicroT>(value), attrs);
    }

    std::shared_ptr<microtel::Histogram<MicroT>> m_histogram;
    ShimOptions m_options;
};

/// @brief otel `ObserverResultT<T>` writing into a microtel
///        `ObservableResult<T>` during one collection cycle.
///
/// Valid only for the duration of the callback invocation that received it —
/// otel-cpp's own SDK observer results have the same lifetime.
template <typename T>
class ObserverResultAdapter final : public opentelemetry::metrics::ObserverResultT<T>
{
public:
    ObserverResultAdapter(microtel::ObservableResult<T>& sink, ShimOptions options) noexcept
        : m_sink{sink}, m_options{options}
    {
    }

    void Observe(T value) noexcept override
    {
        m_sink.Observe(value, {});
    }

    void Observe(T value, const otel_common::KeyValueIterable& attributes) noexcept override
    {
        const std::vector<microtel::KeyValue> converted = ConvertKeyValues(attributes, m_options);
        m_sink.Observe(value, microtel::AttributeSpan{converted});
    }

private:
    microtel::ObservableResult<T>& m_sink;
    ShimOptions m_options;
};

/// @brief An object that a forked child gives up instead of destroying,
///        because a thread that does not exist there may have held its locks
///        and been changing it at the fork (issue #666). The SDK's own
///        `MakeForkAware` is not public.
class ForkAbandoned
{
public:
    ForkAbandoned() noexcept = default;
    ForkAbandoned(const ForkAbandoned&) = delete;
    ForkAbandoned& operator=(const ForkAbandoned&) = delete;
    ForkAbandoned(ForkAbandoned&&) = delete;
    ForkAbandoned& operator=(ForkAbandoned&&) = delete;

    /// @brief Never let @p object be destroyed. Allocates nothing: the object
    ///        keeps itself alive, and stays reachable for a leak checker.
    static void Abandon(std::shared_ptr<ForkAbandoned> object) noexcept
    {
        ForkAbandoned& self = *object;
        self.m_self = std::move(object);
        self.m_next = s_abandoned.load();
        while (!s_abandoned.compare_exchange_weak(self.m_next, &self))
        {
            // m_next now holds the head another thread put there.
        }
    }

protected:
    ~ForkAbandoned() = default;

private:
    std::shared_ptr<ForkAbandoned> m_self;
    ForkAbandoned* m_next = nullptr;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
    inline static std::atomic<ForkAbandoned*> s_abandoned{nullptr};
};

/// @brief Shared list of otel observer callbacks for one observable
///        instrument.
///
/// Bridges the callback-model mismatch: otel-cpp adds and removes callbacks
/// after creation; microtel binds exactly one callback at creation. The one
/// microtel callback fans out to whatever this registry holds at collection
/// time. Shared between the `ObservableShim` (which mutates it) and the
/// microtel callback (which reads it), so it outlives whichever goes first.
///
/// @threadsafety Thread-safe: the app thread mutates while microtel's
///               collection cycle reads.
template <typename T>
class ObservableCallbackRegistry : public ForkAbandoned
{
public:
    /// @param options applied to the attributes every callback observes.
    explicit ObservableCallbackRegistry(ShimOptions options = {}) noexcept : m_options{options} {}

    /// @brief Add a callback. A null one is ignored: calling it at the next
    ///        collection would end the process. So is any in a forked child,
    ///        for the reason `Remove` gives.
    void Add(opentelemetry::metrics::ObservableCallbackPtr callback, void* state)
    {
        if (callback == nullptr || InForkedChild())
        {
            return;
        }
        const std::scoped_lock lock{m_mu};
        m_callbacks.push_back({.callback = callback, .state = state});
    }

    /// @brief Remove a callback. Once this returns, it is not running and will
    ///        not run again, so the caller may free its state.
    ///
    /// Waits for a collection cycle of this instrument that is running, as
    /// otel-cpp's SDK does, unless a callback of this instrument is the caller.
    ///
    /// @warning **Do not hold a lock that a callback takes** when removing a
    ///          callback or destroying the instrument: the callback waits for
    ///          the lock and this waits for the callback. Nor may callbacks of
    ///          two instruments of different providers, which collect on their
    ///          own threads, each remove from the other.
    ///
    /// In a forked child this does nothing. The threads that collect do not
    /// exist there, so no callback runs again, and one that was running at the
    /// fork never ends (issue #666).
    void Remove(opentelemetry::metrics::ObservableCallbackPtr callback, void* state)
    {
        if (InForkedChild())
        {
            return;
        }
        const std::scoped_lock cycle{m_cycle_mu};
        const std::scoped_lock lock{m_mu};
        std::erase_if(m_callbacks,
                      [callback, state](const Entry& entry)
                      { return entry.callback == callback && entry.state == state; });
    }

    /// @brief Remove every callback, with `Remove`'s guarantee and warning.
    void Clear()
    {
        const std::scoped_lock cycle{m_cycle_mu};
        const std::scoped_lock lock{m_mu};
        m_callbacks.clear();
    }

    /// @brief Whether this process is a fork of the one that made the registry.
    ///
    /// By process id alone, which is what this header can ask without a new
    /// public API. A child that was given an ancestor's id is missed, and then
    /// waits as the parent does, for ever only if a lock was held at the fork.
    [[nodiscard]] bool InForkedChild() const noexcept
    {
        return ::getpid() != m_pid;
    }

    /// @brief One collection cycle: hand every registered otel callback an
    ///        adapter writing into @p result.
    ///
    /// `m_cycle_mu` is held throughout, which is what `Remove` waits for. It
    /// is recursive, so a callback may add or remove callbacks on its own
    /// instrument (e.g. itself, after a terminal observation); the list is
    /// copied first, and one removed meanwhile is skipped. Adding from another
    /// thread never waits.
    ///
    /// Each callback runs behind its own exception boundary: otel-cpp does
    /// not require observer callbacks to be noexcept, and one throwing
    /// callback must cost neither the process (microtel's collection path is
    /// noexcept) nor the other callbacks' observations in the same cycle.
    void Invoke(microtel::ObservableResult<T>& result)
    {
        const std::scoped_lock cycle{m_cycle_mu};
        std::vector<Entry> snapshot;
        {
            const std::scoped_lock lock{m_mu};
            snapshot = m_callbacks;
        }
        const auto adapter = std::make_shared<ObserverResultAdapter<T>>(result, m_options);
        for (const auto& entry : snapshot)
        {
            if (!Contains(entry))
            {
                continue;
            }
            try
            {
                entry.callback(opentelemetry::metrics::ObserverResult{adapter}, entry.state);
            }
            // Deliberate catch-all swallow: this is the boundary between
            // arbitrary application code and microtel's noexcept collection
            // path; anything escaping here would std::terminate inside a
            // telemetry library. Observations the callback made before
            // throwing are kept.
            catch (...)
            {
                RecordObserverCallbackFailure();
            }
        }
    }

private:
    struct Entry
    {
        opentelemetry::metrics::ObservableCallbackPtr callback = nullptr;
        void* state = nullptr;

        [[nodiscard]] bool operator==(const Entry&) const = default;
    };

    [[nodiscard]] bool Contains(const Entry& entry)
    {
        const std::scoped_lock lock{m_mu};
        return std::ranges::find(m_callbacks, entry) != m_callbacks.end();
    }

    std::recursive_mutex m_cycle_mu;  ///< held while callbacks run; taken before m_mu
    std::mutex m_mu;                  ///< guards m_callbacks
    std::vector<Entry> m_callbacks;
    ShimOptions m_options;
    pid_t m_pid = ::getpid();  ///< the process whose threads collect
};

/// @brief otel `ObservableInstrument` fronting a registry; the paired
///        microtel observable holds the other reference to the registry.
///
/// Destroying it removes its callbacks, as in otel-cpp's SDK: the microtel
/// observable lives on, and must not call into state that died with this. Both
/// that and `RemoveCallback` can wait for a running callback: see the warning
/// on `ObservableCallbackRegistry::Remove`.
template <typename T>
class ObservableShim final : public opentelemetry::metrics::ObservableInstrument
{
public:
    explicit ObservableShim(std::shared_ptr<ObservableCallbackRegistry<T>> registry) noexcept
        : m_registry{std::move(registry)}
    {
    }

    ~ObservableShim() noexcept override
    {
        if (m_registry->InForkedChild())
        {
            // This may be the last reference: the microtel observable is gone
            // with its provider, or a view or a signal that is off left none.
            ForkAbandoned::Abandon(std::move(m_registry));
            return;
        }
        m_registry->Clear();
    }

    ObservableShim(const ObservableShim&) = delete;
    ObservableShim& operator=(const ObservableShim&) = delete;
    ObservableShim(ObservableShim&&) = delete;
    ObservableShim& operator=(ObservableShim&&) = delete;

    void AddCallback(opentelemetry::metrics::ObservableCallbackPtr callback,
                     void* state) noexcept override
    {
        m_registry->Add(callback, state);
    }

    void RemoveCallback(opentelemetry::metrics::ObservableCallbackPtr callback,
                        void* state) noexcept override
    {
        m_registry->Remove(callback, state);
    }

private:
    std::shared_ptr<ObservableCallbackRegistry<T>> m_registry;
};

}  // namespace detail

}  // namespace microtel::adapters::otelcpp
