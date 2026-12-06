# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.22)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(unipar VERSION 4.0.0 LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

option(UNIPAR_TESTS "Build unipar correctness tests" ${PROJECT_IS_TOP_LEVEL})
option(UNIPAR_NATIVE_ARCH "Tune unipar compiled core for the host CPU microarchitecture" ON)
option(UNIPAR_WARNINGS_AS_ERRORS "Treat compiler warnings as errors on unipar targets" OFF)
set(HIGHWAY_INCLUDE_DIR "" CACHE PATH "Optional pre-discovered Google Highway include directory")

function(unipar_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4 /utf-8 /permissive-
            $<$<BOOL:${UNIPAR_WARNINGS_AS_ERRORS}>:/WX>
        )
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic
            $<$<BOOL:${UNIPAR_WARNINGS_AS_ERRORS}>:-Werror>
        )
    endif()
endfunction()

set(UNIPAR_NATIVE_FLAGS "")
if(UNIPAR_NATIVE_ARCH AND NOT CMAKE_CROSSCOMPILING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    include(CheckCXXCompilerFlag)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
        check_cxx_compiler_flag("-mcpu=native" UNIPAR_HAS_MCPU_NATIVE)
        if(UNIPAR_HAS_MCPU_NATIVE)
            list(APPEND UNIPAR_NATIVE_FLAGS -mcpu=native)
        else()
            check_cxx_compiler_flag("-march=native" UNIPAR_HAS_MARCH_NATIVE)
            if(UNIPAR_HAS_MARCH_NATIVE)
                list(APPEND UNIPAR_NATIVE_FLAGS -march=native)
            endif()
        endif()
    else()
        check_cxx_compiler_flag("-march=native" UNIPAR_HAS_MARCH_NATIVE)
        if(UNIPAR_HAS_MARCH_NATIVE)
            list(APPEND UNIPAR_NATIVE_FLAGS -march=native)
        else()
            check_cxx_compiler_flag("-mcpu=native" UNIPAR_HAS_MCPU_NATIVE)
            if(UNIPAR_HAS_MCPU_NATIVE)
                list(APPEND UNIPAR_NATIVE_FLAGS -mcpu=native)
            endif()
        endif()
    endif()
endif()

function(unipar_apply_native_arch target_name)
    if(UNIPAR_NATIVE_FLAGS)
        target_compile_options(${target_name} PRIVATE ${UNIPAR_NATIVE_FLAGS})
    endif()
endfunction()

find_package(Threads REQUIRED)

# Portable Google Highway discovery:
# 1. Pre-supplied HIGHWAY_INCLUDE_DIR (e.g. consumer add_subdirectory such as v16)
# 2. CMake config package (find_package(hwy CONFIG))
# 3. PkgConfig (libhwy)
# 4. Standard system include path search
# 5. FetchContent fallback (google/highway 1.2.0)
set(UNIPAR_HWY_TARGET "")
set(UNIPAR_HWY_INCLUDE "")

if(HIGHWAY_INCLUDE_DIR AND EXISTS "${HIGHWAY_INCLUDE_DIR}/hwy/highway.h")
    set(UNIPAR_HWY_INCLUDE "${HIGHWAY_INCLUDE_DIR}")
else()
    find_package(hwy CONFIG QUIET)
    if(TARGET hwy::hwy)
        set(UNIPAR_HWY_TARGET hwy::hwy)
    else()
        find_package(PkgConfig QUIET)
        if(PkgConfig_FOUND)
            pkg_check_modules(UNIPAR_HWY QUIET IMPORTED_TARGET libhwy)
        endif()
        if(TARGET PkgConfig::UNIPAR_HWY)
            set(UNIPAR_HWY_TARGET PkgConfig::UNIPAR_HWY)
        else()
            find_path(UNIPAR_FOUND_HWY_DIR NAMES hwy/highway.h)
            if(UNIPAR_FOUND_HWY_DIR)
                set(UNIPAR_HWY_INCLUDE "${UNIPAR_FOUND_HWY_DIR}")
            else()
                include(FetchContent)
                set(HWY_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
                set(HWY_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
                set(HWY_ENABLE_CONTRIB OFF CACHE BOOL "" FORCE)
                FetchContent_Declare(
                    highway
                    GIT_REPOSITORY https://github.com/google/highway.git
                    GIT_TAG        1.2.0
                    GIT_SHALLOW    TRUE
                )
                FetchContent_MakeAvailable(highway)
                set(UNIPAR_HWY_TARGET hwy)
            endif()
        endif()
    endif()
endif()

add_library(unipar STATIC
    src/slab.cpp
    src/simd.cpp
    src/poller.cpp
    src/scheduler.cpp
    src/process.cpp
)
add_library(unipar::unipar ALIAS unipar)

set_target_properties(unipar PROPERTIES CXX_EXTENSIONS OFF)
target_compile_features(unipar PUBLIC cxx_std_20)
target_include_directories(unipar PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_include_directories(unipar PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")

if(UNIPAR_HWY_TARGET)
    target_link_libraries(unipar PRIVATE ${UNIPAR_HWY_TARGET})
elseif(UNIPAR_HWY_INCLUDE)
    target_include_directories(unipar SYSTEM PRIVATE "${UNIPAR_HWY_INCLUDE}")
else()
    message(FATAL_ERROR "unipar requires Google Highway (hwy/highway.h not found)")
endif()

target_link_libraries(unipar PUBLIC Threads::Threads)
unipar_apply_warnings(unipar)
unipar_apply_native_arch(unipar)

if(WIN32)
    target_link_libraries(unipar PUBLIC ws2_32 psapi synchronization)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(unipar PUBLIC rt)
endif()

if(UNIPAR_TESTS)
    enable_testing()
    find_program(UNIPAR_TIMEOUT NAMES gtimeout timeout)
    add_executable(unipar_test tests/test_all.cpp)
    set_target_properties(unipar_test PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(unipar_test PRIVATE unipar::unipar)
    unipar_apply_warnings(unipar_test)
    unipar_apply_native_arch(unipar_test)
    foreach(threads 1 8)
        if(UNIPAR_TIMEOUT)
            add_test(NAME unipar_test_${threads}
                     COMMAND "${UNIPAR_TIMEOUT}" -k 2s 30s $<TARGET_FILE:unipar_test> ${threads})
        else()
            add_test(NAME unipar_test_${threads}
                     COMMAND $<TARGET_FILE:unipar_test> ${threads})
        endif()
        set_tests_properties(unipar_test_${threads} PROPERTIES TIMEOUT 30)
    endforeach()
endif()

include(GNUInstallDirs)
install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
