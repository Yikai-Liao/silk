# Engine Reference

This document describes the internal architecture, subsystem boundaries, and data-structure invariants of the C++20 Unipar engine (`cpp/`). Public behavioral guarantees live in [shared semantics](../../conformance/semantics.md).

## 1. M+N decoupling (`cpp/include/` + `cpp/src/`)

Unipar separates **M** C++20 frontend modalities (dot-first and pipe data-parallel chains, `flow<T>` coroutines, zero-child-frame `io::op<T>` awaitables, and `isolated<&kernel>()` batches) from **N** compiled backend primitives in `libunipar.a`:

| Subsystem | Files | Responsibility |
|---|---|---|
| Frontend & ABI boundary | `cpp/include/unipar/*.hpp`, `cpp/include/unipar/detail/core.hpp` | Zero-OS, zero-Highway expression trees, `result<T>`, `flow<T>`, `io::op<T>`, `shm_buffer<T>`, and the thin `unipar::detail` ABI (`sizeof(flow_state) == 32`, `sizeof(timer_waiter) == 32`). |
| Work-stealing scheduler | `cpp/src/scheduler.cpp`, `cpp/src/internal.hpp` | Unified `P`-thread worker runtime, `spmc_queue`, shard-local `aff_ring` + `mailbox`, `lane_group_seed`, `parallel_Execute_ranges`, `co::compute`, and `pin_guard`. |
| Speculative I/O & timers | `cpp/src/poller.cpp` | Three-stage generation-aligned user-space I/O pipeline, intrusive 4-ary `unified_timer_heap`, and sharded OS multiplexers (`kqueue`, `epoll`, `IOCP`, POSIX `poll`). |
| Coroutine frame slab | `cpp/src/slab.cpp` | Thread-cached 16-byte-aligned coroutine frame slab (`{64, 96, 128, 192, 320, 576, 1088}` bytes) with lock-free Treiber remote-free reclamation. |
| Privately compiled SIMD | `cpp/src/simd.cpp` | Isolated Google Highway (`HWY_COMPILE_ONLY_STATIC 1`) 4-way multi-accumulator `f32`/`f64` sum, dot, square-sum, and predicated filter-sum kernels. |
| Crash-isolated processes | `cpp/src/process.cpp` | Cross-platform shared memory (`shm_open` with Darwin `<= 30`-char naming and `/tmp` `MAP_SHARED` fallback; Windows `CreateFileMappingA`) and single-roundtrip worker pools. |

`policy.toml` mechanically enforces that `cpp/include/**/*.hpp` never includes OS multiplexer headers or `<hwy/...>`, and that `<hwy/...>` appears only in `cpp/src/simd.cpp`.

## 2. Work-stealing and co-located affinity scheduler (`cpp/src/scheduler.cpp`)

| Component | Mechanism | Architectural invariant |
|---|---|---|
| **Unpinned queue (`spmc_queue`)** | 4096-slot SPMC FIFO ring (`acquire`/`release` + `acq_rel` CAS, zero `seq_cst` fences) with batch stealing (`<= 16` items). | Low-contention FIFO work stealing across homogeneous and heterogeneous P+E cores. |
| **Shard affinity (`aff_ring` + `mailbox`)** | Zero-atomic TLS FIFO ring plus bounded `lifo_slot` (streak cap `< 3`), flushed to `mailbox` on `pin_guard`. | Preserves shard identity (`post_on` / `lanes(..., 1)`) and keeps active socket pairs cache-resident without cross-core wake storms. |
| **Atomic co-location (`lane_group_seed`)** | `co::lanes(fn, count, G)` (`G >= 2`) publishes indivisible group seeds to `spmc_queue` unpacked at controlled cadence. | Co-locates coupled coroutines (such as client + server endpoints) on one shard while balancing groups across core speeds. |
| **Register-resident `co::compute`** | Cooperatively wakes idle peers when stealable work exists, then executes `fn()` inline in registers on worker threads when no backlog pressure requires offload. | Avoids unnecessary coroutine suspension and payload cache-line bouncing on mixed I/O + CPU workloads. |
| **Guided range engine (`parallel_Execute_ranges`)** | Per-worker atomic cursors with dynamic chunk caps (`max_chunk`) and steal-half tail balancing. | Saturates memory bandwidth on contiguous reductions while eliminating heavy-tail stragglers. |
| **Elastic pinning (`pin_guard`)** | Flushes local affinity work to visible mailboxes and spawns temporary substitute workers when a pool thread blocks inside reentrant `unipar::run(...)`. | Guarantees deadlock-free reentrancy across arbitrary C callbacks for any `num_threads >= 1`. |

## 3. Platform-agnostic speculative async I/O (`cpp/src/poller.cpp` & `cpp/include/unipar/io.hpp`)

Unipar avoids Linux-only `io_uring` lock-in by combining value awaitables with a generation-aligned user-space pipeline:

1. **Zero-child-frame value awaitables (`unipar::io::op<T>`):** `io::read`, `io::read_exact`, `io::write`, `io::write_all`, `io::read_then_write`, and `io::write_then_read` embed their `io_waiter` state machine directly inside the caller's coroutine frame (`0` child `flow<T>` allocations when awaited directly or via `attempt(...)`), while still converting to `flow<T>` when stored or returned.
2. **Three-stage speculative pipeline (`fresh -> aged -> cold -> kernel`):**
   - Immediate readiness resolves inline inside `await_ready()` via non-blocking `recv`/`send` (`MSG_NOSIGNAL` on Linux; cached `SO_NOSIGPIPE` bitmap on macOS/BSD).
   - On `EAGAIN`, local workers link `io_waiter` into `fresh_pending_` without cross-thread CAS or `seq_cst` wakeups.
   - Across runnable-queue generation boundaries, `aged_pending_` waiters complete in user space after co-located peers finish their write/compute turn, avoiding redundant `kevent`/`epoll_ctl` churn on active streams. Only connections idle across two full generations (`cold_pending_`) promote to the OS multiplexer (`kqueue` batched `EV_ONESHOT`, `epoll` `EPOLL_CTL_MOD | EPOLLONESHOT` with `ENOENT` recovery, `IOCP` `GetQueuedCompletionStatusEx`, or `poll`).
3. **Intrusive 4-ary timer heap (`unified_timer_heap`):** `sleep_for`/`sleep_until` and per-operation `.timeout(...)` share one per-shard 4-ary min-heap guarded by an atomic earliest-deadline cache (`next_timer_ns_`), allowing busy workers to skip clock syscalls when no timer is armed.

## 4. Coroutine frame slab (`cpp/src/slab.cpp`)

`flow_promise_base` inherits `frame_allocation`, routing coroutine frame `operator new`/`delete` through `slab_allocate` / `slab_release`. Seven size classes (`64, 96, 128, 192, 320, 576, 1088` bytes, 16-byte aligned) serve thread-local free lists with zero atomics on owner-thread allocation/free and a lock-free Treiber stack for remote-thread returns. Frames larger than `1088` bytes fall back to standard aligned allocation.

## 5. Highway SIMD reductions (`cpp/src/simd.cpp`)

`reduce_4way` maintains four independent `hwy::HWY_NAMESPACE::ScalableTag<T>` vector accumulators (`a0..a3`) to hide FMA latency across ARM64 NEON/SVE and x86_64 AVX2/AVX-512, followed by a single vector tail and scalar epilogue. Arbitrary scalar lambdas remain fused scalar loops; explicit `unipar::dot`, `unipar::sum`, `unipar::square`, and `unipar::greater_than` route into `cpp/src/simd.cpp`.
