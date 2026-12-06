<h1 align="center">Unipar</h1>

<p align="center">
  <strong>Unified C++20 data parallelism, stackless async I/O, and crash-isolated execution.</strong><br>
  An M+N compiled deep core with zero-OS, zero-Highway public headers, work-stealing shard affinity, and platform-agnostic speculative async I/O.
</p>

<p align="center">
  <a href="https://github.com/Yikai-Liao/unipar/actions/workflows/ci.yml"><img src="https://github.com/Yikai-Liao/unipar/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="https://github.com/Yikai-Liao/unipar/blob/main/LICENSE"><img src="https://img.shields.io/badge/license-MIT-blue.svg" alt="License: MIT"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C.svg" alt="C++20">
</p>

## Why Unipar

High-performance services routinely split data-parallel compute (OpenMP, TBB, Rayon), async network I/O (`asio`, `io_uring`, Tokio), and fault-isolated native workers across separate thread pools, competing queues, and OS-specific headers. Unipar unifies all three under a single **M+N** architecture: expressive C++20 dot-first and pipe (`|`) combinators in thin public headers (`cpp/include/unipar/`) backed by one compiled, platform-agnostic execution kernel (`libunipar.a`).

- **Zero-OS, zero-Highway public headers.** `<unipar/unipar.hpp>` includes zero OS multiplexer headers (`<sys/event.h>`, `<sys/epoll.h>`, `<windows.h>`, `<liburing.h>`) and zero `<hwy/highway.h>` headers, keeping downstream builds fast and clean (including [`v16`](https://github.com/Yikai-Liao/v16) embedding via `add_subdirectory`).
- **Platform-agnostic async I/O without `io_uring` lock-in.** Zero-child-frame `unipar::io::op<T>` awaitables, a three-stage speculative user-space completion pipeline (`fresh -> aged -> cold -> kernel`), an intrusive 4-ary timer heap, and sharded OS pollers (`kqueue` on macOS/BSD, `epoll` on Linux, `IOCP` on Windows, POSIX `poll` fallback) deliver consistent throughput across platforms.
- **Work-stealing + co-located shard affinity.** An `acquire`/`release` SPMC work-stealing ring (`spmc_queue`), zero-atomic TLS affinity queues (`aff_ring`), atomic co-location groups (`co::lanes(..., G)`), register-resident `co::compute`, and elastic `pin_guard` reentrancy run CPU and I/O workloads without cross-pool hops or deadlocks.
- **Privately compiled Highway SIMD reductions.** Multi-accumulator Google Highway kernels in `cpp/src/simd.cpp` accelerate `dot`, `sum`, `square`, and predicated reductions while preserving deterministic left-fold ordering for arbitrary `reduce(init, fn)`.
- **Crash-isolated shared-memory process pools.** `shm_buffer<T>` + `isolated<&kernel>()` execute untrusted or fault-prone kernels in single-roundtrip worker processes, turning `SIGSEGV` crashes into `fault_kind::worker_crashed` with automatic worker respawn.

## Quick start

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

```cpp
#include <unipar/unipar.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <span>
#include <vector>

unipar::flow<> read_header(unipar::native_handle fd) {
    std::array<std::byte, 128> header{};
    const auto n = co_await unipar::io::read_exact(fd, header);
    (void)std::span(header).first(n);
}

int main() {
    std::vector<double> a(1u << 16, 1.5);
    std::vector<double> b(1u << 16, 2.0);

    // Dot-first and pipe syntax compile to the exact same expression tree
    const double sq_dot  = unipar::par(a).map(unipar::square).sum();
    const double sq_pipe = a | unipar::par | unipar::map(unipar::square) | unipar::sum();
    const double inner   = unipar::dot<double>(a, b);
    (void)sq_dot;
    (void)sq_pipe;
    (void)inner;
}
```

| API | Use |
|---|---|
| `unipar::par(range)` / `range \| unipar::par` | Dot-first or pipe data-parallel and async-stream combinator chains (`map`, `filter`, `read`, `timeout`, `ignore_errors`, `sum`, `reduce`, `collect`, `for_each`, `count`) |
| `unipar::dot<T>(a, b)` / `unipar::square` / `unipar::greater_than(v)` | Explicitly vectorized Google Highway SIMD reduction primitives |
| `unipar::flow<T>` / `unipar::run(flow)` / `unipar::attempt(flow)` | Stackless coroutines with slab-backed frames, zero-allocation error propagation, and local error capture |
| `unipar::io::{read, read_exact, write, write_all, read_then_write, write_then_read, sleep_for}` | Zero-child-frame non-blocking stream I/O and timer awaitables (`socket_ref` fast path) |
| `unipar::co::{lanes, all, compute, sleep_for}` | Co-located coroutine lane groups, structured concurrency join, and cooperative compute offload |
| `unipar::shm_buffer<T>` / `unipar::isolated<&kernel>()` | Zero-copy shared memory and crash-isolated worker process batches (`UNIPAR_ISOLATED_KERNEL`) |

See [getting started](docs/guide/getting-started.md) for CMake options (`UNIPAR_TESTS`, `UNIPAR_NATIVE_ARCH`, `HIGHWAY_INCLUDE_DIR`), single-header amalgamation (`tools/amalgamate.py`), and crash-isolated worker registration.

## Performance

Pull requests run paired AB/BA commit benchmarks and shuffled multi-block peer comparisons against a portable C++20 `std::thread` pool + `poll()` reference (`std-pool`) and a single-threaded baseline (`serial`) across 6 orthogonal workloads — reporting physical bandwidth (`GB/s` on 32 MiB Highway dot product), physical per-item latency (`ns/item` on 64K parallel transform, 128K skewed group-by, and 8K 2-level coroutine dispatch), and composite call latency on heavy-tail work-stealing and 32-connection async socket ping-pong. Every case verifies exact seed-dependent 64-bit digests outside the clock. See the [benchmark protocol](docs/development/benchmarking.md) for commands and oracle rules.

[![Main performance trend](https://raw.githubusercontent.com/Yikai-Liao/unipar/benchmark-data/preview.svg)](docs/development/benchmarking.md)

## When to use something else

- **OS-level privilege sandboxing:** `isolated<&kernel>()` isolates memory faults and crashes across child processes in the same user credential domain; it is not a `seccomp` / pledge / capability security sandbox.
- **Async disk file I/O with preemptible timeouts:** POSIX readiness multiplexers (`kqueue` / `epoll` / `poll`) target non-blocking sockets and pipes; regular-file fallback reads are synchronous and cannot be preempted mid-syscall.
- **Dynamic runtime thread-pool resizing:** `unipar::configure(...)` fixes the pool's worker count once per process before first dispatch; if you need multiple independent pools with changing thread counts in one process, use a standalone executor.

## Status by language

Each language package is versioned and released independently ([`RELEASING.md`](RELEASING.md)).

| Capability | C++20 (`cpp/`) | Rust (`rust/unipar/`) |
|---|---|---|
| Work-stealing + shard-affinity scheduler | Implemented | Planned |
| Zero-child-frame speculative async I/O & timers | Implemented | Planned |
| Privately compiled SIMD reductions | Implemented | Planned |
| Crash-isolated shared-memory process pool | Implemented | Planned |

See the [roadmap](ROADMAP.md) for the planned native Rust crate design and acceptance criteria.

## Learn more

| Topic | Document |
|---|---|
| Getting started, CMake options, and API guide | [`docs/guide/getting-started.md`](docs/guide/getting-started.md) |
| Work-stealing progress, cancellation, error unwinding, and async I/O contracts | [`conformance/semantics.md`](conformance/semantics.md) |
| M+N architecture, scheduler queues, speculative I/O pipeline, slab, and Highway SIMD | [`docs/design/engine.md`](docs/design/engine.md) |
| Benchmarks, physical units, `std-pool` peer anchor, and Core SLOC | [`docs/development/benchmarking.md`](docs/development/benchmarking.md) |
| All documentation and single-owner index | [`docs/README.md`](docs/README.md) |

## Contributing

Bug reports, measurements on other CPUs and operating systems, and PRs are welcome, including AI-assisted contributions reviewed and owned by a human contributor. Read [`CONTRIBUTING.md`](CONTRIBUTING.md) first. Commits use Conventional Commits and are signed off under the [Developer Certificate of Origin](https://developercertificate.org/) (`git commit -s`).

## License

Unipar is licensed under the [MIT License](LICENSE).
