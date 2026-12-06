# Contributing to Unipar

Bug reports, real-workload measurements on other CPUs and operating systems, and PRs are welcome. Agree the scope of larger architectural changes with the maintainer in an issue before implementing them.

## Development

Use a C++20 compiler (Clang 15+, GCC 11+, or MSVC 2022), CMake 3.22+, Google Highway (discovered via `HIGHWAY_INCLUDE_DIR`, CMake config, `pkg-config`, or FetchContent), and the Bun version pinned in `package.json`. Install tooling dependencies with `bun install --frozen-lockfile`; `bun.lock` is the only JavaScript lockfile. Run the applicable [local checks](AGENTS.md#commands); CI covers macOS ARM64, Linux x86_64 + ASan/UBSan, governance, and hosted benchmarks.

### Refactoring

A refactor reduces the concepts, states, and coordinated edits needed to maintain the library: retire obsolete paths together, keep runtime semantics and benchmark inputs unchanged, and keep structural and performance changes independently reviewable. Moving hot scheduler, poller, or slab paths can change inlining and cache layout, so evaluate it as a [performance change](#performance-changes).

### Engine changes

Read [shared semantics](conformance/semantics.md), the [engine reference](docs/design/engine.md), and the language instructions ([`cpp/AGENTS.md`](cpp/AGENTS.md)) before editing `cpp/include/` or `cpp/src/`.

1. Identify the affected subsystem and invariant in the reference, source, and tests. Reproduce a defect before modifying the implementation.
2. Make the smallest complete change. Keep `cpp/include/**/*.hpp` strictly free of OS multiplexer headers and `<hwy/...>`, and keep Google Highway isolated in `cpp/src/simd.cpp` (`public-headers-zero-os-simd` and `simd-containment` in `policy.toml`).
3. Add focused regression coverage in `cpp/tests/test_all.cpp` covering the changed boundary: dual syntax equivalence, parallel reductions, timeout cancellation, reverse-nesting error unwinding, reentrant `pin_guard` callbacks, or crash-isolated process recovery.
4. Update [shared semantics](conformance/semantics.md) for contract changes and [the engine reference](docs/design/engine.md) for boundary or invariant changes.

### Validation

Run the applicable [local checks](AGENTS.md#commands):

```sh
bun run --silent tools check
bun run --silent tools code HEAD --text
cmake -B build -DCMAKE_BUILD_TYPE=Release -DUNIPAR_TESTS=ON -DUNIPAR_BUILD_BENCHMARKS=ON
cmake --build build -j 8
ctest --test-dir build --output-on-failure
./build/unipar_bench_worker
```

Report the invariant preserved or contract changed, regression coverage, commands actually run, and anything left to CI or unavailable locally.

## Performance changes

A pull request's performance acceptance is its hosted paired benchmark verdict against the base commit ([benchmarking](docs/development/benchmarking.md)). Investigate every slowdown alert; fix it or document it as an accepted trade-off with its justification. Compare against the full-strength portable `std-pool` reference, never against weakened baselines.

Do not edit `policy.toml`, `bench/catalog.toml`, `bench/plans/*`, `conformance/**`, or `.github/workflows/*` inside optimization PRs; trusted-file governance separates harness changes from engine changes.

## Documentation

[`docs/README.md`](docs/README.md#who-owns-what) maps every fact to one owner; edit the owner, link from everywhere else, and never restate its numbers or rules. Delete obsolete instructions instead of annotating them. Record conclusions and reasoning, not line counts or raw benchmark dumps; raw runs stay outside Git. Markdown paragraphs occupy one line.

## AI-assisted contributions

AI assistance is welcome; a person remains accountable for the whole submission.

- Read and understand every submitted line and be able to explain it in review.
- Verify code with CTest, `./build/unipar_bench_worker`, and `bun run --silent tools check`; never estimate performance results.
- A sign-off certifies the whole change, including generated code and license compatibility.

## Commit messages

Use [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/): `type(scope)!: summary`.

| Type | Change |
|---|---|
| `feat` | Public API or capability |
| `fix` | Incorrect behavior |
| `perf` | Measured performance change |
| `refactor` | Structure without behavior changes |
| `docs` | Documentation, comments, or guides |
| `test` | Tests only |
| `ci` | Workflows or CI scripts |
| `build` | Toolchain, CMake, or dependency configuration |
| `chore`, `revert` | Other maintenance or a revert |

Keep the imperative English title concise (at most 64 characters) with no trailing period. Breaking changes add `!` and a `BREAKING CHANGE:` paragraph describing migration.

## Sign-off (DCO)

Every commit needs an author-matching `Signed-off-by` line certifying the [DCO 1.1](https://developercertificate.org/):

```sh
git commit -s
```

## License

Contributions use the [MIT License](LICENSE). New source files carry an `SPDX-License-Identifier: MIT` header matching `policy.toml`. Third-party dependencies such as Google Highway are discovered or fetched via CMake rather than vendored into this repository.
