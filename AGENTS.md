# Working on Unipar

Build a lean, portable, M+N unified parallel execution, stackless async I/O, and crash-isolated worker engine with paired regression and peer benchmarks powered by Foundry. Prefer fewer concepts, states, and independently maintained rules over ad-hoc fast paths or wrappers. Code and documentation are in English. `CLAUDE.md` is a symlink to this file; edit `AGENTS.md` directly.

## Start with the task

| Task | Read |
|---|---|
| Public scheduling, cancellation, async I/O, or isolation contracts | [Shared semantics](conformance/semantics.md) |
| M+N core layout, queues, speculative poller, slab, SIMD, or C++ rules | [Engine reference](docs/design/engine.md) and [C++20 rules](cpp/AGENTS.md) |
| Benchmark workloads, physical units, or paired/peer comparisons | [Benchmarking](docs/development/benchmarking.md) and [`bench/catalog.toml`](bench/catalog.toml) |
| Governance rules, AST boundaries, or Core SLOC budgets | [`policy.toml`](policy.toml) |
| Commits, PR validation, or release checklist | [Contributing](CONTRIBUTING.md) or [Releasing](RELEASING.md) |
| Unfinished work or planned Rust port | [Roadmap](ROADMAP.md) |

Read only the sections your task needs. [The documentation index](docs/README.md) maps every fact to its single owner.

## Development loop

Run the maintained Foundry CLI and CMake commands from the repository root (`bun run --silent tools` keeps output compact for agents):

- Check governance gates: `bun run --silent tools check`.
- Inspect Core Engine Production SLOC: `bun run --silent tools code HEAD --text`.
- Build and run correctness tests + benchmark oracle smoke check: `cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON && cmake --build build -j 8 && ctest --test-dir build --output-on-failure && ./build/unipar_bench_worker`.
- Paired A/B screen vs `HEAD`: `bun run --silent tools compare commit HEAD --pairs 15`.
- Shuffled peer comparison vs `std-pool` and `serial`: `bun run --silent tools compare peers --blocks 3 --out target/unipar-peers`.

Keep raw benchmark outputs in `target/` or `bench/results/` (gitignored) and remove temporary `build/` / `target/` directories before committing.

## Engine design and quality boundaries

- **Keep M+N headers OS-free and Highway-free.** `cpp/include/**/*.hpp` must never include OS multiplexer headers (`<sys/event.h>`, `<sys/epoll.h>`, `<windows.h>`, `<liburing.h>`) or `<hwy/...>`, and Google Highway stays isolated inside `cpp/src/simd.cpp` (`public-headers-zero-os-simd` and `simd-containment` in `policy.toml`).
- **Preserve consumer compatibility (`v16`).** Root `CMakeLists.txt` and `cpp/CMakeLists.txt` must keep `add_subdirectory` with `UNIPAR_TESTS`, `UNIPAR_NATIVE_ARCH`, `HIGHWAY_INCLUDE_DIR`, and `unipar::unipar` (`<unipar/detail/core.hpp>`) working without machine-local paths.
- **Preserve cancellation and lifetime safety.** Timeouts request termination and wait for the poller to finish touching caller buffers before resuming; `flow_state::reject` unwinds skipped frames in reverse nesting order; `pin_guard` guarantees deadlock-free reentrant `unipar::run(...)` for `num_threads >= 1`.
- **One owner per fact.** Before documenting a rule or number, check the [ownership table](docs/README.md#who-owns-what) and link to the owner instead of duplicating it. Track unfinished work in [`ROADMAP.md`](ROADMAP.md).
- **Anti-cheat benchmark discipline.** Every benchmark kernel in `bench/cpp/worker.cpp` derives inputs from `seed` (so canary seeds differ from `seed=1`), uses physical units (`bytes`, `items`, `calls`; zero synthetic `ops/s`), and verifies exact 64-bit digests outside the clock. Never edit `policy.toml`, `bench/catalog.toml`, `bench/plans/*`, `conformance/**`, or `.github/workflows/*` inside optimization PRs.
- **Language-specific rules stay in language directories.** C++20 formatting, clang-tidy, Highway SIMD, and ABI rules live in [`cpp/AGENTS.md`](cpp/AGENTS.md); future Rust rules will live in `rust/AGENTS.md`.

## Commands

Run checks for the affected boundary:

```sh
bun run --silent tools check
bun run --silent tools code HEAD --text
cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON
cmake --build build -j 8
ctest --test-dir build --output-on-failure
./build/unipar_bench_worker
```

Use Conventional Commits (at most 64 characters in the title) and sign off every commit with `git commit -s` (DCO). Report checks actually run and any remaining gaps.
