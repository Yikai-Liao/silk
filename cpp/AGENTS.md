# Working on the C++20 implementation

The C++20 library lives in `cpp/include/unipar/` (public headers plus the forwarding umbrella `cpp/include/unipar.hpp`), `cpp/src/` (compiled static core `libunipar.a`), and `cpp/tests/` (correctness suite). `cpp/CLAUDE.md` is a symlink to this file; edit `cpp/AGENTS.md` directly. The repository [instructions](../AGENTS.md), [shared semantics](../conformance/semantics.md), and [engine reference](../docs/design/engine.md) apply alongside the C++20 rules below.

## Unipar M+N core invariants

- **Zero-OS, zero-Highway public headers (`cpp/include/**/*.hpp`):** public headers must never include OS multiplexer headers (`<sys/event.h>`, `<sys/epoll.h>`, `<windows.h>`, `<winsock2.h>`, `<liburing.h>`) or `<hwy/...>`. Mechanically enforced by `public-headers-zero-os-simd` in [`policy.toml`](../policy.toml).
- **Isolated Highway SIMD (`cpp/src/simd.cpp`):** all vector reductions (`simd_sum_*`, `simd_dot_*`, `simd_square_*`, `simd_gt_*`) stay inside `cpp/src/simd.cpp` using `hwy::HWY_NAMESPACE` (`HWY_COMPILE_ONLY_STATIC 1`). Mechanically enforced by `simd-containment` in [`policy.toml`](../policy.toml). Never write raw NEON/AVX intrinsics for SIMD loops.
- **Stable consumer ABI (`unipar::unipar` + `cpp/include/unipar/detail/core.hpp`):** downstream runtimes (such as `v16`) embed `unipar` via `add_subdirectory` with `UNIPAR_TESTS=OFF`, `UNIPAR_NATIVE_ARCH=OFF`, and `HIGHWAY_INCLUDE_DIR`, and call `unipar::detail::executor::{worker_count, post_task}`, `task_node`, and `slab_{allocate, release}`. Keep `sizeof(flow_state) == 32` and `sizeof(timer_waiter) == 32` intact.
- **Safe cancellation and reverse-nesting unwinding:** timeouts and cancellation must only request termination and wait for the poller to finalize an operation before resuming or releasing caller buffers; `flow_state::reject` delivers errors to the nearest `attempt()` or terminal observer while owners destroy skipped frames in reverse nesting order.
- **Deadlock-free reentrancy (`pin_guard`):** blocking inside `unipar::run(...)` from a pool worker (including across opaque `extern "C"` callbacks) must flush shard-local affinity queues to mailboxes and maintain substitute worker progress for any `num_threads >= 1`.
- **Portable CMake discovery:** discover Google Highway via pre-supplied `HIGHWAY_INCLUDE_DIR` -> `find_package(hwy CONFIG)` -> `PkgConfig` -> system `find_path` -> `FetchContent` (`1.2.0`). Never hardcode machine-local paths (`/opt/homebrew`, `/Users/`, `/home/`); enforced by `portable-build-paths` in [`policy.toml`](../policy.toml).

## Universal C++20 engineering rules

- **Toolchain & compiler floor:** C++20 (`cxx_std_20`, `CMAKE_CXX_EXTENSIONS OFF`), CMake 3.22+, GCC 11+, Clang 15+, MSVC 2022, macOS 13.0+ libc++. Compile all targets with `-Wall -Wextra -Wpedantic` (plus `-Werror` when `UNIPAR_WARNINGS_AS_ERRORS=ON`; MSVC `/W4 /utf-8 /permissive-` + `/WX`). Never add unreasoned `#pragma diagnostic ignored` or `NOLINT` suppressions.
- **Formatting & static analysis:** [`.clang-format`](../.clang-format) owns layout (LLVM-based, 4-space indent, 100 columns, `PointerAlignment: Left`, `SortIncludes: Never`, `Standard: c++20`); [`.clang-tidy`](../.clang-tidy) configures static safety and naming checks. Format new or edited C++ code with `clang-format` (or `clice format`) and lint against `build/compile_commands.json` with `clang-tidy` (or `clice lint`).
- **Naming:** use `PascalCase` for new internal types, concepts, enums, enumerators, and template parameters; `snake_case` for functions, variables, and public struct fields (no `get_` prefix, no `*_inplace`); `snake_case_` (trailing underscore) for private class members; `UPPER_CASE` for new `constexpr`/`static const` constants and tables; `UNIPAR_UPPER_CASE` for macros; `snake_case.hpp`/`.cpp` for files; `is_*`/`has_*` for domain predicates (STL-like types keep `.empty()` / `.has_value()`). Existing 4.0 STL-style public names (`flow`, `result`, `error`, `fault_kind`, `execution_options`, `shm_buffer`, `shm_span`, `socket_ref`) are preserved for API stability. Never use leading `_` + uppercase or `__`.
- **Namespaces & headers:** use `unipar`, `unipar::io`, `unipar::co`, and `unipar::detail` only (no `using namespace` in headers; no `namespace std` injection). Use `#pragma once` only in C++ headers. Group includes in 4 blank-line-separated alphabetical blocks: (1) own header, (2) C/C++ standard library `<...>`, (3) third-party `<...>`, (4) project `"..."`.
- **Ownership, views & classes:** values own; views borrow. Default to value semantics and Rule of Zero outside encapsulated low-level runtime primitives (`slab`, `shared_region`, `worker_process`, `flow_await`). No raw `new`/`delete`/`malloc` outside encapsulated slab/allocator primitives. `std::span`/`std::string_view` are borrowed parameters/locals (never stored as owning members or returned dangling). Single-argument constructors must be `explicit`; forbid implicit conversion operators except documented `flow<T>` value-awaitable interoperability. Pass cheap values/views by value, larger non-consumed inputs by `const&`, and consumed sinks by `&&`; return values rather than out-parameters. Use aggregate options structs (`execution_options`) or `enum class`, never boolean flag chains.
- **CQS, errors & `noexcept`:** follow Command-Query Separation — mutators return `void` with strong exception safety; producers are `[[nodiscard]] const` returning a new value. Validate at boundaries; trust invariants internally. Core runtime files must not print to `stdout`/`stderr` or include `<iostream>` in public headers. Use `noexcept` only where throwing is impossible (moves, `swap`, dtors, infallible kernels, and coroutine promise/poller transitions — never on allocating paths). Keep `-fno-exceptions` support working on core execution paths.
- **Integers, casts, macros & banned features:** use checked arithmetic / `std::in_range` before narrowing or unsigned subtraction. Use named casts only (`static_cast`, `std::bit_cast`); zero C-style casts; restrict `reinterpret_cast` to explicit OS/socket/shared-memory/slab byte boundaries with alignment and aliasing comments. Prefer templates, concepts, `if constexpr`, and fold expressions over macros; restrict macros to `UNIPAR_*` compiler/platform or kernel-registration guards. Zero RTTI/`dynamic_cast`, zero virtual inheritance, zero C++20 modules.
- **Comments:** document new or revised public APIs with concise NumPy-style `/** ... */` interface comments (`Parameters`, `Returns`, `Throws`, `Notes`; no `@param` tags); use `//` body comments to state invariants, units, ownership, and memory-ordering/aliasing contracts.

## Validation

Build and run from the repository root:

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON
cmake --build build -j 8
ctest --test-dir build --output-on-failure -V
./build/unipar_bench_worker
```

For ASan + UBSan validation:

```sh
cmake -B build-san -DCMAKE_BUILD_TYPE=RelWithDebInfo -DUNIPAR_TESTS=ON \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-san -j 8
ctest --test-dir build-san --output-on-failure -V
```
