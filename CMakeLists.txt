cmake_minimum_required(VERSION 3.20)
project(unipar VERSION 4.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(UNIPAR_NATIVE_ARCH "Tune unipar's compiled core for the host CPU microarchitecture" ON)
option(UNIPAR_TESTS "Build unipar's correctness tests" ON)

find_package(Threads REQUIRED)
find_package(hwy CONFIG QUIET)
if(NOT hwy_FOUND)
    find_path(HIGHWAY_INCLUDE_DIR NAMES hwy/highway.h REQUIRED)
endif()

function(unipar_apply_native_arch target_name)
    if(UNIPAR_NATIVE_ARCH AND NOT CMAKE_CROSSCOMPILING AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$" AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(${target_name} PRIVATE -mcpu=native)
        else()
            target_compile_options(${target_name} PRIVATE -march=native)
        endif()
    endif()
endfunction()

add_library(unipar STATIC
    src/slab.cpp
    src/simd.cpp
    src/poller.cpp
    src/scheduler.cpp
    src/process.cpp
)
add_library(unipar::unipar ALIAS unipar)

target_compile_features(unipar PUBLIC cxx_std_20)
target_include_directories(unipar PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
if(TARGET hwy::hwy)
    target_link_libraries(unipar PRIVATE hwy::hwy)
else()
    target_include_directories(unipar SYSTEM PRIVATE "${HIGHWAY_INCLUDE_DIR}")
endif()
target_link_libraries(unipar PUBLIC Threads::Threads)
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
    target_link_libraries(unipar_test PRIVATE unipar::unipar)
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
