# Benchmarking

Unipar uses [Foundry](https://github.com/Yikai-Liao/foundry) for paired AB/BA commit regression screening, shuffled multi-block peer comparisons, and Core Engine Production SLOC tracking. The authoritative workload catalog lives in [`bench/catalog.toml`](../../bench/catalog.toml), sampling plans live in [`bench/plans/`](../../bench/plans/), and the C++20 worker lives in [`bench/cpp/worker.cpp`](../../bench/cpp/worker.cpp).

## Orthogonal workloads and physical units

Every case reports a first-principles physical metric (`bytes` as `GB/s`, `items` as `ns/item`, or `calls` as composite job latency) — never synthetic `ops/s`. All multi-threaded comparisons run at 4 threads (`t4`) to match hosted `ubuntu-24.04-arm` CI runners.

| Operation | Case ID | Domain | Unit / Display | Columns |
|---|---|---|---|---|
| `simd_dot` | `simd_dot/2m@t4` | 32 MiB `f64` Highway parallel dot product | `bytes` (`GB/s`) | `unipar`, `std-pool`, `serial` |
| `parallel_for_fine` | `parallel_for_fine/64k@t4` | 64K-item fine-grained fork-join hash transform | `items` (`ns/item`) | `unipar`, `std-pool`, `serial` |
| `imbalanced_steal` | `imbalanced_steal/2k@t4` | 2K tasks with 5% heavy-tail stragglers (work-stealing) | `calls` (latency) | `unipar`, `std-pool`, `serial` |
| `skewed_groupby` | `skewed_groupby/128k@t4` | 128K-row two-stage skewed map-reduce aggregation | `items` (`ns/item`) | `unipar`, `std-pool`, `serial` |
| `coro_dispatch` | `coro_dispatch/8k@t4` | 8K 2-level stackless coroutine chains (slab + scheduler) | `items` (`ns/item`) | `unipar`, `std-pool` |
| `async_pingpong` | `async_pingpong/32x32@t4` | 32 non-blocking socket pairs x 32 round-trips (64 B payload) | `calls` (latency) | `unipar`, `std-pool` |

## Peer anchors

- **`std-pool` (reference):** persistent 4-thread C++20 `std::thread` pool with static and atomic-chunk parallel dispatch, standard C++20 `<coroutine>` symmetric-transfer tasks (`operator new`/`delete`), and multi-threaded POSIX `poll()` non-blocking socket state machines.
- **`serial` (peer):** single-threaded C++20 reference on data-parallel workloads to expose multi-core scaling efficiency directly.

## Anti-cheat verification oracles

1. **Seed-dependent inputs and canary checks:** every kernel constructs its input vectors, permutation order, or socket payloads from `seed`. Foundry verifies that canary seeds produce strictly different 64-bit digests from `seed = 1`.
2. **Bit-exact cross-column agreement:** `simd_dot` uses exact dyadic `double` inputs (`k / 16.0`) whose products (`1/256`) and sums (`< 2^29 << 2^53`) are strictly associative in IEEE-754 `double`, so `unipar`, `std-pool`, and `serial` produce identical 64-bit digests across every SIMD width and thread schedule. All integer, coroutine, and socket workloads verify exact deterministic 64-bit checksums outside the timed clock.
3. **Trusted-file isolation:** `policy.toml`, `bench/catalog.toml`, `bench/plans/*`, `conformance/**`, and `.github/workflows/*` are protected by Foundry governance and must not be modified inside optimization PRs.

## Local commands

```sh
# Build the benchmark worker and run the smoke oracle across all cases and columns
cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON
cmake --build build -j 8
./build/unipar_bench_worker

# Shuffled multi-block peer comparison vs std-pool and serial
bun run --silent tools compare peers --blocks 3 --out target/unipar-peers

# Paired AB/BA regression screen against HEAD
bun run --silent tools compare commit HEAD --pairs 15

# Inspect Core Engine Production SLOC by subsystem
bun run --silent tools code HEAD --text
```

Keep raw outputs in `target/` or `bench/results/` (gitignored) and remove temporary `build/` and `target/` directories before committing.

## Continuous benchmarks

- **Pull requests (`pr-benchmarks`):** runs lockstep paired AB/BA measurement on `ubuntu-24.04-arm` against the merge base and publishes a check run, SVGs, and PR report.
- **Main pushes (`main-benchmarks`):** runs shuffled multi-block peer anchor tracking on `ubuntu-24.04-arm` and updates the `benchmark-data` branch (`preview.svg` displayed in [`README.md`](../../README.md#performance)).
