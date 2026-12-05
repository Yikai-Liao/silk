#pragma once

#include "detail/core.hpp"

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
