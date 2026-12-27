# M14 L6 — spdlog bridge sink. microtel_sdk backs the test that runs a real
# provider (a sink that outlives it, issue #417).
if(MICROTEL_USE_SPDLOG)
    microtel_add_test(
        NAME    spdlog_sink_test
        SOURCES spdlog_sink_test.cpp
        LIBS    microtel_spdlog_bridge microtel_sdk)
    target_include_directories(spdlog_sink_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)
    target_compile_options(spdlog_sink_test PRIVATE
        -Wno-missing-field-initializers)
endif()

# Issue #304 — glog and log4cxx bridges. microtel_sdk backs the tests that run
# a real provider (trace correlation, post-shutdown drop accounting); src/ is
# for the internal SdkProvider header those tests construct it through.
if(MICROTEL_BUILD_GLOG_BRIDGE)
    microtel_add_test(
        NAME    glog_sink_test
        SOURCES glog_sink_test.cpp
        LIBS    microtel_glog_bridge microtel_sdk)
    target_include_directories(glog_sink_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)
endif()

if(MICROTEL_BUILD_LOG4CXX_BRIDGE)
    microtel_add_test(
        NAME    log4cxx_appender_test
        SOURCES log4cxx_appender_test.cpp
        LIBS    microtel_log4cxx_bridge microtel_sdk)
    target_include_directories(log4cxx_appender_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)
endif()

# M17 L1 — pins the opentelemetry-cpp API configuration the shim is built
# against. Mostly static_asserts: the failure this guards against (falling back
# to otel-cpp's vendored abseil snapshot) is invisible at runtime, so it has to
# be caught at compile time.
if(MICROTEL_BUILD_OTELCPP_SHIM)
    microtel_add_test(
        NAME    otelcpp_config_test
        SOURCES otelcpp_config_test.cpp
        LIBS    microtel_otelcpp_shim)

    # M17 L2 — otel-cpp's 16-alternative AttributeValue to microtel's 8.
    microtel_add_test(
        NAME    otelcpp_attribute_conversion_test
        SOURCES otelcpp_attribute_conversion_test.cpp
        LIBS    microtel_otelcpp_shim)
    target_include_directories(otelcpp_attribute_conversion_test
        PRIVATE ${PROJECT_SOURCE_DIR}/src)

    # M17 L2 — TraceId / SpanId / SpanContext bridging, both directions.
    # microtel_api provides microtel::TraceState's out-of-line definitions,
    # which the tracestate leg of the bridge calls (issue #208); the shim
    # target itself is header-only.
    microtel_add_test(
        NAME    otelcpp_context_conversion_test
        SOURCES otelcpp_context_conversion_test.cpp
        LIBS    microtel_otelcpp_shim microtel_api)
    target_include_directories(otelcpp_context_conversion_test
        PRIVATE ${PROJECT_SOURCE_DIR}/src)

    # M17 L2 — SpanShim: otel-cpp trace::Span over a microtel SpanHandle.
    # microtel_sdk provides the out-of-line SpanDeleter::operator() the
    # SpanHandle in the test destroys; consumers link it as a matter of course.
    microtel_add_test(
        NAME    otelcpp_span_shim_test
        SOURCES otelcpp_span_shim_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)
    target_include_directories(otelcpp_span_shim_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)

    # M17 L2 — TracerShim / TracerProviderShim over microtel Tracer/Provider.
    microtel_add_test(
        NAME    otelcpp_tracer_shim_test
        SOURCES otelcpp_tracer_shim_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)
    target_include_directories(otelcpp_tracer_shim_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)

    # M17 L3 — MeterShim / MeterProviderShim over microtel Meter/Provider.
    microtel_add_test(
        NAME    otelcpp_meter_shim_test
        SOURCES otelcpp_meter_shim_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)
    target_include_directories(otelcpp_meter_shim_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)

    # ICP 0016 — shim-local diagnostics for adapter-level omissions. Calls
    # nothing in microtel's libraries, so linking the shim, which brings
    # headers only, is enough.
    microtel_add_test(
        NAME    otelcpp_shim_diagnostics_test
        SOURCES otelcpp_shim_diagnostics_test.cpp
        LIBS    microtel_otelcpp_shim)

    # M17 L4 — LogRecordShim: otel-cpp logs::LogRecord as a field accumulator.
    microtel_add_test(
        NAME    otelcpp_log_record_shim_test
        SOURCES otelcpp_log_record_shim_test.cpp
        LIBS    microtel_otelcpp_shim)
    target_include_directories(otelcpp_log_record_shim_test
        PRIVATE ${PROJECT_SOURCE_DIR}/src)

    # M17 L4 — LoggerShim / LoggerProviderShim over microtel Logger/Provider.
    microtel_add_test(
        NAME    otelcpp_logger_shim_test
        SOURCES otelcpp_logger_shim_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)
    target_include_directories(otelcpp_logger_shim_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)

    # M17 L5 — RegisterGlobally/UnregisterGlobally: one-call startup wiring
    # all three signals over a single microtel::Provider.
    microtel_add_test(
        NAME    otelcpp_global_registration_test
        SOURCES otelcpp_global_registration_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)
    target_include_directories(otelcpp_global_registration_test
        PRIVATE
            ${PROJECT_SOURCE_DIR}/src
            ${PROJECT_SOURCE_DIR}/tests)

    # Regression test for the shim's public include path (see the test file's
    # own comment). Deliberately no target_include_directories call here —
    # that is the point.
    microtel_add_test(
        NAME    otelcpp_shim_public_include_test
        SOURCES otelcpp_shim_public_include_test.cpp
        LIBS    microtel_otelcpp_shim microtel_sdk)

    # The migration guide's two build rules, as an application's CMake would have
    # them. A library with the startup code links the shim and microtel; one that
    # only uses the API links the shim, which brings headers and nothing to link.
    add_library(otelcpp_startup_library STATIC otelcpp_startup_library.cpp)
    target_link_libraries(otelcpp_startup_library
        PRIVATE microtel_otelcpp_shim microtel::microtel)
    add_library(otelcpp_api_only_library SHARED otelcpp_api_only_library.cpp)
    target_link_libraries(otelcpp_api_only_library PRIVATE microtel_otelcpp_shim)
    # Record every library on the link line, needed or not, for the check below.
    target_link_options(otelcpp_api_only_library PRIVATE -Wl,--no-as-needed)
    microtel_add_test(
        NAME    otelcpp_build_rules_test
        SOURCES otelcpp_build_rules_test.cpp
        LIBS    microtel_otelcpp_shim otelcpp_startup_library otelcpp_api_only_library)

    # microtel's libraries bring these. In a shared library that only uses the
    # API they mean a second copy of the SDK, or code that is not PIC.
    if(CMAKE_READELF)
        add_test(NAME otelcpp_api_only_library_links_no_sdk
            COMMAND ${CMAKE_READELF} --dynamic $<TARGET_FILE:otelcpp_api_only_library>)
        set_tests_properties(otelcpp_api_only_library_links_no_sdk PROPERTIES
            LABELS "unit"
            PASS_REGULAR_EXPRESSION "NEEDED"
            FAIL_REGULAR_EXPRESSION "NEEDED.*lib(nghttp2|ssl|crypto|z)\\.so")
    endif()
endif()
