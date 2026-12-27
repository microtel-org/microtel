// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Instrumented code in a shared library that knows nothing of microtel. See
// otelcpp_build_rules_test.cpp.

#include <opentelemetry/trace/provider.h>

bool RecordFromASharedLibrary()
{
    const auto span = opentelemetry::trace::Provider::GetTracerProvider()
                          ->GetTracer("api_only_library")
                          ->StartSpan("s");
    return span->GetContext().IsValid();
}
