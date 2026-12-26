cmake_minimum_required(VERSION 3.24)

project(AstraX
    VERSION 0.1.0
    DESCRIPTION "Deterministic Multi-Instrument Matching Engine"
    LANGUAGES CXX
)

option(ASTRAX_BUILD_TESTS "Build AstraX unit and golden contract tests" ON)
option(ASTRAX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

find_package(Threads REQUIRED)
find_package(ZLIB QUIET)

add_library(astrax_core STATIC
    src/config.cpp
    src/v1_engine.cpp
    src/itch50.cpp
    src/journal.cpp
    src/checkpoint.cpp
)

target_include_directories(astrax_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(astrax_core PUBLIC cxx_std_20)
target_link_libraries(astrax_core PUBLIC Threads::Threads)
set_target_properties(astrax_core PROPERTIES
    CXX_EXTENSIONS OFF
)

function(astrax_apply_warnings target_name)
    if (MSVC)
        target_compile_options(${target_name} PRIVATE /W4)
        if (ASTRAX_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wconversion
            -Wsign-conversion
            -Wshadow
            -Wnon-virtual-dtor
        )
        if (ASTRAX_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
    endif()
endfunction()

astrax_apply_warnings(astrax_core)

if (ASTRAX_BUILD_TESTS)
    enable_testing()

    add_library(astrax_golden STATIC
        tests/golden/golden_parser.cpp
        tests/golden/golden_harness.cpp
    )
    target_include_directories(astrax_golden
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(astrax_golden PUBLIC astrax_core)
    target_compile_features(astrax_golden PUBLIC cxx_std_20)
    set_target_properties(astrax_golden PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_golden)

    add_executable(astrax_m0_tests
        tests/test_m0.cpp
    )
    target_link_libraries(astrax_m0_tests PRIVATE astrax_golden astrax_core)
    target_compile_features(astrax_m0_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m0_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m0_tests)

    add_test(
        NAME astrax_m0_contract_and_golden_parse
        COMMAND astrax_m0_tests
            --fixtures-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/fixtures"
            --report
    )

    add_executable(astrax_m1_tests
        tests/test_m1.cpp
    )
    target_link_libraries(astrax_m1_tests PRIVATE astrax_golden astrax_core)
    target_compile_features(astrax_m1_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m1_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m1_tests)

    add_test(
        NAME astrax_m1_v1_engine_golden_and_fuzz
        COMMAND astrax_m1_tests
            --fixtures-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/fixtures"
    )

    add_executable(astrax_m2_tests
        tests/test_m2.cpp
    )
    target_link_libraries(astrax_m2_tests PRIVATE astrax_golden astrax_core)
    target_compile_features(astrax_m2_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m2_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m2_tests)

    add_test(
        NAME astrax_m2_v2_engine_diff_and_zero_alloc
        COMMAND astrax_m2_tests
            --fixtures-dir "${CMAKE_CURRENT_SOURCE_DIR}/tests/golden/fixtures"
    )

    add_executable(astrax_m3_itch_tests
        tests/test_m3_itch.cpp
    )
    target_link_libraries(astrax_m3_itch_tests PRIVATE astrax_core)
    target_compile_features(astrax_m3_itch_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m3_itch_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m3_itch_tests)

    add_test(
        NAME astrax_m3_itch50_replay_and_parity
        COMMAND astrax_m3_itch_tests
    )

    add_executable(astrax_m4_pipeline_journal_tests
        tests/test_m4_pipeline_journal.cpp
    )
    target_link_libraries(astrax_m4_pipeline_journal_tests PRIVATE astrax_core)
    target_compile_features(astrax_m4_pipeline_journal_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m4_pipeline_journal_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m4_pipeline_journal_tests)

    add_test(
        NAME astrax_m4_pipeline_and_journal_recovery
        COMMAND astrax_m4_pipeline_journal_tests
    )

    add_executable(astrax_m5_checkpoint_tests
        tests/test_m5_checkpoint_recovery.cpp
    )
    target_link_libraries(astrax_m5_checkpoint_tests PRIVATE astrax_core)
    target_compile_features(astrax_m5_checkpoint_tests PRIVATE cxx_std_20)
    set_target_properties(astrax_m5_checkpoint_tests PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_m5_checkpoint_tests)

    add_test(
        NAME astrax_m5_checkpoint_and_incremental_recovery
        COMMAND astrax_m5_checkpoint_tests
    )
endif()

option(ASTRAX_BUILD_TOOLS "Build AstraX CLI tools (ITCH 5.0 replay runner)" ON)
if (ASTRAX_BUILD_TOOLS)
    add_executable(astrax_itch_replay
        tools/itch_replay_cli.cpp
    )
    target_link_libraries(astrax_itch_replay PRIVATE astrax_core)
    if (ZLIB_FOUND)
        target_link_libraries(astrax_itch_replay PRIVATE ZLIB::ZLIB)
        target_compile_definitions(astrax_itch_replay PRIVATE ASTRAX_HAS_ZLIB=1)
    else()
        target_compile_definitions(astrax_itch_replay PRIVATE ASTRAX_HAS_ZLIB=0)
    endif()
    target_compile_features(astrax_itch_replay PRIVATE cxx_std_20)
    set_target_properties(astrax_itch_replay PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_itch_replay)
endif()

option(ASTRAX_BUILD_BENCHMARKS "Build AstraX comparative microbenchmarks" ON)
if (ASTRAX_BUILD_BENCHMARKS)
    add_executable(astrax_bench_v1_vs_v2
        benchmarks/bench_v1_vs_v2.cpp
    )
    target_link_libraries(astrax_bench_v1_vs_v2 PRIVATE astrax_core)
    target_compile_features(astrax_bench_v1_vs_v2 PRIVATE cxx_std_20)
    set_target_properties(astrax_bench_v1_vs_v2 PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_bench_v1_vs_v2)

    add_executable(astrax_bench_pipeline
        benchmarks/bench_pipeline.cpp
    )
    target_link_libraries(astrax_bench_pipeline PRIVATE astrax_core)
    target_compile_features(astrax_bench_pipeline PRIVATE cxx_std_20)
    set_target_properties(astrax_bench_pipeline PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_bench_pipeline)

    add_executable(astrax_bench_journal
        benchmarks/bench_journal.cpp
    )
    target_link_libraries(astrax_bench_journal PRIVATE astrax_core)
    target_compile_features(astrax_bench_journal PRIVATE cxx_std_20)
    set_target_properties(astrax_bench_journal PROPERTIES CXX_EXTENSIONS OFF)
    astrax_apply_warnings(astrax_bench_journal)
endif()
