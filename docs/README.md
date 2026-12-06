# Documentation

Every fact has one owner. Other pages link to it and never restate its numbers or rules, so a change touches its owner and the code, not a chain of pages. Pick your task below.

## Start here

| Task | Read |
|---|---|
| Use Unipar in a C++20 project | [Getting started](guide/getting-started.md) |
| Check scheduling, cancellation, async I/O, or isolation guarantees | [Shared semantics](../conformance/semantics.md) |
| Understand or modify the M+N C++20 engine | [Engine reference](design/engine.md) and [C++20 rules](../cpp/AGENTS.md) |
| Run paired commit comparisons or peer benchmarks | [Benchmarking](development/benchmarking.md) |
| Contribute, validate, or format commits | [Contributing](../CONTRIBUTING.md) |
| Plan future work or Rust port status | [Roadmap](../ROADMAP.md) |
| Version and cut a release | [Releasing](../RELEASING.md) |

## Who owns what

| Fact | Owner | Update it when |
|---|---|---|
| Scheduling, cancellation, error unwinding, async I/O, and isolation contracts | [Shared semantics](../conformance/semantics.md) | Any public behavioral guarantee changes |
| M+N architecture, scheduler queues, speculative I/O pipeline, slab, and Highway SIMD | [Engine reference](design/engine.md) | A subsystem boundary, data structure, or internal invariant changes |
| C++20 coding, Highway containment, consumer ABI, and clang-tidy rules | [C++20 instructions](../cpp/AGENTS.md) | C++ toolchain or implementation discipline changes |
| Mechanical governance rules (SPDX, symlinks, AST boundaries, Core SLOC budgets) | [`policy.toml`](../policy.toml) | A boundary, budget, or language scope changes |
| Benchmark workloads, physical units, and verification oracles | [Benchmarking](development/benchmarking.md) and [`bench/catalog.toml`](../bench/catalog.toml) | A benchmark case, unit, peer, or command changes |
| Public API usage, CMake integration (`v16`), and amalgamation | [Getting started](guide/getting-started.md) | Public headers, CMake options, or consumer setup changes |
| Unfinished work and planned Rust port acceptance | [Roadmap](../ROADMAP.md) | Work starts, lands, or is rejected |
| Versioning, compatibility policy, and release checklist | [Releasing](../RELEASING.md) | Release process or package scope changes |
| Automated PR code-review checklist | [Review rubric](../.agentic-review.md) | Review bars change |
