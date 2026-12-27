// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "microtel/internal/batch.hpp"
#include "microtel/internal/log_record_processor.hpp"
#include "microtel/log_record.hpp"
#include "microtel/resource.hpp"
#include "microtel/status.hpp"

#include <chrono>
#include <memory>
#include <utility>
#include <vector>

namespace microtel::testing
{

/// @brief Fake `ILogRecordProcessor` that records what the leaf receiver hands
///        over: each record with its scope and its leaf's Resource.
///
/// `FakeLogRecordProcessor` keeps the interface's default for the overload
/// with a Resource, which drops it; this one overrides it.
class FakeLeafLogProcessor : public internal::ILogRecordProcessor
{
public:
    struct Emitted
    {
        LogRecord record;
        internal::InstrumentationScope scope;
        std::shared_ptr<const Resource> resource;  ///< null when there was none
    };

    std::vector<Emitted> emitted;

    void OnEmit(LogRecord&& record, const internal::InstrumentationScope& scope) noexcept override
    {
        OnEmit(std::move(record), scope, nullptr);
    }

    void OnEmit(LogRecord&& record,
                const internal::InstrumentationScope& scope,
                std::shared_ptr<const Resource> resource) noexcept override
    {
        emitted.push_back(
            Emitted{.record = std::move(record), .scope = scope, .resource = std::move(resource)});
    }

    [[nodiscard]] Status ForceFlush(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return Status::Completed;
    }

    [[nodiscard]] Status Shutdown(std::chrono::milliseconds /*timeout*/) noexcept override
    {
        return Status::Completed;
    }
};

}  // namespace microtel::testing
