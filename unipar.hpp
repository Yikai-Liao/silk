#pragma once
/*
MIT License

Copyright (c) 2026 Silk contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#ifndef UNIPAR_HEADER_ONLY
#define UNIPAR_HEADER_ONLY 1
#endif

// include/unipar/unipar.hpp


// include/unipar/result.hpp

#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>

namespace unipar {

enum class fault_kind : std::uint8_t {
    io_error,
    end_of_stream,
    timed_out,
    worker_crashed,
    resource_exhausted,
    exception
};

struct error {
    fault_kind kind = fault_kind::io_error;
    int native_code = 0;
    friend constexpr bool operator==(error, error) = default;
};

// Access value() or error() only after checking which alternative is active.
template<class T = void, class E = error>
class [[nodiscard]] result {
    struct unit {};
    using storage_type = std::conditional_t<std::is_void_v<T>, unit, T>;
    std::variant<storage_type, E> state_;

public:
    constexpr result() requires std::is_default_constructible_v<storage_type>
        : state_(std::in_place_index<0>) {}

    template<class U>
        requires (!std::is_void_v<T> && !std::is_same_v<std::remove_cvref_t<U>, result> &&
                  !std::is_same_v<std::remove_cvref_t<U>, E> &&
                  std::is_constructible_v<T, U>)
    constexpr result(U&& value) : state_(std::in_place_index<0>, std::forward<U>(value)) {}

    constexpr result(E failure) : state_(std::in_place_index<1>, std::move(failure)) {}

    template<class... U>
    [[nodiscard]] static constexpr result success(U&&... value) {
        return result(std::in_place_index<0>, std::forward<U>(value)...);
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return state_.index() == 0; }
    constexpr explicit operator bool() const noexcept { return has_value(); }

    constexpr decltype(auto) value() & {
        if constexpr (!std::is_void_v<T>) return std::get<0>(state_);
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr decltype(auto) value() const& {
        if constexpr (!std::is_void_v<T>) return std::get<0>(state_);
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr decltype(auto) value() && {
        if constexpr (!std::is_void_v<T>) return std::get<0>(std::move(state_));
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr E& error() & { return std::get<1>(state_); }
    constexpr const E& error() const& { return std::get<1>(state_); }
    constexpr E&& error() && { return std::get<1>(std::move(state_)); }

private:
    template<class... U>
    explicit constexpr result(std::in_place_index_t<0> slot, U&&... value)
        : state_(slot, std::forward<U>(value)...) {}
};

} // namespace unipar

// include/unipar/flow.hpp


// include/unipar/detail/core.hpp

// ============================================================================
// unipar Core Runtime Boundary (`unipar::detail`)
// ----------------------------------------------------------------------------
// Thin, OS-header-free and Highway-header-free ABI bridging M C++20 frontend
// expressions (`par`, `flow`, `io`, `isolated`) to the unified platform-agnostic
// worker-integrated scheduler, speculative non-blocking I/O poller, SIMD
// kernels, and shared-memory process pool.
// ============================================================================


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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

namespace unipar {

template<class T = void>
class [[nodiscard]] flow;

namespace detail {

struct flow_start;

struct flow_promise_base : frame_allocation, flow_state {
    std::suspend_always initial_suspend() const noexcept { return {}; }

    struct completion {
        bool await_ready() const noexcept { return false; }
        template<class Promise>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) const noexcept {
            auto& state = handle.promise();
            return state.has_failure() ? state.reject(state.get_failure()) : state.resume_target();
        }
        void await_resume() const noexcept {}
    };

    completion final_suspend() const noexcept { return {}; }
    void unhandled_exception() noexcept { set_failure(error{fault_kind::exception}); }
};

template<class T>
struct flow_promise : flow_promise_base {
    std::optional<T> output;
    flow<T> get_return_object() noexcept;

    template<class U> requires std::constructible_from<T, U>
    void return_value(U&& value) noexcept(std::is_nothrow_constructible_v<T, U>) {
        output.emplace(std::forward<U>(value));
    }

    result<T> take() {
        if (has_failure()) return get_failure();
        return result<T>::success(std::move(*output));
    }
};

template<>
struct flow_promise<void> : flow_promise_base {
    flow<> get_return_object() noexcept;
    void return_void() const noexcept {}
    result<> take() const noexcept {
        if (has_failure()) return get_failure();
        return {};
    }
};

// The owner of a suspended child is its await expression. Skipped callers
// destroy the entire chain from the root in reverse nesting order.
template<class T, bool Capture>
class flow_await {
    using handle_type = std::coroutine_handle<flow_promise<T>>;
    handle_type handle_;
    clock::duration budget_;

public:
    explicit flow_await(handle_type handle, clock::duration budget) noexcept
        : handle_(handle), budget_(budget) {}
    flow_await(const flow_await&) = delete;
    flow_await(flow_await&& other) noexcept
        : handle_(std::exchange(other.handle_, {})), budget_(other.budget_) {}
    ~flow_await() { if (handle_) handle_.destroy(); }

    bool await_ready() const noexcept { return false; }

    void inherit_deadline_ns(std::int64_t deadline_ns) noexcept {
        handle_.promise().deadline_ns = std::min(handle_.promise().deadline_ns, deadline_ns);
    }

    template<class Parent>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) noexcept {
        auto& child = handle_.promise();
        child.continuation = parent;
        if (budget_ != clock::duration::max()) inherit_deadline_ns(deadline_after_ns(budget_));
        if constexpr (std::derived_from<Parent, flow_promise_base>) {
            child.deadline_ns = std::min(child.deadline_ns, parent.promise().deadline_ns);
            if constexpr (!Capture) child.parent = &parent.promise();
        } else {
            static_assert(Capture, "use attempt() to observe errors from a foreign coroutine");
        }
        return handle_;
    }

    auto await_resume() {
        if constexpr (Capture) {
            return handle_.promise().take();
        } else if constexpr (!std::is_void_v<T>) {
            return T(std::move(*handle_.promise().output));
        }
    }
};

class detached {
    std::coroutine_handle<> handle_;
    explicit detached(std::coroutine_handle<> handle) noexcept : handle_(handle) {}

public:
    struct promise_type : frame_allocation {
        detached get_return_object() noexcept {
            return detached{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        [[noreturn]] void unhandled_exception() const noexcept { std::terminate(); }
    };

    detached(detached&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    detached(const detached&) = delete;
    ~detached() { if (handle_) handle_.destroy(); }

    template<class Publish>
    void submit_to(Publish&& publish) {
        std::invoke(std::forward<Publish>(publish), handle_);
        handle_ = {};
    }

    void submit() { submit_to([](auto handle) { executor::post(handle); }); }
};

template<class T>
concept unipar_async_op = requires {
    typename std::remove_cvref_t<T>::value_type;
    requires std::remove_cvref_t<T>::is_unipar_async_op;
};

} // namespace detail

template<class T>
detail::flow_await<T, true> attempt(flow<T> op) noexcept;

// A lazy, move-only protocol. Waiting consumes it, and a failed flow
// short-circuits its caller unless the caller explicitly uses attempt().
template<class T>
class [[nodiscard]] flow {
    using handle_type = std::coroutine_handle<detail::flow_promise<T>>;
    handle_type handle_;
    detail::clock::duration budget_ = detail::clock::duration::max();

    explicit flow(handle_type handle) noexcept : handle_(handle) {}
    friend detail::flow_promise<T>;
    friend detail::flow_start;

    template<class U>
    friend detail::flow_await<U, true> attempt(flow<U> op) noexcept;

public:
    using promise_type = detail::flow_promise<T>;
    using value_type = T;
    static constexpr bool is_suspending = true;
    static constexpr bool is_unipar_async_op = true;

    flow(const flow&) = delete;
    flow& operator=(const flow&) = delete;
    flow(flow&& other) noexcept
        : handle_(std::exchange(other.handle_, {})), budget_(other.budget_) {}
    flow& operator=(flow&& other) noexcept {
        if (this == &other) return *this;
        if (handle_) handle_.destroy();
        handle_ = std::exchange(other.handle_, {});
        budget_ = other.budget_;
        return *this;
    }
    ~flow() { if (handle_) handle_.destroy(); }

    template<class Rep, class Period>
    flow timeout(std::chrono::duration<Rep, Period> budget) && noexcept {
        budget_ = std::min(budget_, std::chrono::duration_cast<detail::clock::duration>(budget));
        return std::move(*this);
    }

    auto operator co_await() && noexcept {
        return detail::flow_await<T, false>(std::exchange(handle_, {}), budget_);
    }
};

struct detail::flow_start {
    static std::coroutine_handle<> prepare(flow<>& task, flow_terminal& terminal,
                                           std::int64_t deadline_ns) noexcept {
        auto handle = std::exchange(task.handle_, {});
        handle.promise().terminal = &terminal;
        if (task.budget_ != clock::duration::max()) {
            deadline_ns = std::min(deadline_ns, deadline_after_ns(task.budget_));
        }
        handle.promise().deadline_ns = deadline_ns;
        return handle;
    }

    static void submit(flow<>& task, flow_terminal& terminal, std::int64_t deadline_ns,
                       std::optional<unsigned> worker) {
        auto handle = prepare(task, terminal, deadline_ns);
        if (worker) executor::post_on(*worker, handle);
        else executor::post(handle);
    }
};

template<class T>
flow<T> detail::flow_promise<T>::get_return_object() noexcept {
    return flow<T>(std::coroutine_handle<flow_promise<T>>::from_promise(*this));
}

inline flow<> detail::flow_promise<void>::get_return_object() noexcept {
    return flow<>(std::coroutine_handle<flow_promise<void>>::from_promise(*this));
}

template<class T>
detail::flow_await<T, true> attempt(flow<T> op) noexcept {
    return detail::flow_await<T, true>(std::exchange(op.handle_, {}), op.budget_);
}

template<detail::unipar_async_op Op>
    requires requires(Op&& op) { std::forward<Op>(op).make_capturing_awaiter(); }
[[nodiscard]] auto attempt(Op&& op) noexcept {
    return std::forward<Op>(op).make_capturing_awaiter();
}

namespace detail {

struct failure_await {
    error failure;
    bool await_ready() const noexcept { return false; }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) const noexcept {
        return handle.promise().reject(failure);
    }

    void await_resume() const noexcept {}
};

template<class T>
struct run_completion {
    sync_wait_latch latch;
    std::optional<result<T>> output;

    template<class Value>
    void complete(Value&& value) noexcept {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
            output.emplace(std::forward<Value>(value));
        } catch (...) {
            output.emplace(error{fault_kind::exception});
        }
#else
        output.emplace(std::forward<Value>(value));
#endif
        latch.complete();
    }
};

template<class Task>
detached observe_run(Task task, run_completion<typename Task::value_type>* completion) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try {
#endif
        auto outcome = co_await ::unipar::attempt(std::move(task));
        completion->complete(std::move(outcome));
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    } catch (...) {
        completion->complete(error{fault_kind::exception});
    }
#endif
}

template<class T>
flow<T> as_flow(flow<T> task) { return task; }

template<unipar_async_op Op>
    requires (!std::is_same_v<std::remove_cvref_t<Op>, flow<typename std::remove_cvref_t<Op>::value_type>>)
auto as_flow(Op&& op) -> flow<typename std::remove_cvref_t<Op>::value_type> {
    using V = typename std::remove_cvref_t<Op>::value_type;
    if constexpr (std::is_void_v<V>) {
        co_await std::forward<Op>(op);
    } else {
        co_return co_await std::forward<Op>(op);
    }
}

template<class Fn>
    requires (!unipar_async_op<Fn>)
auto as_flow(Fn fn) -> flow<std::invoke_result_t<Fn&>> {
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&>>) {
        std::invoke(fn);
        co_return;
    } else {
        co_return std::invoke(fn);
    }
}

class completion_group {
    std::atomic<std::size_t> remaining_;
    std::coroutine_handle<> parent_{};
    std::atomic<bool> has_failure_{false};
    std::mutex failures_;
    std::optional<error> failure_;

public:
    explicit completion_group(std::size_t count) noexcept : remaining_(count + 1) {}
    void bind(std::coroutine_handle<> parent) noexcept { parent_ = parent; }

    void record(error cause) noexcept {
        if (has_failure_.load(std::memory_order_relaxed)) return;
        std::lock_guard lock(failures_);
        if (!failure_) {
            failure_ = cause;
            has_failure_.store(true, std::memory_order_release);
        }
    }

    std::optional<error> failure() const noexcept {
        if (!has_failure_.load(std::memory_order_acquire)) return std::nullopt;
        return failure_;
    }

    std::coroutine_handle<> arrive(std::size_t count = 1) noexcept {
        if (remaining_.fetch_sub(count, std::memory_order_acq_rel) == count) return parent_;
        return std::noop_coroutine();
    }
};

class group_admission {
    completion_group& group_;
    std::size_t unsent_;

public:
    group_admission(completion_group& group, std::coroutine_handle<> parent, std::size_t size) noexcept
        : group_(group), unsent_(size) { group_.bind(parent); }

    template<class Submit>
    bool send(Submit&& submit) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            std::invoke(std::forward<Submit>(submit));
            --unsent_;
            return true;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            group_.record(error{fault_kind::resource_exhausted});
            return false;
        }
#endif
    }

    std::coroutine_handle<> finish() noexcept { return group_.arrive(1 + unsent_); }
};

template<class... T>
struct join_state : completion_group {
    std::tuple<std::optional<result<T>>...> outputs;
    join_state() noexcept : completion_group(sizeof...(T)) {}
};

template<std::size_t I, class T, class State>
detached join_child(flow<T> task, State* state, std::int64_t deadline_ns) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try {
#else
    {
#endif
        auto observer = ::unipar::attempt(std::move(task));
        observer.inherit_deadline_ns(deadline_ns);
        std::get<I>(state->outputs).emplace(co_await observer);
    }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    catch (...) {
        std::get<I>(state->outputs).emplace(error{fault_kind::exception});
    }
#endif
    const auto parent = state->arrive();
    if (parent != std::noop_coroutine()) parent.resume();
}

template<class... T>
struct join_await {
    std::tuple<flow<T>...>& tasks;
    join_state<T...>& state;

    bool await_ready() const noexcept { return sizeof...(T) == 0; }

    template<class Parent>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) {
        group_admission admission(state, parent, sizeof...(T));
        const auto deadline_ns = parent.promise().deadline_ns;
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            auto children = std::tuple{join_child<I>(std::move(std::get<I>(tasks)), &state, deadline_ns)...};
            std::apply([&](auto&... child) {
                (void)(admission.send([&] { child.submit(); }) && ...);
            }, children);
        }(std::index_sequence_for<T...>{});
        return admission.finish();
    }

    void await_resume() const noexcept {}
};

template<class... T>
flow<std::tuple<result<T>...>> join(std::tuple<flow<T>...> tasks) {
    join_state<T...> state;
    co_await join_await<T...>{tasks, state};
    if (auto failure = state.failure()) co_await failure_await{*failure};
    co_return std::apply([](auto&... entry) { return std::tuple{std::move(*entry)...}; }, state.outputs);
}

struct lane_completion : flow_terminal, completion_group {
    explicit lane_completion(std::size_t count) noexcept
        : flow_terminal{&complete}, completion_group(count) {}

    static std::coroutine_handle<> complete(flow_terminal& terminal, flow_state& state) noexcept {
        auto& group = static_cast<lane_completion&>(terminal);
        const bool failed = state.has_failure();
        const auto err = failed ? state.get_failure() : error{};
        auto root = std::coroutine_handle<flow_promise<void>>::from_promise(
            static_cast<flow_promise<void>&>(state));
        root.destroy();
        if (failed) group.record(err);
        return group.arrive();
    }
};

struct lane_group_seed : task_node {
    std::coroutine_handle<>* handles = nullptr;
    std::size_t len = 0;

    static void run_group(task_node* raw) noexcept {
        auto& self = *static_cast<lane_group_seed*>(raw);
        const unsigned w = executor::current_worker().value_or(0u);
        for (std::size_t k = 0; k < self.len; ++k) {
            executor::post_on(w, self.handles[k]);
        }
    }
};

template<class Fn>
struct start_lanes {
    Fn& fn;
    std::size_t count;
    lane_completion& completion;
    std::size_t affinity_group;
    std::unique_ptr<std::coroutine_handle<>[]>& group_handles;
    std::unique_ptr<lane_group_seed[]>& group_seeds;

    bool await_ready() const noexcept { return count == 0; }

    template<class Parent>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) {
        group_admission admission(completion, parent, count);
        const auto deadline_ns = parent.promise().deadline_ns;
        const auto workers = executor::worker_count();
        for (std::size_t i = 0; i < count; ++i) {
            const bool ok = admission.send([&] {
                flow<> task = fn(i);
                if (affinity_group >= 2 && group_handles) {
                    group_handles[i] = flow_start::prepare(task, completion, deadline_ns);
                } else if (affinity_group == 1) {
                    const auto worker = static_cast<unsigned>(i % workers);
                    flow_start::submit(task, completion, deadline_ns, worker);
                } else {
                    flow_start::submit(task, completion, deadline_ns, std::nullopt);
                }
            });
            if (!ok) {
                if (group_handles) {
                    for (std::size_t j = 0; j < i; ++j) {
                        if (group_handles[j]) group_handles[j].destroy();
                    }
                    group_handles.reset();
                    group_seeds.reset();
                }
                return admission.finish();
            }
        }
        if (affinity_group >= 2 && group_handles) {
            const std::size_t ngroups = (count + affinity_group - 1) / affinity_group;
            for (std::size_t g = 0; g < ngroups; ++g) {
                const std::size_t base = g * affinity_group;
                const std::size_t len = std::min(affinity_group, count - base);
                auto& seed = group_seeds[g];
                seed.invoke = &lane_group_seed::run_group;
                seed.next = nullptr;
                seed.handles = group_handles.get() + base;
                seed.len = len;
                executor::post_task(seed, true);
            }
        }
        return admission.finish();
    }

    void await_resume() const noexcept {}
};

template<class Fn>
flow<> lanes(Fn& fn, std::size_t count, std::size_t affinity_group = 0) {
    lane_completion completion(count);
    std::unique_ptr<std::coroutine_handle<>[]> group_handles;
    std::unique_ptr<lane_group_seed[]> group_seeds;
    if (affinity_group >= 2 && count > 0 && executor::worker_count() > 1) {
        group_handles = std::make_unique<std::coroutine_handle<>[]>(count);
        group_seeds = std::make_unique<lane_group_seed[]>((count + affinity_group - 1) / affinity_group);
    }
    co_await start_lanes<Fn>{fn, count, completion, affinity_group, group_handles, group_seeds};
    if (auto failure = completion.failure()) co_await failure_await{*failure};
}

} // namespace detail

[[nodiscard]] inline auto fail(error failure) noexcept {
    return detail::failure_await{failure};
}

// Wait for the whole protocol, including cancellation and frame cleanup.
// A blocked worker yields native execution capacity to an elastic substitute.
template<detail::unipar_async_op Task>
[[nodiscard]] result<typename std::remove_cvref_t<Task>::value_type> run(Task&& task) {
    using Value = typename std::remove_cvref_t<Task>::value_type;
    detail::pin_guard pinned;
    detail::run_completion<Value> completion;
    detail::observe_run(std::forward<Task>(task), &completion).submit();
    completion.latch.wait();
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try { return std::move(*completion.output); }
    catch (...) { return error{fault_kind::exception}; }
#else
    return std::move(*completion.output);
#endif
}

namespace detail {

template<class Op, class T>
auto unpack_join(result<T> outcome) {
    if constexpr (unipar_async_op<Op> || std::is_void_v<T>) {
        return outcome;
    } else {
        return std::move(outcome).value();
    }
}

template<class Op, class T>
using joined_value = decltype(unpack_join<Op>(std::declval<result<T>>()));

template<class... Ops, class... T>
flow<std::tuple<joined_value<Ops, T>...>> join_values(std::tuple<flow<T>...> tasks) {
    auto values = co_await join(std::move(tasks));
    co_return std::apply([](auto&&... entry) {
        return std::tuple{unpack_join<Ops>(std::move(entry))...};
    }, std::move(values));
}

// Work-stealing-cooperative CPU awaitable:
// - On a unipar worker, flushes any private LIFO coroutine into the shard's
//   stealable SPMC queue, wakes an idle peer if siblings are waiting, and
//   executes `work_()` directly inline in registers (zero suspension, zero
//   cross-core payload transfer).
// - When awaited from a foreign non-worker thread, publishes a `task_node` to
//   the unipar pool and resumes on completion.
template<class Fn>
class compute_await : task_node {
    using value_type = std::decay_t<std::invoke_result_t<Fn&>>;
    struct unit {};
    using storage = std::conditional_t<std::is_void_v<value_type>, unit, value_type>;

    Fn work_;
    std::optional<storage> value_;
    std::coroutine_handle<> continuation_{};
    flow_state* state_ = nullptr;
    std::optional<unsigned> origin_worker_{};
    bool inline_failed_ = false;

    static void run_step(task_node* raw) noexcept {
        auto& self = *static_cast<compute_await*>(raw);
        const auto origin = self.origin_worker_;
        auto continuation = self.continuation_;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            if constexpr (std::is_void_v<value_type>) {
                std::invoke(self.work_);
                self.value_.emplace(unit{});
            } else {
                self.value_.emplace(std::invoke(self.work_));
            }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            continuation = self.state_->reject(error{fault_kind::exception});
        }
#endif
        if (continuation == std::noop_coroutine()) return;
        if (origin) executor::post_on(*origin, continuation);
        else executor::post_local_or_global(continuation);
    }

public:
    explicit compute_await(Fn work) : task_node{&run_step, nullptr}, work_(std::move(work)) {}

    bool await_ready() noexcept {
        if (!executor::prepare_inline_compute()) return false;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            if constexpr (std::is_void_v<value_type>) {
                std::invoke(work_);
                value_.emplace(unit{});
            } else {
                value_.emplace(std::invoke(work_));
            }
            return true;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            inline_failed_ = true;
            return false;
        }
#endif
    }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) {
        if (inline_failed_) {
            return handle.promise().reject(error{fault_kind::exception});
        }
        continuation_ = handle;
        state_ = &handle.promise();
        origin_worker_ = executor::current_worker();
        executor::post_task(*this, true);
        return std::noop_coroutine();
    }

    auto await_resume() {
        if constexpr (!std::is_void_v<value_type>) return std::move(*value_);
    }
};

} // namespace detail

namespace co {

template<class Fn>
[[nodiscard]] auto compute(Fn&& work) {
    return detail::compute_await<std::decay_t<Fn>>(std::forward<Fn>(work));
}

template<class... Ops>
[[nodiscard]] auto all(Ops&&... ops) {
    return detail::join_values<Ops...>(std::tuple{detail::as_flow(std::forward<Ops>(ops))...});
}

template<class Fn>
[[nodiscard]] flow<> lanes(Fn&& fn, std::size_t count, std::size_t affinity_group = 0) {
    return detail::lanes(fn, count, affinity_group);
}

} // namespace co

template<class... Ops>
[[nodiscard]] auto all(Ops&&... ops) {
    return run(co::all(std::forward<Ops>(ops)...)).value();
}

} // namespace unipar

// include/unipar/io.hpp


#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>

namespace unipar::io {

// Borrows a socket handle for native non-blocking stream I/O. The descriptor
// and caller buffer must remain valid until the operation completes.
struct socket_ref {
    native_handle handle;
};

namespace impl {

template<class Value, bool Capture>
class io_awaiter {
    detail::io_waiter waiter_{};
    detail::clock::duration budget_ = detail::clock::duration::max();
    bool eager_done_ = false;

public:
    io_awaiter(native_handle fd, std::byte* buf1, std::size_t len1,
               std::byte* buf2, std::size_t len2, std::uint8_t flags,
               detail::clock::duration budget) noexcept
        : budget_(budget) {
        waiter_.fd = fd;
        waiter_.buf1 = buf1;
        waiter_.len1 = len1;
        waiter_.buf2 = buf2;
        waiter_.len2 = len2;
        waiter_.flags = flags;
    }

    io_awaiter(const io_awaiter&) = delete;
    io_awaiter(io_awaiter&&) = default;

    void inherit_deadline_ns(std::int64_t deadline_ns) noexcept {
        waiter_.deadline_ns = std::min(waiter_.deadline_ns, deadline_ns);
    }

    bool await_ready() noexcept {
        if (budget_ != detail::clock::duration::max()) {
            waiter_.deadline_ns = std::min(waiter_.deadline_ns, detail::deadline_after_ns(budget_));
        }
        if (waiter_.len1 == 0 && !(waiter_.flags & detail::io_flag_has_phase2)) {
            if (detail::deadline_elapsed_ns(waiter_.deadline_ns)) {
                waiter_.flags |= detail::io_flag_failed;
                waiter_.fault = fault_kind::timed_out;
                waiter_.native_err = 0;
                if constexpr (!Capture) {
                    eager_done_ = true;
                    return false;
                }
            }
            return true;
        }
        const auto status = detail::io_try_transfer(waiter_);
        if (status == detail::io_try_status::completed) {
            return true;
        }
        if (status == detail::io_try_status::failed) {
            eager_done_ = true;
            return Capture;
        }
        return false;
    }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
            waiter_.deadline_ns = std::min(waiter_.deadline_ns, handle.promise().deadline_ns);
        }
        if (eager_done_) {
            if constexpr (Capture) {
                return handle;
            } else {
                return handle.promise().reject(error{waiter_.fault, waiter_.native_err});
            }
        }
        if (detail::deadline_elapsed_ns(waiter_.deadline_ns)) {
            waiter_.flags |= detail::io_flag_failed;
            waiter_.fault = fault_kind::timed_out;
            waiter_.native_err = 0;
            if constexpr (Capture) return handle;
            else return handle.promise().reject(error{fault_kind::timed_out});
        }
        waiter_.continuation = handle;
        if constexpr (!Capture) {
            waiter_.reject_target = &handle.promise();
        }
        if (!detail::io_submit_waiter(waiter_)) {
            if constexpr (Capture) return handle;
            else return handle.promise().reject(error{waiter_.fault, waiter_.native_err});
        }
        return std::noop_coroutine();
    }

    auto await_resume() noexcept {
        if constexpr (Capture) {
            if (waiter_.flags & detail::io_flag_failed) {
                return result<Value>{error{waiter_.fault, waiter_.native_err}};
            }
            if constexpr (std::is_void_v<Value>) return result<>{};
            else return result<Value>::success(waiter_.transferred);
        } else {
            if constexpr (!std::is_void_v<Value>) return waiter_.transferred;
        }
    }
};

template<bool Capture>
class timer_awaiter {
    detail::timer_waiter waiter_{};

public:
    explicit timer_awaiter(std::int64_t when_ns) noexcept {
        waiter_.when_ns = when_ns;
    }

    timer_awaiter(const timer_awaiter&) = delete;
    timer_awaiter(timer_awaiter&&) = default;

    bool await_ready() const noexcept { return false; }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        waiter_.continuation = handle;
        bool deadline_wins = false;
        if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
            auto& state = handle.promise();
            if (state.deadline_ns < waiter_.when_ns) {
                waiter_.when_ns = state.deadline_ns;
                deadline_wins = true;
                if constexpr (!Capture) waiter_.reject_target = &state;
            }
        }
        if (waiter_.when_ns <= detail::now_ns()) {
            if (deadline_wins) {
                if constexpr (Capture) {
                    waiter_.when_ns = -1; // mark timed_out for Capture resume
                    return handle;
                } else {
                    return waiter_.reject_target->reject(error{fault_kind::timed_out});
                }
            }
            waiter_.when_ns = 0;
            return handle;
        }
        if constexpr (Capture) {
            if (deadline_wins) waiter_.when_ns = -waiter_.when_ns; // encode deadline flag
        }
        if (!detail::io_submit_timer(waiter_)) {
            if constexpr (Capture) {
                waiter_.when_ns = -2;
                return handle;
            } else if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
                return handle.promise().reject(error{fault_kind::resource_exhausted});
            } else {
                return handle;
            }
        }
        return std::noop_coroutine();
    }

    auto await_resume() const noexcept {
        if constexpr (Capture) {
            if (waiter_.when_ns == -1) return result<>{error{fault_kind::timed_out}};
            if (waiter_.when_ns == -2) return result<>{error{fault_kind::resource_exhausted}};
            return result<>{};
        }
    }
};

} // namespace impl

// Zero-allocation value-type async stream operation descriptor.
// Directly `co_await`-ing or wrapping with `unipar::attempt(...)` runs the
// speculative user-space loop and shard poller in the caller's coroutine frame
// without allocating a child `flow<T>` frame; implicit conversion to `flow<T>`
// preserves full composability when stored or returned.
template<class Value>
class [[nodiscard]] op {
    native_handle fd_{};
    std::byte* buf1_ = nullptr;
    std::size_t len1_ = 0;
    std::byte* buf2_ = nullptr;
    std::size_t len2_ = 0;
    std::uint8_t flags_ = 0;
    detail::clock::duration budget_ = detail::clock::duration::max();

public:
    using value_type = Value;
    static constexpr bool is_suspending = true;
    static constexpr bool is_unipar_async_op = true;

    op(native_handle fd, std::byte* buf1, std::size_t len1,
       std::byte* buf2, std::size_t len2, std::uint8_t flags,
       detail::clock::duration budget = detail::clock::duration::max()) noexcept
        : fd_(fd), buf1_(buf1), len1_(len1), buf2_(buf2), len2_(len2),
          flags_(flags), budget_(budget) {}

    template<class Rep, class Period>
    [[nodiscard]] op timeout(std::chrono::duration<Rep, Period> wait) && noexcept {
        budget_ = std::min(budget_, std::chrono::duration_cast<detail::clock::duration>(wait));
        return *this;
    }

    template<class Rep, class Period>
    [[nodiscard]] op timeout(std::chrono::duration<Rep, Period> wait) const& noexcept {
        auto copy = *this;
        copy.budget_ = std::min(copy.budget_, std::chrono::duration_cast<detail::clock::duration>(wait));
        return copy;
    }

    [[nodiscard]] auto operator co_await() const noexcept {
        return impl::io_awaiter<Value, false>(fd_, buf1_, len1_, buf2_, len2_, flags_, budget_);
    }

    [[nodiscard]] auto make_capturing_awaiter() const noexcept {
        return impl::io_awaiter<Value, true>(fd_, buf1_, len1_, buf2_, len2_, flags_, budget_);
    }

    operator flow<Value>() const {
        auto self = *this;
        if constexpr (std::is_void_v<Value>) {
            co_await self;
        } else {
            co_return co_await self;
        }
    }
};

[[nodiscard]] inline op<std::size_t> read(native_handle fd, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(fd, bytes.data(), bytes.size(), nullptr, 0, 0);
}

[[nodiscard]] inline op<std::size_t> read_exact(native_handle fd, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(fd, bytes.data(), bytes.size(), nullptr, 0, detail::io_flag_exact);
}

[[nodiscard]] inline op<std::size_t> write(native_handle fd, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(fd, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write);
}

[[nodiscard]] inline op<std::size_t> write_all(native_handle fd, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(fd, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_exact);
}

[[nodiscard]] inline op<std::size_t> read(socket_ref socket, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, bytes.data(), bytes.size(),
                           nullptr, 0, detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> read_exact(socket_ref socket, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, bytes.data(), bytes.size(),
                           nullptr, 0, detail::io_flag_exact | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> write(socket_ref socket, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> write_all(socket_ref socket, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_exact | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<void> write_then_read(socket_ref socket, std::span<const std::byte> outgoing,
                                              std::span<std::byte> incoming) noexcept {
    return op<void>(socket.handle,
                    const_cast<std::byte*>(outgoing.data()), outgoing.size(),
                    incoming.data(), incoming.size(),
                    detail::io_flag_write | detail::io_flag_exact |
                    detail::io_flag_has_phase2 | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<void> read_then_write(socket_ref socket, std::span<std::byte> incoming,
                                              std::span<const std::byte> outgoing) noexcept {
    return op<void>(socket.handle,
                    incoming.data(), incoming.size(),
                    const_cast<std::byte*>(outgoing.data()), outgoing.size(),
                    detail::io_flag_exact | detail::io_flag_has_phase2 |
                    detail::io_flag_phase2_write | detail::io_flag_known_socket);
}

[[nodiscard]] inline flow<> sleep_until(detail::clock::time_point when) {
    co_await impl::timer_awaiter<false>(detail::time_point_to_ns(when));
}

template<class Rep, class Period>
[[nodiscard]] flow<> sleep_for(std::chrono::duration<Rep, Period> time) {
    co_await impl::timer_awaiter<false>(
        detail::deadline_after_ns(std::chrono::duration_cast<detail::clock::duration>(time)));
}

[[nodiscard]] inline const char* backend() noexcept {
    return detail::io_backend_name();
}

} // namespace unipar::io



namespace unipar::co {

// Direct capturing forms reuse the calling coroutine frame with zero allocation.
[[nodiscard]] inline auto write_then_read(io::socket_ref socket, std::span<const std::byte> outgoing,
                                          std::span<std::byte> incoming) noexcept {
    return io::write_then_read(socket, outgoing, incoming).make_capturing_awaiter();
}

[[nodiscard]] inline auto read_then_write(io::socket_ref socket, std::span<std::byte> incoming,
                                          std::span<const std::byte> outgoing) noexcept {
    return io::read_then_write(socket, incoming, outgoing).make_capturing_awaiter();
}

[[nodiscard]] inline auto sleep_until(detail::clock::time_point when) noexcept {
    return io::impl::timer_awaiter<false>(detail::time_point_to_ns(when));
}

template<class Rep, class Period>
[[nodiscard]] auto sleep_for(std::chrono::duration<Rep, Period> delay) noexcept {
    return io::impl::timer_awaiter<false>(
        detail::deadline_after_ns(std::chrono::duration_cast<detail::clock::duration>(delay)));
}

} // namespace unipar::co

// include/unipar/process.hpp


#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace unipar {

// Specialize only for trivially copyable records whose members are all
// address independent and whose representation is valid in the same binary.
template<class T>
inline constexpr bool enable_shm_type = false;

template<class T>
concept shm_safe = !std::is_reference_v<T> && !std::is_pointer_v<T> &&
    std::is_trivially_copyable_v<std::remove_cv_t<T>> &&
    (std::is_arithmetic_v<std::remove_cv_t<T>> || std::is_enum_v<std::remove_cv_t<T>> ||
     enable_shm_type<std::remove_cv_t<T>>);

template<shm_safe T> class shm_buffer;

// A shared region identity and element bounds, with no process-local pointer.
// The originating buffer must outlive every use of the descriptor.
template<shm_safe T>
class shm_span {
    detail::shm_name name_{};
    std::size_t offset_ = 0;
    std::size_t count_ = 0;

    shm_span(detail::shm_name name, std::size_t offset, std::size_t count) noexcept
        : name_(name), offset_(offset), count_(count) {}
    template<shm_safe U> friend class shm_buffer;
    template<shm_safe U> friend class shm_span;

public:
    shm_span() = default;
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] T* data() const {
        if (name_[0] == '\0') return nullptr;
        return static_cast<T*>(detail::resolve_region(name_, offset_ * sizeof(T), count_ * sizeof(T)));
    }
    [[nodiscard]] std::span<T> local() const { return {data(), count_}; }
    [[nodiscard]] shm_span<const T> as_const() const noexcept { return {name_, offset_, count_}; }
    [[nodiscard]] shm_span subspan(std::size_t offset, std::size_t count) const noexcept {
        if (offset > count_ || count > count_ - offset) std::terminate();
        return {name_, offset_ + offset, count};
    }
};

template<shm_safe T>
inline constexpr bool enable_shm_type<shm_span<T>> = true;

// Move-only ownership of an OS shared mapping. Call create() to observe
// allocation failure. The buffer is zero-initialized by the operating system.
template<shm_safe T>
class shm_buffer {
    std::unique_ptr<detail::shared_region> region_;
    std::size_t count_ = 0;

    void reset() noexcept {
        if (!region_) return;
        detail::unregister_local_region(region_->name);
        region_.reset();
    }

public:
    shm_buffer(const shm_buffer&) = delete;
    shm_buffer& operator=(const shm_buffer&) = delete;
    shm_buffer(shm_buffer&& other) noexcept
        : region_(std::move(other.region_)), count_(std::exchange(other.count_, 0)) {}
    shm_buffer& operator=(shm_buffer&& other) noexcept {
        if (this == &other) return *this;
        reset();
        region_ = std::move(other.region_);
        count_ = std::exchange(other.count_, 0);
        return *this;
    }
    ~shm_buffer() { reset(); }

    [[nodiscard]] static result<shm_buffer> create(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            return error{fault_kind::resource_exhausted};
        }
        auto region = std::make_unique<detail::shared_region>();
        if (!region->create(std::max<std::size_t>(1, count * sizeof(T)))) {
            return error{fault_kind::resource_exhausted};
        }
        detail::register_local_region(region->name, region.get());
        return shm_buffer(std::move(region), count);
    }

    [[nodiscard]] std::span<T> local() noexcept {
        return {region_ ? static_cast<T*>(region_->data()) : nullptr, count_};
    }
    [[nodiscard]] shm_span<T> span() const noexcept {
        if (!region_) return {};
        return {region_->name, 0, count_};
    }

private:
    explicit shm_buffer(std::unique_ptr<detail::shared_region> region, std::size_t count) noexcept
        : region_(std::move(region)), count_(count) {}
};

namespace detail {

template<auto Fn>
inline constexpr char kernel_identity = 0;

template<class>
struct kernel_signature;

template<class Out, class In>
struct kernel_signature<Out(*)(In)> {
    using input = std::remove_cv_t<In>;
    using output = Out;
};

template<class Out, class In>
struct kernel_signature<Out(*)(In) noexcept> : kernel_signature<Out(*)(In)> {};

template<auto Fn>
struct kernel_layout {
    using input = typename kernel_signature<decltype(Fn)>::input;
    using output = typename kernel_signature<decltype(Fn)>::output;
    using wire_output = std::conditional_t<std::is_void_v<output>, std::byte, output>;
    static_assert(shm_safe<input>);
    static_assert(shm_safe<wire_output>);

    struct slot {
        std::array<std::byte, sizeof(input)> in;
        std::array<std::byte, sizeof(wire_output)> out;
    };
    static constexpr std::size_t capacity = std::clamp<std::size_t>(16384 / sizeof(slot), 1, 64);
    static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);

    std::uint32_t end;
    alignas(std::atomic_ref<std::uint32_t>::required_alignment) std::uint32_t completed;
    std::array<slot, capacity> work;
};

template<auto Fn>
bool register_kernel(const char* name) {
    using layout = kernel_layout<Fn>;
    register_kernel_entry(kernel_entry{
        name,
        &kernel_identity<Fn>,
        sizeof(layout),
        [](void* memory) {
            auto& wire = *static_cast<layout*>(memory);
            auto progress = std::atomic_ref(wire.completed);
            const auto first = progress.load(std::memory_order_acquire);
            const auto limit = wire.end;
            if (first > limit || limit > layout::capacity) std::terminate();
            for (auto i = first; i < limit; ++i) {
                auto& slot = wire.work[i];
                auto input = std::bit_cast<typename layout::input>(slot.in);
                if constexpr (std::is_void_v<typename layout::output>) {
                    std::invoke(Fn, input);
                } else {
                    const auto output = std::invoke(Fn, input);
                    std::memcpy(slot.out.data(), &output, sizeof(output));
                }
                progress.store(i + 1, std::memory_order_release);
            }
        }
    });
    return true;
}

template<auto Fn>
class isolated_pool {
    using layout = kernel_layout<Fn>;
    using In = typename layout::input;
    using Out = typename layout::output;

    struct lane {
        std::mutex mutex;
        shared_region region;
        worker_process process;
    };

    std::vector<std::unique_ptr<lane>> lanes_;
    const char* name_ = nullptr;

public:
    isolated_pool() {
        if (const auto* entry = find_kernel_by_identity(&kernel_identity<Fn>)) {
            name_ = entry->name;
        }
        const auto count = executor::worker_count();
        lanes_.reserve(count);
        for (unsigned i = 0; i < count; ++i) lanes_.push_back(std::make_unique<lane>());
    }

    static isolated_pool& instance() {
        static isolated_pool pool;
        return pool;
    }

    result<Out> run(std::size_t index, const In& input) {
        auto& lane = *lanes_[index % lanes_.size()];
        std::lock_guard lock(lane.mutex);
        result<Out> output(error{fault_kind::resource_exhausted});
        const auto bytes = std::as_bytes(std::span{&input, std::size_t{1}});
        dispatch(lane, bytes, 'w', [&](std::size_t, result<Out> value) { output = std::move(value); });
        return output;
    }

    template<class Input, class Emit>
    void collect(std::size_t count, Input input, Emit emit) {
        const auto active = std::min(count, lanes_.size());
        parallel_for_chunks(active, 1, [&](unsigned, std::size_t first, std::size_t last) {
            for (auto index = first; index < last; ++index) {
                collect_lane(index, count, input, emit);
            }
        });
    }

private:
    template<class Input, class Emit>
    void collect_lane(std::size_t index, std::size_t count, const Input& input, const Emit& emit) {
        auto& lane = *lanes_[index];
        const auto stride = lanes_.size();
        std::array<std::byte, layout::capacity * sizeof(In)> inputs{};
        std::array<std::optional<result<Out>>, layout::capacity> outputs{};
        while (index < count) {
            const auto length = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
            for (std::size_t i = 0; i < length; ++i) {
                // Range dereference may execute user code and reenter this pool.
                const In& value = input(index + i * stride);
                std::memcpy(inputs.data() + i * sizeof(In), &value, sizeof(In));
            }
            {
                std::lock_guard lock(lane.mutex);
                // 'B' executes the full batch and drops transient worker mappings
                // in a single IPC round-trip.
                dispatch(lane, std::span<const std::byte>(inputs.data(), length * sizeof(In)), 'B',
                         [&](std::size_t i, result<Out> value) { outputs[i].emplace(std::move(value)); });
            }
            for (std::size_t i = 0; i < length; ++i) {
                emit(index + i * stride, std::move(*outputs[i]));
                outputs[i].reset();
            }
            index += length * stride;
        }
    }

    template<class Emit>
    void dispatch(lane& lane, std::span<const std::byte> input, char command, Emit emit) {
        const auto length = static_cast<std::uint32_t>(input.size() / sizeof(In));
        if (!name_ || (!lane.region.data() && !lane.region.create(sizeof(layout)))) {
            for (std::size_t i = 0; i < length; ++i) emit(i, error{fault_kind::resource_exhausted});
            return;
        }
        auto& wire = *static_cast<layout*>(lane.region.data());
        for (std::size_t i = 0; i < length; ++i) {
            std::memcpy(wire.work[i].in.data(), input.data() + i * sizeof(In), sizeof(In));
        }
        wire.end = length;
        auto progress = std::atomic_ref(wire.completed);
        std::uint32_t next = 0;
        while (next < length) {
            if (!lane.process.running() && !lane.process.spawn(name_, lane.region.name)) {
                for (; next < length; ++next) emit(next, error{fault_kind::resource_exhausted});
                return;
            }
            progress.store(next, std::memory_order_release);
            const bool acknowledged = lane.process.exchange(command);
            if (!acknowledged) lane.process.reset();
            const auto completed = progress.load(std::memory_order_acquire);
            if (completed < next || completed > length || (acknowledged && completed != length)) {
                lane.process.reset();
                for (; next < length; ++next) emit(next, error{fault_kind::worker_crashed});
                return;
            }
            for (; next < completed; ++next) {
                if constexpr (std::is_void_v<Out>) emit(next, result<Out>{});
                else emit(next, result<Out>::success(std::bit_cast<Out>(wire.work[next].out)));
            }
            if (next < length) {
                emit(next++, error{fault_kind::worker_crashed});
            }
            if (!lane.process.running()) (void)lane.process.spawn(name_, lane.region.name);
        }
    }
};

} // namespace detail

// Call at the start of main() and return the supplied code in worker mode.
[[nodiscard]] inline std::optional<int> worker_main(int argc, char** argv) {
    return detail::run_worker_main(argc, argv);
}

#define UNIPAR_DETAIL_CAT_IMPL(a, b) a##b
#define UNIPAR_DETAIL_CAT(a, b) UNIPAR_DETAIL_CAT_IMPL(a, b)
#define UNIPAR_ISOLATED_KERNEL(fn) \
    [[maybe_unused]] static const bool UNIPAR_DETAIL_CAT(unipar_kernel_, __COUNTER__) = \
        ::unipar::detail::register_kernel<&fn>(#fn)

} // namespace unipar

// include/unipar/pipeline.hpp


#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <exception>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace unipar {

// A single read's buffer owns its bytes, including when collected directly.
class byte_buffer {
    std::unique_ptr<std::byte[]> bytes_;
    std::size_t size_;

public:
    explicit byte_buffer(std::size_t capacity)
        : bytes_(std::make_unique_for_overwrite<std::byte[]>(capacity)), size_(capacity) {}
    std::size_t size() const noexcept { return size_; }
    std::byte* data() const noexcept { return bytes_.get(); }
    std::span<std::byte> writable() noexcept { return {data(), size_}; }
    void truncate(std::size_t count) noexcept { size_ = count; }
    operator std::span<const std::byte>() const noexcept { return {data(), size_}; }
};

namespace detail {

struct square_fn {
    template<class T>
    constexpr T operator()(T value) const noexcept { return value * value; }
};

template<class T>
struct greater_than_fn {
    T limit;

    template<class U>
    constexpr bool operator()(U value) const noexcept { return value > limit; }
};

template<class Fn> inline constexpr bool is_square_fn = std::is_same_v<Fn, square_fn>;
template<class Fn, class T> inline constexpr bool is_gt_fn = false;
template<class U, class T> inline constexpr bool is_gt_fn<greater_than_fn<U>, T> = std::is_same_v<U, T>;

struct sync_stage { static constexpr bool is_suspending = false; };
struct map_tag : sync_stage {};
struct filter_tag : sync_stage {};
template<class Fn> struct map_stage : map_tag { Fn fn; };
template<class Fn> struct filter_stage : filter_tag { Fn fn; };
template<class Fn> struct async_map_stage {
    static constexpr bool is_suspending = true;
    Fn fn;
};
template<class S> inline constexpr bool is_async_map = false;
template<class Fn> inline constexpr bool is_async_map<async_map_stage<Fn>> = true;
template<class S> inline constexpr bool is_filter_stage = std::derived_from<S, filter_tag>;

template<class S, class T> inline constexpr bool vector_stage = false;
template<class Fn, class T> inline constexpr bool vector_stage<map_stage<Fn>, T> = is_square_fn<Fn>;
template<class Fn, class T> inline constexpr bool vector_stage<filter_stage<Fn>, T> = is_gt_fn<Fn, T>;

struct read_stage {
    static constexpr bool is_suspending = true;
    std::size_t bytes;
};
struct skip_errors_stage : sync_stage {};
struct timeout_stage : sync_stage { clock::duration budget; };

template<auto Fn>
struct isolated_stage : sync_stage {
    static constexpr auto kernel = Fn;
};
template<class> inline constexpr bool is_isolated = false;
template<auto Fn> inline constexpr bool is_isolated<isolated_stage<Fn>> = true;

template<class Stage, class Input> struct project { using type = Input; };
template<class Fn, class Input>
struct project<map_stage<Fn>, Input> { using type = std::invoke_result_t<const Fn&, Input>; };
template<class Fn, class Input>
struct project<async_map_stage<Fn>, Input> {
    using type = typename std::remove_cvref_t<std::invoke_result_t<const Fn&, Input>>::value_type;
    static_assert(!std::is_void_v<type>, "an asynchronous map must produce an element");
};
template<class Input>
struct project<read_stage, Input> { using type = byte_buffer; };
template<auto Fn, class Input>
struct project<isolated_stage<Fn>, Input> {
    using type = result<typename kernel_layout<Fn>::output>;
};

template<class Input, class... Stage> struct projection { using type = Input; };
template<class Input, class First, class... Rest>
struct projection<Input, First, Rest...> : projection<
    typename project<First, Input>::type, Rest...> {};

template<class Input, class Tuple, std::size_t Index>
struct prefix_projection;
template<class Input, class... S>
struct prefix_projection<Input, std::tuple<S...>, 0> { using type = Input; };
template<class Input, class First, class... Rest, std::size_t Index> requires (Index > 0)
struct prefix_projection<Input, std::tuple<First, Rest...>, Index>
    : prefix_projection<typename project<First, Input>::type, std::tuple<Rest...>, Index - 1> {};

template<class T>
struct pipe_item {
    using storage = std::conditional_t<std::is_lvalue_reference_v<T>, T, std::remove_reference_t<T>>;
    storage value;
    decltype(auto) consume() { return std::forward<T>(value); }
};

template<class T>
auto hold_item(T&& value) {
    return pipe_item<T>{std::forward<T>(value)};
}

template<class R>
concept indexed = std::ranges::random_access_range<R> && std::ranges::sized_range<R>;

// Check whether the stage immediately consuming `read_stage`'s output can accept
// a borrowed `std::span<const std::byte>` without requiring an owning `byte_buffer`.
template<class Tuple, std::size_t NextIdx, std::size_t EndIdx>
consteval bool can_borrow_read_span() {
    if constexpr (NextIdx >= EndIdx) {
        return false; // Terminal directly collects or reduces `byte_buffer`.
    } else {
        using NextStage = std::tuple_element_t<NextIdx, Tuple>;
        if constexpr (std::same_as<NextStage, skip_errors_stage> ||
                      std::same_as<NextStage, timeout_stage>) {
            return can_borrow_read_span<Tuple, NextIdx + 1, EndIdx>();
        } else if constexpr (std::derived_from<NextStage, map_tag> ||
                             std::derived_from<NextStage, filter_tag>) {
            using Fn = decltype(NextStage::fn);
            return std::invocable<const Fn&, std::span<const std::byte>>;
        } else {
            return false;
        }
    }
}

} // namespace detail

inline constexpr detail::square_fn square{};
template<class T>
constexpr auto greater_than(T value) noexcept { return detail::greater_than_fn<T>{value}; }

// A lazy expression owning its stages and owning or borrowing the source view.
// Dotted methods and adaptor objects construct the same specialization.
template<class R, class... Stages>
class pipe_chain {
    R range_;
    std::tuple<Stages...> stages_;

    template<class, class...> friend class pipe_chain;

    static constexpr std::size_t end = sizeof...(Stages);
    static constexpr std::size_t reads = (std::size_t{0} + ... +
                                         std::size_t(std::same_as<Stages, detail::read_stage>));
    static constexpr bool has_async_map = (detail::is_async_map<Stages> || ...);
    static constexpr bool has_filter = (detail::is_filter_stage<Stages> || ...);
    static constexpr std::size_t isolated_stages = (std::size_t{0} + ... +
                                                    std::size_t(detail::is_isolated<Stages>));
    static constexpr bool suspends = (Stages::is_suspending || ...);
    static constexpr bool ignores_errors = (std::same_as<Stages, detail::skip_errors_stage> || ...);
    using input_type = std::ranges::range_reference_t<R>;
    using output = typename detail::projection<input_type, Stages...>::type;
    using element = std::remove_cvref_t<output>;

    template<class Tag, std::size_t... I>
    static consteval std::size_t index_of(std::index_sequence<I...>) {
        std::size_t index = end;
        ((std::same_as<Stages, Tag> ? static_cast<void>(index = I) : void()), ...);
        return index;
    }

    static constexpr std::size_t read_index = index_of<detail::read_stage>(std::index_sequence_for<Stages...>{});

    static_assert(reads <= 1);
    static_assert(isolated_stages <= 1 && !(suspends && isolated_stages));

    template<class Stage>
    auto append(Stage stage) && {
        return pipe_chain<R, Stages..., Stage>(
            std::move(range_), std::tuple_cat(std::move(stages_), std::tuple{std::move(stage)}));
    }

    template<std::size_t I, std::size_t Stop, class V, class Emit>
    void apply(V&& value, const Emit& emit, std::size_t index) const {
        if constexpr (I == Stop) {
            std::invoke(emit, std::forward<V>(value));
        } else {
            const auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                apply<I + 1, Stop>(std::invoke(stage.fn, std::forward<V>(value)), emit, index);
            } else if constexpr (std::derived_from<S, detail::filter_tag>) {
                if (std::invoke(stage.fn, value)) apply<I + 1, Stop>(std::forward<V>(value), emit, index);
            } else if constexpr (detail::is_isolated<S>) {
                auto outcome = detail::isolated_pool<S::kernel>::instance().run(index, value);
                apply<I + 1, Stop>(std::move(outcome), emit, index);
            } else {
                apply<I + 1, Stop>(std::forward<V>(value), emit, index);
            }
        }
    }

    template<class Emit>
    void scan(const Emit& emit) {
        std::size_t index = 0;
        for (auto&& value : range_) {
            apply<0, end>(std::forward<decltype(value)>(value), emit, index++);
        }
    }

    template<class Emit>
    void scan_indexed(std::size_t first, std::size_t last, const Emit& emit) {
        auto start = std::ranges::begin(range_);
        for (auto i = first; i < last; ++i) {
            apply<0, end>(start[static_cast<std::ranges::range_difference_t<R>>(i)], emit, i);
        }
    }

    template<class Acc, class Modify>
    auto total(Acc initial, const Modify& modify) {
        if constexpr (suspends) {
            const auto count = size();
            const auto active = std::min(count, detail::default_io_window());
            auto terms = std::make_unique<Acc[]>(active);
            auto failure = async_scan(0, count, active,
                [&](std::size_t lane, std::size_t, auto&& value) {
                    std::invoke(modify, terms[lane], std::forward<decltype(value)>(value));
                });
            for (std::size_t i = 0; i < active; ++i) initial = std::move(initial) + std::move(terms[i]);
            return async_result(std::move(initial), failure);
        } else if constexpr (detail::indexed<R>) {
            const auto count = size();
            const auto grain = detail::default_grain_size();
            if (count == 0) return initial;
            if (count <= grain || detail::executor::worker_count() <= 1) {
                scan_indexed(0, count, [&](auto&& value) {
                    std::invoke(modify, initial, std::forward<decltype(value)>(value));
                });
                return initial;
            }
            const auto max_slots = detail::executor::worker_count();
            if constexpr (std::is_arithmetic_v<Acc>) {
                std::vector<Acc> partials(max_slots, Acc{});
                detail::parallel_for_chunks(count, grain, [&](unsigned slot, std::size_t first, std::size_t last) {
                    Acc local{};
                    scan_indexed(first, last, [&](auto&& value) {
                        std::invoke(modify, local, std::forward<decltype(value)>(value));
                    });
                    partials[slot] += local;
                });
                for (auto& p : partials) initial += p;
                return initial;
            } else {
                // Non-arithmetic `+` (such as std::string concatenation) preserves
                // deterministic index order across static contiguous partitions.
                std::vector<Acc> partials(max_slots);
                detail::parallel_static_chunks(count, grain, [&](unsigned slot, std::size_t first, std::size_t last) {
                    Acc local{};
                    scan_indexed(first, last, [&](auto&& value) {
                        std::invoke(modify, local, std::forward<decltype(value)>(value));
                    });
                    partials[slot] = std::move(local);
                });
                for (auto& p : partials) initial = std::move(initial) + std::move(p);
                return initial;
            }
        } else {
            scan([&](auto&& value) {
                std::invoke(modify, initial, std::forward<decltype(value)>(value));
            });
            return initial;
        }
    }

    detail::clock::duration budget() const noexcept {
        auto wait = detail::clock::duration::max();
        std::apply([&](const auto&... stage) {
            ([&] {
                if constexpr (std::same_as<std::remove_cvref_t<decltype(stage)>, detail::timeout_stage>) {
                    wait = std::min(wait, stage.budget);
                }
            }(), ...);
        }, stages_);
        return wait;
    }

    std::size_t size() {
        static_assert(detail::indexed<R>, "async and isolated pipelines require a sized random access range");
        return static_cast<std::size_t>(std::ranges::size(range_));
    }

    template<std::size_t First>
    static consteval std::size_t next_suspending() {
        constexpr std::array flags{Stages::is_suspending...};
        for (auto i = First; i < end; ++i) if (flags[i]) return i;
        return end;
    }

    template<std::size_t First, class Item, class Emit>
    flow<> async_apply(Item item, const Emit& emit, std::size_t index,
                       detail::clock::duration wait) const {
        constexpr auto stop = next_suspending<First>();
        if constexpr (stop == end) {
            apply<First, end>(item.consume(), emit, index);
        } else if constexpr (stop == read_index) {
            std::optional<native_handle> fd;
            apply<First, stop>(item.consume(),
                [&](auto&& value) { fd.emplace(static_cast<native_handle>(value)); }, index);
            if (fd) {
                byte_buffer buffer(std::get<stop>(stages_).bytes);
                const auto count = co_await io::read(*fd, buffer.writable()).timeout(wait);
                buffer.truncate(count);
                co_await async_apply<stop + 1>(detail::hold_item(std::move(buffer)), emit, index, wait);
            }
        } else {
            using projected = typename detail::prefix_projection<input_type,
                std::tuple<Stages...>, stop>::type;
            std::optional<detail::pipe_item<projected>> input;
            apply<First, stop>(item.consume(), [&](auto&& value) {
                input.emplace(detail::pipe_item<projected>{std::forward<decltype(value)>(value)});
            }, index);
            if (input) {
                auto mapped = co_await std::invoke(std::get<stop>(stages_).fn, input->consume()).timeout(wait);
                co_await async_apply<stop + 1>(detail::hold_item(std::move(mapped)), emit, index, wait);
            }
        }
        co_return;
    }

    template<class Emit>
    std::optional<error> async_scan(std::size_t first, std::size_t count, std::size_t active,
                                    const Emit& emit) {
        if (!active) return std::nullopt;
        struct failure_record {
            std::size_t index;
            error value;
        };
        std::atomic<std::size_t> next{0};
        std::atomic<bool> has_error{false};
        std::mutex failure_mutex;
        std::optional<failure_record> earliest;
        auto start = std::ranges::begin(range_);
        const auto wait = budget();

        auto lane = [&](std::size_t lane_index) -> flow<> {
            constexpr bool borrow_scratch = !has_async_map && (reads == 1) &&
                detail::can_borrow_read_span<std::tuple<Stages...>, read_index + 1, end>();
            std::unique_ptr<std::byte[]> scratch;
            std::size_t scratch_cap = 0;
            if constexpr (borrow_scratch) {
                scratch_cap = std::get<read_index>(stages_).bytes;
                scratch = std::make_unique_for_overwrite<std::byte[]>(scratch_cap);
            }

            for (;;) {
                const auto offset = next.fetch_add(1, std::memory_order_relaxed);
                if (offset >= count) break;
                const auto i = first + offset;
                const auto position = static_cast<std::ranges::range_difference_t<R>>(i);
                auto forward = [&](auto&& value) {
                    std::invoke(emit, lane_index, i, std::forward<decltype(value)>(value));
                };
                std::optional<error> failure_for_item;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
                try {
#else
                {
#endif
                    if constexpr (has_async_map) {
                        auto outcome = co_await attempt(async_apply<0>(
                            detail::hold_item(start[position]), forward, i, wait));
                        if (!outcome) failure_for_item = outcome.error();
                    } else if constexpr (borrow_scratch) {
                        std::optional<native_handle> fd;
                        apply<0, read_index>(start[position],
                            [&](auto&& value) { fd.emplace(static_cast<native_handle>(value)); }, i);
                        if (!fd) continue;
                        auto outcome = co_await attempt(
                            io::read(*fd, std::span<std::byte>(scratch.get(), scratch_cap)).timeout(wait));
                        if (outcome) {
                            apply<read_index + 1, end>(
                                std::span<const std::byte>(scratch.get(), outcome.value()), forward, i);
                        } else {
                            failure_for_item = outcome.error();
                        }
                    } else {
                        std::optional<native_handle> fd;
                        apply<0, read_index>(start[position],
                            [&](auto&& value) { fd.emplace(static_cast<native_handle>(value)); }, i);
                        if (!fd) continue;
                        byte_buffer buffer(std::get<read_index>(stages_).bytes);
                        auto outcome = co_await attempt(io::read(*fd, buffer.writable()).timeout(wait));
                        if (outcome) {
                            buffer.truncate(outcome.value());
                            apply<read_index + 1, end>(std::move(buffer), forward, i);
                        } else {
                            failure_for_item = outcome.error();
                        }
                    }
                }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
                catch (...) {
                    failure_for_item = error{fault_kind::exception};
                }
#endif
                if constexpr (!ignores_errors) {
                    if (failure_for_item) {
                        std::lock_guard lock(failure_mutex);
                        if (!earliest || i < earliest->index) {
                            earliest = failure_record{i, *failure_for_item};
                            has_error.store(true, std::memory_order_release);
                        }
                    }
                }
            }
        };
        auto outcome = run(detail::lanes(lane, active));
        if (!outcome) return outcome.error();
        if (has_error.load(std::memory_order_acquire) && earliest) return earliest->value;
        return std::nullopt;
    }

    template<class T>
    static auto async_result(T value, std::optional<error> failure) {
        if constexpr (ignores_errors) return value;
        else {
            if (failure) return result<T>(*failure);
            return result<T>::success(std::move(value));
        }
    }

    element vector_chunk_sum(const element* data, std::size_t n) const noexcept {
        if constexpr (sizeof...(Stages) == 0) {
            if constexpr (std::same_as<element, float>) return detail::simd_sum_f32(data, n);
            else return detail::simd_sum_f64(data, n);
        } else if constexpr (sizeof...(Stages) == 1) {
            using S0 = std::tuple_element_t<0, std::tuple<Stages...>>;
            if constexpr (std::derived_from<S0, detail::map_tag>) {
                if constexpr (std::same_as<element, float>) return detail::simd_square_sum_f32(data, n);
                else return detail::simd_square_sum_f64(data, n);
            } else {
                const auto lim = std::get<0>(stages_).fn.limit;
                if constexpr (std::same_as<element, float>) return detail::simd_gt_sum_f32(data, n, lim);
                else return detail::simd_gt_sum_f64(data, n, lim);
            }
        } else if constexpr (sizeof...(Stages) == 2) {
            using S0 = std::tuple_element_t<0, std::tuple<Stages...>>;
            using S1 = std::tuple_element_t<1, std::tuple<Stages...>>;
            if constexpr (std::derived_from<S0, detail::map_tag> &&
                          std::derived_from<S1, detail::filter_tag>) {
                const auto lim = std::get<1>(stages_).fn.limit;
                if constexpr (std::same_as<element, float>) return detail::simd_square_gt_sum_f32(data, n, lim);
                else return detail::simd_square_gt_sum_f64(data, n, lim);
            }
        }
        // Fallback fused loop with 4-way unrolling for arbitrary stage permutations
        element acc0{}, acc1{}, acc2{}, acc3{};
        std::size_t i = 0;
        for (; i + 4 <= n; i += 4) {
            apply<0, end>(data[i],     [&](element x) { acc0 += x; }, i);
            apply<0, end>(data[i + 1], [&](element x) { acc1 += x; }, i + 1);
            apply<0, end>(data[i + 2], [&](element x) { acc2 += x; }, i + 2);
            apply<0, end>(data[i + 3], [&](element x) { acc3 += x; }, i + 3);
        }
        element res = (acc0 + acc1) + (acc2 + acc3);
        for (; i < n; ++i) apply<0, end>(data[i], [&](element x) { res += x; }, i);
        return res;
    }

    template<std::size_t I, class View>
    auto make_view(View view) && {
        if constexpr (I == end) {
            return view;
        } else {
            auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                return std::move(*this).template make_view<I + 1>(
                    std::views::transform(std::move(view), std::move(stage.fn)));
            } else if constexpr (std::derived_from<S, detail::filter_tag>) {
                return std::move(*this).template make_view<I + 1>(
                    std::views::filter(std::move(view), std::move(stage.fn)));
            } else {
                return std::move(*this).template make_view<I + 1>(std::move(view));
            }
        }
    }

public:
    static constexpr bool is_suspending = suspends;

    explicit pipe_chain(R range, std::tuple<Stages...> stages = {})
        : range_(std::move(range)), stages_(std::move(stages)) {}

    template<class Fn> auto map(Fn fn) && {
        using value = std::invoke_result_t<const Fn&, output>;
        if constexpr (detail::unipar_async_op<value>) {
            return std::move(*this).append(detail::async_map_stage<Fn>{std::move(fn)});
        } else {
            return std::move(*this).append(detail::map_stage<Fn>{{}, std::move(fn)});
        }
    }

    template<class Fn> auto filter(Fn fn) && {
        return std::move(*this).append(detail::filter_stage<Fn>{{}, std::move(fn)});
    }

    auto read(std::size_t bytes) && {
        return std::move(*this).append(detail::read_stage{bytes});
    }

    template<class Rep, class Period>
    auto timeout(std::chrono::duration<Rep, Period> wait) && {
        return std::move(*this).append(detail::timeout_stage{
            {}, std::chrono::duration_cast<detail::clock::duration>(wait)});
    }

    auto ignore_errors() && { return std::move(*this).append(detail::skip_errors_stage{}); }

    template<auto Fn>
    auto isolated() && {
        return std::move(*this).append(detail::isolated_stage<Fn>{});
    }

    auto as_view() && requires (!is_suspending && isolated_stages == 0) {
        return std::move(*this).template make_view<0>(std::move(range_));
    }

    [[nodiscard]] auto sum() {
        if constexpr (std::ranges::contiguous_range<R> && std::ranges::sized_range<R> &&
                      (std::same_as<element, float> || std::same_as<element, double>) &&
                      std::same_as<element, std::remove_cvref_t<input_type>> &&
                      (detail::vector_stage<Stages, element> && ...)) {
            const auto* data = std::ranges::data(range_);
            const auto count = size();
            if (count == 0) return element{};
            const auto grain = detail::default_grain_size();
            if (count <= grain || detail::executor::worker_count() <= 1) {
                return vector_chunk_sum(data, count);
            }
            std::vector<element> partials(detail::executor::worker_count(), element{});
            detail::parallel_for_chunks(count, grain, [&](unsigned slot, std::size_t first, std::size_t last) {
                partials[slot] += vector_chunk_sum(data + first, last - first);
            });
            element out{};
            for (auto p : partials) out += p;
            return out;
        } else {
            return total(element{}, [](auto& part, auto&& value) {
                part += std::forward<decltype(value)>(value);
            });
        }
    }

    [[nodiscard]] auto count() {
        return total(std::size_t{}, [](auto& part, auto&&) { ++part; });
    }

    template<class Acc, class Fn>
    [[nodiscard]] auto reduce(Acc initial, Fn fn) {
        auto fold = [&](auto&& value) {
            initial = std::invoke(fn, std::move(initial), std::forward<decltype(value)>(value));
        };
        if constexpr (suspends) {
            static_assert(!reads || !(std::is_reference_v<output> || std::is_pointer_v<element> ||
                                      std::ranges::view<element>),
                          "ordered async terminals require owning packet projections");
            const auto n = size();
            const auto width = std::min(n, detail::default_io_window());
            auto entries = std::make_unique<std::optional<element>[]>(width);
            for (std::size_t first = 0; first < n; first += width) {
                const auto count = std::min(width, n - first);
                auto failure = async_scan(first, count, count,
                    [&](std::size_t, std::size_t i, auto&& value) {
                        entries[i - first].emplace(std::forward<decltype(value)>(value));
                    });
                if constexpr (!ignores_errors) {
                    if (failure) return async_result(std::move(initial), failure);
                }
                for (std::size_t i = 0; i < count; ++i) {
                    if (entries[i]) fold(std::move(*entries[i]));
                    entries[i].reset();
                }
            }
            return async_result(std::move(initial), std::nullopt);
        } else {
            scan(fold);
            return initial;
        }
    }

    [[nodiscard]] auto collect() {
        std::vector<element> output;
        if constexpr (suspends) {
            return reduce(std::move(output), [](auto values, auto&& value) {
                values.push_back(std::forward<decltype(value)>(value));
                return values;
            });
        } else if constexpr (isolated_stages != 0 && sizeof...(Stages) == 1) {
            const auto n = size();
            output.resize(n, error{fault_kind::resource_exhausted});
            if (n == 0) return output;
            using stage = std::tuple_element_t<0, std::tuple<Stages...>>;
            auto start = std::ranges::begin(range_);
            detail::isolated_pool<stage::kernel>::instance().collect(n,
                [&](std::size_t i) -> decltype(auto) {
                    return start[static_cast<std::ranges::range_difference_t<R>>(i)];
                },
                [&](std::size_t i, element value) { output[i] = std::move(value); });
            return output;
        } else if constexpr (detail::indexed<R> && !has_filter && isolated_stages == 0 &&
                             std::is_default_constructible_v<element>) {
            const auto n = size();
            const auto grain = detail::default_grain_size();
            if (n <= grain || detail::executor::worker_count() <= 1) {
                output.reserve(n);
                scan_indexed(0, n, [&](auto&& value) { output.emplace_back(std::forward<decltype(value)>(value)); });
                return output;
            }
            output.resize(n);
            auto start = std::ranges::begin(range_);
            detail::parallel_for_chunks(n, grain, [&](unsigned, std::size_t first, std::size_t last) {
                for (auto i = first; i < last; ++i) {
                    apply<0, end>(start[static_cast<std::ranges::range_difference_t<R>>(i)],
                                  [&](auto&& v) { output[i] = std::forward<decltype(v)>(v); }, i);
                }
            });
            return output;
        } else {
            if constexpr (std::ranges::sized_range<R>) output.reserve(std::ranges::size(range_));
            scan([&](auto&& value) { output.emplace_back(std::forward<decltype(value)>(value)); });
            return output;
        }
    }

    template<class Fn>
    auto for_each(Fn fn) {
        if constexpr (suspends) {
            const auto n = size();
            auto failure = async_scan(0, n, std::min(n, detail::default_io_window()),
                [&](std::size_t, std::size_t, auto&& value) {
                    std::invoke(fn, std::forward<decltype(value)>(value));
                });
            if constexpr (!ignores_errors) {
                if (failure) return result<>(*failure);
                return result<>{};
            }
        } else if constexpr (detail::indexed<R>) {
            const auto n = size();
            // Unlike trivial float arithmetic, `for_each` shard bodies carry
            // arbitrary user work; split down to fine steals (`1` shard) once
            // `n > 1` and workers > 1, while honoring explicit `min_grain` if smaller.
            const auto grain = std::min<std::size_t>(detail::default_grain_size(),
                                                     std::max<std::size_t>(1, n / (detail::executor::worker_count() * 4u)));
            detail::parallel_for_chunks(n, grain, [&](unsigned, std::size_t first, std::size_t last) {
                scan_indexed(first, last, std::as_const(fn));
            });
        } else {
            scan(fn);
        }
    }
};

namespace detail {

struct par_adaptor {
    template<std::ranges::viewable_range R>
    auto operator()(R&& range) const {
        auto source = std::views::all(std::forward<R>(range));
        return pipe_chain<decltype(source)>(std::move(source));
    }

    template<std::ranges::viewable_range R>
    friend auto operator|(R&& range, par_adaptor op) { return op(std::forward<R>(range)); }
};

template<class Op>
struct pipe_adaptor {
    Op operation;

    template<class Value>
        requires std::invocable<Op, Value>
    friend decltype(auto) operator|(Value&& value, pipe_adaptor adaptor) {
        return std::invoke(std::move(adaptor.operation), std::forward<Value>(value));
    }
};

template<class Op>
pipe_adaptor(Op) -> pipe_adaptor<Op>;

} // namespace detail

inline constexpr detail::par_adaptor par{};

template<class R, class... Stages, class Adaptor>
    requires requires(pipe_chain<R, Stages...>&& chain, Adaptor&& adaptor) {
        std::invoke(std::forward<Adaptor>(adaptor), std::move(chain).as_view());
    }
auto operator|(pipe_chain<R, Stages...>&& chain, Adaptor&& adaptor) {
    return std::invoke(std::forward<Adaptor>(adaptor), std::move(chain).as_view());
}

template<class Fn> auto map(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return std::move(chain).map(std::move(fn));
    }};
}

template<class Fn> auto filter(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return std::move(chain).filter(std::move(fn));
    }};
}

inline auto read(std::size_t bytes) {
    return detail::pipe_adaptor{[bytes](auto&& chain) { return std::move(chain).read(bytes); }};
}

template<class Rep, class Period>
auto timeout(std::chrono::duration<Rep, Period> wait) {
    return detail::pipe_adaptor{[wait](auto&& operation) {
        return std::move(operation).timeout(wait);
    }};
}

inline auto ignore_errors() {
    return detail::pipe_adaptor{[](auto&& chain) { return std::move(chain).ignore_errors(); }};
}

template<auto Fn> auto isolated() {
    return detail::pipe_adaptor{[](auto&& chain) { return std::move(chain).template isolated<Fn>(); }};
}

inline auto sum() { return detail::pipe_adaptor{[](auto&& chain) { return chain.sum(); }}; }
inline auto count() { return detail::pipe_adaptor{[](auto&& chain) { return chain.count(); }}; }
inline auto collect() { return detail::pipe_adaptor{[](auto&& chain) { return chain.collect(); }}; }

template<class Acc, class Fn> auto reduce(Acc acc, Fn fn) {
    return detail::pipe_adaptor{[acc = std::move(acc), fn = std::move(fn)](auto&& chain) mutable {
        return chain.reduce(std::move(acc), std::move(fn));
    }};
}

template<class Fn> auto for_each(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return chain.for_each(std::move(fn));
    }};
}

template<class T> requires (std::same_as<T, float> || std::same_as<T, double>)
[[nodiscard]] T dot(std::span<const T> first, std::span<const T> second) {
    if (first.size() != second.size()) std::terminate();
    const auto n = first.size();
    if (n == 0) return T{};
    const auto grain = detail::default_grain_size();
    auto eval = [&](std::size_t low, std::size_t high) noexcept -> T {
        if (low == high) return T{};
        if constexpr (std::same_as<T, float>) {
            return detail::simd_dot_f32(first.data() + low, second.data() + low, high - low);
        } else {
            return detail::simd_dot_f64(first.data() + low, second.data() + low, high - low);
        }
    };
    if (n <= grain || detail::executor::worker_count() <= 1) return eval(0, n);
    std::vector<T> partials(detail::executor::worker_count(), T{});
    detail::parallel_for_chunks(n, grain, [&](unsigned slot, std::size_t low, std::size_t high) {
        partials[slot] += eval(low, high);
    });
    T out{};
    for (auto p : partials) out += p;
    return out;
}

} // namespace unipar

// src/slab.cpp

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define UNIPAR_DETAIL_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace unipar::detail {
namespace {

class frame_slab_arena {
    static constexpr std::size_t block_size = 65536;
    static constexpr std::array<std::size_t, 7> sizes{64, 96, 128, 192, 320, 576, 1088};

    struct slot {
        slot* next;
    };

    struct alignas(64) block {
        std::atomic<slot*> remote{nullptr};
        std::atomic<std::uint64_t> owning_cache{0};
        block* next = nullptr;
        block* next_owned = nullptr;
        slot* local = nullptr;
        std::size_t used = sizeof(block);
    };
    static_assert(sizeof(block) == 64);

    std::mutex mutex_;
    block* blocks_ = nullptr;
    std::array<block*, sizes.size()> available_{};

    inline static std::atomic<std::uint64_t> next_cache_id_{1};

    struct thread_cache {
        const std::uint64_t id = next_cache_id_.fetch_add(1, std::memory_order_relaxed);
        frame_slab_arena* owner = nullptr;
        std::array<block*, sizes.size()> blocks{};

        ~thread_cache() { retire(); }

        void retire() noexcept {
            if (!owner) return;
            std::lock_guard lock(owner->mutex_);
            for (std::size_t i = 0; i < blocks.size(); ++i) {
                while (auto* b = blocks[i]) {
                    blocks[i] = b->next_owned;
                    b->owning_cache.store(0, std::memory_order_relaxed);
                    b->next_owned = owner->available_[i];
                    owner->available_[i] = b;
                }
            }
            owner = nullptr;
        }
    };

    static thread_cache& local_cache() noexcept {
        thread_local thread_cache cache;
        return cache;
    }

    static constexpr std::size_t size_class(std::size_t size) noexcept {
        if (size <= 64) return 0;
        if (size <= 96) return 1;
        if (size <= 128) return 2;
        if (size <= 192) return 3;
        if (size <= 320) return 4;
        if (size <= 576) return 5;
        if (size <= 1088) return 6;
        return sizes.size();
    }

    block* acquire_block(std::size_t index) {
        std::lock_guard lock(mutex_);
        if (auto* b = available_[index]) {
            available_[index] = b->next_owned;
            return b;
        }
        auto* b = ::new (::operator new(block_size, std::align_val_t(block_size))) block;
        b->next = blocks_;
        blocks_ = b;
        return b;
    }

    static slot* take_from(block& b, std::size_t slot_bytes) noexcept {
        if (auto* item = b.local) {
            b.local = item->next;
            return item;
        }
        if (b.remote.load(std::memory_order_relaxed) != nullptr) {
            b.local = b.remote.exchange(nullptr, std::memory_order_acquire);
            if (auto* item = b.local) {
                b.local = item->next;
                return item;
            }
        }
        if (b.used + slot_bytes > block_size) return nullptr;
        auto* item = reinterpret_cast<slot*>(reinterpret_cast<std::byte*>(&b) + b.used);
        b.used += slot_bytes;
        return item;
    }

public:
    ~frame_slab_arena() {
        while (auto* b = blocks_) {
            blocks_ = b->next;
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
            __asan_unpoison_memory_region(b, block_size);
#endif
            b->~block();
            ::operator delete(b, std::align_val_t(block_size));
        }
    }

    static frame_slab_arena& instance() {
        static frame_slab_arena arena;
        return arena;
    }

    static void retire_local() noexcept { local_cache().retire(); }

    void* allocate(std::size_t size) {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            return ::operator new(size, std::align_val_t(16));
        }
        const auto slot_bytes = sizes[index];
        auto& local = local_cache();
        local.owner = this;
        auto*& first = local.blocks[index];
        auto* link = &first;
        slot* item = nullptr;
        while (*link) {
            if ((item = take_from(**link, slot_bytes))) break;
            link = &(*link)->next_owned;
        }
        if (!item) {
            do {
                auto* b = acquire_block(index);
                b->owning_cache.store(local.id, std::memory_order_relaxed);
                b->next_owned = first;
                first = b;
                item = take_from(*b, slot_bytes);
            } while (!item);
        } else if (link != &first) {
            auto* b = *link;
            *link = b->next_owned;
            b->next_owned = first;
            first = b;
        }
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
        __asan_unpoison_memory_region(item, slot_bytes);
#endif
        return item;
    }

    static void release(void* address, std::size_t size) noexcept {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            ::operator delete(address, std::align_val_t(16));
            return;
        }
        auto* b = reinterpret_cast<block*>(
            reinterpret_cast<std::uintptr_t>(address) & ~std::uintptr_t(block_size - 1));
        auto* item = ::new (address) slot;
#if defined(__SANITIZE_ADDRESS__) || defined(UNIPAR_DETAIL_ASAN)
        __asan_poison_memory_region(reinterpret_cast<std::byte*>(address) + sizeof(slot),
                                    sizes[index] - sizeof(slot));
#endif
        if (b->owning_cache.load(std::memory_order_relaxed) == local_cache().id) {
            item->next = b->local;
            b->local = item;
            return;
        }
        auto* head = b->remote.load(std::memory_order_relaxed);
        do {
            item->next = head;
        } while (!b->remote.compare_exchange_weak(
            head, item, std::memory_order_release, std::memory_order_relaxed));
    }
};

} // namespace

UNIPAR_API void* slab_allocate(std::size_t size) {
    return frame_slab_arena::instance().allocate(size);
}

UNIPAR_API void slab_release(void* address, std::size_t size) noexcept {
    frame_slab_arena::release(address, size);
}

UNIPAR_API void slab_retire_thread_cache() noexcept {
    frame_slab_arena::retire_local();
}

} // namespace unipar::detail

// src/simd.cpp

#ifndef HWY_COMPILE_ONLY_STATIC
#define HWY_COMPILE_ONLY_STATIC 1
#endif
#include <hwy/highway.h>

#include <cstddef>

HWY_BEFORE_NAMESPACE();
namespace unipar::detail::hwy_kernels {

namespace hn = hwy::HWY_NAMESPACE;

template<class T, class VectorBody, class ScalarBody>
HWY_ATTR T reduce_4way(std::size_t n, const VectorBody& vec_fn, const ScalarBody& scalar_fn) noexcept {
    const hn::ScalableTag<T> d;
    const std::size_t lanes = hn::Lanes(d);
    auto a0 = hn::Zero(d);
    auto a1 = hn::Zero(d);
    auto a2 = hn::Zero(d);
    auto a3 = hn::Zero(d);
    std::size_t i = 0;
    for (; n - i >= 4 * lanes; i += 4 * lanes) {
        a0 = vec_fn(d, a0, i);
        a1 = vec_fn(d, a1, i + lanes);
        a2 = vec_fn(d, a2, i + 2 * lanes);
        a3 = vec_fn(d, a3, i + 3 * lanes);
    }
    a0 = hn::Add(hn::Add(a0, a1), hn::Add(a2, a3));
    for (; n - i >= lanes; i += lanes) {
        a0 = vec_fn(d, a0, i);
    }
    T total = hn::ReduceSum(d, a0);
    for (; i < n; ++i) {
        total += scalar_fn(i);
    }
    return total;
}

template<class T>
HWY_ATTR T sum_impl(const T* data, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            return hn::Add(acc, hn::LoadU(d, data + idx));
        },
        [&](std::size_t idx) { return data[idx]; });
}

template<class T>
HWY_ATTR T dot_impl(const T* a, const T* b, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            return hn::MulAdd(hn::LoadU(d, a + idx), hn::LoadU(d, b + idx), acc);
        },
        [&](std::size_t idx) { return a[idx] * b[idx]; });
}

template<class T>
HWY_ATTR T square_sum_impl(const T* data, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            return hn::MulAdd(v, v, acc);
        },
        [&](std::size_t idx) { return data[idx] * data[idx]; });
}

template<class T>
HWY_ATTR T gt_sum_impl(const T* data, std::size_t n, T limit) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            const auto mask = hn::Gt(v, hn::Set(d, limit));
            return hn::Add(acc, hn::IfThenElseZero(mask, v));
        },
        [&](std::size_t idx) { return data[idx] > limit ? data[idx] : T{0}; });
}

template<class T>
HWY_ATTR T square_gt_sum_impl(const T* data, std::size_t n, T limit) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            const auto sq = hn::Mul(v, v);
            const auto mask = hn::Gt(sq, hn::Set(d, limit));
            return hn::Add(acc, hn::IfThenElseZero(mask, sq));
        },
        [&](std::size_t idx) {
            const T sq = data[idx] * data[idx];
            return sq > limit ? sq : T{0};
        });
}

} // namespace unipar::detail::hwy_kernels
HWY_AFTER_NAMESPACE();

namespace unipar {

UNIPAR_API const char* simd_target() noexcept {
    return hwy::TargetName(HWY_TARGET);
}

namespace detail {

UNIPAR_API float simd_sum_f32(const float* data, std::size_t n) noexcept {
    return hwy_kernels::sum_impl<float>(data, n);
}

UNIPAR_API double simd_sum_f64(const double* data, std::size_t n) noexcept {
    return hwy_kernels::sum_impl<double>(data, n);
}

UNIPAR_API float simd_dot_f32(const float* a, const float* b, std::size_t n) noexcept {
    return hwy_kernels::dot_impl<float>(a, b, n);
}

UNIPAR_API double simd_dot_f64(const double* a, const double* b, std::size_t n) noexcept {
    return hwy_kernels::dot_impl<double>(a, b, n);
}

UNIPAR_API float simd_square_sum_f32(const float* data, std::size_t n) noexcept {
    return hwy_kernels::square_sum_impl<float>(data, n);
}

UNIPAR_API double simd_square_sum_f64(const double* data, std::size_t n) noexcept {
    return hwy_kernels::square_sum_impl<double>(data, n);
}

UNIPAR_API float simd_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept {
    return hwy_kernels::gt_sum_impl<float>(data, n, limit);
}

UNIPAR_API double simd_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept {
    return hwy_kernels::gt_sum_impl<double>(data, n, limit);
}

UNIPAR_API float simd_square_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept {
    return hwy_kernels::square_gt_sum_impl<float>(data, n, limit);
}

UNIPAR_API double simd_square_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept {
    return hwy_kernels::square_gt_sum_impl<double>(data, n, limit);
}

} // namespace detail
} // namespace unipar

// src/poller.cpp

// src/internal.hpp


#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace unipar::detail {

class shard_poller {
public:
    virtual ~shard_poller() = default;

    virtual bool submit_io(io_waiter& waiter, bool on_owner_shard) noexcept = 0;
    virtual bool submit_timer(timer_waiter& waiter, bool on_owner_shard) noexcept = 0;

    // True only when newly submitted cross-thread waiters sit in lock-free inboxes.
    [[nodiscard]] virtual bool has_inbox_work() const noexcept = 0;

    // True when inboxes or active waiters/timers exist.
    [[nodiscard]] virtual bool has_any_work() const noexcept = 0;

    // True when at least one descriptor is currently armed in the OS kernel poller.
    [[nodiscard]] virtual bool has_kernel_work() const noexcept = 0;

    // Lock-free earliest timer deadline (`no_deadline_ns` if empty).
    [[nodiscard]] virtual std::int64_t next_timer_deadline_ns() const noexcept = 0;

    // Fast user-space timer expiration without kernel syscalls (safe from any worker).
    virtual unsigned sweep_timers(unsigned shard_index) noexcept = 0;

    // Generation-aligned speculative user-space I/O sweep; promotes twice-aged
    // waiters to the OS multiplexer when `allow_kernel_promote` is true.
    virtual unsigned sweep_user_space(unsigned shard_index, bool allow_kernel_promote) noexcept = 0;

    // Full kernel multiplexer + timer expiration poll.
    virtual bool poll(unsigned shard_index, bool block, std::int64_t max_block_ns) noexcept = 0;

    virtual void wake() noexcept = 0;
};

[[nodiscard]] UNIPAR_API std::unique_ptr<shard_poller> make_shard_poller();

UNIPAR_API void scheduler_publish_ready(unsigned shard_index, std::coroutine_handle<> handle,
                                      bool urgent = false) noexcept;

[[nodiscard]] UNIPAR_API bool scheduler_shard_has_runnable(unsigned shard_index) noexcept;

[[nodiscard]] UNIPAR_API shard_poller* scheduler_poller_for(std::uintptr_t affinity_key) noexcept;

} // namespace unipar::detail

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#else
#include <cerrno>
#include <climits>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define UNIPAR_POLLER_KQUEUE 1
#include <sys/event.h>
#elif defined(__linux__)
#define UNIPAR_POLLER_EPOLL 1
#include <sys/epoll.h>
#include <sys/eventfd.h>
#else
#define UNIPAR_POLLER_POLL 1
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>
#include <vector>

namespace unipar::detail {

UNIPAR_API std::int64_t now_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               clock::now().time_since_epoch())
        .count();
}

UNIPAR_API const char* io_backend_name() noexcept {
#if defined(_WIN32)
    return "IOCP";
#elif defined(UNIPAR_POLLER_KQUEUE)
    return "kqueue";
#elif defined(UNIPAR_POLLER_EPOLL)
    return "epoll";
#else
    return "poll";
#endif
}

namespace {

#if !defined(_WIN32)
struct nosigpipe_cache {
    std::array<std::atomic<std::uint64_t>, 1024> bits{};

    bool ensure(int fd) noexcept {
#if defined(SO_NOSIGPIPE) && !defined(MSG_NOSIGNAL)
        if (fd < 0) return false;
        const auto ufd = static_cast<unsigned>(fd);
        if (ufd < 65536u) {
            auto& word = bits[ufd >> 6];
            const std::uint64_t mask = std::uint64_t{1} << (ufd & 63u);
            if (word.load(std::memory_order_relaxed) & mask) return true;
            int one = 1;
            if (::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0) {
                word.fetch_or(mask, std::memory_order_relaxed);
                return true;
            }
            return errno != ENOTSOCK;
        }
        int one = 1;
        return ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0 || errno != ENOTSOCK;
#else
        (void)fd;
        return true;
#endif
    }

    void invalidate(int fd) noexcept {
#if defined(SO_NOSIGPIPE) && !defined(MSG_NOSIGNAL)
        if (fd >= 0 && fd < 65536) {
            bits[static_cast<unsigned>(fd) >> 6].fetch_and(
                ~(std::uint64_t{1} << (static_cast<unsigned>(fd) & 63u)),
                std::memory_order_relaxed);
        }
#else
        (void)fd;
#endif
    }
};

inline nosigpipe_cache& sigpipe_guard() noexcept {
    static nosigpipe_cache cache;
    return cache;
}

inline ssize_t posix_nonblocking_step(io_waiter& waiter, std::byte* ptr, std::size_t len, bool is_write) noexcept {
    const int fd = waiter.fd;
    const std::size_t clamped = std::min<std::size_t>(len, 0x7ffff000u);

    if (!(waiter.flags & io_flag_non_socket)) {
        if (is_write && !sigpipe_guard().ensure(fd)) {
            waiter.flags |= io_flag_non_socket;
        } else {
            ssize_t n;
            do {
                if (!is_write) {
                    n = ::recv(fd, ptr, clamped, MSG_DONTWAIT);
                } else {
                    int send_flags = MSG_DONTWAIT;
#if defined(MSG_NOSIGNAL)
                    send_flags |= MSG_NOSIGNAL;
#endif
                    n = ::send(fd, ptr, clamped, send_flags);
                }
            } while (n < 0 && errno == EINTR);

            if (n >= 0) {
                waiter.flags |= io_flag_known_socket;
                return n;
            }
            const int err = errno;
            if (err != ENOTSOCK) {
                waiter.flags |= io_flag_known_socket;
                return -err;
            }
            waiter.flags |= io_flag_non_socket;
        }
    }

    ssize_t n;
    do {
        n = is_write ? ::write(fd, ptr, clamped) : ::read(fd, ptr, clamped);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -errno : n;
}
#endif

class unified_timer_heap {
    struct entry {
        std::int64_t when_ns;
        std::uintptr_t tagged;
    };

    std::vector<entry> heap_;

    static void update_index(std::uintptr_t tagged, std::size_t idx) noexcept {
        if ((tagged & 1u) == 0u) {
            reinterpret_cast<io_waiter*>(tagged)->timer_idx = idx;
        }
    }

    void sift_up(std::size_t idx) noexcept {
        auto item = heap_[idx];
        while (idx > 0) {
            const std::size_t parent = (idx - 1) >> 2;
            if (heap_[parent].when_ns <= item.when_ns) break;
            heap_[idx] = heap_[parent];
            update_index(heap_[idx].tagged, idx);
            idx = parent;
        }
        heap_[idx] = item;
        update_index(item.tagged, idx);
    }

    void sift_down(std::size_t idx) noexcept {
        const std::size_t n = heap_.size();
        auto item = heap_[idx];
        for (;;) {
            const std::size_t first_child = (idx << 2) + 1;
            if (first_child >= n) break;
            std::size_t smallest = first_child;
            const std::size_t limit = std::min(n, first_child + 4);
            for (std::size_t c = first_child + 1; c < limit; ++c) {
                if (heap_[c].when_ns < heap_[smallest].when_ns) smallest = c;
            }
            if (item.when_ns <= heap_[smallest].when_ns) break;
            heap_[idx] = heap_[smallest];
            update_index(heap_[idx].tagged, idx);
            idx = smallest;
        }
        heap_[idx] = item;
        update_index(item.tagged, idx);
    }

public:
    [[nodiscard]] bool empty() const noexcept { return heap_.empty(); }
    [[nodiscard]] std::int64_t next_deadline_ns() const noexcept {
        return heap_.empty() ? no_deadline_ns : heap_.front().when_ns;
    }

    void push_io(io_waiter& w) {
        const std::size_t idx = heap_.size();
        heap_.push_back(entry{w.deadline_ns, reinterpret_cast<std::uintptr_t>(&w)});
        sift_up(idx);
    }

    void push_timer(timer_waiter& t) {
        const std::size_t idx = heap_.size();
        heap_.push_back(entry{t.when_ns, reinterpret_cast<std::uintptr_t>(&t) | 1u});
        sift_up(idx);
    }

    void erase_io(io_waiter& w) noexcept {
        const std::size_t idx = w.timer_idx;
        if (idx >= heap_.size()) return;
        w.timer_idx = ~std::size_t{0};
        const std::size_t last = heap_.size() - 1;
        if (idx == last) {
            heap_.pop_back();
            return;
        }
        const auto moved = heap_[last];
        heap_.pop_back();
        heap_[idx] = moved;
        update_index(moved.tagged, idx);
        if (idx > 0 && heap_[idx].when_ns < heap_[(idx - 1) >> 2].when_ns) {
            sift_up(idx);
        } else {
            sift_down(idx);
        }
    }

    std::uintptr_t pop_expired(std::int64_t current_ns) noexcept {
        if (heap_.empty() || heap_.front().when_ns > current_ns) return 0;
        const auto top = heap_.front().tagged;
        if ((top & 1u) == 0u) {
            reinterpret_cast<io_waiter*>(top)->timer_idx = ~std::size_t{0};
        }
        const std::size_t last = heap_.size() - 1;
        if (last == 0) {
            heap_.pop_back();
        } else {
            heap_[0] = heap_[last];
            heap_.pop_back();
            sift_down(0);
        }
        return top;
    }
};

template<class Node>
void push_treiber(std::atomic<Node*>& head_atomic, Node& node) noexcept {
    Node* old_head = head_atomic.load(std::memory_order_relaxed);
    do {
        node.next = old_head;
    } while (!head_atomic.compare_exchange_weak(
        old_head, &node, std::memory_order_release, std::memory_order_relaxed));
}

template<class Node>
Node* drain_treiber_fifo(std::atomic<Node*>& head_atomic) noexcept {
    if (!head_atomic.load(std::memory_order_relaxed)) return nullptr;
    Node* raw = head_atomic.exchange(nullptr, std::memory_order_acquire);
    Node* ordered = nullptr;
    while (raw) {
        Node* cur = raw;
        raw = raw->next;
        cur->next = ordered;
        ordered = cur;
    }
    return ordered;
}

inline void complete_waiter_handle(unsigned shard_index, io_waiter& w, bool urgent = false) noexcept {
    std::coroutine_handle<> target = w.continuation;
    if ((w.flags & io_flag_failed) && w.reject_target) {
        target = w.reject_target->reject(error{w.fault, w.native_err});
    }
    if (target && target != std::noop_coroutine()) {
        scheduler_publish_ready(shard_index, target, urgent);
    }
}

inline void complete_timer_handle(unsigned shard_index, timer_waiter& t) noexcept {
    std::coroutine_handle<> target = t.reject_target
        ? t.reject_target->reject(error{fault_kind::timed_out})
        : t.continuation;
    if (target && target != std::noop_coroutine()) {
        scheduler_publish_ready(shard_index, target, true);
    }
}

#if !defined(_WIN32)
struct waiter_list {
    io_waiter* head = nullptr;
    io_waiter* tail = nullptr;

    [[nodiscard]] bool empty() const noexcept { return head == nullptr; }

    void push_back(io_waiter& w) noexcept {
        w.next = nullptr;
        w.prev = tail;
        if (tail) tail->next = &w;
        else head = &w;
        tail = &w;
    }

    io_waiter* pop_front() noexcept {
        io_waiter* w = head;
        if (!w) return nullptr;
        head = w->next;
        if (head) head->prev = nullptr;
        else tail = nullptr;
        w->next = nullptr;
        w->prev = nullptr;
        return w;
    }

    void remove(io_waiter& w) noexcept {
        if (w.prev) w.prev->next = w.next;
        else head = w.next;
        if (w.next) w.next->prev = w.prev;
        else tail = w.prev;
        w.next = nullptr;
        w.prev = nullptr;
    }
};

// `queued_dir` encoding:
// 0 = unlinked
// 1 = kernel-armed reader (`entry.readers`)
// 2 = kernel-armed writer (`entry.writers`)
// 3 = fresh user-space pending (`fresh_pending_` — stage 0: awaiting peer coroutine turn)
// 4 = aged user-space pending (`aged_pending_` — stage 1: ready for 1st retry)
// 5 = cold user-space pending (`cold_pending_` — stage 2: promotes to kernel if still blocked)
struct fd_entry {
    waiter_list readers{};
    waiter_list writers{};
#if defined(UNIPAR_POLLER_EPOLL)
    bool epoll_registered = false;
    std::uint32_t epoll_armed_mask = 0;
#elif defined(UNIPAR_POLLER_KQUEUE)
    bool kq_read_armed = false;
    bool kq_write_armed = false;
#endif
};

class posix_shard_poller final : public shard_poller {
    static constexpr std::uintptr_t wake_sentinel = ~std::uintptr_t{0};

    std::atomic<io_waiter*> io_inbox_{nullptr};
    std::atomic<timer_waiter*> timer_inbox_{nullptr};
    std::atomic<bool> sleeping_{false};
    std::atomic<bool> wake_signaled_{false};
    std::atomic<std::size_t> active_count_{0};
    std::atomic<std::size_t> user_pending_count_{0};
    std::atomic<std::size_t> kernel_armed_count_{0};
    std::atomic<std::int64_t> next_timer_ns_{no_deadline_ns};
    std::atomic_flag poll_lock_ = ATOMIC_FLAG_INIT;

    waiter_list fresh_pending_{};
    waiter_list aged_pending_{};
    waiter_list cold_pending_{};
    std::size_t fresh_count_ = 0;
    std::size_t aged_count_ = 0;
    std::size_t cold_count_ = 0;

    unified_timer_heap timers_;
    std::vector<fd_entry> fds_;
#if defined(UNIPAR_POLLER_KQUEUE)
    int kq_ = ::kqueue();
    std::vector<struct kevent> changes_;
#elif defined(UNIPAR_POLLER_EPOLL)
    int epfd_ = ::epoll_create1(EPOLL_CLOEXEC);
    int wake_fd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#else
    int wake_pipe_[2]{-1, -1};
    std::vector<int> active_fds_;
#endif

    void refresh_next_timer() noexcept {
        next_timer_ns_.store(timers_.next_deadline_ns(), std::memory_order_relaxed);
    }

    fd_entry& slot_for(int fd) {
        const auto idx = static_cast<std::size_t>(fd);
        if (idx >= fds_.size()) {
            fds_.resize(std::max<std::size_t>(idx + 1, fds_.empty() ? 256 : fds_.size() * 2));
        }
        return fds_[idx];
    }

#if defined(UNIPAR_POLLER_KQUEUE)
    void stage_kq_change(int fd, int16_t filter, uint16_t flags) {
        struct kevent ev{};
        EV_SET(&ev, static_cast<uintptr_t>(fd), filter, flags, 0, 0,
               reinterpret_cast<void*>(static_cast<std::uintptr_t>(fd)));
        changes_.push_back(ev);
    }

    void sync_arm(int fd, fd_entry& entry) {
        if (!entry.readers.empty() && !entry.kq_read_armed) {
            stage_kq_change(fd, EVFILT_READ, EV_ADD | EV_ONESHOT);
            entry.kq_read_armed = true;
        } else if (entry.readers.empty() && entry.kq_read_armed) {
            struct kevent del{};
            EV_SET(&del, static_cast<uintptr_t>(fd), EVFILT_READ, EV_DELETE, 0, 0, nullptr);
            (void)::kevent(kq_, &del, 1, nullptr, 0, nullptr);
            entry.kq_read_armed = false;
        }
        if (!entry.writers.empty() && !entry.kq_write_armed) {
            stage_kq_change(fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT);
            entry.kq_write_armed = true;
        } else if (entry.writers.empty() && entry.kq_write_armed) {
            struct kevent del{};
            EV_SET(&del, static_cast<uintptr_t>(fd), EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
            (void)::kevent(kq_, &del, 1, nullptr, 0, nullptr);
            entry.kq_write_armed = false;
        }
    }
#elif defined(UNIPAR_POLLER_EPOLL)
    bool sync_epoll(int fd, fd_entry& entry) noexcept {
        const std::uint32_t want =
            (!entry.readers.empty() ? EPOLLIN : 0u) |
            (!entry.writers.empty() ? EPOLLOUT : 0u);
        if (want == 0) {
            if (entry.epoll_registered && entry.epoll_armed_mask != 0) {
                epoll_event disarm{};
                disarm.events = EPOLLONESHOT;
                disarm.data.u64 = static_cast<std::uint64_t>(static_cast<unsigned>(fd));
                if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &disarm) != 0) {
                    entry.epoll_registered = false;
                }
                entry.epoll_armed_mask = 0;
            }
            return true;
        }
        if (entry.epoll_registered && entry.epoll_armed_mask == want) {
            return true;
        }
        epoll_event ev{};
        ev.events = EPOLLONESHOT | want;
        ev.data.u64 = static_cast<std::uint64_t>(static_cast<unsigned>(fd));
        if (entry.epoll_registered) {
            if (::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0) {
                entry.epoll_armed_mask = want;
                return true;
            }
            entry.epoll_registered = false;
            entry.epoll_armed_mask = 0;
            if (errno != ENOENT) return false;
        }
        if (::epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) == 0) {
            entry.epoll_registered = true;
            entry.epoll_armed_mask = want;
            return true;
        }
        if (errno == EEXIST && ::epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev) == 0) {
            entry.epoll_registered = true;
            entry.epoll_armed_mask = want;
            return true;
        }
        return false;
    }
#endif

    void enqueue_fresh_locked(unsigned shard_index, io_waiter& w) {
        if (w.fd < 0) {
            w.flags |= io_flag_failed;
            w.fault = fault_kind::io_error;
            w.native_err = EBADF;
            complete_waiter_handle(shard_index, w);
            return;
        }
        fresh_pending_.push_back(w);
        w.queued_dir = 3;
        ++fresh_count_;
        user_pending_count_.fetch_add(1, std::memory_order_relaxed);
        active_count_.fetch_add(1, std::memory_order_relaxed);
        if (w.deadline_ns != no_deadline_ns) {
            timers_.push_io(w);
            refresh_next_timer();
        }
    }

    void enqueue_timer_locked(timer_waiter& t) {
        timers_.push_timer(t);
        active_count_.fetch_add(1, std::memory_order_relaxed);
        refresh_next_timer();
    }

    void unlink_waiter(io_waiter& w) noexcept {
        if (w.timer_idx != ~std::size_t{0}) {
            timers_.erase_io(w);
            refresh_next_timer();
        }
        if (w.queued_dir == 3) {
            fresh_pending_.remove(w);
            w.queued_dir = 0;
            --fresh_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        if (w.queued_dir == 4) {
            aged_pending_.remove(w);
            w.queued_dir = 0;
            --aged_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        if (w.queued_dir == 5) {
            cold_pending_.remove(w);
            w.queued_dir = 0;
            --cold_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        if (w.queued_dir != 0) {
            auto& entry = fds_[static_cast<std::size_t>(w.fd)];
            if (w.queued_dir == 1) entry.readers.remove(w);
            else entry.writers.remove(w);
            w.queued_dir = 0;
            kernel_armed_count_.fetch_sub(1, std::memory_order_relaxed);
            active_count_.fetch_sub(1, std::memory_order_relaxed);
#if defined(UNIPAR_POLLER_KQUEUE)
            sync_arm(w.fd, entry);
#elif defined(UNIPAR_POLLER_EPOLL)
            (void)sync_epoll(w.fd, entry);
#endif
        }
    }

    void ingest_inboxes(unsigned shard_index) {
        for (io_waiter* w = drain_treiber_fifo(io_inbox_); w != nullptr;) {
            io_waiter* next_w = w->next;
            w->next = nullptr;
            enqueue_fresh_locked(shard_index, *w);
            w = next_w;
        }
        for (timer_waiter* t = drain_treiber_fifo(timer_inbox_); t != nullptr;) {
            timer_waiter* next_t = t->next;
            t->next = nullptr;
            enqueue_timer_locked(*t);
            t = next_t;
        }
    }

    void arm_waiter_in_kernel(unsigned shard_index, io_waiter& w) {
        auto& entry = slot_for(w.fd);
        const bool is_write = (w.flags & io_flag_write) != 0;
        if (is_write) {
            entry.writers.push_back(w);
            w.queued_dir = 2;
        } else {
            entry.readers.push_back(w);
            w.queued_dir = 1;
        }
        kernel_armed_count_.fetch_add(1, std::memory_order_relaxed);
#if defined(UNIPAR_POLLER_KQUEUE)
        sync_arm(w.fd, entry);
        (void)shard_index;
#elif defined(UNIPAR_POLLER_EPOLL)
        if (!sync_epoll(w.fd, entry)) {
            const int err = errno;
            unlink_waiter(w);
            w.flags |= io_flag_failed;
            w.fault = fault_kind::io_error;
            w.native_err = err;
            complete_waiter_handle(shard_index, w);
        }
#else
        (void)shard_index;
        if (std::find(active_fds_.begin(), active_fds_.end(), w.fd) == active_fds_.end()) {
            active_fds_.push_back(w.fd);
        }
#endif
    }

    // Generation-aligned speculative user-space pipeline:
    // - `cold_pending_` (survived 2 generations): retry once; if still blocked and
    //   `allow_kernel_promote` is true, arm in OS multiplexer (`kqueue`/`epoll`).
    // - `aged_pending_` (survived 1 full peer generation): retry once! Active local
    //   peers (`read -> compute -> write` in W5/W9 and `read_then_write` in W4)
    //   complete right here on their FIRST retry with 0 wasted `EAGAIN` syscalls!
    // - `fresh_pending_` (just parked in the generation that ended): graduate to
    //   `aged_pending_` in O(1) with ZERO syscalls while woken peers run their turn;
    //   only when no runnable work exists (`drain_fresh == true`) do we also retry
    //   `fresh_pending_` immediately.
    unsigned run_generation_sweep(unsigned shard_index, bool allow_kernel_promote, bool drain_fresh,
                                  bool urgent_wake = false) {
        unsigned completed = 0;

        std::size_t n_cold = cold_count_;
        while (n_cold-- > 0) {
            io_waiter* w = cold_pending_.pop_front();
            if (!w) break;
            --cold_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            w->queued_dir = 0;

            const auto status = io_try_transfer(*w);
            if (status != io_try_status::would_block) {
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                if (w->timer_idx != ~std::size_t{0}) {
                    timers_.erase_io(*w);
                    refresh_next_timer();
                }
                complete_waiter_handle(shard_index, *w, urgent_wake);
                ++completed;
            } else if (allow_kernel_promote) {
                arm_waiter_in_kernel(shard_index, *w);
            } else {
                cold_pending_.push_back(*w);
                w->queued_dir = 5;
                ++cold_count_;
                user_pending_count_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        std::size_t n_aged = aged_count_;
        while (n_aged-- > 0) {
            io_waiter* w = aged_pending_.pop_front();
            if (!w) break;
            --aged_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            w->queued_dir = 0;

            const auto status = io_try_transfer(*w);
            if (status != io_try_status::would_block) {
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                if (w->timer_idx != ~std::size_t{0}) {
                    timers_.erase_io(*w);
                    refresh_next_timer();
                }
                complete_waiter_handle(shard_index, *w, urgent_wake);
                ++completed;
            } else {
                cold_pending_.push_back(*w);
                w->queued_dir = 5;
                ++cold_count_;
                user_pending_count_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (drain_fresh || completed == 0) {
            // Either shard is draining to idle (`drain_fresh`), OR `aged`/`cold`
            // were empty (e.g. `read_then_write` in W4 where replies are already
            // in socket buffers!): test `fresh_pending_` right away!
            std::size_t n_fresh = fresh_count_;
            while (n_fresh-- > 0) {
                io_waiter* w = fresh_pending_.pop_front();
                if (!w) break;
                --fresh_count_;
                user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
                w->queued_dir = 0;

                const auto status = io_try_transfer(*w);
                if (status != io_try_status::would_block) {
                    active_count_.fetch_sub(1, std::memory_order_relaxed);
                    if (w->timer_idx != ~std::size_t{0}) {
                        timers_.erase_io(*w);
                        refresh_next_timer();
                    }
                    complete_waiter_handle(shard_index, *w, urgent_wake);
                    ++completed;
                } else {
                    aged_pending_.push_back(*w);
                    w->queued_dir = 4;
                    ++aged_count_;
                    user_pending_count_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else {
            // `aged`/`cold` already woke peers (`completed > 0`): graduate `fresh_pending_`
            // into `aged_pending_` with ZERO wasted `EAGAIN` syscalls so woken peers run
            // their `compute + write` turn first!
            while (io_waiter* w = fresh_pending_.pop_front()) {
                --fresh_count_;
                aged_pending_.push_back(*w);
                w->queued_dir = 4;
                ++aged_count_;
            }
        }

        return completed;
    }

    void promote_all_remaining_without_retry(unsigned shard_index) {
        while (io_waiter* w = cold_pending_.pop_front()) {
            --cold_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            w->queued_dir = 0;
            arm_waiter_in_kernel(shard_index, *w);
        }
        while (io_waiter* w = aged_pending_.pop_front()) {
            --aged_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            w->queued_dir = 0;
            arm_waiter_in_kernel(shard_index, *w);
        }
        while (io_waiter* w = fresh_pending_.pop_front()) {
            --fresh_count_;
            user_pending_count_.fetch_sub(1, std::memory_order_relaxed);
            w->queued_dir = 0;
            arm_waiter_in_kernel(shard_index, *w);
        }
    }

    // Completions arriving from the OS kernel (`kqueue`/`epoll`/`poll`) represent
    // connections that waited across generations (e.g. 1ms probes or network peers);
    // wake them urgently ahead of batch queues to preserve sub-millisecond tail latency!
    void drive_ready_list(unsigned shard_index, int fd, fd_entry& entry, bool drive_read, bool drive_write) {
        auto process_dir = [&](waiter_list& list, bool dir_is_write) {
            io_waiter* cur = list.head;
            while (cur) {
                io_waiter* next_w = cur->next;
                const auto status = io_try_transfer(*cur);
                if (status == io_try_status::would_block) {
                    const bool now_write = (cur->flags & io_flag_write) != 0;
                    if (now_write != dir_is_write) {
                        list.remove(*cur);
                        if (now_write) {
                            entry.writers.push_back(*cur);
                            cur->queued_dir = 2;
                        } else {
                            entry.readers.push_back(*cur);
                            cur->queued_dir = 1;
                        }
                        cur = next_w;
                        continue;
                    }
                    break;
                }
                list.remove(*cur);
                cur->queued_dir = 0;
                kernel_armed_count_.fetch_sub(1, std::memory_order_relaxed);
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                if (cur->timer_idx != ~std::size_t{0}) {
                    timers_.erase_io(*cur);
                    refresh_next_timer();
                }
                complete_waiter_handle(shard_index, *cur, true);
                cur = next_w;
            }
        };

        if (drive_read && !entry.readers.empty()) process_dir(entry.readers, false);
        if (drive_write && !entry.writers.empty()) process_dir(entry.writers, true);

#if defined(UNIPAR_POLLER_KQUEUE)
        sync_arm(fd, entry);
#elif defined(UNIPAR_POLLER_EPOLL)
        (void)sync_epoll(fd, entry);
#else
        (void)fd;
#endif
    }

    unsigned expire_due(unsigned shard_index) {
        if (timers_.empty()) return 0;
        const std::int64_t current = now_ns();
        if (timers_.next_deadline_ns() > current) return 0;
        unsigned fired = 0;
        while (const std::uintptr_t raw = timers_.pop_expired(current)) {
            ++fired;
            if (raw & 1u) {
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                auto* t = reinterpret_cast<timer_waiter*>(raw & ~std::uintptr_t(1));
                complete_timer_handle(shard_index, *t);
            } else {
                auto* w = reinterpret_cast<io_waiter*>(raw);
                unlink_waiter(*w);
                w->flags |= io_flag_failed;
                w->fault = fault_kind::timed_out;
                w->native_err = 0;
                complete_waiter_handle(shard_index, *w, true);
            }
        }
        refresh_next_timer();
        return fired;
    }

#if defined(UNIPAR_POLLER_KQUEUE)
    void harvest_kqueue_nonblocking(unsigned shard_index) {
        if (changes_.empty() && kernel_armed_count_.load(std::memory_order_relaxed) == 0) {
            return;
        }
        std::array<struct kevent, 128> events{};
        timespec zero_ts{0, 0};
        const int n_changes = static_cast<int>(changes_.size());
        const int n = ::kevent(kq_, n_changes ? changes_.data() : nullptr, n_changes,
                               events.data(), static_cast<int>(events.size()), &zero_ts);
        changes_.clear();
        if (n > 0) {
            dispatch_kqueue_events(shard_index, events.data(), n);
        }
    }

    void dispatch_kqueue_events(unsigned shard_index, const struct kevent* events, int n) {
        for (int i = 0; i < n; ++i) {
            const auto& ev = events[i];
            if (ev.flags & EV_ERROR) {
                const auto fd = static_cast<int>(ev.ident);
                if (fd >= 0 && static_cast<std::size_t>(fd) < fds_.size()) {
                    auto& entry = fds_[static_cast<std::size_t>(fd)];
                    if (ev.filter == EVFILT_READ) entry.kq_read_armed = false;
                    if (ev.filter == EVFILT_WRITE) entry.kq_write_armed = false;
                    drive_ready_list(shard_index, fd, entry,
                                     ev.filter == EVFILT_READ, ev.filter == EVFILT_WRITE);
                }
                continue;
            }
            const auto key = reinterpret_cast<std::uintptr_t>(ev.udata);
            if (key == wake_sentinel || ev.filter == EVFILT_USER) {
                continue;
            }
            const int fd = static_cast<int>(key);
            if (fd >= 0 && static_cast<std::size_t>(fd) < fds_.size()) {
                auto& entry = fds_[static_cast<std::size_t>(fd)];
                const bool is_r = (ev.filter == EVFILT_READ);
                const bool is_w = (ev.filter == EVFILT_WRITE);
                if (is_r) entry.kq_read_armed = false;
                if (is_w) entry.kq_write_armed = false;
                drive_ready_list(shard_index, fd, entry, is_r, is_w);
            }
        }
    }
#endif

public:
    posix_shard_poller() {
#if defined(UNIPAR_POLLER_KQUEUE)
        if (kq_ >= 0) {
            ::fcntl(kq_, F_SETFD, FD_CLOEXEC);
            struct kevent ev{};
            EV_SET(&ev, wake_sentinel, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
                   reinterpret_cast<void*>(wake_sentinel));
            (void)::kevent(kq_, &ev, 1, nullptr, 0, nullptr);
            changes_.reserve(128);
        }
#elif defined(UNIPAR_POLLER_EPOLL)
        if (epfd_ >= 0 && wake_fd_ >= 0) {
            epoll_event ev{};
            ev.events = EPOLLIN;
            ev.data.u64 = wake_sentinel;
            (void)::epoll_ctl(epfd_, EPOLL_CTL_ADD, wake_fd_, &ev);
        }
#else
        if (::pipe(wake_pipe_) == 0) {
            for (int p : wake_pipe_) {
                ::fcntl(p, F_SETFD, FD_CLOEXEC);
                ::fcntl(p, F_SETFL, O_NONBLOCK);
            }
        }
#endif
    }

    ~posix_shard_poller() override {
#if defined(UNIPAR_POLLER_KQUEUE)
        if (kq_ >= 0) ::close(kq_);
#elif defined(UNIPAR_POLLER_EPOLL)
        if (wake_fd_ >= 0) ::close(wake_fd_);
        if (epfd_ >= 0) ::close(epfd_);
#else
        for (int p : wake_pipe_) if (p >= 0) ::close(p);
#endif
    }

    [[nodiscard]] bool valid() const noexcept {
#if defined(UNIPAR_POLLER_KQUEUE)
        return kq_ >= 0;
#elif defined(UNIPAR_POLLER_EPOLL)
        return epfd_ >= 0 && wake_fd_ >= 0;
#else
        return wake_pipe_[0] >= 0;
#endif
    }

    bool submit_io(io_waiter& waiter, bool on_owner_shard) noexcept override {
        if (!valid()) {
            waiter.flags |= io_flag_failed;
            waiter.fault = fault_kind::resource_exhausted;
            return false;
        }
        if (on_owner_shard && !poll_lock_.test_and_set(std::memory_order_acquire)) {
            if (waiter.fd < 0) {
                poll_lock_.clear(std::memory_order_release);
                waiter.flags |= io_flag_failed;
                waiter.fault = fault_kind::io_error;
                waiter.native_err = EBADF;
                return false;
            }
            fresh_pending_.push_back(waiter);
            waiter.queued_dir = 3;
            ++fresh_count_;
            user_pending_count_.fetch_add(1, std::memory_order_relaxed);
            active_count_.fetch_add(1, std::memory_order_relaxed);
            if (waiter.deadline_ns != no_deadline_ns) {
                timers_.push_io(waiter);
                refresh_next_timer();
            }
            poll_lock_.clear(std::memory_order_release);
            return true;
        }
        push_treiber(io_inbox_, waiter);
        if (sleeping_.load(std::memory_order_seq_cst)) wake();
        return true;
    }

    bool submit_timer(timer_waiter& waiter, bool on_owner_shard) noexcept override {
        if (!valid()) return false;
        if (on_owner_shard && !poll_lock_.test_and_set(std::memory_order_acquire)) {
            enqueue_timer_locked(waiter);
            poll_lock_.clear(std::memory_order_release);
            return true;
        }
        push_treiber(timer_inbox_, waiter);
        if (sleeping_.load(std::memory_order_seq_cst)) wake();
        return true;
    }

    [[nodiscard]] bool has_inbox_work() const noexcept override {
        return io_inbox_.load(std::memory_order_relaxed) != nullptr ||
               timer_inbox_.load(std::memory_order_relaxed) != nullptr;
    }

    [[nodiscard]] bool has_any_work() const noexcept override {
        return has_inbox_work() || active_count_.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] bool has_kernel_work() const noexcept override {
        return kernel_armed_count_.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] std::int64_t next_timer_deadline_ns() const noexcept override {
        return next_timer_ns_.load(std::memory_order_relaxed);
    }

    void wake() noexcept override {
        if (wake_signaled_.exchange(true, std::memory_order_seq_cst)) return;
#if defined(UNIPAR_POLLER_KQUEUE)
        struct kevent ev{};
        EV_SET(&ev, wake_sentinel, EVFILT_USER, 0, NOTE_TRIGGER, 0,
               reinterpret_cast<void*>(wake_sentinel));
        (void)::kevent(kq_, &ev, 1, nullptr, 0, nullptr);
#elif defined(UNIPAR_POLLER_EPOLL)
        const std::uint64_t one = 1;
        while (::write(wake_fd_, &one, sizeof(one)) < 0 && errno == EINTR) {}
#else
        const char byte = 1;
        while (::write(wake_pipe_[1], &byte, 1) < 0 && errno == EINTR) {}
#endif
    }

    unsigned sweep_timers(unsigned shard_index) noexcept override {
        if (timer_inbox_.load(std::memory_order_relaxed) == nullptr) {
            const auto dl = next_timer_ns_.load(std::memory_order_relaxed);
            if (dl == no_deadline_ns || now_ns() < dl) return 0;
        }
        if (poll_lock_.test_and_set(std::memory_order_acquire)) return 0;
        struct unlock_guard {
            std::atomic_flag& flag;
            ~unlock_guard() { flag.clear(std::memory_order_release); }
        } guard{poll_lock_};

        for (timer_waiter* t = drain_treiber_fifo(timer_inbox_); t != nullptr;) {
            timer_waiter* next_t = t->next;
            t->next = nullptr;
            enqueue_timer_locked(*t);
            t = next_t;
        }
        return expire_due(shard_index);
    }

    unsigned sweep_user_space(unsigned shard_index, bool allow_kernel_promote) noexcept override {
        if (!has_inbox_work() &&
            user_pending_count_.load(std::memory_order_relaxed) == 0) {
            const auto dl = next_timer_ns_.load(std::memory_order_relaxed);
            if (dl == no_deadline_ns || now_ns() < dl) return 0;
        }
        if (poll_lock_.test_and_set(std::memory_order_acquire)) return 0;
        struct unlock_guard {
            std::atomic_flag& flag;
            ~unlock_guard() { flag.clear(std::memory_order_release); }
        } guard{poll_lock_};

        ingest_inboxes(shard_index);
        unsigned completed = expire_due(shard_index);
        completed += run_generation_sweep(shard_index, allow_kernel_promote, !allow_kernel_promote);
#if defined(UNIPAR_POLLER_KQUEUE)
        if (!changes_.empty()) {
            harvest_kqueue_nonblocking(shard_index);
        }
#endif
        return completed;
    }

    bool poll(unsigned shard_index, bool block, std::int64_t max_block_ns) noexcept override {
        if (!block && !has_any_work()) return true;
        if (poll_lock_.test_and_set(std::memory_order_acquire)) return false;

        struct unlock_guard {
            std::atomic_flag& flag;
            ~unlock_guard() { flag.clear(std::memory_order_release); }
        } guard{poll_lock_};

        const bool pre_signaled = wake_signaled_.exchange(false, std::memory_order_seq_cst);

        ingest_inboxes(shard_index);
        unsigned local_done = expire_due(shard_index);

        if (!block) {
            if (kernel_armed_count_.load(std::memory_order_relaxed) == 0
#if defined(UNIPAR_POLLER_KQUEUE)
                && changes_.empty()
#endif
            ) {
                return true;
            }
        } else {
            local_done += run_generation_sweep(shard_index, true, true);
            if (local_done > 0) {
#if defined(UNIPAR_POLLER_KQUEUE)
                if (!changes_.empty()) harvest_kqueue_nonblocking(shard_index);
#endif
                return true;
            }
            promote_all_remaining_without_retry(shard_index);
        }

        std::int64_t wait_ns = 0;
        if (block && !pre_signaled) {
            sleeping_.store(true, std::memory_order_seq_cst);
            if (!scheduler_shard_has_runnable(shard_index) &&
                io_inbox_.load(std::memory_order_seq_cst) == nullptr &&
                timer_inbox_.load(std::memory_order_seq_cst) == nullptr &&
                !wake_signaled_.load(std::memory_order_seq_cst)) {
                const std::int64_t next_dl = timers_.next_deadline_ns();
                if (next_dl == no_deadline_ns) {
                    wait_ns = max_block_ns;
                } else {
                    const std::int64_t diff = next_dl - now_ns();
                    wait_ns = diff <= 0 ? 0 : std::min(diff, max_block_ns);
                }
            }
        }

#if defined(UNIPAR_POLLER_KQUEUE)
        if (!block && changes_.empty() && kernel_armed_count_.load(std::memory_order_relaxed) == 0) {
            return true;
        }
        std::array<struct kevent, 128> events{};
        timespec ts{};
        const timespec* tsp = nullptr;
        if (wait_ns != no_deadline_ns) {
            ts.tv_sec = static_cast<time_t>(wait_ns / 1000000000LL);
            ts.tv_nsec = static_cast<long>(wait_ns % 1000000000LL);
            tsp = &ts;
        }
        const int n_changes = static_cast<int>(changes_.size());
        const int n = ::kevent(kq_, n_changes ? changes_.data() : nullptr, n_changes,
                               events.data(), static_cast<int>(events.size()), tsp);
        changes_.clear();
        if (block) sleeping_.store(false, std::memory_order_seq_cst);

        if (n > 0) {
            dispatch_kqueue_events(shard_index, events.data(), n);
        }
#elif defined(UNIPAR_POLLER_EPOLL)
        if (!block && kernel_armed_count_.load(std::memory_order_relaxed) == 0) {
            return true;
        }
        std::array<epoll_event, 128> events{};
        int timeout_ms = 0;
        if (wait_ns == no_deadline_ns) {
            timeout_ms = -1;
        } else if (wait_ns > 0) {
            timeout_ms = static_cast<int>(
                std::min<std::int64_t>(INT_MAX, (wait_ns + 999999LL) / 1000000LL));
        }
        const int n = ::epoll_wait(epfd_, events.data(), static_cast<int>(events.size()), timeout_ms);
        if (block) sleeping_.store(false, std::memory_order_seq_cst);

        if (n > 0) {
            for (int i = 0; i < n; ++i) {
                const auto key = events[i].data.u64;
                if (key == wake_sentinel) {
                    std::uint64_t cnt = 0;
                    while (::read(wake_fd_, &cnt, sizeof(cnt)) < 0 && errno == EINTR) {}
                    continue;
                }
                const int fd = static_cast<int>(key);
                if (fd >= 0 && static_cast<std::size_t>(fd) < fds_.size()) {
                    auto& entry = fds_[static_cast<std::size_t>(fd)];
                    entry.epoll_armed_mask = 0;
                    const uint32_t mask = events[i].events;
                    const bool err_or_hup = (mask & (EPOLLERR | EPOLLHUP)) != 0;
                    const bool is_r = (mask & EPOLLIN) != 0 || err_or_hup;
                    const bool is_w = (mask & EPOLLOUT) != 0 || err_or_hup;
                    drive_ready_list(shard_index, fd, entry, is_r, is_w);
                }
            }
        }
#else
        std::vector<pollfd> pfds;
        pfds.reserve(1 + active_fds_.size());
        pfds.push_back(pollfd{wake_pipe_[0], POLLIN, 0});
        for (std::size_t i = 0; i < active_fds_.size();) {
            const int fd = active_fds_[i];
            auto& entry = fds_[static_cast<std::size_t>(fd)];
            short ev = 0;
            if (!entry.readers.empty()) ev |= POLLIN;
            if (!entry.writers.empty()) ev |= POLLOUT;
            if (ev == 0) {
                active_fds_[i] = active_fds_.back();
                active_fds_.pop_back();
            } else {
                pfds.push_back(pollfd{fd, ev, 0});
                ++i;
            }
        }
        int timeout_ms = 0;
        if (wait_ns == no_deadline_ns) timeout_ms = -1;
        else if (wait_ns > 0) {
            timeout_ms = static_cast<int>(
                std::min<std::int64_t>(INT_MAX, (wait_ns + 999999LL) / 1000000LL));
        }
        const int n = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
        if (block) sleeping_.store(false, std::memory_order_seq_cst);
        if (n > 0) {
            if (pfds[0].revents) {
                char buf[32];
                while (::read(wake_pipe_[0], buf, sizeof(buf)) > 0) {}
            }
            for (std::size_t i = 1; i < pfds.size(); ++i) {
                const short rev = pfds[i].revents;
                if (!rev) continue;
                const int fd = pfds[i].fd;
                auto& entry = fds_[static_cast<std::size_t>(fd)];
                const bool err = (rev & (POLLERR | POLLHUP | POLLNVAL)) != 0;
                drive_ready_list(shard_index, fd, entry, (rev & POLLIN) || err, (rev & POLLOUT) || err);
            }
        }
#endif

        ingest_inboxes(shard_index);
        if (user_pending_count_.load(std::memory_order_relaxed) != 0) {
            (void)run_generation_sweep(shard_index, false, true);
        }
        (void)expire_due(shard_index);
        return true;
    }
};

#else // defined(_WIN32)

struct win_ov_record {
    OVERLAPPED ov{};
    io_waiter* owner = nullptr;
    WSABUF wsa_buf{};
    DWORD wsa_flags = 0;
    bool is_socket = false;
    bool timed_out = false;
};
static_assert(sizeof(win_ov_record) <= sizeof(io_waiter::win_overlapped));

class win32_shard_poller final : public shard_poller {
    static constexpr ULONG_PTR wake_key = 1;

    HANDLE port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    std::atomic<io_waiter*> io_inbox_{nullptr};
    std::atomic<timer_waiter*> timer_inbox_{nullptr};
    std::atomic<bool> sleeping_{false};
    std::atomic<bool> wake_signaled_{false};
    std::atomic<std::size_t> active_count_{0};
    std::atomic<std::int64_t> next_timer_ns_{no_deadline_ns};
    std::atomic_flag poll_lock_ = ATOMIC_FLAG_INIT;

    unified_timer_heap timers_;
    std::unordered_set<native_handle> attached_;

    void refresh_next_timer() noexcept {
        next_timer_ns_.store(timers_.next_deadline_ns(), std::memory_order_relaxed);
    }

    static win_ov_record& ov_of(io_waiter& w) noexcept {
        return *reinterpret_cast<win_ov_record*>(w.win_overlapped);
    }

    void issue_step(unsigned shard_index, io_waiter& w) {
        auto& rec = ov_of(w);
        std::memset(&rec.ov, 0, sizeof(rec.ov));
        rec.owner = &w;

        const HANDLE h = reinterpret_cast<HANDLE>(w.fd);
        if (CreateIoCompletionPort(h, port_, 0, 0)) {
            attached_.insert(w.fd);
        } else {
            const DWORD err = GetLastError();
            if (err != ERROR_INVALID_PARAMETER || !attached_.contains(w.fd)) {
                if (w.timer_idx != ~std::size_t{0}) {
                    timers_.erase_io(w);
                    refresh_next_timer();
                }
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                w.flags |= io_flag_failed;
                w.fault = fault_kind::io_error;
                w.native_err = static_cast<int>(err);
                complete_waiter_handle(shard_index, w);
                return;
            }
        }

        if (!(w.flags & (io_flag_known_socket | io_flag_non_socket))) {
            int type = 0;
            int len = sizeof(type);
            if (::getsockopt(static_cast<SOCKET>(w.fd), SOL_SOCKET, SO_TYPE,
                             reinterpret_cast<char*>(&type), &len) == 0) {
                w.flags |= io_flag_known_socket;
            } else {
                w.flags |= io_flag_non_socket;
            }
        }
        rec.is_socket = (w.flags & io_flag_known_socket) != 0;

        std::byte* ptr = w.buf1 + w.offset;
        const DWORD amount = static_cast<DWORD>(
            std::min<std::size_t>(w.len1 - w.offset, MAXDWORD));
        const bool is_write = (w.flags & io_flag_write) != 0;

        if (rec.is_socket) {
            rec.wsa_buf = WSABUF{amount, reinterpret_cast<char*>(ptr)};
            rec.wsa_flags = 0;
            const int rc = is_write
                ? ::WSASend(static_cast<SOCKET>(w.fd), &rec.wsa_buf, 1, nullptr, 0, &rec.ov, nullptr)
                : ::WSARecv(static_cast<SOCKET>(w.fd), &rec.wsa_buf, 1, nullptr, &rec.wsa_flags, &rec.ov, nullptr);
            if (rc != 0) {
                const int err = ::WSAGetLastError();
                if (err != WSA_IO_PENDING) {
                    if (w.timer_idx != ~std::size_t{0}) {
                        timers_.erase_io(w);
                        refresh_next_timer();
                    }
                    active_count_.fetch_sub(1, std::memory_order_relaxed);
                    w.flags |= io_flag_failed;
                    w.fault = fault_kind::io_error;
                    w.native_err = err;
                    complete_waiter_handle(shard_index, w);
                }
            }
            return;
        }

        const BOOL ok = is_write
            ? ::WriteFile(h, ptr, amount, nullptr, &rec.ov)
            : ::ReadFile(h, ptr, amount, nullptr, &rec.ov);
        if (!ok) {
            const DWORD err = ::GetLastError();
            if (err != ERROR_IO_PENDING) {
                if (w.timer_idx != ~std::size_t{0}) {
                    timers_.erase_io(w);
                    refresh_next_timer();
                }
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                w.flags |= io_flag_failed;
                w.fault = fault_kind::io_error;
                w.native_err = static_cast<int>(err);
                complete_waiter_handle(shard_index, w);
            }
        }
    }

    void handle_completion(unsigned shard_index, io_waiter& w, bool ok, DWORD bytes, DWORD win_err) {
        auto& rec = ov_of(w);
        if (rec.timed_out) {
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            w.flags |= io_flag_failed;
            w.fault = fault_kind::timed_out;
            w.native_err = 0;
            complete_waiter_handle(shard_index, w, true);
            return;
        }
        if (!ok) {
            if (w.timer_idx != ~std::size_t{0}) {
                timers_.erase_io(w);
                refresh_next_timer();
            }
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            w.flags |= io_flag_failed;
            w.fault = fault_kind::io_error;
            w.native_err = static_cast<int>(win_err);
            complete_waiter_handle(shard_index, w);
            return;
        }
        const bool is_write = (w.flags & io_flag_write) != 0;
        const bool is_exact = (w.flags & io_flag_exact) != 0;
        if (bytes == 0 && !is_write) {
            if (w.timer_idx != ~std::size_t{0}) {
                timers_.erase_io(w);
                refresh_next_timer();
            }
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            if (!is_exact && w.offset == 0) {
                w.transferred = 0;
            } else {
                w.flags |= io_flag_failed;
                w.fault = fault_kind::end_of_stream;
                w.native_err = 0;
            }
            complete_waiter_handle(shard_index, w, true);
            return;
        }
        w.offset += static_cast<std::size_t>(bytes);
        if (!is_exact || w.offset == w.len1) {
            if ((w.flags & io_flag_has_phase2) && w.offset == w.len1) {
                w.buf1 = w.buf2;
                w.len1 = w.len2;
                w.offset = 0;
                w.flags = static_cast<std::uint8_t>(
                    (w.flags & ~(io_flag_has_phase2 | io_flag_write)) |
                    ((w.flags & io_flag_phase2_write) ? io_flag_write : 0u));
                if (w.len1 > 0) {
                    issue_step(shard_index, w);
                    return;
                }
            }
            if (w.timer_idx != ~std::size_t{0}) {
                timers_.erase_io(w);
                refresh_next_timer();
            }
            active_count_.fetch_sub(1, std::memory_order_relaxed);
            w.transferred = w.offset;
            complete_waiter_handle(shard_index, w, true);
            return;
        }
        issue_step(shard_index, w);
    }

    void drain_inboxes(unsigned shard_index) {
        for (io_waiter* w = drain_treiber_fifo(io_inbox_); w != nullptr;) {
            io_waiter* next_w = w->next;
            w->next = nullptr;
            if (deadline_elapsed_ns(w->deadline_ns)) {
                w->flags |= io_flag_failed;
                w->fault = fault_kind::timed_out;
                w->native_err = 0;
                complete_waiter_handle(shard_index, *w, true);
            } else {
                auto& rec = ov_of(*w);
                rec = win_ov_record{};
                active_count_.fetch_add(1, std::memory_order_relaxed);
                if (w->deadline_ns != no_deadline_ns) {
                    timers_.push_io(*w);
                    refresh_next_timer();
                }
                issue_step(shard_index, *w);
            }
            w = next_w;
        }
        for (timer_waiter* t = drain_treiber_fifo(timer_inbox_); t != nullptr;) {
            timer_waiter* next_t = t->next;
            t->next = nullptr;
            timers_.push_timer(*t);
            active_count_.fetch_add(1, std::memory_order_relaxed);
            refresh_next_timer();
            t = next_t;
        }
    }

    unsigned expire_due(unsigned shard_index) {
        if (timers_.empty()) return 0;
        const std::int64_t current = now_ns();
        if (timers_.next_deadline_ns() > current) return 0;
        unsigned fired = 0;
        while (const std::uintptr_t raw = timers_.pop_expired(current)) {
            ++fired;
            if (raw & 1u) {
                active_count_.fetch_sub(1, std::memory_order_relaxed);
                auto* t = reinterpret_cast<timer_waiter*>(raw & ~std::uintptr_t(1));
                complete_timer_handle(shard_index, *t);
            } else {
                auto* w = reinterpret_cast<io_waiter*>(raw);
                auto& rec = ov_of(*w);
                rec.timed_out = true;
                ::CancelIoEx(reinterpret_cast<HANDLE>(w->fd), &rec.ov);
            }
        }
        refresh_next_timer();
        return fired;
    }

public:
    ~win32_shard_poller() override {
        if (port_) ::CloseHandle(port_);
    }

    bool submit_io(io_waiter& waiter, bool) noexcept override {
        if (!port_) {
            waiter.flags |= io_flag_failed;
            waiter.fault = fault_kind::resource_exhausted;
            return false;
        }
        push_treiber(io_inbox_, waiter);
        if (sleeping_.load(std::memory_order_seq_cst)) wake();
        return true;
    }

    bool submit_timer(timer_waiter& waiter, bool) noexcept override {
        if (!port_) return false;
        push_treiber(timer_inbox_, waiter);
        if (sleeping_.load(std::memory_order_seq_cst)) wake();
        return true;
    }

    [[nodiscard]] bool has_inbox_work() const noexcept override {
        return io_inbox_.load(std::memory_order_relaxed) != nullptr ||
               timer_inbox_.load(std::memory_order_relaxed) != nullptr;
    }

    [[nodiscard]] bool has_any_work() const noexcept override {
        return has_inbox_work() || active_count_.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] bool has_kernel_work() const noexcept override {
        return active_count_.load(std::memory_order_relaxed) != 0;
    }

    [[nodiscard]] std::int64_t next_timer_deadline_ns() const noexcept override {
        return next_timer_ns_.load(std::memory_order_relaxed);
    }

    unsigned sweep_timers(unsigned shard_index) noexcept override {
        if (poll_lock_.test_and_set(std::memory_order_acquire)) return 0;
        struct unlock_guard {
            std::atomic_flag& flag;
            ~unlock_guard() { flag.clear(std::memory_order_release); }
        } guard{poll_lock_};
        drain_inboxes(shard_index);
        return expire_due(shard_index);
    }

    unsigned sweep_user_space(unsigned, bool) noexcept override { return 0; }

    void wake() noexcept override {
        if (wake_signaled_.exchange(true, std::memory_order_seq_cst)) return;
        if (port_) ::PostQueuedCompletionStatus(port_, 0, wake_key, nullptr);
    }

    bool poll(unsigned shard_index, bool block, std::int64_t max_block_ns) noexcept override {
        if (!block && !has_any_work()) return true;
        if (poll_lock_.test_and_set(std::memory_order_acquire)) return false;

        struct unlock_guard {
            std::atomic_flag& flag;
            ~unlock_guard() { flag.clear(std::memory_order_release); }
        } guard{poll_lock_};

        const bool pre_signaled = wake_signaled_.exchange(false, std::memory_order_seq_cst);
        drain_inboxes(shard_index);
        (void)expire_due(shard_index);

        DWORD timeout_ms = 0;
        if (block && !pre_signaled) {
            sleeping_.store(true, std::memory_order_seq_cst);
            if (!scheduler_shard_has_runnable(shard_index) &&
                io_inbox_.load(std::memory_order_seq_cst) == nullptr &&
                timer_inbox_.load(std::memory_order_seq_cst) == nullptr &&
                !wake_signaled_.load(std::memory_order_seq_cst)) {
                const std::int64_t next_dl = timers_.next_deadline_ns();
                std::int64_t wait_ns = max_block_ns;
                if (next_dl != no_deadline_ns) {
                    const std::int64_t diff = next_dl - now_ns();
                    wait_ns = diff <= 0 ? 0 : std::min(diff, max_block_ns);
                }
                if (wait_ns == no_deadline_ns) {
                    timeout_ms = INFINITE;
                } else if (wait_ns > 0) {
                    timeout_ms = static_cast<DWORD>(
                        std::min<std::int64_t>(INFINITE - 1, (wait_ns + 999999LL) / 1000000LL));
                }
            }
        }

        std::array<OVERLAPPED_ENTRY, 64> entries{};
        ULONG removed = 0;
        const BOOL batch_ok = ::GetQueuedCompletionStatusEx(
            port_, entries.data(), static_cast<ULONG>(entries.size()), &removed, timeout_ms, FALSE);
        if (block) sleeping_.store(false, std::memory_order_seq_cst);

        if (batch_ok && removed > 0) {
            for (ULONG i = 0; i < removed; ++i) {
                const auto& e = entries[i];
                if (!e.lpOverlapped || e.lpCompletionKey == wake_key) {
                    continue;
                }
                auto* rec = reinterpret_cast<win_ov_record*>(e.lpOverlapped);
                DWORD transferred = 0;
                DWORD flags = 0;
                BOOL op_ok = FALSE;
                DWORD op_err = 0;
                if (rec->is_socket) {
                    op_ok = ::WSAGetOverlappedResult(
                        static_cast<SOCKET>(rec->owner->fd), &rec->ov, &transferred, FALSE, &flags);
                    if (!op_ok) op_err = static_cast<DWORD>(::WSAGetLastError());
                } else {
                    op_ok = ::GetOverlappedResult(
                        reinterpret_cast<HANDLE>(rec->owner->fd), &rec->ov, &transferred, FALSE);
                    if (!op_ok) op_err = ::GetLastError();
                }
                handle_completion(shard_index, *rec->owner, op_ok != FALSE, transferred, op_err);
            }
        }

        drain_inboxes(shard_index);
        (void)expire_due(shard_index);
        return true;
    }
};
#endif

} // namespace

UNIPAR_API io_try_status io_try_transfer(io_waiter& waiter) noexcept {
    if (deadline_elapsed_ns(waiter.deadline_ns)) {
        waiter.flags |= io_flag_failed;
        waiter.fault = fault_kind::timed_out;
        waiter.native_err = 0;
        return io_try_status::failed;
    }

#if defined(_WIN32)
    return io_try_status::would_block;
#else
    for (;;) {
        if (waiter.offset == waiter.len1) {
            if (waiter.flags & io_flag_has_phase2) {
                waiter.buf1 = waiter.buf2;
                w_phase2:
                waiter.len1 = waiter.len2;
                waiter.offset = 0;
                waiter.flags = static_cast<std::uint8_t>(
                    (waiter.flags & ~(io_flag_has_phase2 | io_flag_write)) |
                    ((waiter.flags & io_flag_phase2_write) ? io_flag_write : 0u));
                if (waiter.len1 == 0) {
                    waiter.transferred = 0;
                    return io_try_status::completed;
                }
            } else {
                waiter.transferred = waiter.offset;
                return io_try_status::completed;
            }
        }

        const bool is_write = (waiter.flags & io_flag_write) != 0;
        const bool is_exact = (waiter.flags & io_flag_exact) != 0;
        const ssize_t n = posix_nonblocking_step(
            waiter, waiter.buf1 + waiter.offset, waiter.len1 - waiter.offset, is_write);

        if (n > 0) {
            waiter.offset += static_cast<std::size_t>(n);
            if (!is_exact) {
                waiter.transferred = waiter.offset;
                return io_try_status::completed;
            }
            if (waiter.offset == waiter.len1 && (waiter.flags & io_flag_has_phase2)) {
                waiter.buf1 = waiter.buf2;
                goto w_phase2;
            }
            continue;
        }

        if (n == 0) {
            if (!is_write) {
                if (!is_exact && waiter.offset == 0) {
                    waiter.transferred = 0;
                    return io_try_status::completed;
                }
                waiter.flags |= io_flag_failed;
                w_eof_err:
                waiter.fault = fault_kind::end_of_stream;
                waiter.native_err = 0;
                return io_try_status::failed;
            }
            (void)&&w_eof_err;
            return io_try_status::would_block;
        }

        const int err = static_cast<int>(-n);
        if (err == EAGAIN || err == EWOULDBLOCK) {
            return io_try_status::would_block;
        }
        if (err == EBADF) sigpipe_guard().invalidate(waiter.fd);
        waiter.flags |= io_flag_failed;
        waiter.fault = fault_kind::io_error;
        waiter.native_err = err;
        return io_try_status::failed;
    }
#endif
}

UNIPAR_API bool io_submit_waiter(io_waiter& waiter) noexcept {
#if !defined(_WIN32)
    if (const auto cur = executor::current_worker()) {
        auto* poller = scheduler_poller_for(*cur);
        if (!poller) {
            waiter.flags |= io_flag_failed;
            waiter.fault = fault_kind::resource_exhausted;
            return false;
        }
        return poller->submit_io(waiter, true);
    }
#endif
    const auto key = static_cast<std::uintptr_t>(waiter.fd);
    auto* poller = scheduler_poller_for(key);
    if (!poller) {
        waiter.flags |= io_flag_failed;
        waiter.fault = fault_kind::resource_exhausted;
        return false;
    }
    return poller->submit_io(waiter, false);
}

UNIPAR_API bool io_submit_timer(timer_waiter& waiter) noexcept {
    if (const auto cur = executor::current_worker()) {
        auto* poller = scheduler_poller_for(*cur);
        return poller && poller->submit_timer(waiter, true);
    }
    const auto key = reinterpret_cast<std::uintptr_t>(&waiter) >> 5;
    auto* poller = scheduler_poller_for(key);
    return poller && poller->submit_timer(waiter, false);
}

UNIPAR_API std::unique_ptr<shard_poller> make_shard_poller() {
#if defined(_WIN32)
    return std::make_unique<win32_shard_poller>();
#else
    return std::make_unique<posix_shard_poller>();
#endif
}

} // namespace unipar::detail

// src/scheduler.cpp

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace unipar::detail {
namespace {

inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    _mm_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
    asm volatile("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

struct thread_parker {
    std::mutex mtx;
    std::condition_variable cv;
    std::atomic<std::uint32_t> token{0};

    void reset() noexcept {
        token.store(0, std::memory_order_relaxed);
    }

    void unpark() noexcept {
        if (token.exchange(1, std::memory_order_release) == 0) {
            std::lock_guard lk(mtx);
            cv.notify_one();
        }
    }

    void park() noexcept {
        for (int spin = 0; spin < 256; ++spin) {
            if (token.load(std::memory_order_acquire) != 0) return;
            cpu_relax();
        }
        std::unique_lock lk(mtx);
        cv.wait(lk, [&] { return token.load(std::memory_order_acquire) != 0; });
    }
};

inline thread_parker& local_parker() noexcept {
    thread_local thread_parker p;
    return p;
}

// Bounded SPMC FIFO work-stealing ring buffer for unpinned tasks/coroutines:
// - Zero `seq_cst` fences on push AND pop (both owner and thieves advance `head_`
//   via `acq_rel` CAS while only owner advances `tail_` via `release` store).
// - Strict FIFO fairness + batch half-stealing (`<= 32` items per CAS).
class spmc_queue {
    static constexpr std::uint32_t capacity = 4096;
    static constexpr std::uint32_t mask = capacity - 1;

    alignas(128) std::atomic<std::uint32_t> head_{0};
    alignas(128) std::atomic<std::uint32_t> tail_{0};
    alignas(128) std::array<std::atomic<std::uintptr_t>, capacity> items_{};

public:
    [[nodiscard]] std::uint32_t size() const noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto h = head_.load(std::memory_order_relaxed);
        const auto diff = static_cast<std::int32_t>(t - h);
        return diff > 0 ? static_cast<std::uint32_t>(diff) : 0u;
    }

    [[nodiscard]] bool empty() const noexcept { return size() == 0u; }

    bool push(std::uintptr_t item) noexcept {
        const auto t = tail_.load(std::memory_order_relaxed);
        const auto h = head_.load(std::memory_order_acquire);
        if (static_cast<std::uint32_t>(t - h) >= capacity) return false;
        items_[t & mask].store(item, std::memory_order_relaxed);
        tail_.store(t + 1u, std::memory_order_release);
        return true;
    }

    std::uintptr_t pop() noexcept {
        auto h = head_.load(std::memory_order_relaxed);
        for (;;) {
            const auto t = tail_.load(std::memory_order_acquire);
            if (static_cast<std::int32_t>(t - h) <= 0) return 0;
            const auto item = items_[h & mask].load(std::memory_order_relaxed);
            if (head_.compare_exchange_weak(
                    h, h + 1u, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return item;
            }
        }
    }

    std::uintptr_t steal_batch(spmc_queue* dst) noexcept {
        if (!dst) return pop();
        std::array<std::uintptr_t, 32> batch{};
        auto h = head_.load(std::memory_order_relaxed);
        for (;;) {
            const auto t = tail_.load(std::memory_order_acquire);
            const auto avail = static_cast<std::int32_t>(t - h);
            if (avail <= 0) return 0;

            const auto dst_t = dst->tail_.load(std::memory_order_relaxed);
            const auto dst_h = dst->head_.load(std::memory_order_acquire);
            const auto dst_used = static_cast<std::uint32_t>(dst_t - dst_h);
            const auto dst_free = dst_used < capacity ? (capacity - dst_used) : 0u;
            const auto max_take = std::min<std::uint32_t>(16u, dst_free + 1u);
            const auto n = std::min<std::uint32_t>(
                max_take, static_cast<std::uint32_t>((avail + 1) / 2));

            for (std::uint32_t i = 0; i < n; ++i) {
                batch[i] = items_[(h + i) & mask].load(std::memory_order_relaxed);
            }
            if (head_.compare_exchange_weak(
                    h, h + n, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                for (std::uint32_t i = 1; i < n; ++i) {
                    dst->items_[(dst_t + i - 1u) & mask].store(batch[i], std::memory_order_relaxed);
                }
                if (n > 1u) {
                    dst->tail_.store(dst_t + (n - 1u), std::memory_order_release);
                }
                return batch[0];
            }
        }
    }
};

class mpmc_inbox {
    static constexpr std::size_t capacity = 4096;
    static constexpr std::size_t mask = capacity - 1;

    struct cell {
        std::atomic<std::size_t> seq;
        std::uintptr_t data;
    };

    alignas(128) std::array<cell, capacity> ring_{};
    alignas(128) std::atomic<std::size_t> enqueue_pos_{0};
    alignas(128) std::atomic<std::size_t> dequeue_pos_{0};

    std::atomic<bool> overflow_nonempty_{false};
    std::mutex overflow_mtx_;
    std::deque<std::uintptr_t> overflow_;

public:
    mpmc_inbox() noexcept {
        for (std::size_t i = 0; i < capacity; ++i) {
            ring_[i].seq.store(i, std::memory_order_relaxed);
            ring_[i].data = 0;
        }
    }

    [[nodiscard]] std::size_t approx_size() const noexcept {
        const auto e = enqueue_pos_.load(std::memory_order_relaxed);
        const auto d = dequeue_pos_.load(std::memory_order_relaxed);
        return e > d ? (e - d) : 0u;
    }

    [[nodiscard]] bool empty() const noexcept {
        if (overflow_nonempty_.load(std::memory_order_relaxed)) return false;
        const std::size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
        const std::size_t seq = ring_[pos & mask].seq.load(std::memory_order_acquire);
        return seq != pos + 1;
    }

    void push(std::uintptr_t item) {
        std::size_t pos = enqueue_pos_.load(std::memory_order_relaxed);
        for (int tries = 0; tries < 64; ++tries) {
            cell& c = ring_[pos & mask];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const auto diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
            if (diff == 0) {
                if (enqueue_pos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    c.data = item;
                    c.seq.store(pos + 1, std::memory_order_release);
                    return;
                }
            } else if (diff < 0) {
                break;
            } else {
                pos = enqueue_pos_.load(std::memory_order_relaxed);
            }
        }
        std::lock_guard lk(overflow_mtx_);
        overflow_.push_back(item);
        overflow_nonempty_.store(true, std::memory_order_release);
    }

    std::uintptr_t pop() noexcept {
        std::size_t pos = dequeue_pos_.load(std::memory_order_relaxed);
        for (;;) {
            cell& c = ring_[pos & mask];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const auto diff = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1);
            if (diff == 0) {
                if (dequeue_pos_.compare_exchange_weak(
                        pos, pos + 1, std::memory_order_relaxed, std::memory_order_relaxed)) {
                    const std::uintptr_t item = c.data;
                    c.seq.store(pos + capacity, std::memory_order_release);
                    return item;
                }
            } else if (diff < 0) {
                break;
            } else {
                pos = dequeue_pos_.load(std::memory_order_relaxed);
            }
        }
        if (!overflow_nonempty_.load(std::memory_order_acquire)) return 0;
        std::lock_guard lk(overflow_mtx_);
        if (overflow_.empty()) {
            overflow_nonempty_.store(false, std::memory_order_relaxed);
            return 0;
        }
        const std::uintptr_t item = overflow_.front();
        overflow_.pop_front();
        if (overflow_.empty()) overflow_nonempty_.store(false, std::memory_order_relaxed);
        return item;
    }
};

class unified_runtime {
public:
    struct worker_tls {
        unified_runtime* runtime = nullptr;
        spmc_queue* local_deque = nullptr;
        unsigned shard_index = 0;
        unsigned pinned_depth = 0;
        bool is_substitute = false;

        std::uintptr_t lifo_slot = 0;
        unsigned lifo_streak = 0;
        std::uint32_t rng_state = 0x9e3779b9u;

        // Zero-atomic shard-affinitized FIFO ring (`post_on` + local poller wakes);
        // flushed to `shard::mailbox` whenever `enter_pin` yields shard ownership.
        static constexpr unsigned aff_cap = 4096;
        std::array<std::uintptr_t, aff_cap> aff_ring{};
        unsigned aff_head = 0;
        unsigned aff_tail = 0;
        unsigned deque_cadence = 0;

        [[nodiscard]] unsigned aff_size() const noexcept { return aff_tail - aff_head; }
        [[nodiscard]] bool has_aff() const noexcept { return aff_head != aff_tail; }
        bool push_aff(std::uintptr_t item) noexcept {
            if (aff_tail - aff_head == aff_cap) return false;
            aff_ring[aff_tail++ & (aff_cap - 1u)] = item;
            return true;
        }
        std::uintptr_t pop_aff() noexcept {
            return has_aff() ? aff_ring[aff_head++ & (aff_cap - 1u)] : 0;
        }
    };

    struct alignas(128) shard {
        spmc_queue deque;   // Unpinned work-stealable queue (`post`, `post_task`, `par`)
        mpmc_inbox mailbox; // Shard-affinitized cross-thread inbox (`post_on`, substitutes)
        std::unique_ptr<shard_poller> poller;
        std::atomic<unsigned> substitutes_live{0};
        unsigned pins = 0;
        unsigned substitutes = 0;

        shard() : poller(make_shard_poller()) {}
    };

private:
    inline static thread_local worker_tls* tls_ = nullptr;

    std::vector<std::unique_ptr<shard>> shards_;
    mpmc_inbox global_injector_;
    std::vector<std::thread> core_threads_;

    alignas(128) std::atomic<std::uint64_t> idle_mask_{0};
    std::atomic<unsigned> extra_idle_{0};
    std::atomic<bool> stopping_{false};

    std::mutex pin_mtx_;
    std::condition_variable pin_cv_;
    unsigned living_substitutes_ = 0;

    static void execute_item(std::uintptr_t item) noexcept {
        if (item & 1u) {
            auto* node = reinterpret_cast<task_node*>(item & ~std::uintptr_t(1));
            node->invoke(node);
        } else {
            std::coroutine_handle<>::from_address(reinterpret_cast<void*>(item)).resume();
        }
    }

    static std::uint32_t xorshift32(std::uint32_t& s) noexcept {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }

    void push_aff_or_mailbox(worker_tls& ctx, std::uintptr_t item) {
        if (!ctx.is_substitute && ctx.pinned_depth == 0 && ctx.push_aff(item)) return;
        shards_[ctx.shard_index]->mailbox.push(item);
    }

    void push_stealable_overflow(worker_tls& ctx, std::uintptr_t item) {
        if (ctx.local_deque && ctx.pinned_depth == 0 && ctx.local_deque->push(item)) return;
        shards_[ctx.shard_index]->mailbox.push(item);
    }

    unsigned current_shard_qlen(const worker_tls& ctx) const noexcept {
        const auto& s = *shards_[ctx.shard_index];
        return (ctx.lifo_slot != 0 ? 1u : 0u) +
               ctx.aff_size() +
               s.deque.size() +
               static_cast<unsigned>(s.mailbox.approx_size());
    }

    std::uintptr_t pop_local_work(worker_tls& ctx) noexcept {
        if (ctx.lifo_slot != 0 && ctx.lifo_streak < 3u) {
            ++ctx.lifo_streak;
            return std::exchange(ctx.lifo_slot, 0);
        }
        ctx.lifo_streak = 0;

        if (((++ctx.deque_cadence & 3u) == 0u) && ctx.local_deque && !ctx.local_deque->empty()) {
            if (const auto item = ctx.local_deque->pop()) return item;
        }
        if (const auto item = ctx.pop_aff()) return item;
        if (const auto item = shards_[ctx.shard_index]->mailbox.pop()) {
            // Drain cross-thread shard-affinitized batch into zero-atomic `aff_ring`
            if (!ctx.is_substitute && ctx.pinned_depth == 0) {
                for (unsigned k = 0; k < 63u; ++k) {
                    const auto extra = shards_[ctx.shard_index]->mailbox.pop();
                    if (!extra) break;
                    if (!ctx.push_aff(extra)) {
                        shards_[ctx.shard_index]->mailbox.push(extra);
                        break;
                    }
                }
            }
            return item;
        }
        if (ctx.local_deque) {
            if (const auto item = ctx.local_deque->pop()) return item;
        }
        if (ctx.lifo_slot != 0) {
            return std::exchange(ctx.lifo_slot, 0);
        }
        return global_injector_.pop();
    }

    std::uintptr_t steal_from_peers(worker_tls& ctx) noexcept {
        const unsigned n = static_cast<unsigned>(shards_.size());
        if (n <= 1 && ctx.local_deque != nullptr) return 0;

        const unsigned start = xorshift32(ctx.rng_state) % n;
        std::int64_t cached_now = 0;
        for (unsigned step = 0; step < n; ++step) {
            const unsigned v = (start + step) % n;
            auto& victim = *shards_[v];
            if (&victim.deque != ctx.local_deque && !victim.deque.empty()) {
                if (const auto stolen = victim.deque.steal_batch(ctx.local_deque)) {
                    return stolen;
                }
            }
            const auto dl = victim.poller->next_timer_deadline_ns();
            if (dl != no_deadline_ns) {
                if (cached_now == 0) cached_now = now_ns();
                if (cached_now >= dl) {
                    (void)victim.poller->sweep_timers(v);
                }
            }
        }
        return 0;
    }

    bool any_stealable_work(unsigned self_idx) const noexcept {
        if (!shards_[self_idx]->mailbox.empty()) return true;
        if (!shards_[self_idx]->deque.empty()) return true;
        if (!global_injector_.empty()) return true;
        for (std::size_t i = 0; i < shards_.size(); ++i) {
            if (!shards_[i]->deque.empty()) return true;
        }
        return false;
    }

    void worker_loop(unsigned index, bool is_substitute) {
#if defined(__APPLE__)
        (void)::pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
        worker_tls ctx{};
        ctx.runtime = this;
        ctx.local_deque = is_substitute ? nullptr : &shards_[index]->deque;
        ctx.shard_index = index;
        ctx.is_substitute = is_substitute;
        ctx.rng_state = 0x9e3779b9u ^ (index * 0x85ebca6bu + (is_substitute ? 0xc2b2ae35u : 0u));
        tls_ = &ctx;

        auto& my_shard = *shards_[index];
        unsigned gen_ticks = 0;
        unsigned gen_budget = 32;
        std::int64_t kernel_deadline_ns = 0;
        bool sub_accounted = false;

        while (!stopping_.load(std::memory_order_acquire)) {
            std::uintptr_t item = pop_local_work(ctx);
            if (!item) {
                gen_ticks = 0;
                if (my_shard.poller->sweep_user_space(index, false) > 0) {
                    item = pop_local_work(ctx);
                    gen_budget = std::clamp<unsigned>(current_shard_qlen(ctx) + 1u, 8u, 64u);
                }
                if (!item) {
                    item = steal_from_peers(ctx);
                    if (item) {
                        gen_budget = std::clamp<unsigned>(current_shard_qlen(ctx) + 1u, 8u, 64u);
                    }
                }
            }

            if (item) {
                execute_item(item);
                ++gen_ticks;

                if ((gen_ticks & 15u) == 0u) {
                    const auto dl = my_shard.poller->next_timer_deadline_ns();
                    const bool has_kern = my_shard.poller->has_kernel_work();
                    if (dl != no_deadline_ns || has_kern) {
                        const auto now = now_ns();
                        if (dl != no_deadline_ns && now >= dl) {
                            (void)my_shard.poller->sweep_timers(index);
                        }
                        if (has_kern && now >= kernel_deadline_ns) {
                            kernel_deadline_ns = now + 200000LL;
                            (void)my_shard.poller->poll(index, false, 0);
                        }
                    }
                }

                if (gen_ticks >= gen_budget) {
                    if (const auto ext = global_injector_.pop()) {
                        push_stealable_overflow(ctx, ext);
                    }
                    (void)my_shard.poller->sweep_user_space(index, true);
                    gen_ticks = 0;
                    gen_budget = std::clamp<unsigned>(current_shard_qlen(ctx), 8u, 64u);
                }
                continue;
            }

            gen_ticks = 0;
            kernel_deadline_ns = 0;

            if (my_shard.poller->has_any_work()) {
                (void)my_shard.poller->poll(index, false, 0);
                if (ctx.lifo_slot != 0 || ctx.has_aff() ||
                    !my_shard.deque.empty() || !my_shard.mailbox.empty()) {
                    gen_budget = std::clamp<unsigned>(current_shard_qlen(ctx), 8u, 64u);
                    continue;
                }
            }

            if (is_substitute) {
                std::unique_lock lk(pin_mtx_);
                if (my_shard.substitutes > my_shard.pins && !any_stealable_work(index)) {
                    --my_shard.substitutes;
                    my_shard.substitutes_live.store(my_shard.substitutes, std::memory_order_relaxed);
                    sub_accounted = true;
                    break;
                }
                lk.unlock();
                (void)my_shard.poller->poll(index, true, 1000000LL);
                continue;
            }

            const bool mask_tracked = index < 64u;
            const std::uint64_t my_bit = mask_tracked ? (std::uint64_t{1} << index) : 0u;
            if (mask_tracked) {
                idle_mask_.fetch_or(my_bit, std::memory_order_seq_cst);
            } else {
                extra_idle_.fetch_add(1, std::memory_order_seq_cst);
            }

            if (!stopping_.load(std::memory_order_seq_cst) &&
                ctx.lifo_slot == 0 && !ctx.has_aff() && !any_stealable_work(index)) {
                (void)my_shard.poller->poll(index, true, no_deadline_ns);
            }

            if (mask_tracked) {
                idle_mask_.fetch_and(~my_bit, std::memory_order_relaxed);
            } else {
                extra_idle_.fetch_sub(1, std::memory_order_relaxed);
            }
        }

        if (ctx.lifo_slot) my_shard.mailbox.push(std::exchange(ctx.lifo_slot, 0));
        while (const auto r = ctx.pop_aff()) my_shard.mailbox.push(r);

        tls_ = nullptr;
        slab_retire_thread_cache();

        if (is_substitute) {
            std::lock_guard lk(pin_mtx_);
            if (!sub_accounted) {
                --my_shard.substitutes;
                my_shard.substitutes_live.store(my_shard.substitutes, std::memory_order_relaxed);
            }
            --living_substitutes_;
            pin_cv_.notify_all();
        }
    }

    void wake_shard_if_parked(unsigned target) noexcept {
        if (target < 64u) {
            const std::uint64_t bit = std::uint64_t{1} << target;
            if ((idle_mask_.load(std::memory_order_seq_cst) & bit) != 0) {
                if (idle_mask_.fetch_and(~bit, std::memory_order_acq_rel) & bit) {
                    shards_[target]->poller->wake();
                    return;
                }
            }
        } else if (extra_idle_.load(std::memory_order_seq_cst) != 0) {
            shards_[target]->poller->wake();
            return;
        }
        if (shards_[target]->substitutes_live.load(std::memory_order_relaxed) != 0) {
            shards_[target]->poller->wake();
        }
    }

public:
    explicit unified_runtime(unsigned thread_count) {
        (void)slab_allocate(64);
        slab_retire_thread_cache();

        shards_.reserve(thread_count);
        for (unsigned i = 0; i < thread_count; ++i) {
            shards_.push_back(std::make_unique<shard>());
        }
        core_threads_.reserve(thread_count);
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            for (unsigned i = 0; i < thread_count; ++i) {
                core_threads_.emplace_back([this, i] { worker_loop(i, false); });
            }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            shutdown();
            throw;
        }
#endif
    }

    void shutdown() noexcept {
        stopping_.store(true, std::memory_order_seq_cst);
        for (auto& s : shards_) s->poller->wake();
        pin_cv_.notify_all();
        for (auto& t : core_threads_) {
            if (t.joinable()) t.join();
        }
        core_threads_.clear();
        std::unique_lock lk(pin_mtx_);
        pin_cv_.wait(lk, [&] { return living_substitutes_ == 0; });
    }

    ~unified_runtime() { shutdown(); }

    static unified_runtime& instance(unsigned requested = 0) {
        static unified_runtime rt([requested] {
            const unsigned hw = std::thread::hardware_concurrency();
            const unsigned n = requested ? requested : (hw ? hw : 1u);
            return std::max(1u, n);
        }());
        return rt;
    }

    [[nodiscard]] unsigned size() const noexcept {
        return static_cast<unsigned>(shards_.size());
    }

    [[nodiscard]] static worker_tls* current_tls() noexcept { return tls_; }

    [[nodiscard]] bool on_this_runtime() const noexcept {
        return tls_ && tls_->runtime == this;
    }

    [[nodiscard]] bool current_has_backlog() const noexcept {
        if (!tls_ || tls_->runtime != this || tls_->pinned_depth != 0) return true;
        if (tls_->lifo_slot != 0 || tls_->has_aff()) return true;
        auto& s = *shards_[tls_->shard_index];
        return !s.mailbox.empty() || !s.deque.empty() || s.poller->has_inbox_work();
    }

    [[nodiscard]] bool prepare_inline_compute() noexcept {
        if (!tls_ || tls_->runtime != this || tls_->pinned_depth != 0) return false;
        auto& s = *shards_[tls_->shard_index];
        const auto dl = s.poller->next_timer_deadline_ns();
        if (dl != no_deadline_ns && now_ns() >= dl) {
            (void)s.poller->sweep_timers(tls_->shard_index);
        }
        if (!s.deque.empty() &&
            (idle_mask_.load(std::memory_order_relaxed) != 0 ||
             extra_idle_.load(std::memory_order_relaxed) != 0)) {
            wake_one_idle();
        }
        return true;
    }

    [[nodiscard]] bool shard_has_runnable(unsigned idx) const noexcept {
        if (tls_ && tls_->shard_index == idx && tls_->pinned_depth == 0 &&
            (tls_->lifo_slot != 0 || tls_->has_aff())) {
            return true;
        }
        return any_stealable_work(idx);
    }

    [[nodiscard]] shard_poller* poller_for(std::uintptr_t key) noexcept {
        if (shards_.empty()) return nullptr;
        return shards_[key % shards_.size()]->poller.get();
    }

    void wake_one_idle() noexcept {
        std::uint64_t mask = idle_mask_.load(std::memory_order_seq_cst);
        while (mask != 0) {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            const std::uint64_t bit = std::uint64_t{1} << idx;
            if (idle_mask_.compare_exchange_weak(
                    mask, mask & ~bit, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                shards_[idx]->poller->wake();
                return;
            }
        }
        if (extra_idle_.load(std::memory_order_relaxed) != 0) {
            for (std::size_t i = 64; i < shards_.size(); ++i) {
                shards_[i]->poller->wake();
            }
        }
    }

    void wake_n_idle(unsigned count) noexcept {
        if (count == 0) return;
        std::uint64_t mask = idle_mask_.load(std::memory_order_seq_cst);
        unsigned woken = 0;
        while (mask != 0 && woken < count) {
            const unsigned idx = static_cast<unsigned>(std::countr_zero(mask));
            const std::uint64_t bit = std::uint64_t{1} << idx;
            if (idle_mask_.compare_exchange_weak(
                    mask, mask & ~bit, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                shards_[idx]->poller->wake();
                ++woken;
            }
        }
        if (woken < count && extra_idle_.load(std::memory_order_relaxed) != 0) {
            for (std::size_t i = 64; i < shards_.size() && woken < count; ++i, ++woken) {
                shards_[i]->poller->wake();
            }
        }
    }

    void publish_ready_from_poller(unsigned idx, std::coroutine_handle<> handle, bool urgent) noexcept {
        const auto raw = reinterpret_cast<std::uintptr_t>(handle.address());
        if (tls_ && tls_->runtime == this && tls_->shard_index == idx && tls_->pinned_depth == 0) {
            if (urgent) {
                if (tls_->lifo_slot != 0) {
                    push_aff_or_mailbox(*tls_, std::exchange(tls_->lifo_slot, 0));
                }
                tls_->lifo_slot = raw;
                tls_->lifo_streak = 0;
                return;
            }
            if (tls_->lifo_slot == 0) {
                tls_->lifo_slot = raw;
                return;
            }
            push_aff_or_mailbox(*tls_, raw);
            return;
        }
        shards_[idx]->mailbox.push(raw);
        if (!tls_ || tls_->shard_index != idx || tls_->pinned_depth != 0) {
            wake_shard_if_parked(idx);
        }
    }

    void post_item(std::uintptr_t item, bool wake_peer) {
        if (on_this_runtime() && tls_->pinned_depth == 0) {
            if (tls_->local_deque && tls_->local_deque->push(item)) {
                if (wake_peer) wake_one_idle();
                return;
            }
            shards_[tls_->shard_index]->mailbox.push(item);
            if (wake_peer) wake_one_idle();
            return;
        }
        if (on_this_runtime()) {
            shards_[tls_->shard_index]->mailbox.push(item);
            wake_shard_if_parked(tls_->shard_index);
            if (wake_peer) wake_one_idle();
            return;
        }
        global_injector_.push(item);
        wake_one_idle();
    }

    void post_lifo_or_global(std::uintptr_t item) {
        if (on_this_runtime() && tls_->pinned_depth == 0) {
            if (tls_->lifo_slot == 0) {
                tls_->lifo_slot = item;
                return;
            }
            const auto prev = std::exchange(tls_->lifo_slot, item);
            if (tls_->local_deque && tls_->local_deque->push(prev)) {
                if (idle_mask_.load(std::memory_order_relaxed) != 0) wake_one_idle();
                return;
            }
            shards_[tls_->shard_index]->mailbox.push(prev);
            wake_one_idle();
            return;
        }
        post_item(item, true);
    }

    void post_to_shard(unsigned target, std::uintptr_t item) {
        target %= size();
        if (on_this_runtime() && tls_->shard_index == target &&
            !tls_->is_substitute && tls_->pinned_depth == 0) {
            if (tls_->push_aff(item)) return;
        }
        shards_[target]->mailbox.push(item);
        if (!on_this_runtime() || tls_->shard_index != target || tls_->pinned_depth != 0) {
            wake_shard_if_parked(target);
        }
    }

    void heartbeat_local() noexcept {
        if (!on_this_runtime()) return;
        const auto dl = shards_[tls_->shard_index]->poller->next_timer_deadline_ns();
        if (dl != no_deadline_ns && now_ns() >= dl) {
            (void)shards_[tls_->shard_index]->poller->sweep_timers(tls_->shard_index);
        }
    }

    bool help_one_while_joining() noexcept {
        if (on_this_runtime() && tls_->pinned_depth == 0) {
            std::uintptr_t item = pop_local_work(*tls_);
            if (!item) item = steal_from_peers(*tls_);
            if (item) {
                execute_item(item);
                return true;
            }
        }
        return false;
    }

    unsigned enter_pin() {
        if (!on_this_runtime()) return ~0u;
        const unsigned idx = tls_->shard_index;
        ++tls_->pinned_depth;
        auto& s = *shards_[idx];
        if (tls_->lifo_slot != 0) {
            s.mailbox.push(std::exchange(tls_->lifo_slot, 0));
        }
        while (const auto r = tls_->pop_aff()) {
            s.mailbox.push(r);
        }
        {
            std::lock_guard lk(pin_mtx_);
            if (s.substitutes <= s.pins) {
                ++s.substitutes;
                s.substitutes_live.store(s.substitutes, std::memory_order_relaxed);
                ++living_substitutes_;
                std::thread([this, idx] { worker_loop(idx, true); }).detach();
            }
            ++s.pins;
        }
        s.poller->wake();
        return idx;
    }

    void leave_pin(unsigned idx) noexcept {
        if (idx == ~0u) return;
        if (tls_ && tls_->pinned_depth > 0) --tls_->pinned_depth;
        std::lock_guard lk(pin_mtx_);
        --shards_[idx]->pins;
        shards_[idx]->poller->wake();
        pin_cv_.notify_all();
    }
};

inline std::atomic<std::size_t> g_default_grain{4096};
inline std::atomic<std::size_t> g_default_window{64};

struct parallel_range_batch {
    struct alignas(128) slot_cursor {
        std::atomic<std::size_t> cur{0};
        std::size_t end = 0;
    };

    struct helper_task : task_node {
        parallel_range_batch* batch = nullptr;
        unsigned slot_id = 0;
    };

    void* user_ctx = nullptr;
    range_chunk_fn user_fn = nullptr;
    std::size_t grain = 1;
    std::size_t max_chunk = 16;
    unsigned num_slots = 1;
    bool ordered_static = false;

    std::atomic<unsigned> remaining_helpers{0};
    std::atomic<std::uintptr_t> waiter_parker{0};
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    std::atomic<bool> has_exception{false};
    std::mutex exc_mtx;
    std::exception_ptr captured_exc;
#endif

    slot_cursor* cursors = nullptr;

    void run_slot(unsigned my_slot) noexcept {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            if (ordered_static) {
                auto& c = cursors[my_slot];
                const std::size_t first = c.cur.exchange(c.end, std::memory_order_acq_rel);
                if (first < c.end) {
                    user_fn(user_ctx, my_slot, first, c.end);
                }
                executor::heartbeat();
                return;
            }

            {
                auto& own = cursors[my_slot];
                std::size_t pos = own.cur.load(std::memory_order_relaxed);
                while (pos < own.end) {
                    const std::size_t rem = own.end - pos;
                    const std::size_t guided = std::max(grain, (rem + 3u) >> 2);
                    const std::size_t step = std::min(rem, std::min(max_chunk, guided));
                    const std::size_t next_pos = pos + step;
                    if (own.cur.compare_exchange_weak(
                            pos, next_pos, std::memory_order_relaxed, std::memory_order_relaxed)) {
                        user_fn(user_ctx, my_slot, pos, next_pos);
                        executor::heartbeat();
                        pos = own.cur.load(std::memory_order_relaxed);
                    }
                }
            }

            for (unsigned step_idx = 1; step_idx < num_slots; ++step_idx) {
                const unsigned victim_id = (my_slot + step_idx) % num_slots;
                auto& victim = cursors[victim_id];
                std::size_t pos = victim.cur.load(std::memory_order_relaxed);
                while (pos < victim.end) {
                    const std::size_t rem = victim.end - pos;
                    const std::size_t half = std::max(grain, (rem + 1u) >> 1);
                    const std::size_t take = std::min(rem, std::min(max_chunk, half));
                    const std::size_t next_pos = pos + take;
                    if (victim.cur.compare_exchange_weak(
                            pos, next_pos, std::memory_order_relaxed, std::memory_order_relaxed)) {
                        user_fn(user_ctx, my_slot, pos, next_pos);
                        executor::heartbeat();
                        pos = victim.cur.load(std::memory_order_relaxed);
                    }
                }
            }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            std::lock_guard lk(exc_mtx);
            if (!captured_exc) {
                captured_exc = std::current_exception();
                has_exception.store(true, std::memory_order_release);
            }
        }
#endif
    }

    static void invoke_helper(task_node* raw) noexcept {
        auto* h = static_cast<helper_task*>(raw);
        auto* batch = h->batch;
        batch->run_slot(h->slot_id);
        if (batch->remaining_helpers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            const auto p = batch->waiter_parker.exchange(1u, std::memory_order_acq_rel);
            if (p > 1u) {
                reinterpret_cast<thread_parker*>(p)->unpark();
            }
        }
    }
};

} // namespace

UNIPAR_API void scheduler_publish_ready(unsigned shard_index, std::coroutine_handle<> handle,
                                      bool urgent) noexcept {
    unified_runtime::instance().publish_ready_from_poller(shard_index, handle, urgent);
}

UNIPAR_API bool scheduler_shard_has_runnable(unsigned shard_index) noexcept {
    return unified_runtime::instance().shard_has_runnable(shard_index);
}

UNIPAR_API shard_poller* scheduler_poller_for(std::uintptr_t affinity_key) noexcept {
    return unified_runtime::instance().poller_for(affinity_key);
}

UNIPAR_API unsigned executor::worker_count() noexcept {
    return unified_runtime::instance().size();
}

UNIPAR_API std::optional<unsigned> executor::current_worker() noexcept {
    if (auto* tls = unified_runtime::current_tls()) return tls->shard_index;
    return std::nullopt;
}

UNIPAR_API bool executor::on_worker() noexcept {
    return unified_runtime::instance().on_this_runtime();
}

UNIPAR_API bool executor::current_worker_has_backlog() noexcept {
    return unified_runtime::instance().current_has_backlog();
}

UNIPAR_API bool executor::prepare_inline_compute() noexcept {
    return unified_runtime::instance().prepare_inline_compute();
}

UNIPAR_API void executor::post(std::coroutine_handle<> handle) {
    unified_runtime::instance().post_item(
        reinterpret_cast<std::uintptr_t>(handle.address()), true);
}

UNIPAR_API void executor::post_local_or_global(std::coroutine_handle<> handle) {
    unified_runtime::instance().post_lifo_or_global(
        reinterpret_cast<std::uintptr_t>(handle.address()));
}

UNIPAR_API void executor::post_on(unsigned worker, std::coroutine_handle<> handle) {
    unified_runtime::instance().post_to_shard(
        worker, reinterpret_cast<std::uintptr_t>(handle.address()));
}

UNIPAR_API void executor::post_task(task_node& node, bool wake_peer) {
    unified_runtime::instance().post_item(
        reinterpret_cast<std::uintptr_t>(&node) | 1u, wake_peer);
}

UNIPAR_API void executor::heartbeat() noexcept {
    unified_runtime::instance().heartbeat_local();
}

UNIPAR_API pin_guard::pin_guard()
    : slot_(unified_runtime::instance().enter_pin()) {}

UNIPAR_API pin_guard::~pin_guard() {
    if (slot_ != ~0u) unified_runtime::instance().leave_pin(slot_);
}

UNIPAR_API void sync_wait_latch::complete() noexcept {
    const auto prev = parker_or_done_.exchange(1u, std::memory_order_acq_rel);
    if (prev > 1u) {
        reinterpret_cast<thread_parker*>(prev)->unpark();
    }
}

UNIPAR_API void sync_wait_latch::wait() noexcept {
    for (int spin = 0; spin < 256; ++spin) {
        if (parker_or_done_.load(std::memory_order_acquire) == 1u) return;
        cpu_relax();
    }
    auto& parker = local_parker();
    parker.reset();
    std::uintptr_t expected = 0;
    if (parker_or_done_.compare_exchange_strong(
            expected, reinterpret_cast<std::uintptr_t>(&parker),
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        parker.park();
    }
}

UNIPAR_API std::size_t default_grain_size() noexcept {
    return g_default_grain.load(std::memory_order_relaxed);
}

UNIPAR_API std::size_t default_io_window() noexcept {
    return g_default_window.load(std::memory_order_relaxed);
}

UNIPAR_API void parallel_Execute_ranges(std::size_t count, std::size_t grain,
                                      bool ordered_static, void* ctx, range_chunk_fn fn) {
    auto& rt = unified_runtime::instance();
    const std::size_t eff_grain = std::max<std::size_t>(1, grain);
    const std::size_t max_tiles = 1 + (count - 1) / eff_grain;
    const unsigned workers = static_cast<unsigned>(
        std::min<std::size_t>(rt.size(), max_tiles));

    if (workers <= 1) {
        fn(ctx, 0u, 0, count);
        return;
    }

    static constexpr unsigned stack_cap = 64;
    std::array<parallel_range_batch::slot_cursor, stack_cap> stack_cursors{};
    std::array<parallel_range_batch::helper_task, stack_cap> stack_helpers{};
    std::unique_ptr<parallel_range_batch::slot_cursor[]> heap_cursors;
    std::unique_ptr<parallel_range_batch::helper_task[]> heap_helpers;

    auto* cursors = stack_cursors.data();
    auto* helpers = stack_helpers.data();
    if (workers > stack_cap) {
        heap_cursors = std::make_unique<parallel_range_batch::slot_cursor[]>(workers);
        heap_helpers = std::make_unique<parallel_range_batch::helper_task[]>(workers - 1);
        cursors = heap_cursors.get();
        helpers = heap_helpers.get();
    }

    const std::size_t base_width = count / workers;
    const std::size_t rem = count % workers;
    std::size_t offset = 0;
    for (unsigned s = 0; s < workers; ++s) {
        const std::size_t len = base_width + (s < rem ? 1u : 0u);
        cursors[s].cur.store(offset, std::memory_order_relaxed);
        cursors[s].end = offset + len;
        offset += len;
    }

    const std::size_t dynamic_cap = std::max<std::size_t>(
        eff_grain * 16u,
        std::min<std::size_t>(eff_grain * 64u, count / (std::size_t{workers} * 32u)));

    parallel_range_batch batch{};
    batch.user_ctx = ctx;
    batch.user_fn = fn;
    batch.grain = eff_grain;
    batch.max_chunk = dynamic_cap;
    batch.num_slots = workers;
    batch.ordered_static = ordered_static;
    batch.cursors = cursors;
    batch.remaining_helpers.store(workers - 1, std::memory_order_release);

    for (unsigned i = 1; i < workers; ++i) {
        auto& h = helpers[i - 1];
        h.invoke = &parallel_range_batch::invoke_helper;
        h.next = nullptr;
        h.batch = &batch;
        h.slot_id = i;
        rt.post_item(reinterpret_cast<std::uintptr_t>(&h) | 1u, false);
    }
    rt.wake_n_idle(workers - 1);

    batch.run_slot(0u);

    while (batch.remaining_helpers.load(std::memory_order_acquire) != 0) {
        if (rt.help_one_while_joining()) continue;
        bool finished = false;
        for (int spin = 0; spin < 256; ++spin) {
            if (batch.remaining_helpers.load(std::memory_order_acquire) == 0) {
                finished = true;
                break;
            }
            cpu_relax();
        }
        if (finished) break;
        if (rt.on_this_runtime()) {
            std::this_thread::yield();
            continue;
        }
        auto& parker = local_parker();
        parker.reset();
        std::uintptr_t expected = 0;
        if (batch.waiter_parker.compare_exchange_strong(
                expected, reinterpret_cast<std::uintptr_t>(&parker),
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            if (batch.remaining_helpers.load(std::memory_order_acquire) != 0) {
                parker.park();
            }
            break;
        }
        break;
    }

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    if (batch.has_exception.load(std::memory_order_acquire) && batch.captured_exc) {
        std::rethrow_exception(batch.captured_exc);
    }
#endif
}

} // namespace unipar::detail

namespace unipar {

UNIPAR_API void configure(execution_options options) {
    auto& rt = detail::unified_runtime::instance(options.num_threads);
    if (options.num_threads && options.num_threads != rt.size()) std::terminate();
    detail::g_default_grain.store(std::max<std::size_t>(1, options.min_grain), std::memory_order_relaxed);
    detail::g_default_window.store(std::max<std::size_t>(1, options.max_concurrency), std::memory_order_relaxed);
}

} // namespace unipar

// src/process.cpp

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#elif defined(__APPLE__)
#include <crt_externs.h>
#include <mach/mach.h>
#endif
#if !defined(__APPLE__)
extern char** environ;
#endif
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace unipar::detail {
namespace {

inline std::mutex g_region_mtx;
inline std::unordered_map<std::string, shared_region*> g_local_regions;
inline thread_local std::vector<std::unique_ptr<shared_region>> g_worker_regions;

inline std::mutex g_kernel_mtx;
inline std::vector<kernel_entry>& kernel_table() {
    static std::vector<kernel_entry> table;
    return table;
}

inline std::string g_executable_path;
inline constexpr char kWorkerFlag[] = "--unipar-worker";

#if defined(_WIN32)
inline bool win_byte_read(HANDLE handle, char& byte) noexcept {
    DWORD size = 0;
    return ::ReadFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
inline bool win_byte_write(HANDLE handle, char byte) noexcept {
    DWORD size = 0;
    return ::WriteFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
#else
inline constexpr int kWorkerSocket = 3;

inline bool posix_byte_read(int sock, char& byte) noexcept {
    ssize_t n;
    do {
        n = ::recv(sock, &byte, 1, 0);
    } while (n < 0 && errno == EINTR);
    return n == 1;
}

inline bool posix_byte_write(int sock, char byte) noexcept {
    ssize_t n;
#if defined(MSG_NOSIGNAL)
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    do {
        n = ::send(sock, &byte, 1, flags);
    } while (n < 0 && errno == EINTR);
    return n == 1;
}
#endif

} // namespace

// ----------------------------------------------------------------------------
// Cross-Platform OS Shared Memory (`shared_region`)
// ----------------------------------------------------------------------------
UNIPAR_API shared_region::~shared_region() {
#if defined(_WIN32)
    if (address_) ::UnmapViewOfFile(address_);
    if (os_handle_) ::CloseHandle(reinterpret_cast<HANDLE>(os_handle_));
#else
    if (address_) ::munmap(address_, size_);
    if (creator_ && name[0] != '\0') {
        if (file_backed_) ::unlink(name.data());
        else ::shm_unlink(name.data());
    }
#endif
}

UNIPAR_API bool shared_region::create(std::size_t bytes) {
    static std::atomic<unsigned long long> seq{0};
    const auto id = seq.fetch_add(1, std::memory_order_relaxed);
    size_ = bytes;

#if defined(_WIN32)
    std::snprintf(name.data(), name.size(), "Local\\sk_%lx_%llx",
                  static_cast<unsigned long>(::GetCurrentProcessId()), id);
    const auto total = static_cast<std::uint64_t>(bytes);
    HANDLE mapping = ::CreateFileMappingA(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        static_cast<DWORD>(total >> 32), static_cast<DWORD>(total), name.data());
    if (!mapping || ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (mapping) ::CloseHandle(mapping);
        return false;
    }
    os_handle_ = reinterpret_cast<std::uintptr_t>(mapping);
    address_ = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
    return address_ != nullptr;
#else
    const auto pid = static_cast<unsigned long>(::getpid());
    const auto tick = static_cast<unsigned long>(now_ns() & 0xffffful);
    // Keep POSIX `shm_open` name strictly <= 30 bytes for XNU (`PSHM_NAMELEN = 31`).
    std::snprintf(name.data(), name.size(), "/sk%lx_%lx_%llx", pid, tick, id);
    int fd = ::shm_open(name.data(), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd >= 0) {
        file_backed_ = false;
        creator_ = true;
    } else if (errno == EPERM || errno == EACCES || errno == ENOSYS || errno == ENOENT) {
        // Sandboxed macOS Seatbelt / container environments without `/dev/shm`
        // block `shm_open` with EPERM; transparently fall back to `/tmp` MAP_SHARED.
        std::snprintf(name.data(), name.size(), "/tmp/sk%lx_%lx_%llx", pid, tick, id);
        fd = ::open(name.data(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        file_backed_ = true;
        creator_ = true;
    } else {
        return false;
    }

    if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
        void* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) address_ = ptr;
    }
    ::close(fd);
    if (!address_) {
        if (file_backed_) ::unlink(name.data());
        else ::shm_unlink(name.data());
        creator_ = false;
        return false;
    }
    return true;
#endif
}

UNIPAR_API bool shared_region::open(shm_name key, std::size_t minimum) {
    name = key;
#if defined(_WIN32)
    HANDLE mapping = ::OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.data());
    if (!mapping) return false;
    os_handle_ = reinterpret_cast<std::uintptr_t>(mapping);
    address_ = ::MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    MEMORY_BASIC_INFORMATION info{};
    if (address_ && ::VirtualQuery(address_, &info, sizeof(info))) {
        size_ = info.RegionSize;
    }
    return address_ && size_ >= minimum;
#else
    file_backed_ = std::strncmp(name.data(), "/tmp/", 5) == 0;
    const int fd = file_backed_
        ? ::open(name.data(), O_RDWR | O_CLOEXEC, 0)
        : ::shm_open(name.data(), O_RDWR, 0);
    if (fd < 0) return false;
    struct stat info{};
    if (::fstat(fd, &info) == 0 && info.st_size > 0) {
        size_ = static_cast<std::size_t>(info.st_size);
        void* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr != MAP_FAILED) address_ = ptr;
    }
    ::close(fd);
    return address_ && size_ >= minimum;
#endif
}

UNIPAR_API void register_local_region(const shm_name& name, shared_region* region) {
    std::lock_guard lk(g_region_mtx);
    g_local_regions.emplace(name.data(), region);
}

UNIPAR_API void unregister_local_region(const shm_name& name) noexcept {
    std::lock_guard lk(g_region_mtx);
    g_local_regions.erase(name.data());
}

UNIPAR_API void* resolve_region(shm_name name, std::size_t offset, std::size_t size) {
    auto slice = [&](shared_region& region) -> void* {
        if (offset > region.size() || size > region.size() - offset) std::terminate();
        return static_cast<std::byte*>(region.data()) + offset;
    };
    {
        std::lock_guard lk(g_region_mtx);
        if (auto it = g_local_regions.find(name.data()); it != g_local_regions.end()) {
            return slice(*it->second);
        }
    }
    for (auto& cached : g_worker_regions) {
        if (cached->name == name) return slice(*cached);
    }
    auto opened = std::make_unique<shared_region>();
    if (!opened->open(name)) std::terminate();
    void* ptr = slice(*opened);
    g_worker_regions.push_back(std::move(opened));
    return ptr;
}

// ----------------------------------------------------------------------------
// Isolated Worker Process (`worker_process` & `run_worker_main`)
// ----------------------------------------------------------------------------
UNIPAR_API worker_process::~worker_process() { reset(); }

UNIPAR_API bool worker_process::running() const noexcept {
#if defined(_WIN32)
    return pid_ != -1 && pid_ != 0;
#else
    return pid_ != -1;
#endif
}

UNIPAR_API void worker_process::reset() noexcept {
#if defined(_WIN32)
    if (in_handle_ != -1 && in_handle_ != 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(std::exchange(in_handle_, -1)));
    }
    if (out_handle_ != -1 && out_handle_ != 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(std::exchange(out_handle_, -1)));
    }
    if (pid_ != -1 && pid_ != 0) {
        HANDLE proc = reinterpret_cast<HANDLE>(std::exchange(pid_, -1));
        ::WaitForSingleObject(proc, INFINITE);
        ::CloseHandle(proc);
    }
#else
    if (in_handle_ != -1) {
        ::close(static_cast<int>(std::exchange(in_handle_, -1)));
        out_handle_ = -1;
    }
    if (pid_ != -1) {
        int status = 0;
        const auto child = static_cast<pid_t>(pid_);
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
    }
#endif
}

UNIPAR_API bool worker_process::exchange(char command) noexcept {
    char reply = 0;
#if defined(_WIN32)
    return win_byte_write(reinterpret_cast<HANDLE>(in_handle_), command) &&
           win_byte_read(reinterpret_cast<HANDLE>(out_handle_), reply) &&
           reply == 'd';
#else
    const int sock = static_cast<int>(in_handle_);
    return posix_byte_write(sock, command) &&
           posix_byte_read(sock, reply) &&
           reply == 'd';
#endif
}

UNIPAR_API bool worker_process::spawn(std::string_view kernel_name, const shm_name& region_name) {
#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE child_in = nullptr;
    HANDLE child_out = nullptr;
    HANDLE host_in = nullptr;
    HANDLE host_out = nullptr;
    const bool pipes_ok =
        ::CreatePipe(&child_in, &host_in, &sa, 0) &&
        ::CreatePipe(&host_out, &child_out, &sa, 0) &&
        ::SetHandleInformation(host_in, HANDLE_FLAG_INHERIT, 0) &&
        ::SetHandleInformation(host_out, HANDLE_FLAG_INHERIT, 0);
    if (pipes_ok) {
        std::array<wchar_t, 32768> path{};
        const DWORD len = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (len && len < path.size()) {
            auto to_wide = [](std::string_view sv) { return std::wstring(sv.begin(), sv.end()); };
            auto cli = L"\"" + std::wstring(path.data(), len) + L"\" " + to_wide(kWorkerFlag) +
                       L" " + to_wide(kernel_name) + L" " + to_wide(region_name.data());
            HANDLE sink = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            SIZE_T attr_bytes = 0;
            ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_bytes);
            auto storage = std::make_unique_for_overwrite<std::byte[]>(attr_bytes);
            auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
            if (sink != INVALID_HANDLE_VALUE &&
                ::InitializeProcThreadAttributeList(attrs, 1, 0, &attr_bytes)) {
                HANDLE inherited[]{child_in, child_out, sink};
                if (::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                inherited, sizeof(inherited), nullptr, nullptr)) {
                    STARTUPINFOEXW si{};
                    si.StartupInfo.cb = sizeof(si);
                    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                    si.StartupInfo.hStdInput = child_in;
                    si.StartupInfo.hStdOutput = child_out;
                    si.StartupInfo.hStdError = sink;
                    si.lpAttributeList = attrs;
                    PROCESS_INFORMATION pi{};
                    const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
                    if (::CreateProcessW(path.data(), cli.data(), nullptr, nullptr, TRUE, flags,
                                         nullptr, nullptr, &si.StartupInfo, &pi)) {
                        ::CloseHandle(pi.hThread);
                        pid_ = reinterpret_cast<std::intptr_t>(pi.hProcess);
                        in_handle_ = reinterpret_cast<std::intptr_t>(host_in);
                        out_handle_ = reinterpret_cast<std::intptr_t>(host_out);
                        host_in = nullptr;
                        host_out = nullptr;
                    }
                }
                ::DeleteProcThreadAttributeList(attrs);
            }
            if (sink != INVALID_HANDLE_VALUE) ::CloseHandle(sink);
        }
    }
    if (child_in) ::CloseHandle(child_in);
    if (child_out) ::CloseHandle(child_out);
    if (host_in) ::CloseHandle(host_in);
    if (host_out) ::CloseHandle(host_out);

    char ready = 0;
    if (running() && win_byte_read(reinterpret_cast<HANDLE>(out_handle_), ready) && ready == 'r') {
        return true;
    }
    reset();
    return false;
#else
    if (g_executable_path.empty()) return false;
    int pair[2];
#if defined(__linux__)
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return false;
#else
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return false;
    for (int s : pair) {
        ::fcntl(s, F_SETFD, FD_CLOEXEC);
#if defined(SO_NOSIGPIPE)
        int one = 1;
        ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    }
#endif
    const int inherited = ::fcntl(pair[1], F_DUPFD_CLOEXEC, kWorkerSocket + 1);
    ::close(pair[1]);
    if (inherited < 0) {
        ::close(pair[0]);
        return false;
    }

    posix_spawn_file_actions_t actions;
    int code = ::posix_spawn_file_actions_init(&actions);
    if (code == 0) {
        code = ::posix_spawn_file_actions_adddup2(&actions, inherited, kWorkerSocket);
        auto flag = std::string(kWorkerFlag);
        auto key = std::string(kernel_name);
        auto mapping = std::string(region_name.data());
        auto path = g_executable_path;
        char* launcher = std::getenv("UNIPAR_WORKER_LAUNCHER");
        std::array<char*, 6> argv{};
        std::size_t next = 0;
        if (launcher && *launcher) argv[next++] = launcher;
        argv[next++] = path.data();
        argv[next++] = flag.data();
        argv[next++] = key.data();
        argv[next++] = mapping.data();
#if defined(__APPLE__)
        char** env = *_NSGetEnviron();
#else
        char** env = ::environ;
#endif
        pid_t child = -1;
        if (code == 0) code = ::posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), env);
        if (code == 0) pid_ = static_cast<std::intptr_t>(child);
        ::posix_spawn_file_actions_destroy(&actions);
    }
    ::close(inherited);
    if (code != 0) {
        ::close(pair[0]);
        return false;
    }
    in_handle_ = pair[0];
    out_handle_ = pair[0];

    char ready = 0;
    if (posix_byte_read(pair[0], ready) && ready == 'r') return true;
    reset();
    return false;
#endif
}

UNIPAR_API void register_kernel_entry(kernel_entry entry) {
    std::lock_guard lk(g_kernel_mtx);
    auto& entries = kernel_table();
    for (const auto& existing : entries) {
        if (std::string_view(existing.name) == entry.name) {
            if (existing.identity != entry.identity) std::terminate();
            return;
        }
    }
    entries.push_back(entry);
}

UNIPAR_API const kernel_entry* find_kernel_by_identity(const void* identity) noexcept {
    std::lock_guard lk(g_kernel_mtx);
    for (const auto& entry : kernel_table()) {
        if (entry.identity == identity) return &entry;
    }
    return nullptr;
}

UNIPAR_API std::optional<int> run_worker_main(int argc, char** argv) {
    if (argc > 0 && argv[0]) g_executable_path = argv[0];
    if (argc < 2 || std::string_view(argv[1]) != kWorkerFlag) return std::nullopt;
    if (argc != 4) return 127;

#if defined(_WIN32)
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
#else
    const struct rlimit zero_core{0, 0};
    (void)::setrlimit(RLIMIT_CORE, &zero_core);
#if defined(__linux__)
    (void)::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
#elif defined(__APPLE__)
    // Detach Mach crash-reporting ports (`ReportCrash`) so intentional worker
    // faults reap immediately without multi-second `.ips` corpse generation.
    (void)::task_set_exception_ports(
        ::mach_task_self(), EXC_MASK_CRASH | EXC_MASK_CORPSE_NOTIFY,
        MACH_PORT_NULL, EXCEPTION_DEFAULT, THREAD_STATE_NONE);
#endif
    const int in = kWorkerSocket;
    const int out = kWorkerSocket;
#endif

    shm_name key{};
    const auto arg_region = std::string_view(argv[3]);
    if (arg_region.size() >= key.size()) return 127;
    std::copy(arg_region.begin(), arg_region.end(), key.begin());

    const kernel_entry* target = nullptr;
    {
        std::lock_guard lk(g_kernel_mtx);
        for (const auto& entry : kernel_table()) {
            if (std::string_view(argv[2]) == entry.name) {
                target = &entry;
                break;
            }
        }
    }
    if (!target) return 127;

    shared_region region;
#if defined(_WIN32)
    if (!region.open(key, target->size) || !win_byte_write(out, 'r')) return 127;
    char command = 0;
    while (win_byte_read(in, command)) {
        if (command == 'B' || command == 'b' || command == 'w') {
            target->invoke(region.data());
        } else if (command != 'u') {
            return 127;
        }
        if (command != 'b') g_worker_regions.clear();
        if (!win_byte_write(out, 'd')) break;
    }
#else
    if (!region.open(key, target->size) || !posix_byte_write(out, 'r')) return 127;
    char command = 0;
    while (posix_byte_read(in, command)) {
        if (command == 'B' || command == 'b' || command == 'w') {
            target->invoke(region.data());
        } else if (command != 'u') {
            return 127;
        }
        if (command != 'b') g_worker_regions.clear();
        if (!posix_byte_write(out, 'd')) break;
    }
#endif
    return 0;
}

} // namespace unipar::detail
