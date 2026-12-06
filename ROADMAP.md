# Roadmap

This page tracks unfinished work and its acceptance conditions. Current behavior belongs in [getting started](docs/guide/getting-started.md), the [engine reference](docs/design/engine.md), and [shared semantics](conformance/semantics.md); remove an item once it lands or is rejected.

## C++20 engine

- **Windows CI coverage:** enable native Windows (MSVC 2022 + IOCP) build and CTest validation in GitHub Actions alongside macOS ARM64 and Linux x86_64 + ASan/UBSan. Done when all IOCP and crash-isolated worker tests pass on hosted Windows runners.
- **TSan stress lane:** add a dedicated ThreadSanitizer CI check covering `spmc_queue` batch stealing, `aff_ring` / `mailbox` handoff, and `pin_guard` reentrancy under high thread contention.
- **Standalone public header audit target:** add a CMake compile-check target verifying every header under `cpp/include/` compiles standalone with only `-Icpp/include` under `-std=c++20 -Wall -Wextra -Wpedantic -pedantic-errors -Werror`.
- **Extended SIMD combinators:** expand explicit vectorized stages in `cpp/src/simd.cpp` (such as affine maps and `min`/`max` reductions) while preserving zero-Highway public headers and the `simd-kernels-concise` Core SLOC ceiling.

## Rust implementation (planned)

A native Rust port in `rust/unipar/` is planned to implement the shared runtime contracts in [`conformance/semantics.md`](conformance/semantics.md) with idiomatic Rust ownership and `Send`/`Sync` guarantees:

1. **Unified work-stealing + shard-affinity executor:** bounded lock-free SPMC steal rings paired with per-shard local affinity queues, atomic lane co-location groups, and deadlock-free reentrant `block_on` pinning.
2. **Speculative non-blocking async I/O & timers:** generation-aligned user-space completion pipeline backed by sharded OS readiness pollers (`kqueue` / `epoll` / `IOCP`) and an intrusive 4-ary timer heap without `io_uring` lock-in.
3. **Cross-language conformance & benchmarks:** register `[code.languages.rust]` in `policy.toml` and add Rust worker targets in `bench/rust/` once the crate passes the shared contracts in [`conformance/semantics.md`](conformance/semantics.md).

## Benchmark tooling

- **Additional portable C++ peers:** evaluate optional third-party C++ task-graph peers (such as Taskflow) under identical seed-dependent 64-bit verification oracles once pinned cleanly via CMake `FetchContent`.
- **Tail-latency auxiliary metrics:** expose P95/P99 latency auxiliary metrics on mixed I/O + compute probe workloads in `bench/catalog.toml`.

## Not planned

- **OS privilege sandboxing in `isolated<&kernel>()`:** Unipar isolates crashes (`SIGSEGV`, abort) into `fault_kind::worker_crashed` with automatic worker respawn inside the caller's user credential domain; kernel-level security sandboxing (`seccomp`, AppArmor, containers) remains the application's responsibility.
- **Linux-only `io_uring` hard dependency:** Unipar remains platform-agnostic across macOS, Linux, BSD, and Windows without requiring `io_uring` syscalls or privileged container `seccomp` profiles.
