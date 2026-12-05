# unipar Architecture

## 1. M+N Decoupling: Thin C++20 Frontend (`include/unipar/`) + Compiled Deep Core (`libunipar.a`)

`unipar` decouples expressive C++20 range/coroutine combinators (**M** frontend modalities) from a lean, platform-agnostic compiled execution kernel (**N** backend primitives) so every optimization in the core uplifts data parallelism, stackless async I/O, timers, and crash-isolated shared-memory workers simultaneously:

- **Zero-OS, Zero-Highway Public Headers (`include/unipar/`)**: Public headers (`result.hpp`, `flow.hpp`, `io.hpp`, `process.hpp`, `pipeline.hpp`, `unipar.hpp`, and `detail/core.hpp`) include **zero** OS multiplexer headers (`<sys/event.h>`, `<sys/epoll.h>`, `<windows.h>`, `<liburing.h>`) and **zero** `<hwy/highway.h>` headers. Downstream `-std=c++20 -O2` translation units compile in `~407 ms` (`2.33x` faster than header-only inclusion) without requiring Highway on consumer include paths. A single-file `unipar.hpp` (`UNIPAR_HEADER_ONLY=1`) is generated via `scripts/amalgamate.py` for drop-in integration.
- **Compiled Static Core (`src/` -> `libunipar.a`)**:
  - `src/scheduler.cpp`: Unified `P`-thread worker-integrated work-stealing & shard-affinity scheduler.
  - `src/poller.cpp`: Platform-agnostic speculative user-space I/O pipeline + 4-ary intrusive timer heap + sharded readiness/completion poller (`kqueue` / `epoll` / `IOCP` / POSIX `poll`).
  - `src/slab.cpp`: Thread-cached 16-byte-aligned coroutine frame slab allocator (`{64, 96, 128, 192, 320, 576, 1088}` bytes) with lock-free Treiber remote-free reclamation.
  - `src/simd.cpp`: Privately compiled Google Highway multi-accumulator SIMD reduction kernels (`f32`/`f64` sum, dot product, square-sum, and predicated filter-sum).
  - `src/process.cpp`: Cross-platform shared-memory regions (`shm_open` with Darwin `<= 30`-char naming and automatic `/tmp` `MAP_SHARED` fallback; Windows `CreateFileMappingA`) and single-roundtrip batch crash-isolated worker processes.

## 2. Platform-Agnostic Async I/O Without `io_uring` Lock-In (`src/poller.cpp` & `io.hpp`)

Rather than coupling coroutine throughput to Linux-specific `io_uring` rings or suffering cross-platform performance cliffs, `unipar` unifies async stream I/O around OS-independent non-blocking state machines:

1. **Zero-Child-Frame Value Awaitables (`unipar::io::op<T>`)**: Operations (`io::read`, `io::read_exact`, `io::write`, `io::write_all`, `io::read_then_write`, `io::write_then_read`) return lightweight value descriptors whose `io_waiter` state machine embeds directly inside the caller's coroutine frame (`0` child `flow<T>` heap/slab allocations when awaited directly or via `unipar::attempt(...)`), while implicitly converting to `flow<T>` when stored or returned.
2. **Three-Stage Generation-Aligned Speculative User-Space Pipeline (`fresh -> aged -> cold -> kernel`)**:
   - Immediate data resolves inline inside `await_ready()` via non-blocking `recv`/`send` (`MSG_NOSIGNAL` on Linux; cached bitmap `SO_NOSIGPIPE` on macOS/BSD).
   - On `EAGAIN`, local workers enqueue `io_waiter` directly into `fresh_pending_` without cross-thread atomic CAS or `seq_cst` wake barriers.
   - At each shard runnable-queue generation boundary, `aged_pending_` waiters complete in a single user-space syscall after local peers finish their compute/write turn (`0` wasted `EAGAIN` retries and `0` kernel `kevent`/`epoll_ctl` syscalls on active local or pipelined streams). Only connections remaining idle across two full generations (`cold_pending_`) promote to the OS multiplexer (`kqueue` batched `EV_ONESHOT`, `epoll` in-place `EPOLL_CTL_MOD | EPOLLONESHOT` with `ENOENT` recovery, `IOCP` `GetQueuedCompletionStatusEx`, or `poll`).
3. **Intrusive 4-ary Unified Timer Heap (`unified_timer_heap`)**: Both `sleep_for`/`sleep_until` and per-operation `.timeout(...)` deadlines share a single per-shard 4-ary min-heap (`137 Bytes/task` resident memory at 50,000 concurrent timers) guarded by an atomic earliest-deadline cache (`next_timer_ns_`) so busy workers skip clock syscalls when no timer is active.

## 3. Orthogonal Work-Stealing & Co-Located Affinity Scheduler (`src/scheduler.cpp`)

| Component | Mechanism | Architectural Guarantee |
| :--- | :--- | :--- |
| **Unpinned Queue (`spmc_queue`)** | 4096-slot SPMC FIFO ring (`acquire`/`release` + `acq_rel` CAS, zero `seq_cst` fences) with batch stealing (`<= 16` items). | Strict FIFO fairness and low-contention work stealing across homogeneous and P+E heterogeneous cores. |
| **Shard Affinity (`aff_ring` + `mailbox`)** | Zero-atomic TLS FIFO ring + `lifo_slot` (capped at streak `< 3`), flushed to `mailbox` on `pin_guard`. | Preserves `post_on` shard identity (`lanes(..., 1)`) and keeps active socket pairs L1-resident without cross-core IPI wake storms. |
| **Atomic Co-Location Groups (`lane_group_seed`)** | `lanes(fn, count, G)` (`G >= 2`) publishes indivisible group seeds to `spmc_queue` unpacked at controlled cadence. | Co-locates coupled coroutines (e.g. client + server) on the same shard while allocating groups proportional to P/E core speed. |
| **Register-Resident `co::compute`** | Cooperatively wakes idle peers when stealable work exists, then executes `fn()` inline in registers on workers. | Eliminates coroutine suspension, cross-core MPMC hops, and `8 KB` payload cache-line transfers on mixed I/O + CPU workloads. |
| **Guided Range Engine (`parallel_Execute_ranges`)** | Per-worker atomic cursors with dynamic heterogenous chunk caps (`max_chunk`) + steal-half tail balancing. | Saturates memory bandwidth on `dot`/`sum` (`97.4 GB/s` on M4) and eliminates heavy-tail stragglers (`W3`, `W8`). |
| **Elastic Pinning (`pin_guard`)** | Spawns temporary substitute workers when a pool thread blocks inside reentrant `unipar::run(...)`. | Deadlock-free reentrancy across arbitrary C callbacks (`n >= 1` workers). |
