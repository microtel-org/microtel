// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// LOCKED: upb headers are confined to src/wire/encoder/ (CLAUDE.md rule 13,
// docs/memory-model.md §3.1).

#include "wire/encoder/upb_decode.hpp"

#include "microtel/attribute.hpp"
#include "microtel/internal/otlp_trace_decoder.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace microtel::wire::upb_decode
{
namespace
{

std::string ToHex(upb_StringView v)
{
    static constexpr std::array<char, 16> kDigits{
        '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    constexpr unsigned kNibbleBits = 4U;
    constexpr unsigned kNibbleMask = 0x0FU;
    std::string out;
    out.reserve(v.size * 2);
    for (std::size_t i = 0; i < v.size; ++i)
    {
        const auto byte = static_cast<unsigned char>(v.data[i]);
        out.push_back(kDigits.at(byte >> kNibbleBits));
        out.push_back(kDigits.at(byte & kNibbleMask));
    }
    return out;
}

/// The value of a scalar AnyValue, or nullopt for one `AttributeValue` has no
/// lossless home for.
std::optional<AttributeValue> ConvertScalar(const UpbAnyValue* v)
{
    switch (opentelemetry_proto_common_v1_AnyValue_value_case(v))
    {
        case opentelemetry_proto_common_v1_AnyValue_value_string_value:
            return AttributeValue{ToString(opentelemetry_proto_common_v1_AnyValue_string_value(v))};
        case opentelemetry_proto_common_v1_AnyValue_value_bool_value:
            return AttributeValue{opentelemetry_proto_common_v1_AnyValue_bool_value(v)};
        case opentelemetry_proto_common_v1_AnyValue_value_int_value:
            return AttributeValue{opentelemetry_proto_common_v1_AnyValue_int_value(v)};
        case opentelemetry_proto_common_v1_AnyValue_value_double_value:
            return AttributeValue{opentelemetry_proto_common_v1_AnyValue_double_value(v)};
        case opentelemetry_proto_common_v1_AnyValue_value_bytes_value:
            return AttributeValue{ToHex(opentelemetry_proto_common_v1_AnyValue_bytes_value(v))};
        default:
            return std::nullopt;
    }
}

/// Collect a homogeneous array of @p T; nullopt if any element is another kind.
/// Kinds are compared on the wire, so a bytes element (a hex string as a
/// scalar) never joins a string array, whichever comes first.
template <typename T>
std::optional<AttributeValue> CollectArray(const UpbAnyValue* const* values, std::size_t n)
{
    const auto kind = opentelemetry_proto_common_v1_AnyValue_value_case(values[0]);
    std::vector<T> out;
    out.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
    {
        if (opentelemetry_proto_common_v1_AnyValue_value_case(values[i]) != kind)
        {
            return std::nullopt;
        }
        auto scalar = ConvertScalar(values[i]);
        auto* const typed = scalar.has_value() ? std::get_if<T>(&*scalar) : nullptr;
        if (typed == nullptr)
        {
            return std::nullopt;
        }
        out.push_back(std::move(*typed));
    }
    return AttributeValue{std::move(out)};
}

std::optional<AttributeValue> ConvertArray(const UpbAnyValue* v)
{
    const auto* const arr = opentelemetry_proto_common_v1_AnyValue_array_value(v);
    std::size_t n = 0;
    const UpbAnyValue* const* values = opentelemetry_proto_common_v1_ArrayValue_values(arr, &n);
    if (n == 0)
    {
        return AttributeValue{std::vector<std::string>{}};
    }
    // The first element decides the type; a nested array, a kvlist, a
    // bytes-as-hex element, or a mixed array has no lossless mapping.
    switch (opentelemetry_proto_common_v1_AnyValue_value_case(values[0]))
    {
        case opentelemetry_proto_common_v1_AnyValue_value_string_value:
            return CollectArray<std::string>(values, n);
        case opentelemetry_proto_common_v1_AnyValue_value_bool_value:
            return CollectArray<bool>(values, n);
        case opentelemetry_proto_common_v1_AnyValue_value_int_value:
            return CollectArray<std::int64_t>(values, n);
        case opentelemetry_proto_common_v1_AnyValue_value_double_value:
            return CollectArray<double>(values, n);
        default:
            return std::nullopt;
    }
}

std::optional<AttributeValue> ConvertValue(const UpbAnyValue* v)
{
    if (v == nullptr)
    {
        return std::nullopt;
    }
    if (opentelemetry_proto_common_v1_AnyValue_value_case(v) ==
        opentelemetry_proto_common_v1_AnyValue_value_array_value)
    {
        return ConvertArray(v);
    }
    return ConvertScalar(v);
}

}  // namespace

void* CountingAllocFunc(upb_alloc* alloc, void* ptr, std::size_t oldsize, std::size_t size)
{
    // Pointer-interconvertible: `base` is the first member of a
    // standard-layout struct.
    auto* const self = reinterpret_cast<CountingAlloc*>(alloc);
    if (size == 0)
    {
        // upb frees through the same function it allocates through.
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
        std::free(ptr);
        return nullptr;
    }
    const std::size_t growth = size > oldsize ? size - oldsize : 0;
    if (growth > self->cap - self->used)
    {
        return nullptr;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory)
    void* const grown = std::realloc(ptr, size);
    if (grown != nullptr)
    {
        self->used += growth;
    }
    return grown;
}

std::string ToString(upb_StringView v)
{
    return std::string{v.data, v.size};
}

std::optional<std::chrono::system_clock::time_point> ToTime(std::uint64_t ns) noexcept
{
    if (ns > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    {
        return std::nullopt;
    }
    return std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::nanoseconds{static_cast<std::int64_t>(ns)})};
}

std::uint64_t ConvertAttributes(const UpbKV* const* kvs, std::size_t n, std::vector<KeyValue>& out)
{
    std::uint64_t dropped = 0;
    out.reserve(out.size() + n);
    for (std::size_t i = 0; i < n; ++i)
    {
        auto value = ConvertValue(opentelemetry_proto_common_v1_KeyValue_value(kvs[i]));
        if (!value.has_value())
        {
            ++dropped;
            continue;
        }
        out.push_back(KeyValue{.key = ToString(opentelemetry_proto_common_v1_KeyValue_key(kvs[i])),
                               .value = std::move(*value)});
    }
    return dropped;
}

internal::DecodeFailure FailureFor(upb_DecodeStatus status) noexcept
{
    // The arena cap surfaces as OutOfMemory; both it and the depth limit are
    // bounds this call was given, so both are TooLarge (design §3.7).
    if (status == kUpb_DecodeStatus_OutOfMemory || status == kUpb_DecodeStatus_MaxDepthExceeded)
    {
        return internal::DecodeFailure::TooLarge;
    }
    return internal::DecodeFailure::Malformed;
}

}  // namespace microtel::wire::upb_decode
