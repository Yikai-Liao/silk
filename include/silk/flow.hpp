#pragma once

#include "detail/executor.hpp"
#include "result.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <chrono>
#include <concepts>
#include <coroutine>
#include <functional>
#include <mutex>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

namespace silk {

template<class T = void>
class [[nodiscard]] flow;

namespace detail {

using clock = std::chrono::steady_clock;

inline clock::time_point deadline_after(clock::duration delay) noexcept {
    auto now = clock::now();
    if (delay <= clock::duration::zero()) return now;
    if (delay >= clock::time_point::max() - now) return clock::time_point::max();
    return now + delay;
}

inline bool deadline_elapsed(clock::time_point deadline) noexcept {
    return deadline != clock::time_point::max() && clock::now() >= deadline;
}

struct frame_allocation {
    static void* operator new(std::size_t size) { return frame_slab::instance().allocate(size); }
    static void operator delete(void* address, std::size_t size) noexcept {
        frame_slab::release(address, size);
    }
};

struct flow_state;

// A group owns its root frames through a terminal, in place of allocating
// an observer coroutine for each independent task.
struct flow_terminal {
    std::coroutine_handle<> (*finish)(flow_terminal&, flow_state&) noexcept;
};

struct flow_state {
    std::coroutine_handle<> continuation;
    union {
        flow_state* parent = nullptr;
        flow_terminal* terminal;
    };
    clock::time_point deadline = clock::time_point::max();
    std::optional<error> failure;

    std::coroutine_handle<> resume_target() noexcept {
        if (continuation) return continuation;
        return terminal->finish(*terminal, *this);
    }

    std::coroutine_handle<> reject(error failure) noexcept {
        auto* state = this;
        while (true) {
            state->failure = failure;
            if (!state->continuation || !state->parent) return state->resume_target();
            state = state->parent;
        }
    }
};

struct flow_start;

struct flow_promise_base : frame_allocation, flow_state {
    std::suspend_always initial_suspend() const noexcept { return {}; }

    struct completion {
        bool await_ready() const noexcept { return false; }
        template<class Promise>
        std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) const noexcept {
            auto& state = handle.promise();
            return state.failure ? state.reject(*state.failure) : state.resume_target();
        }
        void await_resume() const noexcept {}
    };

    completion final_suspend() const noexcept { return {}; }
    void unhandled_exception() noexcept { failure = error{fault_kind::exception}; }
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
        if (failure) return *failure;
        return result<T>::success(std::move(*output));
    }
};

template<>
struct flow_promise<void> : flow_promise_base {
    flow<> get_return_object() noexcept;
    void return_void() const noexcept {}
    result<> take() const noexcept {
        if (failure) return *failure;
        return {};
    }
};

// The owner of a suspended child is its await expression. Skipped callers
// therefore destroy the entire chain from the root in reverse nesting order.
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

    void inherit_deadline(clock::time_point deadline) noexcept {
        handle_.promise().deadline = std::min(handle_.promise().deadline, deadline);
    }

    template<class Parent>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) noexcept {
        auto& child = handle_.promise();
        child.continuation = parent;
        if (budget_ != clock::duration::max()) inherit_deadline(deadline_after(budget_));
        if constexpr (std::derived_from<Parent, flow_promise_base>) {
            child.deadline = std::min(child.deadline, parent.promise().deadline);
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

// A submitted continuation owns its own frame until it returns.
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

    void submit() { submit_to([](auto handle) { executor::get().post(handle); }); }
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
    static void submit(flow<>& task, flow_terminal& terminal, clock::time_point deadline,
                       std::optional<unsigned> worker) {
        auto handle = task.handle_;
        handle.promise().terminal = &terminal;
        if (task.budget_ != clock::duration::max()) deadline = std::min(deadline, deadline_after(task.budget_));
        handle.promise().deadline = deadline;
        auto& pool = executor::get();
        if (worker) pool.post_on(*worker, handle);
        else pool.post(handle);
        task.handle_ = {};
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
    std::mutex mutex;
#if defined(_WIN32)
    std::atomic<unsigned> ready{0};
#else
    std::condition_variable ready;
#endif
    std::optional<result<T>> output;

    template<class Value>
    void complete(Value&& value) {
        std::lock_guard lock(mutex);
        output.emplace(std::forward<Value>(value));
#if defined(_WIN32)
        ready.store(1, std::memory_order_release);
        WakeByAddressSingle(&ready);
#else
        ready.notify_one();
#endif
    }
};

template<class T>
detached observe(flow<T> task, run_completion<T>* completion) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try {
#endif
        auto outcome = co_await attempt(std::move(task));
        completion->complete(std::move(outcome));
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    } catch (...) {
        completion->complete(error{fault_kind::exception});
    }
#endif
}

template<class T>
flow<T> as_flow(flow<T> task) { return task; }

template<class Fn>
auto as_flow(Fn fn) -> flow<std::invoke_result_t<Fn&>> {
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&>>) {
        std::invoke(fn);
    } else {
        co_return std::invoke(fn);
    }
}

// Hold one arrival during publication so a rejected submission can be
// reported after the accepted tasks finish. The group owns the first error.
class completion_group {
    std::atomic<std::size_t> remaining_;
    std::coroutine_handle<> parent_;
    std::mutex failures_;
    std::optional<error> failure_;

public:
    explicit completion_group(std::size_t count) noexcept : remaining_(count + 1) {}
    void bind(std::coroutine_handle<> parent) noexcept { parent_ = parent; }

    void record(error cause) noexcept {
        std::lock_guard lock(failures_);
        if (!failure_) failure_ = cause;
    }

    std::optional<error> failure() const noexcept { return failure_; }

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

    // Call once all unsubmitted descriptors have been destroyed.
    std::coroutine_handle<> finish() noexcept { return group_.arrive(1 + unsent_); }
};

template<class... T>
struct join_state : completion_group {
    std::tuple<std::optional<result<T>>...> outputs;
    join_state() noexcept : completion_group(sizeof...(T)) {}
};

template<std::size_t I, class T, class State>
detached join_child(flow<T> task, State* state, clock::time_point deadline) {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try {
#else
    {
#endif
        auto observer = attempt(std::move(task));
        observer.inherit_deadline(deadline);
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
        const auto deadline = parent.promise().deadline;
        [&]<std::size_t... I>(std::index_sequence<I...>) {
            auto children = std::tuple{join_child<I>(std::move(std::get<I>(tasks)), &state, deadline)...};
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
    // GCC 12 can destroy a moved aggregate awaiter twice when it owns the tuple.
    co_await join_await<T...>{tasks, state};
    if (auto failure = state.failure()) co_await failure_await{*failure};
    co_return std::apply([](auto&... entry) { return std::tuple{std::move(*entry)...}; }, state.outputs);
}

} // namespace detail

[[nodiscard]] inline auto fail(error failure) noexcept {
    return detail::failure_await{failure};
}

// Wait for the whole protocol, including cancellation and frame cleanup.
// A blocked worker yields native execution capacity to a substitute.
template<class T>
[[nodiscard]] result<T> run(flow<T> task) {
    auto& pool = detail::executor::get();
    detail::executor::blocked_worker blocked(pool);
    detail::run_completion<T> completion;
    detail::observe(std::move(task), &completion).submit();
#if defined(_WIN32)
    unsigned waiting = 0;
    while (completion.ready.load(std::memory_order_acquire) == waiting) {
        WaitOnAddress(&completion.ready, &waiting, sizeof(waiting), INFINITE);
    }
    std::lock_guard lock(completion.mutex);
#else
    std::unique_lock lock(completion.mutex);
    completion.ready.wait(lock, [&] { return completion.output.has_value(); });
#endif
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    try { return std::move(*completion.output); }
    catch (...) { return error{fault_kind::exception}; }
#else
    return std::move(*completion.output);
#endif
}

namespace detail {

template<class T> struct is_flow : std::false_type {};
template<class T> struct is_flow<flow<T>> : std::true_type {};

template<class Op, class T>
auto unpack_join(result<T> outcome) {
    if constexpr (is_flow<std::remove_cvref_t<Op>>::value || std::is_void_v<T>) {
        return outcome;
    } else {
        return std::move(outcome).value();
    }
}

} // namespace detail

namespace detail {

template<class Op, class T>
using joined_value = decltype(unpack_join<Op>(std::declval<result<T>>()));

template<class... Ops, class... T>
flow<std::tuple<joined_value<Ops, T>...>> join_values(std::tuple<flow<T>...> tasks) {
    auto values = co_await join(std::move(tasks));
    co_return std::apply([](auto&&... entry) {
        return std::tuple{unpack_join<Ops>(std::move(entry))...};
    }, std::move(values));
}

} // namespace detail

namespace detail {

template<class Fn>
class compute_await : cpu_slice {
    using value_type = std::decay_t<std::invoke_result_t<Fn&>>;
    struct unit {};
    using storage = std::conditional_t<std::is_void_v<value_type>, unit, value_type>;

    Fn work_;
    std::optional<storage> value_;
    std::coroutine_handle<> continuation_;
    flow_state* state_ = nullptr;
    std::optional<unsigned> worker_;

    static void execute(cpu_slice* slice) noexcept {
        auto& self = *static_cast<compute_await*>(slice);
        const auto worker = self.worker_;
        auto continuation = self.continuation_;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            if constexpr (std::is_void_v<value_type>) std::invoke(self.work_);
            else self.value_.emplace(std::invoke(self.work_));
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            continuation = self.state_->reject(error{fault_kind::exception});
        }
#endif
        // Rejecting can destroy the awaiter with its branch. Queue
        // publication is also the final reference to a successful result.
        if (continuation == std::noop_coroutine()) return;
        auto& pool = executor::get();
        if (worker) pool.post_on(*worker, continuation);
        else pool.post(continuation);
    }

public:
    explicit compute_await(Fn work) : cpu_slice{&execute}, work_(std::move(work)) {}
    bool await_ready() const noexcept { return false; }

    template<class Promise>
    void await_suspend(std::coroutine_handle<Promise> handle) {
        continuation_ = handle;
        state_ = &handle.promise();
        worker_ = executor::current_worker();
        executor::get().post(*this, false);
    }

    auto await_resume() {
        if constexpr (!std::is_void_v<value_type>) return std::move(*value_);
    }
};

} // namespace detail

namespace co {

// Runs a CPU step on the shared workers and resumes the flow on its original
// logical worker. The task itself runs to completion once claimed.
template<class Fn>
[[nodiscard]] auto compute(Fn&& work) {
    return detail::compute_await<std::decay_t<Fn>>(std::forward<Fn>(work));
}


template<class... Ops>
[[nodiscard]] auto all(Ops&&... ops) {
    return detail::join_values<Ops...>(std::tuple{detail::as_flow(std::forward<Ops>(ops))...});
}

} // namespace co

template<class... Ops>
[[nodiscard]] auto all(Ops&&... ops) {
    return run(co::all(std::forward<Ops>(ops)...)).value();
}

} // namespace silk
