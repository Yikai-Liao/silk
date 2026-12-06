# Shared Semantics

This document specifies the behavioral contracts shared across the C++20 implementation (`cpp/`) and the planned native Rust implementation (`rust/unipar/`). Any change to these contracts requires updating this file first and adding conformance coverage.

## 1. Unified combinators and data-parallel execution

- **Syntactic equivalence.** Dot-first chains (`unipar::par(range).map(f).filter(p).sum()`) and pipe chains (`range | unipar::par | unipar::map(f) | unipar::filter(p) | unipar::sum()`) construct the exact same expression representation and evaluate with identical result types, suspension semantics, and error propagation.
- **Range ownership.** Lvalue ranges are borrowed for the duration of the terminal call and must remain valid until the terminal returns; rvalue ranges are moved into and owned by the pipeline. Parallel callables (`map`, `filter`, `for_each`) must be safe for concurrent invocation across worker threads.
- **Reduction ordering.** Floating-point `sum()`, `dot()`, and explicitly vectorized stages (`unipar::square`, `unipar::greater_than`) are permitted to reassociate across SIMD lanes and parallel chunks. Generic `reduce(init, op)` requires only `op(Acc, Elem)` and preserves strict input-order left folding. Parallel `collect()` preserves exact input element ordering.
- **Small-range fast path.** Stateless synchronous terminals evaluate inline on the calling thread when `count <= min_grain` or `worker_count() <= 1`, avoiding pool wake overhead.
- **Progress and work-stealing fairness.** Unpinned work executes on bounded lock-free work-stealing queues with dynamic half-range splitting so heavy-tail tasks cannot starve idle workers while runnable work exists.

## 2. Stackless coroutines, errors, and cancellation

- **Structured ownership.** A suspended child `flow<T>` is owned exclusively by its awaiting expression (or top-level `run(...)` / `all(...)` / `lanes(...)` driver). Only the owner destroys the frame.
- **Zero-allocation error propagation.** A bare `co_await` of a failing `flow<T>` or `io::op<T>` propagates `unipar::error` directly to the nearest enclosing `unipar::attempt(...)` or terminal observer without throwing exceptions. Skipped intermediate frames are destroyed in strict reverse nesting order (innermost local objects before outer ones).
- **Exception boundaries.** When compiled with C++ exceptions enabled, uncaught exceptions escaping a coroutine body or async pipeline stage are caught at the runtime boundary and translated into `fault_kind::exception`. Core execution paths must also remain buildable with `-fno-exceptions`.
- **Deadline inheritance and safe cancellation.** A `.timeout(d)` deadline applies to the operation and propagates monotonically (`min(parent, child)`) into nested `flow<T>` and `io::op<T>` awaits. Expiring timers only request cancellation; the poller guarantees the kernel/OS multiplexer is no longer accessing caller buffers before resuming the waiter with `fault_kind::timed_out`, leaving the underlying socket reusable for subsequent operations.

## 3. Async I/O lifetime and thread-safety guarantees

- **Caller-owned descriptors and buffers.** `native_handle` descriptors, `io::socket_ref` handles, and `std::span<std::byte>` buffers passed to `io::read`, `io::read_exact`, `io::write`, `io::write_all`, `io::read_then_write`, and `io::write_then_read` are borrowed and must remain valid until the awaiting operation completes (including on timeout or error).
- **Short reads and exact transfers.** `io::read` and `io::write` may complete with fewer bytes than the buffer size (`0` bytes on clean peer EOF reports `fault_kind::end_of_stream` for exact transfers). `io::read_exact` and `io::write_all` loop until the full span is transferred or an error/timeout occurs. Two-phase `read_then_write` and `write_then_read` complete both phases within one waiter descriptor.
- **Non-blocking readiness backends.** Async stream operations target non-blocking sockets and pipes via platform-native multiplexers (`kqueue`, `epoll`, `IOCP`, or POSIX `poll` fallback). Operations on closed or invalid descriptors fail promptly with `fault_kind::io_error`.
- **Deadlock-free reentrancy.** Calling `unipar::run(...)` from inside a worker thread (including through opaque `extern "C"` callbacks) activates elastic pinning (`pin_guard`), flushing shard-local work to visible queues and provisioning substitute worker progress so nested waits never deadlock even when `num_threads == 1`.

## 4. Crash-isolated shared-memory execution

- **Shared-memory type safety (`shm_safe<T>`).** Only explicitly vetted process-address-independent types (trivially copyable scalars, `shm_span<T>`, and types opted in via `enable_shm_type<T>`) may cross shared-memory boundaries. Raw pointers, references, `std::span`, and `std::string_view` are statically rejected.
- **Stable kernel registration.** Isolated kernels are registered by stable symbol name (`UNIPAR_ISOLATED_KERNEL(fn)`) rather than raw function addresses, and the host executable enters worker mode via `unipar::worker_main(argc, argv)`.
- **Fault containment and recovery.** A child process crash (such as `SIGSEGV`) fails only the affected shard with `fault_kind::worker_crashed`. Unrelated shards succeed and the pool automatically respawns a replacement worker for subsequent batches. Isolated workers execute within the caller's user credential domain (fault isolation, not OS privilege sandboxing).
