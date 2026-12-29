cmake_minimum_required(VERSION 3.20)
project(yt2mp3 LANGUAGES CXX VERSION 0.1.0)

# C++17: the core uses std::filesystem, structured bindings, and
# std::optional-style idioms. (Previous builds used C++11.)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_API "Build the optional loopback HTTP API (needs cpprestsdk, Boost, OpenSSL)" OFF)
option(BUILD_TESTING "Build the CTest suite" ON)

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

# ---------------------------------------------------------------------------
# API: opt-in only. All web dependency discovery is scoped to this target.
# ---------------------------------------------------------------------------
if(BUILD_API)
    find_package(cpprestsdk REQUIRED)
    find_package(Boost REQUIRED COMPONENTS system)
    find_package(OpenSSL REQUIRED)

    add_executable(yt2mp3-API src/api_main.cpp)
    target_link_libraries(yt2mp3-API PRIVATE
        yt2mp3_core
        cpprestsdk::cpprest
        ${Boost_LIBRARIES}
        ${OPENSSL_LIBRARIES}
    )
    target_include_directories(yt2mp3-API PRIVATE
        ${Boost_INCLUDE_DIRS}
        ${OPENSSL_INCLUDE_DIR}
    )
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
endif()

# Warnings: surface, don't hide.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(yt2mp3_core PRIVATE -Wall -Wextra)
    target_compile_options(yt2mp3 PRIVATE -Wall -Wextra)
    if(BUILD_API)
        target_compile_options(yt2mp3-API PRIVATE -Wall -Wextra)
    endif()
endif()
