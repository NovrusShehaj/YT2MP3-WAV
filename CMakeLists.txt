cmake_minimum_required(VERSION 3.20)
project(yt2mp3 LANGUAGES CXX VERSION 1.0.0)

# C++17: the core uses std::filesystem, structured bindings, and
# std::optional-style idioms. (Previous builds used C++11.)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_API "Build the optional loopback HTTP API (needs cpprestsdk, Boost, OpenSSL)" OFF)
option(BUILD_TESTING "Build the CTest suite" ON)

include(GNUInstallDirs)

# ---------------------------------------------------------------------------
# Core library: URL parsing, format enum, process runner, job isolation.
# No shell, no listener, no printing. Shared by the CLI and the API.
# ---------------------------------------------------------------------------
add_library(yt2mp3_core
    src/yt2mp3_core.cpp
    src/process_posix.cpp
)
target_include_directories(yt2mp3_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_features(yt2mp3_core PUBLIC cxx_std_17)

# ---------------------------------------------------------------------------
# CLI: the default build. No web dependencies at all.
# ---------------------------------------------------------------------------
add_executable(yt2mp3 src/main.cpp)
target_link_libraries(yt2mp3 PRIVATE yt2mp3_core)
target_compile_definitions(yt2mp3 PRIVATE YT2MP3_VERSION="${PROJECT_VERSION}")

# ---------------------------------------------------------------------------
# API: opt-in only. All web dependency discovery is scoped to this target.
# ---------------------------------------------------------------------------
if(BUILD_API)
    find_package(cpprestsdk REQUIRED)
    # Boost.System is header-only in current Boost releases (no separate
    # component package); cpprestsdk's own config pulls the components it
    # needs. Request only Boost headers here.
    find_package(Boost REQUIRED)
    find_package(OpenSSL REQUIRED)

    add_executable(yt2mp3-API src/api_main.cpp)
    target_link_libraries(yt2mp3-API PRIVATE
        yt2mp3_core
        cpprestsdk::cpprest
        ${OPENSSL_LIBRARIES}
    )
    if(TARGET Boost::headers)
        target_link_libraries(yt2mp3-API PRIVATE Boost::headers)
    elseif(TARGET Boost::boost)
        target_link_libraries(yt2mp3-API PRIVATE Boost::boost)
    endif()
    target_include_directories(yt2mp3-API PRIVATE
        ${Boost_INCLUDE_DIRS}
        ${OPENSSL_INCLUDE_DIR}
    )
endif()

# ---------------------------------------------------------------------------
# Install rules: `cmake --install build --prefix <dir>` installs the CLI
# (and the API when BUILD_API=ON) under <prefix>/bin.
# ---------------------------------------------------------------------------
install(TARGETS yt2mp3 RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
if(BUILD_API)
    install(TARGETS yt2mp3-API RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# ---------------------------------------------------------------------------
# Tests (CTest). Parser and service tests use a recording fake runner and
# need no network or external media tools. The process-runner test uses
# /bin/true, /bin/false and /bin/sleep directly.
# ---------------------------------------------------------------------------
if(BUILD_TESTING)
    enable_testing()

    add_executable(test_parser tests/test_parser.cpp)
    target_link_libraries(test_parser PRIVATE yt2mp3_core)

    add_executable(test_service tests/test_service.cpp)
    target_link_libraries(test_service PRIVATE yt2mp3_core)

    add_executable(test_process_runner tests/test_process_runner.cpp)
    target_link_libraries(test_process_runner PRIVATE yt2mp3_core)

    add_test(NAME parser COMMAND test_parser)
    add_test(NAME service COMMAND test_service)
    add_test(NAME process_runner COMMAND test_process_runner)

    add_test(NAME cli_help
        COMMAND yt2mp3 --help)
    set_tests_properties(cli_help PROPERTIES PASS_REGULAR_EXPRESSION "Usage: yt2mp3")

    add_test(NAME cli_version
        COMMAND yt2mp3 --version)
    set_tests_properties(cli_version PROPERTIES PASS_REGULAR_EXPRESSION "yt2mp3")

    # Invalid input must exit 2 (not 1), before any tool check or process.
    # WILL_FAIL is avoided: it masks the regex check in some CMake versions.
    add_test(NAME cli_invalid_url
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:yt2mp3>
                -DEXPECTED_EXIT=2 -DEXPECTED_TEXT="invalid YouTube URL"
                -DTEST_ARGS=https://www.youtube.com/watch?v=abc
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_expect.cmake)
    add_test(NAME cli_bad_format
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:yt2mp3>
                -DEXPECTED_EXIT=2 -DEXPECTED_TEXT="unsupported format"
                -DTEST_ARGS=https://www.youtube.com/watch?v=EtOWvxs0AtQ
                -DTEST_ARG2=--format -DTEST_ARG3=ogg
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_expect.cmake)
    # Option values that look like positional arguments must not be
    # mistaken for the URL. With a valid URL and no tools on PATH, a
    # correct parser reaches tool resolution (exit 3), not URL validation.
    add_test(NAME cli_format_before_url
        COMMAND ${CMAKE_COMMAND} -DPROGRAM=$<TARGET_FILE:yt2mp3>
                -DEXPECTED_EXIT=3 -DEXPECTED_TEXT="no downloader found"
                -DTEST_ARGS=--format -DTEST_ARG2=wav
                -DTEST_ARG3=https://www.youtube.com/watch?v=EtOWvxs0AtQ
                -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_expect.cmake)
    set_tests_properties(cli_format_before_url PROPERTIES
        ENVIRONMENT "PATH=/nonexistent")

    # --- Real offline FFmpeg integration tests. Registered only when
    # ffmpeg and ffprobe are available; no network is used. The fixture is
    # generated into a temp dir by tests/generate_fixture.sh.
    find_program(FFMPEG_EXECUTABLE ffmpeg)
    find_program(FFPROBE_EXECUTABLE ffprobe)
    if(FFMPEG_EXECUTABLE AND FFPROBE_EXECUTABLE)
        add_executable(test_integration tests/test_integration.cpp)
        target_link_libraries(test_integration PRIVATE yt2mp3_core)
        set(FIXTURE_DIR "${CMAKE_CURRENT_BINARY_DIR}/fixture")
        add_test(NAME integration_fixture
            COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/generate_fixture.sh
                    ${FIXTURE_DIR})
        set_tests_properties(integration_fixture PROPERTIES FIXTURES_SETUP fixture)
        add_test(NAME integration
            COMMAND test_integration)
        set_tests_properties(integration PROPERTIES
            FIXTURES_REQUIRED fixture
            ENVIRONMENT "YT2MP3_FIXTURE_DIR=${FIXTURE_DIR}")
    else()
        message(STATUS "ffmpeg/ffprobe not found: skipping offline integration tests")
    endif()

    # --- OpenAPI contract check (needs python3 + PyYAML; skipped if absent).
    find_program(PYTHON3_EXECUTABLE python3)
    if(PYTHON3_EXECUTABLE)
        execute_process(
            COMMAND ${PYTHON3_EXECUTABLE} -c "import yaml"
            RESULT_VARIABLE HAVE_YAML)
        if(HAVE_YAML EQUAL 0)
            add_test(NAME openapi_contract
                COMMAND ${PYTHON3_EXECUTABLE}
                        ${CMAKE_CURRENT_SOURCE_DIR}/tests/openapi_check.py
                        ${CMAKE_CURRENT_SOURCE_DIR}/docs/openapi.yaml)
        else()
            message(STATUS "PyYAML not available: skipping OpenAPI contract test")
        endif()
        # --- HTTP lifecycle test (API build only; uses stub tools, no network).
        if(BUILD_API)
            add_test(NAME http_lifecycle
                COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/tests/http_lifecycle_test.sh
                        $<TARGET_FILE:yt2mp3-API> 18099)
            set_tests_properties(http_lifecycle PROPERTIES TIMEOUT 120)
        endif()
    endif()
endif()

# Warnings: surface, don't hide.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(yt2mp3_core PRIVATE -Wall -Wextra)
    target_compile_options(yt2mp3 PRIVATE -Wall -Wextra)
    if(BUILD_API)
        target_compile_options(yt2mp3-API PRIVATE -Wall -Wextra)
    endif()
endif()
