cmake_minimum_required(VERSION 3.24)

project(AstraX
    VERSION 0.1.0
    DESCRIPTION "Deterministic Multi-Instrument Matching Engine"
    LANGUAGES CXX
)

option(ASTRAX_BUILD_TESTS "Build AstraX unit and golden contract tests" ON)
option(ASTRAX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)

add_library(astrax_core STATIC
    src/config.cpp
    src/v1_engine.cpp
)

target_include_directories(astrax_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_compile_features(astrax_core PUBLIC cxx_std_20)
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
endif()
