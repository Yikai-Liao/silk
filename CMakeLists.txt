cmake_minimum_required(VERSION 3.20)
project(Silk VERSION 3.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_path(HIGHWAY_INCLUDE_DIR NAMES hwy/highway.h REQUIRED)

add_library(silk INTERFACE)
add_library(silk::silk ALIAS silk)
target_compile_features(silk INTERFACE cxx_std_20)
target_include_directories(silk INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(silk SYSTEM INTERFACE "${HIGHWAY_INCLUDE_DIR}")
target_link_libraries(silk INTERFACE Threads::Threads)

if(WIN32)
    target_link_libraries(silk INTERFACE ws2_32 psapi synchronization)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(silk INTERFACE rt)
endif()

option(SILK_TESTS "Build Silk's correctness tests" ON)
if(SILK_TESTS)
    enable_testing()
    find_program(SILK_TIMEOUT NAMES gtimeout timeout REQUIRED)
    add_executable(silk_test tests/test_all.cpp)
    target_link_libraries(silk_test PRIVATE silk::silk)
    foreach(threads 1 8)
        add_test(NAME silk_test_${threads}
                 COMMAND "${SILK_TIMEOUT}" -k 2s 30s $<TARGET_FILE:silk_test> ${threads})
    endforeach()
endif()
