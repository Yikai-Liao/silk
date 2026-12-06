# Getting Started

This guide covers building Unipar with CMake, integrating it via `FetchContent` or `add_subdirectory`, generating a single-header amalgamation, and using its data-parallel, async I/O, and crash-isolated APIs.

## Requirements

- C++20 compiler: Clang 15+, GCC 11+, or MSVC 2022
- CMake 3.22+
- Google Highway (discovered automatically via `HIGHWAY_INCLUDE_DIR`, `find_package(hwy CONFIG)`, `PkgConfig`, system include search, or `FetchContent` `1.2.0` — never required on consumer public include paths)

## CMake integration

### Via `FetchContent`

```cmake
include(FetchContent)
FetchContent_Declare(
    unipar
    GIT_REPOSITORY https://github.com/Yikai-Liao/unipar.git
    GIT_TAG        main
)
FetchContent_MakeAvailable(unipar)

target_link_libraries(my_app PRIVATE unipar::unipar)
```

### Via `add_subdirectory` (embedding in another runtime)

Downstream projects such as `v16` can embed Unipar with tests disabled and pass a pre-discovered Google Highway include directory:

```cmake
set(UNIPAR_TESTS OFF CACHE BOOL "" FORCE)
set(UNIPAR_NATIVE_ARCH OFF CACHE BOOL "" FORCE)
set(HIGHWAY_INCLUDE_DIR "${HWY_INCLUDE_DIR}" CACHE PATH "" FORCE)
add_subdirectory(path/to/unipar "${CMAKE_BINARY_DIR}/unipar_build" EXCLUDE_FROM_ALL)

target_link_libraries(my_runtime PUBLIC unipar::unipar)
```

Both `#include <unipar/unipar.hpp>` and `#include <unipar.hpp>` are supported, as well as the low-level runtime ABI header `#include <unipar/detail/core.hpp>`.

### CMake options

| Option | Default | Purpose |
|---|---|---|
| `UNIPAR_TESTS` | `ON` when top-level, `OFF` when embedded | Build and register `unipar_test` CTest targets (`1` and `8` threads) |
| `UNIPAR_BUILD_BENCHMARKS` | `OFF` | Build the Foundry benchmark worker `unipar_bench_worker` |
| `UNIPAR_NATIVE_ARCH` | `ON` | Enable `-mcpu=native` (ARM64) or `-march=native` when not cross-compiling |
| `UNIPAR_WARNINGS_AS_ERRORS` | `OFF` | Add `-Werror` (`/WX` on MSVC) to Unipar targets |
| `HIGHWAY_INCLUDE_DIR` | `""` | Optional pre-discovered path containing `hwy/highway.h` |

## Core usage patterns

### 1. Data parallelism (dot-first and pipe equivalence)

```cpp
#include <unipar/unipar.hpp>

#include <vector>

double compute(const std::vector<double>& a, const std::vector<double>& b) {
    // Highway-vectorized dot product
    const double d = unipar::dot<double>(a, b);

    // Identical expression tree in dot-first and pipe notation
    const double s1 = unipar::par(a).map(unipar::square).filter(unipar::greater_than(1.0)).sum();
    const double s2 = a | unipar::par | unipar::map(unipar::square)
                        | unipar::filter(unipar::greater_than(1.0)) | unipar::sum();
    return d + s1 + s2;
}
```

### 2. Stackless coroutines and non-blocking stream I/O

```cpp
#include <unipar/unipar.hpp>

#include <array>
#include <chrono>
#include <cstddef>

unipar::flow<std::size_t> echo_once(unipar::native_handle fd) {
    std::array<std::byte, 64> buf{};
    const auto n = co_await unipar::io::read_exact(unipar::io::socket_ref{fd}, buf)
                       .timeout(std::chrono::milliseconds(50));
    (void)co_await unipar::io::write_all(unipar::io::socket_ref{fd}, buf);
    co_return n;
}

unipar::result<std::size_t> run_echo(unipar::native_handle fd) {
    return unipar::run(echo_once(fd));
}
```

Use `unipar::attempt(expr)` inside a `flow<T>` to capture an error locally as `unipar::result<T>` instead of propagating it upward. Use `unipar::io::read_then_write` / `unipar::io::write_then_read` to execute two-phase exchanges inside a single waiter descriptor.

### 3. Crash-isolated shared-memory workers

Register each isolated kernel with `UNIPAR_ISOLATED_KERNEL(fn)` and dispatch `unipar::worker_main(argc, argv)` at the top of `main`:

```cpp
#include <unipar/unipar.hpp>

#include <numeric>

extern "C" int sum_shard(unipar::shm_span<const int> shard) {
    auto values = shard.local();
    return std::accumulate(values.begin(), values.end(), 0);
}
UNIPAR_ISOLATED_KERNEL(sum_shard);

int main(int argc, char** argv) {
    if (const auto code = unipar::worker_main(argc, argv)) return *code;

    auto buf = unipar::shm_buffer<int>::create(1024).value();
    // Fill buf.local(), slice into shm_span<const int> shards, then:
    // auto results = shards | unipar::par | unipar::isolated<&sum_shard>() | unipar::collect();
}
```

## Optional single-header amalgamation

Unipar is developed as modular C++ headers (`cpp/include/`) plus a compiled static core (`cpp/src/`). To generate a standalone single-header `build/unipar.hpp` (`UNIPAR_HEADER_ONLY=1`) for drop-in distribution:

```sh
python3 tools/amalgamate.py
```

## Building and testing locally

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON
cmake --build build -j 8
ctest --test-dir build --output-on-failure
./build/unipar_bench_worker
```
