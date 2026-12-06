// SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// unipar Core Runtime Boundary (`unipar::detail`)
// ----------------------------------------------------------------------------
// Thin, OS-header-free and Highway-header-free ABI bridging M C++20 frontend
// expressions (`par`, `flow`, `io`, `isolated`) to the unified platform-agnostic
// worker-integrated scheduler, speculative non-blocking I/O poller, SIMD
// kernels, and shared-memory process pool.
// ============================================================================

#include "../result.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

#if defined(UNIPAR_HEADER_ONLY) && UNIPAR_HEADER_ONLY
#define UNIPAR_API inline
#else
#define UNIPAR_API
#endif

namespace unipar {

#if defined(_WIN32)
using native_handle = std::uintptr_t;
#else
using native_handle = int;
#endif

struct execution_options {
    unsigned num_threads = 0;
    std::size_t min_grain = 4096;
    std::size_t max_concurrency = 64;
};

[[nodiscard]] UNIPAR_API const char* simd_target() noexcept;
UNIPAR_API void configure(execution_options options);

namespace detail {

using clock = std::chrono::steady_clock;
inline constexpr std::int64_t no_deadline_ns = std::numeric_limits<std::int64_t>::max();

[[nodiscard]] UNIPAR_API std::int64_t now_ns() noexcept;

[[nodiscard]] inline std::int64_t deadline_after_ns(clock::duration delay) noexcept {
    if (delay == clock::duration::max()) return no_deadline_ns;
    const auto now = now_ns();
    const auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
    if (delta <= 0) return now;
    if (delta >= no_deadline_ns - now) return no_deadline_ns;
    return now + delta;
}

[[nodiscard]] inline std::int64_t time_point_to_ns(clock::time_point tp) noexcept {
    if (tp == clock::time_point::max()) return no_deadline_ns;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(tp.time_since_epoch()).count();
}

[[nodiscard]] inline bool deadline_elapsed_ns(std::int64_t deadline_ns) noexcept {
    return deadline_ns != no_deadline_ns && now_ns() >= deadline_ns;
}

// ----------------------------------------------------------------------------
// 1. Thread-Cached Coroutine Frame Slab (`src/slab.cpp`)
// ----------------------------------------------------------------------------
[[nodiscard]] UNIPAR_API void* slab_allocate(std::size_t size);
UNIPAR_API void slab_release(void* address, std::size_t size) noexcept;
UNIPAR_API void slab_retire_thread_cache() noexcept;

struct frame_allocation {
    static void* operator new(std::size_t size) { return slab_allocate(size); }
    static void operator delete(void* address, std::size_t size) noexcept {
        slab_release(address, size);
    }
};

// ----------------------------------------------------------------------------
// 2. Stackless Coroutine State (`flow_state`)
// ----------------------------------------------------------------------------
struct flow_state;

struct flow_terminal {
    std::coroutine_handle<> (*finish)(flow_terminal&, flow_state&) noexcept;
};

struct packed_error {
    bool active = false;
    fault_kind kind = fault_kind::io_error;
    int native_code = 0;
};

struct flow_state {
    std::coroutine_handle<> continuation{};
    union {
        flow_state* parent = nullptr;
        flow_terminal* terminal;
    };
    std::int64_t deadline_ns = no_deadline_ns;
    packed_error failure{};

    void set_failure(error err) noexcept {
        failure = packed_error{true, err.kind, err.native_code};
    }

    [[nodiscard]] bool has_failure() const noexcept { return failure.active; }
    [[nodiscard]] error get_failure() const noexcept {
        return error{failure.kind, failure.native_code};
    }

    std::coroutine_handle<> resume_target() noexcept {
        if (continuation) return continuation;
        return terminal->finish(*terminal, *this);
    }

    std::coroutine_handle<> reject(error err) noexcept {
        auto* state = this;
        while (true) {
            state->set_failure(err);
            if (!state->continuation || !state->parent) return state->resume_target();
            state = state->parent;
        }
    }
};

static_assert(sizeof(flow_state) == 32);

// ----------------------------------------------------------------------------
// 3. Unified Worker-Integrated Scheduler (`src/scheduler.cpp`)
// ----------------------------------------------------------------------------
struct alignas(8) task_node {
    void (*invoke)(task_node*) noexcept = nullptr;
    task_node* next = nullptr;
};

struct executor {
    [[nodiscard]] static UNIPAR_API unsigned worker_count() noexcept;
    [[nodiscard]] static UNIPAR_API std::optional<unsigned> current_worker() noexcept;
    [[nodiscard]] static UNIPAR_API bool on_worker() noexcept;
    [[nodiscard]] static UNIPAR_API bool current_worker_has_backlog() noexcept;
    [[nodiscard]] static UNIPAR_API bool prepare_inline_compute() noexcept;

    static UNIPAR_API void post(std::coroutine_handle<> handle);
    static UNIPAR_API void post_local_or_global(std::coroutine_handle<> handle);
    static UNIPAR_API void post_on(unsigned worker, std::coroutine_handle<> handle);
    static UNIPAR_API void post_task(task_node& node, bool wake_peer = true);
    static UNIPAR_API void heartbeat() noexcept;
};

struct pin_guard {
    unsigned slot_ = ~0u;
    UNIPAR_API pin_guard();
    UNIPAR_API ~pin_guard();
    pin_guard(const pin_guard&) = delete;
    pin_guard& operator=(const pin_guard&) = delete;
};

class sync_wait_latch {
    std::atomic<std::uintptr_t> parker_or_done_{0};

public:
    UNIPAR_API void complete() noexcept;
    UNIPAR_API void wait() noexcept;
};

using range_chunk_fn = void (*)(void* ctx, unsigned slot, std::size_t first, std::size_t last);

[[nodiscard]] UNIPAR_API std::size_t default_grain_size() noexcept;
[[nodiscard]] UNIPAR_API std::size_t default_io_window() noexcept;
UNIPAR_API void parallel_Execute_ranges(std::size_t count, std::size_t grain,
                                      bool ordered_static, void* ctx, range_chunk_fn fn);

template<class Body>
void parallel_for_chunks(std::size_t count, std::size_t grain, const Body& body) {
    if (count == 0) return;
    if (count <= grain || executor::worker_count() <= 1) {
        body(0u, std::size_t{0}, count);
        return;
    }
    parallel_Execute_ranges(count, grain, false, const_cast<Body*>(&body),
        [](void* raw, unsigned slot, std::size_t first, std::size_t last) {
            (*static_cast<const Body*>(raw))(slot, first, last);
        });
}

template<class Body>
void parallel_static_chunks(std::size_t count, std::size_t grain, const Body& body) {
    if (count == 0) return;
    if (count <= grain || executor::worker_count() <= 1) {
        body(0u, std::size_t{0}, count);
        return;
    }
    parallel_Execute_ranges(count, grain, true, const_cast<Body*>(&body),
        [](void* raw, unsigned slot, std::size_t first, std::size_t last) {
            (*static_cast<const Body*>(raw))(slot, first, last);
        });
}

// ----------------------------------------------------------------------------
// 4. Platform-Agnostic Speculative I/O & Timer Engine (`src/poller.cpp`)
// ----------------------------------------------------------------------------
enum io_op_flags : std::uint8_t {
    io_flag_write        = 1u << 0,
    io_flag_exact        = 1u << 1,
    io_flag_has_phase2   = 1u << 2,
    io_flag_phase2_write = 1u << 3,
    io_flag_known_socket = 1u << 4,
    io_flag_non_socket   = 1u << 5,
    io_flag_failed       = 1u << 6
};

struct io_waiter {
    io_waiter* next = nullptr;
    io_waiter* prev = nullptr;
    std::size_t timer_idx = ~std::size_t{0};

    native_handle fd{};
    std::byte* buf1 = nullptr;
    std::size_t len1 = 0;
    std::byte* buf2 = nullptr;
    std::size_t len2 = 0;
    std::size_t offset = 0;

    std::int64_t deadline_ns = no_deadline_ns;
    std::coroutine_handle<> continuation{};
    flow_state* reject_target = nullptr;

    std::size_t transferred = 0;
    int native_err = 0;
    fault_kind fault = fault_kind::io_error;
    std::uint8_t flags = 0;
    std::uint8_t queued_dir = 0;

#if defined(_WIN32)
    alignas(void*) std::byte win_overlapped[64]{};
#endif
};

struct timer_waiter {
    timer_waiter* next = nullptr;
    std::int64_t when_ns = 0;
    std::coroutine_handle<> continuation{};
    flow_state* reject_target = nullptr;
};
static_assert(sizeof(timer_waiter) == 32);

enum class io_try_status : std::uint8_t {
    completed,
    would_block,
    failed
};

[[nodiscard]] UNIPAR_API const char* io_backend_name() noexcept;
[[nodiscard]] UNIPAR_API io_try_status io_try_transfer(io_waiter& waiter) noexcept;
[[nodiscard]] UNIPAR_API bool io_submit_waiter(io_waiter& waiter) noexcept;
[[nodiscard]] UNIPAR_API bool io_submit_timer(timer_waiter& waiter) noexcept;

// ----------------------------------------------------------------------------
// 5. Private Highway Multi-Accumulator SIMD Kernels (`src/simd.cpp`)
// ----------------------------------------------------------------------------
[[nodiscard]] UNIPAR_API float simd_sum_f32(const float* data, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API double simd_sum_f64(const double* data, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API float simd_dot_f32(const float* a, const float* b, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API double simd_dot_f64(const double* a, const double* b, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API float simd_square_sum_f32(const float* data, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API double simd_square_sum_f64(const double* data, std::size_t n) noexcept;
[[nodiscard]] UNIPAR_API float simd_square_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept;
[[nodiscard]] UNIPAR_API double simd_square_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept;
[[nodiscard]] UNIPAR_API float simd_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept;
[[nodiscard]] UNIPAR_API double simd_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept;

// ----------------------------------------------------------------------------
// 6. Cross-Platform Shared Memory & Crash-Isolated Process Pool (`src/process.cpp`)
// ----------------------------------------------------------------------------
using shm_name = std::array<char, 48>;

class shared_region {
    void* address_ = nullptr;
    std::size_t size_ = 0;
#if defined(_WIN32)
    std::uintptr_t os_handle_ = 0;
#else
    bool file_backed_ = false;
#endif
    bool creator_ = false;

public:
    shm_name name{};

    shared_region() = default;
    shared_region(const shared_region&) = delete;
    shared_region& operator=(const shared_region&) = delete;
    UNIPAR_API ~shared_region();

    [[nodiscard]] UNIPAR_API bool create(std::size_t bytes);
    [[nodiscard]] UNIPAR_API bool open(shm_name key, std::size_t minimum = 1);
    [[nodiscard]] void* data() const noexcept { return address_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
};

UNIPAR_API void register_local_region(const shm_name& name, shared_region* region);
UNIPAR_API void unregister_local_region(const shm_name& name) noexcept;
[[nodiscard]] UNIPAR_API void* resolve_region(shm_name name, std::size_t offset, std::size_t size);

class worker_process {
    std::intptr_t pid_ = -1;
    std::intptr_t in_handle_ = -1;
    std::intptr_t out_handle_ = -1;

public:
    worker_process() = default;
    worker_process(const worker_process&) = delete;
    worker_process& operator=(const worker_process&) = delete;
    UNIPAR_API ~worker_process();

    [[nodiscard]] UNIPAR_API bool running() const noexcept;
    UNIPAR_API void reset() noexcept;
    [[nodiscard]] UNIPAR_API bool exchange(char command) noexcept;
    [[nodiscard]] UNIPAR_API bool spawn(std::string_view kernel_name, const shm_name& region_name);
};

struct kernel_entry {
    const char* name;
    const void* identity;
    std::size_t size;
    void (*invoke)(void*);
};

UNIPAR_API void register_kernel_entry(kernel_entry entry);
[[nodiscard]] UNIPAR_API const kernel_entry* find_kernel_by_identity(const void* identity) noexcept;
[[nodiscard]] UNIPAR_API std::optional<int> run_worker_main(int argc, char** argv);

} // namespace detail
} // namespace unipar
