# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.22)
project(unipar VERSION 4.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(UNIPAR_TESTS "Build unipar correctness tests" ${PROJECT_IS_TOP_LEVEL})
option(UNIPAR_BUILD_BENCHMARKS "Build unipar Foundry benchmark worker" OFF)
option(UNIPAR_NATIVE_ARCH "Tune unipar compiled core for the host CPU microarchitecture" ON)
option(UNIPAR_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on unipar targets" OFF)
set(HIGHWAY_INCLUDE_DIR "" CACHE PATH "Optional pre-discovered Google Highway include directory")

if(UNIPAR_TESTS)
    enable_testing()
endif()

add_subdirectory(cpp)

if(UNIPAR_BUILD_BENCHMARKS)
    add_executable(unipar_bench_worker bench/cpp/worker.cpp)
    set_target_properties(unipar_bench_worker PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(unipar_bench_worker PRIVATE unipar::unipar)
    if(NOT MSVC)
        target_compile_options(unipar_bench_worker PRIVATE -O3 -DNDEBUG)
    endif()
    unipar_apply_warnings(unipar_bench_worker)
    unipar_apply_native_arch(unipar_bench_worker)

    include(CheckIPOSupported)
    check_ipo_supported(RESULT UNIPAR_HAS_LTO OUTPUT UNIPAR_LTO_ERR)
    if(UNIPAR_HAS_LTO)
        set_property(TARGET unipar_bench_worker PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endif()
