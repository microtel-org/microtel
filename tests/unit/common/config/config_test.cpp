// Copyright (c) 2026 The microtel Authors.
// SPDX-License-Identifier: Apache-2.0
//
// Unit tests for the M6-A config layer:
//   - config.hpp         (Config struct, ParsedEndpoint)
//   - toml_loader.hpp    (LoadToml / ParseTomlString)
//   - env_resolver.hpp   (OverlayEnv)
//   - config_validator.hpp (Validate)

#include "common/config/config.hpp"

#include "microtel/error.hpp"
#include "microtel/log_sink.hpp"
#include "microtel/protocol.hpp"

#include "common/config/config_validator.hpp"
#include "common/config/env_resolver.hpp"
#include "common/config/table_merge.hpp"
#include "common/config/toml_loader.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mc = microtel::config;
namespace mt = microtel;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void SetEnv(const char* key, const char* value)
{
    ::setenv(key, value, /*overwrite=*/1);
}

static void UnsetEnv(const char* key)
{
    ::unsetenv(key);
}

/// RAII guard that unsets a list of env vars on destruction.
struct EnvGuard
{
    std::vector<std::string> keys;

    EnvGuard(std::initializer_list<std::string> k) : keys(k) {}
    ~EnvGuard()
    {
        for (const auto& k : keys)
        {
            ::unsetenv(k.c_str());
        }
    }

    EnvGuard(const EnvGuard&) = delete;
    EnvGuard& operator=(const EnvGuard&) = delete;
    EnvGuard(EnvGuard&&) = delete;
    EnvGuard& operator=(EnvGuard&&) = delete;
};

static mc::Config MinimalValidConfig()
{
    mc::Config cfg;
    cfg.endpoint_url = "https://collector.internal:4317";
    cfg.protocol = mt::Protocol::Grpc;
    return cfg;
}

// ---------------------------------------------------------------------------
// Config struct defaults
// ---------------------------------------------------------------------------

TEST(ConfigTest, DefaultConfig_HasSensibleDefaults)
{
    const mc::Config cfg;
    EXPECT_EQ(cfg.unknown_key_mode, mc::UnknownKeyMode::Error);
    EXPECT_EQ(cfg.protocol, mt::Protocol::Http);
    EXPECT_FALSE(cfg.compression_gzip);
    EXPECT_TRUE(cfg.endpoint_url.empty());
    EXPECT_FALSE(cfg.tls.insecure);
}

// ---------------------------------------------------------------------------
// ParseTomlString — happy paths
// ---------------------------------------------------------------------------

TEST(ParseTomlStringTest, EmptyDocument_ReturnsDefaultConfig)
{
    const auto result = mc::ParseTomlString("");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->endpoint_url.empty());
}

TEST(ParseTomlStringTest, ExporterEndpointAndProtocol)
{
    const std::string toml = R"toml(
[exporter]
endpoint = "https://otel.example.com:4317"
protocol = "grpc"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->endpoint_url, "https://otel.example.com:4317");
    EXPECT_EQ(result->protocol, mt::Protocol::Grpc);
}

TEST(ParseTomlStringTest, ExporterProtocolHttp)
{
    const std::string toml = R"toml(
[exporter]
endpoint = "https://otel.example.com:4318"
protocol = "http"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->protocol, mt::Protocol::Http);
}

TEST(ParseTomlStringTest, CompressionGzip)
{
    const std::string toml = R"toml(
[exporter]
compression = "gzip"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->compression_gzip);
}

TEST(ParseTomlStringTest, ExporterHeaders)
{
    const std::string toml = R"toml(
[exporter.headers]
"Authorization" = "Bearer tok123"
"X-Custom" = "val"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(result->headers.size(), 2U);
    // Keys are not order-guaranteed by toml++; find by key.
    bool found_auth = false;
    for (const auto& h : result->headers)
    {
        if (h.key == "Authorization")
        {
            EXPECT_EQ(std::get<std::string>(h.value), "Bearer tok123");
            found_auth = true;
        }
    }
    EXPECT_TRUE(found_auth);
}

TEST(ParseTomlStringTest, ServiceNameAndVersion)
{
    const std::string toml = R"toml(
[service]
name    = "my-svc"
version = "2.0.0"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->service_name, "my-svc");
    EXPECT_EQ(result->service_version, "2.0.0");
}

TEST(ParseTomlStringTest, ResourceAttributes)
{
    const std::string toml = R"toml(
[resource]
"deployment.environment" = "prod"
"host.id"                = "srv-1"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->resource_attrs.size(), 2U);
}

TEST(ParseTomlStringTest, TlsOptions)
{
    const std::string toml = R"toml(
[tls]
insecure    = true
ca_bundle   = "/etc/ssl/custom-ca.pem"
sni_override = "alt.example.com"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->tls.insecure);
    EXPECT_EQ(result->tls.ca_bundle, "/etc/ssl/custom-ca.pem");
    EXPECT_EQ(result->tls.sni_override, "alt.example.com");
}

TEST(ParseTomlStringTest, SdkBatchOptions)
{
    const std::string toml = R"toml(
[sdk]
max_queue_size        = 4096
max_export_batch_size = 256
schedule_delay_ms     = 2000
drop_policy           = "oldest"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->batch.max_queue_size, 4096U);
    EXPECT_EQ(result->batch.max_export_batch_size, 256U);
    EXPECT_EQ(result->batch.schedule_delay.count(), 2000);
    EXPECT_EQ(result->batch.drop_policy, mt::DropPolicy::DropOldest);
}

TEST(ParseTomlStringTest, TimeoutOptions)
{
    const std::string toml = R"toml(
[timeouts]
connect_ms      = 5000
tls_ms          = 3000
per_export_ms   = 8000
retry_budget_ms = 30000
flush_ms        = 2000
shutdown_ms     = 4000
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->timeouts.connect.count(), 5000);
    EXPECT_EQ(result->timeouts.tls_handshake.count(), 3000);
    EXPECT_EQ(result->timeouts.per_export.count(), 8000);
    EXPECT_EQ(result->timeouts.retry_budget.count(), 30000);
    EXPECT_EQ(result->timeouts.flush.count(), 2000);
    EXPECT_EQ(result->timeouts.shutdown.count(), 4000);
}

TEST(ParseTomlStringTest, UnknownKeysModeWarn)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "warn"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->unknown_key_mode, mc::UnknownKeyMode::Warn);
}

TEST(ParseTomlStringTest, UnknownKeysModeIgnore)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "ignore"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->unknown_key_mode, mc::UnknownKeyMode::Ignore);
}

// ---------------------------------------------------------------------------
// ParseTomlString — error paths
// ---------------------------------------------------------------------------

TEST(ParseTomlStringTest, SyntaxError_ReturnsFileParseFailure)
{
    const std::string toml = "not valid toml !!!@@@";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::FileParseFailure);
}

// Issue #511: each input broke an assumption inside toml++ v3.4.0, which is
// undefined behaviour with NDEBUG and an abort without it. All are plain syntax
// errors.
TEST(ParseTomlStringTest, InputBreakingTomlppPreconditions_ReturnsFileParseFailure)
{
    constexpr std::array<std::string_view, 6> kInputs{
        "[;exporter]",        // table header key starts with neither a key character nor a quote
        "[[[a]]]",            // same, after an array-of-tables bracket
        "a = [}",             // array element starts with a value terminator
        "a = 2000-01-01 1#",  // date-time rescan stops on a value terminator
        "a = 2000-01-01T:",   // time does not start with a digit
        "\xEF\xB3\xAF onfig = 1",  // U+FCEF: shares U+FEFF's lookup bucket, but is not whitespace
    };
    for (const std::string_view input : kInputs)
    {
        SCOPED_TRACE(input);
        const auto result = mc::ParseTomlString(input);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::FileParseFailure);
    }
}

// Issue #511: the whitespace lookup also runs on well-formed documents. These
// share a lookup bucket with a whitespace character but are not whitespace.
TEST(ParseTomlStringTest, CharacterSharingAWhitespaceBucket_IsNotWhitespace)
{
    constexpr std::array<std::string_view, 5> kCharacters{
        "\xC3\xA9",      // U+00E9, with U+00A0
        "\xE1\x9A\x81",  // U+1681, with U+1680
        "\xE2\x80\x94",  // U+2014, with U+2000
        "\xE3\x81\x82",  // U+3042, with U+3000
        "\xEF\xB3\xAF",  // U+FCEF, with U+FEFF
    };
    for (const std::string_view character : kCharacters)
    {
        SCOPED_TRACE(character);
        const auto result = mc::ParseTomlString("[service]\nname = \"\"\"\\\n  " +
                                                std::string{character} + "\"\"\"\n");
        ASSERT_TRUE(result.has_value()) << result.error().message;
        EXPECT_EQ(result->service_name, character);
    }
}

TEST(ParseTomlStringTest, UnknownKey_InErrorMode_ReturnsUnknownKey)
{
    const std::string toml = R"toml(
[exporter]
endpoint      = "https://host:4317"
unknown_field = "oops"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::UnknownKey);
    EXPECT_FALSE(result.error().field.empty());
}

TEST(ParseTomlStringTest, UnknownKey_InWarnMode_Succeeds)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "warn"

[exporter]
endpoint      = "https://host:4317"
unknown_field = "oops"
)toml";
    const auto result = mc::ParseTomlString(toml);
    EXPECT_TRUE(result.has_value());
}

// "warn" collects every unknown key as a dotted path, in every table the
// loader checks, for Build() to log; nothing else collects them.
TEST(ParseTomlStringTest, UnknownKeys_InWarnMode_AreCollectedAsDottedPaths)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "warn"
typo_one = 1

[exporter]
endpoint = "https://host:4317"
endpiont = "a"
protocl  = "b"

[concentrator]
enabled = true

[concentrator.leaf_defaults]
resorce = {}

[concentrator.leaves.lamp]
time_mod = "unix"

[bogus]
x = 1
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    const std::vector<std::string> expected{"config.typo_one",
                                            "bogus",
                                            "exporter.endpiont",
                                            "exporter.protocl",
                                            "concentrator.leaf_defaults.resorce",
                                            "concentrator.leaves.lamp.time_mod"};
    EXPECT_EQ(result->unknown_keys_warned, expected);
}

TEST(ParseTomlStringTest, UnknownKeys_InIgnoreMode_AreNotCollected)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "ignore"

[exporter]
endpiont = "a"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->unknown_keys_warned.empty());
}

TEST(ParseTomlStringTest, UnknownKey_InIgnoreMode_Succeeds)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "ignore"

[exporter]
endpoint      = "https://host:4317"
unknown_field = "oops"
)toml";
    const auto result = mc::ParseTomlString(toml);
    EXPECT_TRUE(result.has_value());
}

TEST(ParseTomlStringTest, InvalidProtocolValue_ReturnsInvalidValue)
{
    const std::string toml = R"toml(
[exporter]
protocol = "websocket"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "exporter.protocol");
}

TEST(ParseTomlStringTest, InvalidDropPolicy_ReturnsInvalidValue)
{
    const std::string toml = R"toml(
[sdk]
drop_policy = "random"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "sdk.drop_policy");
}

TEST(ParseTomlStringTest, InvalidUnknownKeysValue_ReturnsInvalidValue)
{
    const std::string toml = R"toml(
[config]
unknown_keys = "explode"
)toml";
    const auto result = mc::ParseTomlString(toml);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "config.unknown_keys");
}

// ---------------------------------------------------------------------------
// LoadToml — file I/O paths
// ---------------------------------------------------------------------------

TEST(LoadTomlTest, FileNotFound_ReturnsFileNotFound)
{
    const auto result = mc::LoadToml("/nonexistent/path/config.toml");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::FileNotFound);
}

TEST(LoadTomlTest, ValidFile_ParsesCorrectly)
{
    const auto tmp = std::filesystem::temp_directory_path() / "microtel_test_config.toml";
    {
        std::ofstream f{tmp};
        f << "[service]\nname = \"svc-from-file\"\n";
    }
    const auto result = mc::LoadToml(tmp);
    std::filesystem::remove(tmp);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->service_name, "svc-from-file");
}

// ---------------------------------------------------------------------------
// OverlayEnv — happy paths
// ---------------------------------------------------------------------------

TEST(OverlayEnvTest, OtelEndpoint_Overlays)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_ENDPOINT"}};
    SetEnv("OTEL_EXPORTER_OTLP_ENDPOINT", "https://env-host:4317");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint_url, "https://env-host:4317");
}

TEST(OverlayEnvTest, OtelEndpoint_OverridesFileValue)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_ENDPOINT"}};
    SetEnv("OTEL_EXPORTER_OTLP_ENDPOINT", "https://env-host:4317");
    mc::Config cfg;
    cfg.endpoint_url = "https://file-host:4317";
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint_url, "https://env-host:4317");
}

TEST(OverlayEnvTest, OtelProtocolGrpc_SetsGrpc)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_PROTOCOL"}};
    SetEnv("OTEL_EXPORTER_OTLP_PROTOCOL", "grpc");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
}

TEST(OverlayEnvTest, OtelProtocolHttpProtobuf_SetsHttp)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_PROTOCOL"}};
    SetEnv("OTEL_EXPORTER_OTLP_PROTOCOL", "http/protobuf");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Http);
}

TEST(OverlayEnvTest, OtelServiceName_Overlays)
{
    const EnvGuard guard{{"OTEL_SERVICE_NAME"}};
    SetEnv("OTEL_SERVICE_NAME", "env-service");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.service_name, "env-service");
}

TEST(OverlayEnvTest, OtelResourceAttributes_ParsesKeyValuePairs)
{
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "deployment.env=prod,host.id=srv-1");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.resource_attrs.size(), 2U);
    EXPECT_EQ(cfg.resource_attrs[0].key, "deployment.env");
    EXPECT_EQ(std::get<std::string>(cfg.resource_attrs[0].value), "prod");
    EXPECT_EQ(cfg.resource_attrs[1].key, "host.id");
    EXPECT_EQ(std::get<std::string>(cfg.resource_attrs[1].value), "srv-1");
}

TEST(OverlayEnvTest, OtelHeaders_ParsesKeyValuePairs)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "Authorization=Bearer tok,X-Tenant=acme");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.headers.size(), 2U);
    EXPECT_EQ(cfg.headers[0].key, "Authorization");
    EXPECT_EQ(std::get<std::string>(cfg.headers[0].value), "Bearer tok");
}

// Issue #413: the OTel key=value env format is W3C Baggage without metadata,
// so whitespace around keys and values is optional and values are
// percent-encoded.
TEST(OverlayEnvTest, OtelHeaders_TrimsWhitespaceAroundKeysAndValues)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", " x-a = 1 ,\tx-b=2\t, x-c=3");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.headers.size(), 3U);
    EXPECT_EQ(cfg.headers.at(0).key, "x-a");
    EXPECT_EQ(std::get<std::string>(cfg.headers.at(0).value), "1");
    EXPECT_EQ(cfg.headers.at(1).key, "x-b");
    EXPECT_EQ(std::get<std::string>(cfg.headers.at(1).value), "2");
    EXPECT_EQ(cfg.headers.at(2).key, "x-c");
}

TEST(OverlayEnvTest, OtelHeaders_PercentDecodesValues)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "authorization=Bearer%20tok,x-v=a%2Cb%3dc,x-w=%20x%20");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.headers.size(), 3U);
    EXPECT_EQ(std::get<std::string>(cfg.headers.at(0).value), "Bearer tok");
    EXPECT_EQ(std::get<std::string>(cfg.headers.at(1).value), "a,b=c");
    // Encoded whitespace is the user's, so trimming does not touch it.
    EXPECT_EQ(std::get<std::string>(cfg.headers.at(2).value), " x ");
}

TEST(OverlayEnvTest, OtelHeaders_KeysAreNotPercentDecoded)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "x%41=1");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.headers.size(), 1U);
    EXPECT_EQ(cfg.headers.at(0).key, "x%41");
}

TEST(OverlayEnvTest, OtelHeaders_MalformedPercentEscape_ReturnsEnvParseFailure)
{
    for (const char* value : {"x-v=a%2", "x-v=%zz", "x-v=100%"})
    {
        const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
        SetEnv("OTEL_EXPORTER_OTLP_HEADERS", value);
        mc::Config cfg;
        const auto result = mc::OverlayEnv(cfg);
        ASSERT_FALSE(result.has_value()) << value;
        EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure) << value;
        EXPECT_EQ(result.error().field, "OTEL_EXPORTER_OTLP_HEADERS") << value;
        // Names the key, never the value: header values may be secrets.
        EXPECT_NE(result.error().message.find("x-v"), std::string::npos) << value;
        EXPECT_EQ(result.error().message.find(std::string_view{value}.substr(4)), std::string::npos)
            << value;
    }
}

TEST(OverlayEnvTest, OtelResourceAttributes_TrimsAndPercentDecodes)
{
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "deployment.env = prod , team=a%20b");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    ASSERT_EQ(cfg.resource_attrs.size(), 2U);
    EXPECT_EQ(cfg.resource_attrs.at(0).key, "deployment.env");
    EXPECT_EQ(std::get<std::string>(cfg.resource_attrs.at(0).value), "prod");
    EXPECT_EQ(cfg.resource_attrs.at(1).key, "team");
    EXPECT_EQ(std::get<std::string>(cfg.resource_attrs.at(1).value), "a b");
}

TEST(OverlayEnvTest, OtelTimeout_SetsPeerExport)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_TIMEOUT"}};
    SetEnv("OTEL_EXPORTER_OTLP_TIMEOUT", "15000");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.timeouts.per_export.count(), 15000);
}

TEST(OverlayEnvTest, OtelCompression_Gzip_SetsTrue)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_COMPRESSION"}};
    SetEnv("OTEL_EXPORTER_OTLP_COMPRESSION", "gzip");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(cfg.compression_gzip);
}

TEST(OverlayEnvTest, OtelCertificate_SetsCaBundle)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_CERTIFICATE"}};
    SetEnv("OTEL_EXPORTER_OTLP_CERTIFICATE", "/etc/ssl/ca.pem");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.tls.ca_bundle, "/etc/ssl/ca.pem");
}

TEST(OverlayEnvTest, UnsetVars_LeaveConfigUnchanged)
{
    UnsetEnv("OTEL_EXPORTER_OTLP_ENDPOINT");
    UnsetEnv("OTEL_SERVICE_NAME");
    mc::Config cfg;
    cfg.endpoint_url = "https://original:4317";
    cfg.service_name = "original-svc";
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint_url, "https://original:4317");
    EXPECT_EQ(cfg.service_name, "original-svc");
}

// ---------------------------------------------------------------------------
// OverlayEnv — error paths
// ---------------------------------------------------------------------------

TEST(OverlayEnvTest, InvalidProtocol_ReturnsEnvParseFailure)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_PROTOCOL"}};
    SetEnv("OTEL_EXPORTER_OTLP_PROTOCOL", "quic");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
}

TEST(OverlayEnvTest, InvalidTimeout_NonInteger_ReturnsEnvParseFailure)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_TIMEOUT"}};
    SetEnv("OTEL_EXPORTER_OTLP_TIMEOUT", "ten-seconds");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
}

TEST(OverlayEnvTest, MalformedHeader_MissingEquals_ReturnsEnvParseFailure)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "AuthorizationBearerNoEquals");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
}

// A colon instead of '=' is the likely typo, and the entry then holds the
// whole credential: the error names the entry's position, never its content.
TEST(OverlayEnvTest, MalformedHeader_MissingEquals_DoesNotEchoTheEntry)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "x-tenant=a, authorization:Bearer s3cr3t");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
    EXPECT_EQ(result.error().message.find("s3cr3t"), std::string::npos)
        << "the message leaks the entry: " << result.error().message;
    EXPECT_NE(result.error().message.find("entry 2"), std::string::npos) << result.error().message;
}

// ---------------------------------------------------------------------------
// Validate — endpoint URL parsing
// ---------------------------------------------------------------------------

TEST(ValidateTest, EmptyEndpoint_ReturnsEndpointMalformed)
{
    mc::Config cfg;
    EXPECT_FALSE(mc::Validate(cfg).has_value());
    EXPECT_EQ(mc::Validate(cfg).error().kind, mt::ConfigError::Kind::EndpointMalformed);
}

TEST(ValidateTest, ValidHttpsUrl_ParsesComponents)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.endpoint_url = "https://collector.internal:4317";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint.scheme, "https");
    EXPECT_EQ(cfg.endpoint.host, "collector.internal");
    EXPECT_EQ(cfg.endpoint.port, 4317U);
    EXPECT_TRUE(cfg.endpoint.path.empty());
}

TEST(ValidateTest, ValidHttpsUrl_WithPath_ParsesPath)
{
    mc::Config cfg;
    cfg.endpoint_url = "https://collector.internal:4318/prefix";
    cfg.protocol = mt::Protocol::Http;
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint.path, "/prefix");
}

TEST(ValidateTest, HttpUrl_NoPort_UsesDefaultHttp)
{
    mc::Config cfg;
    cfg.endpoint_url = "http://collector.internal";
    cfg.protocol = mt::Protocol::Http;
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.endpoint.scheme, "http");
    EXPECT_EQ(cfg.endpoint.port, 4318U);
}

// ---------------------------------------------------------------------------
// Validate — protocol inference from the endpoint scheme (issue #203)
//
// `grpc://` and `grpcs://` are microtel shorthand for OTLP/gRPC (docs/configuration.md §3.3).
// They select the protocol when the user has not named one; when the user has
// named a conflicting one, the configuration is rejected rather than silently
// resolved in either direction.
// ---------------------------------------------------------------------------

TEST(ValidateTest, GrpcsScheme_SetsGrpcProtocolAndHttpsScheme)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpcs://collector.internal:4317";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
    EXPECT_EQ(cfg.endpoint.scheme, "https");
}

TEST(ValidateTest, GrpcScheme_SetsGrpcProtocolAndHttpScheme)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpc://collector.internal:4317";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
    EXPECT_EQ(cfg.endpoint.scheme, "http");
}

TEST(ValidateTest, GrpcScheme_NoPort_UsesDefaultGrpcPort)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpc://collector.internal";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
    EXPECT_EQ(cfg.endpoint.port, 4317U);
}

TEST(ValidateTest, HttpScheme_NoExplicitProtocol_StaysHttp)
{
    mc::Config cfg;
    cfg.endpoint_url = "http://collector.internal";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Http);
    EXPECT_EQ(cfg.endpoint.port, 4318U);
}

TEST(ValidateTest, GrpcScheme_ExplicitGrpcProtocol_Succeeds)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpc://collector.internal:4317";
    cfg.protocol = mt::Protocol::Grpc;
    cfg.protocol_explicit = true;
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
}

TEST(ValidateTest, GrpcScheme_ExplicitHttpProtocol_ReturnsProtocolMismatch)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpc://collector.internal:4317";
    cfg.protocol = mt::Protocol::Http;
    cfg.protocol_explicit = true;
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::ProtocolMismatch);
    EXPECT_EQ(result.error().field, "exporter.protocol");
}

TEST(ValidateTest, GrpcsScheme_ExplicitHttpProtocol_ReturnsProtocolMismatch)
{
    mc::Config cfg;
    cfg.endpoint_url = "grpcs://collector.internal:4317";
    cfg.protocol = mt::Protocol::Http;
    cfg.protocol_explicit = true;
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::ProtocolMismatch);
}

TEST(ValidateTest, HttpsScheme_ExplicitGrpcProtocol_Succeeds)
{
    // The canonical spelling of an OTLP/gRPC endpoint (configuration.md §3.3). No scheme
    // shorthand is involved, so nothing is inferred and nothing conflicts.
    mc::Config cfg;
    cfg.endpoint_url = "https://collector.internal:4317";
    cfg.protocol = mt::Protocol::Grpc;
    cfg.protocol_explicit = true;
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.protocol, mt::Protocol::Grpc);
    EXPECT_EQ(cfg.endpoint.scheme, "https");
}

TEST(ValidateTest, GrpcEndpoint_WithPath_ReturnsProtocolMismatch)
{
    mc::Config cfg;
    cfg.endpoint_url = "https://collector.internal:4317/mypath";
    cfg.protocol = mt::Protocol::Grpc;
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::ProtocolMismatch);
}

TEST(ValidateTest, MissingScheme_ReturnsEndpointMalformed)
{
    mc::Config cfg;
    cfg.endpoint_url = "collector.internal:4317";
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EndpointMalformed);
}

TEST(ValidateTest, EmptyHost_ReturnsEndpointMalformed)
{
    mc::Config cfg;
    cfg.endpoint_url = "https://:4317";
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EndpointMalformed);
}

// ---------------------------------------------------------------------------
// Validate — TLS checks
// ---------------------------------------------------------------------------

TEST(ValidateTest, CaBundleNotReadable_ReturnsTlsMaterialUnreadable)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.tls.ca_bundle = "/nonexistent/ca.pem";
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::TlsMaterialUnreadable);
}

TEST(ValidateTest, ClientCertWithoutKey_ReturnsInvalidValue)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.tls.client_cert = "/path/to/cert.pem";
    // client_key left empty
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "tls.client_key");
}

TEST(ValidateTest, ClientKeyWithoutCert_ReturnsInvalidValue)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.tls.client_key = "/path/to/key.pem";
    // client_cert left empty
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "tls.client_cert");
}

TEST(ValidateTest, BatchSizeExceedsQueueSize_ReturnsInvalidValue)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.batch.max_queue_size = 100;
    cfg.batch.max_export_batch_size = 200;
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "sdk.max_export_batch_size");
}

// Issue #267: the three rules SetBatchOptions already enforced, now enforced by
// Validate too. The cross-surface agreement is asserted end to end in
// tests/unit/sdk/batch_options_validation_test.cpp.
TEST(ValidateTest, IncoherentBatchOptions_ReturnInvalidValueNamingTheField)
{
    struct Case
    {
        std::uint32_t queue;
        std::uint32_t batch;
        std::chrono::milliseconds delay;
        std::string_view field;
    };
    const Case cases[] = {
        {.queue = 0, .batch = 0, .delay = std::chrono::seconds(5), .field = "sdk.max_queue_size"},
        {.queue = 8192,
         .batch = 0,
         .delay = std::chrono::seconds(5),
         .field = "sdk.max_export_batch_size"},
        {.queue = 8192,
         .batch = 512,
         .delay = std::chrono::milliseconds(0),
         .field = "sdk.schedule_delay_ms"},
        {.queue = 8192,
         .batch = 512,
         .delay = std::chrono::milliseconds(-1),
         .field = "sdk.schedule_delay_ms"},
    };
    for (const auto& c : cases)
    {
        mc::Config cfg = MinimalValidConfig();
        cfg.batch.max_queue_size = c.queue;
        cfg.batch.max_export_batch_size = c.batch;
        cfg.batch.schedule_delay = c.delay;
        const auto result = mc::Validate(cfg);
        ASSERT_FALSE(result.has_value()) << c.field;
        EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue) << c.field;
        EXPECT_EQ(result.error().field, c.field);
    }
}

TEST(ValidateTest, SmallestCoherentBatchOptions_Succeed)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.batch.max_queue_size = 1;
    cfg.batch.max_export_batch_size = 1;
    cfg.batch.schedule_delay = std::chrono::milliseconds(1);
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
}

TEST(ValidateTest, ValidMinimalConfig_Succeeds)
{
    mc::Config cfg = MinimalValidConfig();
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
}

// The OFF half of the MICROTEL_FORBID_INSECURE_TLS gate (issue #200): this
// binary links microtel_config as the default build compiles it, i.e. without
// the macro, so `insecure = true` is legal and only warned about (the warning
// itself is asserted in tests/unit/sdk/sdk_builder_test.cpp). The ON half is
// tests/unit/common/config/forbid_insecure_tls_test.cpp.
TEST(ValidateTest, InsecureTls_WithoutForbidOption_Succeeds)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.tls.insecure = true;
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
}

// ---------------------------------------------------------------------------
// Validate — static request header names (ICP 0038, issue #408)
// ---------------------------------------------------------------------------

namespace
{

/// One header name, the protocol it is configured under, and whether
/// `Validate` must reject it.
struct HeaderNameCase
{
    std::string_view name;
    mt::Protocol protocol;
    bool rejected;
};

constexpr std::string_view kHeaderSecret = "s3cr3t-value";

std::vector<HeaderNameCase> HeaderNameCases()
{
    std::vector<HeaderNameCase> cases;
    // Rejected on both protocols: not a token, connection-specific, or `host`.
    for (const std::string_view name : {":authority",
                                        ":path",
                                        "",
                                        "x tenant",
                                        "x-tenant:",
                                        "connection",
                                        "keep-alive",
                                        "proxy-connection",
                                        "transfer-encoding",
                                        "upgrade",
                                        "te",
                                        "TE",
                                        "host",
                                        "Host"})
    {
        cases.push_back({.name = name, .protocol = mt::Protocol::Grpc, .rejected = true});
        cases.push_back({.name = name, .protocol = mt::Protocol::Http, .rejected = true});
    }
    // Set by the gRPC codec.
    for (const std::string_view name :
         {"content-type", "Content-Type", "user-agent", "grpc-encoding", "grpc-accept-encoding"})
    {
        cases.push_back({.name = name, .protocol = mt::Protocol::Grpc, .rejected = true});
    }
    // Not sent on gRPC, where a fixed length contradicts every body but one
    // (ICP 0038 amendment).
    for (const std::string_view name : {"content-length", "Content-Length"})
    {
        cases.push_back({.name = name, .protocol = mt::Protocol::Grpc, .rejected = true});
    }
    // Set by the HTTP codec.
    for (const std::string_view name : {"content-type",
                                        "content-length",
                                        "Content-Length",
                                        "content-encoding",
                                        "accept-encoding"})
    {
        cases.push_back({.name = name, .protocol = mt::Protocol::Http, .rejected = true});
    }
    // Accepted: ordinary names, and names the other protocol's codec owns.
    for (const std::string_view name : {"x-tenant", "X-Tenant", "authorization", "grpc-timeout"})
    {
        cases.push_back({.name = name, .protocol = mt::Protocol::Grpc, .rejected = false});
        cases.push_back({.name = name, .protocol = mt::Protocol::Http, .rejected = false});
    }
    cases.push_back({.name = "user-agent", .protocol = mt::Protocol::Http, .rejected = false});
    cases.push_back({.name = "grpc-encoding", .protocol = mt::Protocol::Http, .rejected = false});
    cases.push_back({.name = "accept-encoding", .protocol = mt::Protocol::Grpc, .rejected = false});
    return cases;
}

std::string_view ProtocolLabel(mt::Protocol p)
{
    return p == mt::Protocol::Grpc ? "grpc" : "http";
}

}  // namespace

TEST(ValidateTest, HeaderNames_RejectedPerIcp0038)
{
    for (const auto& c : HeaderNameCases())
    {
        mc::Config cfg = MinimalValidConfig();
        cfg.endpoint_url = "https://collector.internal:4318";
        cfg.protocol = c.protocol;
        cfg.protocol_explicit = true;
        cfg.headers = {{.key = std::string{c.name}, .value = std::string{kHeaderSecret}}};
        const auto result = mc::Validate(cfg);
        const std::string label =
            "\"" + std::string{c.name} + "\" on " + std::string{ProtocolLabel(c.protocol)};
        if (!c.rejected)
        {
            EXPECT_TRUE(result.has_value()) << label << ": " << result.error().message;
            continue;
        }
        ASSERT_FALSE(result.has_value()) << label << ": accepted";
        EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue) << label;
        EXPECT_EQ(result.error().field, "exporter.headers." + std::string{c.name}) << label;
        EXPECT_EQ(result.error().message.find(kHeaderSecret), std::string::npos)
            << label << ": the message leaks the header value";
    }
}

TEST(ValidateTest, HeaderNames_FirstOffendingHeaderIsReported)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.headers = {{.key = "x-tenant", .value = std::string{"a"}},
                   {.key = "upgrade", .value = std::string{"h2c"}},
                   {.key = "host", .value = std::string{"b"}}};
    const auto result = mc::Validate(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().field, "exporter.headers.upgrade");
}

// Issue #412: RFC 9113 §8.2.1 makes a field value with NUL, CR or LF, or
// with leading or trailing SP / HTAB, malformed.
TEST(ValidateTest, HeaderValues_RejectedPerRfc9113)
{
    const std::vector<std::string> rejected{
        "a\nb", "a\rb", std::string{"a\0b", 3}, " lead", "trail ", "\tlead", "trail\t"};
    for (const auto& value : rejected)
    {
        mc::Config cfg = MinimalValidConfig();
        cfg.headers = {{.key = "x-v", .value = value}};
        const auto result = mc::Validate(cfg);
        ASSERT_FALSE(result.has_value()) << "accepted: " << value;
        EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
        EXPECT_EQ(result.error().field, "exporter.headers.x-v");
        EXPECT_EQ(result.error().message.find(value), std::string::npos)
            << "the message leaks the value";
    }
}

TEST(ValidateTest, HeaderValues_InnerWhitespaceAndEmptyAreAccepted)
{
    for (const std::string value : {"Bearer tok", "a\tb", "", "x"})
    {
        mc::Config cfg = MinimalValidConfig();
        cfg.headers = {{.key = "x-v", .value = value}};
        const auto result = mc::Validate(cfg);
        EXPECT_TRUE(result.has_value()) << value << ": " << result.error().message;
    }
}

TEST(CheckNoStaticAuthorizationTest, AuthorizationHeader_IsRejected)
{
    const std::vector<mt::KeyValue> headers{
        {.key = "x-tenant", .value = std::string{"a"}},
        {.key = "Authorization", .value = std::string{kHeaderSecret}}};
    const auto result = mc::CheckNoStaticAuthorization(headers);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "exporter.headers.Authorization");
    EXPECT_EQ(result.error().message.find(kHeaderSecret), std::string::npos);
}

TEST(CheckNoStaticAuthorizationTest, NoAuthorizationHeader_IsAccepted)
{
    const std::vector<mt::KeyValue> headers{{.key = "x-tenant", .value = std::string{"a"}}};
    EXPECT_TRUE(mc::CheckNoStaticAuthorization(headers).has_value());
}

// ---------------------------------------------------------------------------
// Validate — service identity resolution (issue #203)
// ---------------------------------------------------------------------------

TEST(ValidateTest, NoServiceName_ResolvesToUnknownService)
{
    mc::Config cfg = MinimalValidConfig();
    ASSERT_TRUE(cfg.service_name.empty());
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.service_name, "unknown_service");
}

TEST(ValidateTest, ServiceNameSet_IsNotOverwritten)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.service_name = "checkout";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.service_name, "checkout");
}

// ---------------------------------------------------------------------------
// OverlayEnv — OTEL_METRIC_EXPORT_INTERVAL (M12)
// ---------------------------------------------------------------------------

TEST(OverlayEnvTest, OtelMetricExportInterval_SetsMetricInterval)
{
    const EnvGuard guard{{"OTEL_METRIC_EXPORT_INTERVAL"}};
    SetEnv("OTEL_METRIC_EXPORT_INTERVAL", "5000");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.metric_interval, std::chrono::milliseconds{5000});
}

TEST(OverlayEnvTest, OtelMetricExportInterval_InvalidValue_ReturnsEnvParseFailure)
{
    const EnvGuard guard{{"OTEL_METRIC_EXPORT_INTERVAL"}};
    SetEnv("OTEL_METRIC_EXPORT_INTERVAL", "not-a-number");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
    EXPECT_EQ(result.error().field, "OTEL_METRIC_EXPORT_INTERVAL");
}

TEST(OverlayEnvTest, OtelMetricExportInterval_Unset_LeavesDefault)
{
    UnsetEnv("OTEL_METRIC_EXPORT_INTERVAL");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(cfg.metric_interval, std::chrono::milliseconds{60'000});
}

TEST(OverlayEnvTest, OtelMetricTemporalityPreference_Cumulative_SetsCumulative)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE"}};
    SetEnv("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE", "cumulative");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.metric_temporality, mt::TemporalityPreference::Cumulative);
}

TEST(OverlayEnvTest, OtelMetricTemporalityPreference_Delta_SetsDelta)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE"}};
    SetEnv("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE", "delta");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.metric_temporality, mt::TemporalityPreference::Delta);
}

TEST(OverlayEnvTest, OtelMetricTemporalityPreference_LowMemory_SetsLowMemory)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE"}};
    SetEnv("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE", "lowmemory");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.metric_temporality, mt::TemporalityPreference::LowMemory);
}

TEST(OverlayEnvTest, OtelMetricTemporalityPreference_Invalid_ReturnsEnvParseFailure)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE"}};
    SetEnv("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE", "unknown");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
    EXPECT_EQ(result.error().field, "OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE");
}

TEST(OverlayEnvTest, OtelMetricTemporalityPreference_Unset_LeavesDefault)
{
    UnsetEnv("OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(cfg.metric_temporality, mt::TemporalityPreference::Cumulative);
}

// ---------------------------------------------------------------------------
// Resource-detector strict/lenient policy (v1.1)
// ---------------------------------------------------------------------------

TEST(ParseTomlStringTest, ResourceDetectorsStrict_DefaultsToLenient)
{
    const auto result = mc::ParseTomlString("[sdk]\nmax_queue_size = 100\n");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_FALSE(result->resource_detectors_strict);
}

TEST(ParseTomlStringTest, ResourceDetectorsStrict_TrueInToml_Parses)
{
    const auto result = mc::ParseTomlString("[sdk]\nresource_detectors_strict = true\n");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(result->resource_detectors_strict);
}

TEST(ParseTomlStringTest, ResourceDetectorsStrict_FalseInToml_Parses)
{
    const auto result = mc::ParseTomlString("[sdk]\nresource_detectors_strict = false\n");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_FALSE(result->resource_detectors_strict);
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_True_Enables)
{
    const EnvGuard guard{{"MICROTEL_RESOURCE_DETECTORS_STRICT"}};
    SetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT", "true");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(cfg.resource_detectors_strict);
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_One_Enables)
{
    const EnvGuard guard{{"MICROTEL_RESOURCE_DETECTORS_STRICT"}};
    SetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT", "1");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(cfg.resource_detectors_strict);
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_False_OverridesFileValue)
{
    const EnvGuard guard{{"MICROTEL_RESOURCE_DETECTORS_STRICT"}};
    SetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT", "false");
    mc::Config cfg;
    cfg.resource_detectors_strict = true;  // as if set in microtel.toml
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_FALSE(cfg.resource_detectors_strict);
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_Zero_Disables)
{
    const EnvGuard guard{{"MICROTEL_RESOURCE_DETECTORS_STRICT"}};
    SetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT", "0");
    mc::Config cfg;
    cfg.resource_detectors_strict = true;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_FALSE(cfg.resource_detectors_strict);
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_Garbage_ReturnsEnvParseFailure)
{
    // A typo that silently left strict mode off would be the worst outcome:
    // the setting exists precisely to turn a silent skip into a loud failure.
    const EnvGuard guard{{"MICROTEL_RESOURCE_DETECTORS_STRICT"}};
    SetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT", "yes-please");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
    EXPECT_EQ(result.error().field, "MICROTEL_RESOURCE_DETECTORS_STRICT");
}

TEST(OverlayEnvTest, ResourceDetectorsStrict_Unset_LeavesFileValue)
{
    UnsetEnv("MICROTEL_RESOURCE_DETECTORS_STRICT");
    mc::Config cfg;
    cfg.resource_detectors_strict = true;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(cfg.resource_detectors_strict);
}

// ---------------------------------------------------------------------------
// Validate — service.name provenance (v1.1; feeds the configuration.md §3.2 merge order)
// ---------------------------------------------------------------------------

TEST(ValidateTest, NoServiceName_MarksTheResolvedNameAsDefaulted)
{
    // `unknown_service` is a built-in default, which sits *below* a detector
    // contribution in the precedence chain. Without this flag the resource
    // builder cannot tell it apart from a user who typed that same string.
    mc::Config cfg = MinimalValidConfig();
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_TRUE(cfg.service_name_defaulted);
}

TEST(ValidateTest, ServiceNameSet_IsNotMarkedAsDefaulted)
{
    mc::Config cfg = MinimalValidConfig();
    cfg.service_name = "checkout";
    const auto result = mc::Validate(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_FALSE(cfg.service_name_defaulted);
}

// ---------------------------------------------------------------------------
// [logging] level / MICROTEL_LOG_LEVEL — ICP 0026 §6 (issue #190)
// ---------------------------------------------------------------------------

TEST(ConfigDefaultsTest, LogLevelDefaultsToInfo)
{
    const mc::Config cfg;
    EXPECT_EQ(cfg.log_level, mt::LogLevel::Info);
}

TEST(ParseTomlStringTest, LoggingLevelIsParsed)
{
    const auto result = mc::ParseTomlString(R"(
[logging]
level = "warn"
)");
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(result->log_level, mt::LogLevel::Warn);
}

TEST(ParseTomlStringTest, LoggingLevelAcceptsEveryEnumerator)
{
    const std::vector<std::pair<std::string, mt::LogLevel>> cases{
        {"trace", mt::LogLevel::Trace},
        {"debug", mt::LogLevel::Debug},
        {"info", mt::LogLevel::Info},
        {"warn", mt::LogLevel::Warn},
        {"error", mt::LogLevel::Error},
    };
    for (const auto& [text, expected] : cases)
    {
        const auto result = mc::ParseTomlString("[logging]\nlevel = \"" + text + "\"\n");
        ASSERT_TRUE(result.has_value()) << text << ": " << result.error().message;
        EXPECT_EQ(result->log_level, expected) << text;
    }
}

TEST(ParseTomlStringTest, LoggingLevelRejectsAnUnknownValue)
{
    const auto result = mc::ParseTomlString(R"(
[logging]
level = "chatty"
)");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::InvalidValue);
    EXPECT_EQ(result.error().field, "logging.level");
}

TEST(ParseTomlStringTest, LoggingUnknownKeyIsRejectedInErrorMode)
{
    // `logging.sink` and `logging.file` remain unimplemented (ICP 0026
    // Migration); only `level` is read, so anything else is an unknown key.
    const auto result = mc::ParseTomlString(R"(
[logging]
sink = "journald"
)");
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::UnknownKey);
}

TEST(OverlayEnvTest, MicrotelLogLevelIsApplied)
{
    const EnvGuard guard{{"MICROTEL_LOG_LEVEL"}};
    SetEnv("MICROTEL_LOG_LEVEL", "error");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.log_level, mt::LogLevel::Error);
}

TEST(OverlayEnvTest, MicrotelLogLevelRejectsAnUnknownValue)
{
    const EnvGuard guard{{"MICROTEL_LOG_LEVEL"}};
    SetEnv("MICROTEL_LOG_LEVEL", "loud");
    mc::Config cfg;
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_FALSE(result.has_value());
    // EnvParseFailure, not InvalidValue: that is what every other rejected
    // env var in this layer returns (MICROTEL_RESOURCE_DETECTORS_STRICT,
    // OTEL_EXPORTER_OTLP_METRICS_TEMPORALITY_PREFERENCE).
    EXPECT_EQ(result.error().kind, mt::ConfigError::Kind::EnvParseFailure);
    EXPECT_EQ(result.error().field, "MICROTEL_LOG_LEVEL");
}

TEST(OverlayEnvTest, MicrotelLogLevelOverridesTheTomlValue)
{
    const EnvGuard guard{{"MICROTEL_LOG_LEVEL"}};
    SetEnv("MICROTEL_LOG_LEVEL", "debug");
    mc::Config cfg;
    cfg.log_level = mt::LogLevel::Warn;  // as if from [logging] level = "warn"
    const auto result = mc::OverlayEnv(cfg);
    ASSERT_TRUE(result.has_value()) << result.error().message;
    EXPECT_EQ(cfg.log_level, mt::LogLevel::Debug);
    UnsetEnv("MICROTEL_LOG_LEVEL");
}

// ---------------------------------------------------------------------------
// Table-valued settings merge per key (issue #257, ICP 0032 Decision 1)
//
// Each key of `[resource]` and `[exporter.headers]` is its own setting. A
// higher-precedence source overrides the keys it names and leaves the rest of
// the lower-precedence table in place. The "code" layer below is what
// `SdkBuilder::WithResource` / `WithHeaders` apply, through the same
// `MergeResourceAttrs` / `MergeHeaders` calls `SdkBuilder` makes.
// ---------------------------------------------------------------------------

namespace
{

/// The value `table` holds for `key`, or "<absent>". Fails the test if `key`
/// (compared exactly) appears more than once.
std::string ValueOf(const std::vector<mt::KeyValue>& table, const std::string& key)
{
    const auto n = std::ranges::count(table, key, &mt::KeyValue::key);
    EXPECT_LE(n, 1) << "duplicate key " << key;
    const auto it = std::ranges::find(table, key, &mt::KeyValue::key);
    if (it == table.end())
    {
        return "<absent>";
    }
    return std::get<std::string>(it->value);
}

constexpr const char* kFileResource = R"toml(
[resource]
"deployment.environment" = "prod"
"service.namespace"      = "payments"
"host.rack"              = "a01"
)toml";

constexpr const char* kFileHeaders = R"toml(
[exporter.headers]
"Authorization" = "Bearer file"
"X-Tenant"      = "acme"
"X-Region"      = "eu"
)toml";

/// File layer then env layer, the order `SdkBuilder::Build` runs them in.
mc::Config FileThenEnv(const char* toml)
{
    auto file_cfg = mc::ParseTomlString(toml);
    EXPECT_TRUE(file_cfg.has_value()) << file_cfg.error().message;
    mc::Config cfg = file_cfg.value_or(mc::Config{});
    const auto r = mc::OverlayEnv(cfg);
    EXPECT_TRUE(r.has_value()) << r.error().message;
    return cfg;
}

}  // namespace

TEST(TableMergeTest, Resource_FileAndEnv_EnvOverridesItsKeyAndFileKeysSurvive)
{
    // The issue's example: an env var that never names the file's other keys
    // must not drop them.
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "host.rack=b12");
    const auto cfg = FileThenEnv(kFileResource);
    ASSERT_EQ(cfg.resource_attrs.size(), 3U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "deployment.environment"), "prod");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "service.namespace"), "payments");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "host.rack"), "b12");
}

TEST(TableMergeTest, Resource_FileAndEnv_EnvOnlyKeyIsAdded)
{
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "k8s.pod.name=p-1");
    const auto cfg = FileThenEnv(kFileResource);
    ASSERT_EQ(cfg.resource_attrs.size(), 4U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "k8s.pod.name"), "p-1");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "host.rack"), "a01");
}

TEST(TableMergeTest, Resource_FileAndCode_CodeOverridesOnlyItsKeys)
{
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    auto cfg = FileThenEnv(kFileResource);
    mc::MergeResourceAttrs(cfg.resource_attrs,
                           {{.key = "service.namespace", .value = std::string{"billing"}}});
    ASSERT_EQ(cfg.resource_attrs.size(), 3U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "deployment.environment"), "prod");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "service.namespace"), "billing");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "host.rack"), "a01");
}

TEST(TableMergeTest, Resource_EnvAndCode_CodeOverridesOnlyItsKeys)
{
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "a=env-a,b=env-b");
    mc::Config cfg;
    ASSERT_TRUE(mc::OverlayEnv(cfg).has_value());
    mc::MergeResourceAttrs(cfg.resource_attrs, {{.key = "b", .value = std::string{"code-b"}}});
    ASSERT_EQ(cfg.resource_attrs.size(), 2U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "a"), "env-a");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "b"), "code-b");
}

TEST(TableMergeTest, Resource_AllThreeLayers_EachKeyResolvesAtItsHighestSource)
{
    // deployment.environment: file only.  service.namespace: file < env.
    // host.rack: file < env < code.  env.only: env only.  code.only: code only.
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "service.namespace=env-ns,host.rack=env-rack,env.only=e");
    auto cfg = FileThenEnv(kFileResource);
    mc::MergeResourceAttrs(cfg.resource_attrs,
                           {{.key = "host.rack", .value = std::string{"code-rack"}},
                            {.key = "code.only", .value = std::string{"c"}}});
    ASSERT_EQ(cfg.resource_attrs.size(), 5U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "deployment.environment"), "prod");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "service.namespace"), "env-ns");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "host.rack"), "code-rack");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "env.only"), "e");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "code.only"), "c");
}

TEST(TableMergeTest, Resource_KeysAreCaseSensitive)
{
    // OTel attribute keys are case-sensitive: "Host.Rack" is a different key.
    const EnvGuard guard{{"OTEL_RESOURCE_ATTRIBUTES"}};
    SetEnv("OTEL_RESOURCE_ATTRIBUTES", "Host.Rack=b12");
    const auto cfg = FileThenEnv(kFileResource);
    ASSERT_EQ(cfg.resource_attrs.size(), 4U);
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "host.rack"), "a01");
    EXPECT_EQ(ValueOf(cfg.resource_attrs, "Host.Rack"), "b12");
}

TEST(TableMergeTest, Headers_FileAndEnv_EnvAddsKeyAndFileKeysSurvive)
{
    // A dropped auth header fails every export: an env var that adds one
    // header must not wipe the file's Authorization.
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "X-Trace-Source=leaf");
    const auto cfg = FileThenEnv(kFileHeaders);
    ASSERT_EQ(cfg.headers.size(), 4U);
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "Bearer file");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Tenant"), "acme");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Region"), "eu");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Trace-Source"), "leaf");
}

TEST(TableMergeTest, Headers_FileAndEnv_EnvOverridesSameKey)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "X-Tenant=globex");
    const auto cfg = FileThenEnv(kFileHeaders);
    ASSERT_EQ(cfg.headers.size(), 3U);
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "Bearer file");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Tenant"), "globex");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Region"), "eu");
}

TEST(TableMergeTest, Headers_FileAndCode_CodeOverridesOnlyItsKeys)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    auto cfg = FileThenEnv(kFileHeaders);
    mc::MergeHeaders(cfg.headers, {{.key = "Authorization", .value = std::string{"Bearer code"}}});
    ASSERT_EQ(cfg.headers.size(), 3U);
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "Bearer code");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Tenant"), "acme");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Region"), "eu");
}

TEST(TableMergeTest, Headers_EnvAndCode_CodeOverridesOnlyItsKeys)
{
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "Authorization=Bearer env,X-Tenant=acme");
    mc::Config cfg;
    ASSERT_TRUE(mc::OverlayEnv(cfg).has_value());
    mc::MergeHeaders(cfg.headers, {{.key = "X-Tenant", .value = std::string{"globex"}}});
    ASSERT_EQ(cfg.headers.size(), 2U);
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "Bearer env");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Tenant"), "globex");
}

TEST(TableMergeTest, Headers_AllThreeLayers_EachKeyResolvesAtItsHighestSource)
{
    // X-Region: file only.  X-Tenant: file < env.  Authorization: file < env <
    // code.  X-Env: env only.  X-Code: code only.
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "X-Tenant=env-t,Authorization=Bearer env,X-Env=e");
    auto cfg = FileThenEnv(kFileHeaders);
    mc::MergeHeaders(cfg.headers,
                     {{.key = "Authorization", .value = std::string{"Bearer code"}},
                      {.key = "X-Code", .value = std::string{"c"}}});
    ASSERT_EQ(cfg.headers.size(), 5U);
    EXPECT_EQ(ValueOf(cfg.headers, "X-Region"), "eu");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Tenant"), "env-t");
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "Bearer code");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Env"), "e");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Code"), "c");
}

TEST(TableMergeTest, Headers_KeysCompareCaseInsensitively)
{
    // HTTP field names are case-insensitive (RFC 9110 §5.1), and HTTP/2 sends
    // them lowercased: "authorization" from env is the same header as the
    // file's "Authorization". Keeping both would send two credentials. The
    // overriding source's spelling and value win.
    const EnvGuard guard{{"OTEL_EXPORTER_OTLP_HEADERS"}};
    SetEnv("OTEL_EXPORTER_OTLP_HEADERS", "authorization=Bearer env,x-TENANT=globex");
    const auto cfg = FileThenEnv(kFileHeaders);
    ASSERT_EQ(cfg.headers.size(), 3U);
    EXPECT_EQ(ValueOf(cfg.headers, "Authorization"), "<absent>");
    EXPECT_EQ(ValueOf(cfg.headers, "authorization"), "Bearer env");
    EXPECT_EQ(ValueOf(cfg.headers, "x-TENANT"), "globex");
    EXPECT_EQ(ValueOf(cfg.headers, "X-Region"), "eu");
}

TEST(TableMergeTest, Headers_CaseInsensitiveOverrideReplacesEveryCaseVariant)
{
    // A lower layer may already carry two spellings of one header (a TOML
    // table can hold "Authorization" and "authorization" as distinct keys).
    // Overriding that header replaces both, not just the first.
    std::vector<mt::KeyValue> base{{.key = "Authorization", .value = std::string{"one"}},
                                   {.key = "X-Keep", .value = std::string{"k"}},
                                   {.key = "authorization", .value = std::string{"two"}}};
    mc::MergeHeaders(base, {{.key = "AUTHORIZATION", .value = std::string{"three"}}});
    ASSERT_EQ(base.size(), 2U);
    EXPECT_EQ(ValueOf(base, "AUTHORIZATION"), "three");
    EXPECT_EQ(ValueOf(base, "X-Keep"), "k");
}

TEST(TableMergeTest, EmptyOverridingTableLeavesBaseUntouched)
{
    std::vector<mt::KeyValue> resource{{.key = "a", .value = std::string{"1"}}};
    std::vector<mt::KeyValue> headers{{.key = "A", .value = std::string{"1"}}};
    mc::MergeResourceAttrs(resource, {});
    mc::MergeHeaders(headers, {});
    ASSERT_EQ(resource.size(), 1U);
    ASSERT_EQ(headers.size(), 1U);
    EXPECT_EQ(ValueOf(resource, "a"), "1");
    EXPECT_EQ(ValueOf(headers, "A"), "1");
}

TEST(TableMergeTest, KeyRepeatedWithinOneSourceResolvesToLastOccurrence)
{
    std::vector<mt::KeyValue> resource;
    std::vector<mt::KeyValue> headers;
    mc::MergeResourceAttrs(
        resource,
        {{.key = "a", .value = std::string{"1"}}, {.key = "a", .value = std::string{"2"}}});
    mc::MergeHeaders(
        headers,
        {{.key = "X-A", .value = std::string{"1"}}, {.key = "x-a", .value = std::string{"2"}}});
    ASSERT_EQ(resource.size(), 1U);
    ASSERT_EQ(headers.size(), 1U);
    EXPECT_EQ(ValueOf(resource, "a"), "2");
    EXPECT_EQ(ValueOf(headers, "x-a"), "2");
}
