// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// An application's startup code, in a library. See otelcpp_build_rules_test.cpp.

#include "microtel/sdk_builder.hpp"

#include "adapters/otelcpp/global_registration.hpp"

bool StartTelemetry()
{
    auto provider = microtel::SdkBuilder().WithEndpoint("http://localhost:4318").Build();
    if (!provider)
    {
        return false;
    }
    microtel::adapters::otelcpp::RegisterGlobally(*provider);
    return true;
}
