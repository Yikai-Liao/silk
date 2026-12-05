#pragma once

// Idiomatic, steelmanned C++20 Standard Library <coroutine> + <thread> + <latch> + OS readiness
// baseline ("std-coro"). Uses standard heap coroutine frames (operator new/delete),
// symmetric transfer, std::jthread workers, std::mutex work-stealing deques,
// std::priority_queue timers, and sharded kqueue (macOS) / epoll (Linux).

#include "support.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <deque>
#include <exception>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <sys/socket.h>
#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#endif

namespace std_coro {

struct final_transfer {
    bool await_ready() noexcept { return false; }
    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> h) noexcept {
        return h.promise().continuation ? h.promise().continuation : std::noop_coroutine();
    }
    void await_resume() noexcept {}
};

template<class T = void>
class [[nodiscard]] task {
public:
    struct promise_type {
        std::optional<T> value;
        std::exception_ptr error;
        std::coroutine_handle<> continuation{};

        task get_return_object() noexcept {
            return task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        final_transfer final_suspend() noexcept { return {}; }
        template<class U>
        void return_value(U&& v) { value.emplace(std::forward<U>(v)); }
        void unhandled_exception() noexcept { error = std::current_exception(); }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    explicit task(handle_type h) noexcept : handle_(h) {}
    task(task&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    task& operator=(task&& other) noexcept {
        if (this != &other) {
            if (handle_) handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }
    ~task() { if (handle_) handle_.destroy(); }

    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
        handle_.promise().continuation = caller;
        return handle_;
    }
    T await_resume() {
        if (handle_.promise().error) std::rethrow_exception(handle_.promise().error);
        return std::move(*handle_.promise().value);
    }

    handle_type release() noexcept { return std::exchange(handle_, {}); }

private:
    handle_type handle_;
};

template<>
class [[nodiscard]] task<void> {
public:
    struct promise_type {
        std::exception_ptr error;
        std::coroutine_handle<> continuation{};

        task get_return_object() noexcept {
            return task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        final_transfer final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { error = std::current_exception(); }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    explicit task(handle_type h) noexcept : handle_(h) {}
    task(task&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    task& operator=(task&& other) noexcept {
        if (this != &other) {
            if (handle_) handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }
    ~task() { if (handle_) handle_.destroy(); }

    bool await_ready() const noexcept { return false; }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
        handle_.promise().continuation = caller;
        return handle_;
    }
    void await_resume() {
        if (handle_.promise().error) std::rethrow_exception(handle_.promise().error);
    }

    handle_type release() noexcept { return std::exchange(handle_, {}); }

private:
    handle_type handle_;
};

struct detached_root {
    struct promise_type {
        std::latch* latch = nullptr;

        detached_root get_return_object() noexcept {
            return detached_root{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct final_awaiter {
            bool await_ready() noexcept { return false; }
            void await_suspend(std::coroutine_handle<promise_type> h) noexcept {
                auto* l = h.promise().latch;
                h.destroy();
                if (l) l->count_down();
            }
            void await_resume() noexcept {}
        };
        final_awaiter final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() { std::abort(); }
    };
    std::coroutine_handle<promise_type> handle;
};

class runtime {
    struct timer_item {
        clock_type::time_point due;
        std::coroutine_handle<> handle;
        bool operator>(const timer_item& other) const noexcept { return due > other.due; }
    };

#if defined(__linux__)
    struct epoll_slot {
        std::coroutine_handle<> rd{};
        std::coroutine_handle<> wr{};
        bool added = false;
    };
#endif

    struct shard {
        int poll_fd = -1;
        int wake_fd[2]{-1, -1};
        std::mutex mtx;
        std::deque<std::coroutine_handle<>> queue;
        std::priority_queue<timer_item, std::vector<timer_item>, std::greater<timer_item>> timers;
        std::atomic<bool> sleeping{false};
#if defined(__linux__)
        std::mutex fd_mtx;
        std::vector<epoll_slot> fds;
#endif

        shard() {
#if defined(__APPLE__)
            poll_fd = ::kqueue();
            check(poll_fd >= 0);
            check(::fcntl(poll_fd, F_SETFD, FD_CLOEXEC) == 0);
#elif defined(__linux__)
            poll_fd = ::epoll_create1(EPOLL_CLOEXEC);
            check(poll_fd >= 0);
#endif
            check(::pipe(wake_fd) == 0);
            for (int fd : wake_fd) {
                check(::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
                check(::fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
            }
#if defined(__APPLE__)
            struct kevent ev{};
            EV_SET(&ev, static_cast<uintptr_t>(wake_fd[0]), EVFILT_READ, EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0, nullptr);
            check(::kevent(poll_fd, &ev, 1, nullptr, 0, nullptr) == 0);
#elif defined(__linux__)
            epoll_event ev{};
            ev.events = EPOLLIN | EPOLLET;
            ev.data.fd = wake_fd[0];
            check(::epoll_ctl(poll_fd, EPOLL_CTL_ADD, wake_fd[0], &ev) == 0);
#endif
        }

        ~shard() {
            if (poll_fd >= 0) ::close(poll_fd);
            for (int fd : wake_fd) if (fd >= 0) ::close(fd);
        }

        void notify() noexcept {
            if (sleeping.exchange(false, std::memory_order_acq_rel)) {
                char byte = 1;
                (void)::write(wake_fd[1], &byte, 1);
            }
        }
    };

    unsigned num_threads_;
    std::vector<std::unique_ptr<shard>> shards_;
    std::vector<std::jthread> workers_;
    std::atomic<bool> stop_{false};
    std::atomic<std::size_t> rr_{0};

    inline static thread_local runtime* tls_rt_ = nullptr;
    inline static thread_local unsigned tls_worker_ = 0;

    std::coroutine_handle<> pop_or_steal(unsigned self) {
        {
            std::lock_guard lock(shards_[self]->mtx);
            if (!shards_[self]->queue.empty()) {
                auto h = shards_[self]->queue.front();
                shards_[self]->queue.pop_front();
                return h;
            }
        }
        for (unsigned step = 1; step < num_threads_; ++step) {
            const auto victim = (self + step) % num_threads_;
            std::lock_guard lock(shards_[victim]->mtx);
            if (!shards_[victim]->queue.empty()) {
                auto h = shards_[victim]->queue.back();
                shards_[victim]->queue.pop_back();
                return h;
            }
        }
        return {};
    }

    void worker_loop(unsigned id) {
        tls_rt_ = this;
        tls_worker_ = id;
        auto& s = *shards_[id];
#if defined(__APPLE__)
        std::array<struct kevent, 64> events{};
#elif defined(__linux__)
        std::array<epoll_event, 64> events{};
#endif
        while (!stop_.load(std::memory_order_acquire)) {
            for (unsigned burst = 0; burst < 64; ++burst) {
                auto h = pop_or_steal(id);
                if (!h) break;
                h.resume();
            }

            const auto now = clock_type::now();
            std::vector<std::coroutine_handle<>> due_timers;
            std::optional<clock_type::time_point> next_deadline;
            bool has_work = false;
            {
                std::lock_guard lock(s.mtx);
                while (!s.timers.empty() && s.timers.top().due <= now) {
                    due_timers.push_back(s.timers.top().handle);
                    s.timers.pop();
                }
                has_work = !s.queue.empty() || !due_timers.empty();
                if (!has_work && !s.timers.empty()) {
                    next_deadline = s.timers.top().due;
                }
                if (!has_work && !stop_.load(std::memory_order_acquire)) {
                    s.sleeping.store(true, std::memory_order_seq_cst);
                }
            }
            for (auto h : due_timers) h.resume();
            if (stop_.load(std::memory_order_acquire)) {
                s.sleeping.store(false, std::memory_order_relaxed);
                break;
            }

            long wait_ns = 0;
            if (!has_work) {
                if (next_deadline) {
                    const auto diff = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        *next_deadline - clock_type::now()).count();
                    wait_ns = diff > 0 ? static_cast<long>(std::min<long long>(diff, 2'000'000LL)) : 0;
                } else {
                    wait_ns = 2'000'000L;
                }
            }

#if defined(__APPLE__)
            timespec ts{0, wait_ns};
            const int n = ::kevent(s.poll_fd, nullptr, 0, events.data(), static_cast<int>(events.size()), &ts);
            s.sleeping.store(false, std::memory_order_relaxed);
            if (n > 0) {
                char drain[64];
                for (int i = 0; i < n; ++i) {
                    if (events[i].udata == nullptr) {
                        while (::read(s.wake_fd[0], drain, sizeof(drain)) > 0) {}
                    } else {
                        std::coroutine_handle<>::from_address(events[i].udata).resume();
                    }
                }
            }
#elif defined(__linux__)
            const int timeout_ms = wait_ns == 0 ? 0 : std::max(1, static_cast<int>((wait_ns + 999'999) / 1'000'000));
            const int n = ::epoll_wait(s.poll_fd, events.data(), static_cast<int>(events.size()), timeout_ms);
            s.sleeping.store(false, std::memory_order_relaxed);
            if (n > 0) {
                char drain[64];
                for (int i = 0; i < n; ++i) {
                    const int fd = events[i].data.fd;
                    if (fd == s.wake_fd[0]) {
                        while (::read(s.wake_fd[0], drain, sizeof(drain)) > 0) {}
                        continue;
                    }
                    std::coroutine_handle<> rd{}, wr{};
                    {
                        std::lock_guard lock(s.fd_mtx);
                        if (static_cast<std::size_t>(fd) < s.fds.size()) {
                            if (events[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP))
                                rd = std::exchange(s.fds[fd].rd, {});
                            if (events[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP))
                                wr = std::exchange(s.fds[fd].wr, {});
                        }
                    }
                    if (rd) rd.resume();
                    if (wr) wr.resume();
                }
            }
#endif
        }
    }

public:
    explicit runtime(unsigned threads) : num_threads_(std::max(1u, threads)) {
        shards_.reserve(num_threads_);
        for (unsigned i = 0; i < num_threads_; ++i) shards_.push_back(std::make_unique<shard>());
        workers_.reserve(num_threads_);
        for (unsigned i = 0; i < num_threads_; ++i) {
            workers_.emplace_back([this, i] { worker_loop(i); });
        }
    }

    ~runtime() {
        stop_.store(true, std::memory_order_release);
        for (auto& s : shards_) s->notify();
        workers_.clear();
    }

    static runtime* current() noexcept { return tls_rt_; }
    unsigned num_threads() const noexcept { return num_threads_; }

    void schedule(std::coroutine_handle<> h) {
        const unsigned target = (tls_rt_ == this)
            ? tls_worker_
            : static_cast<unsigned>(rr_.fetch_add(1, std::memory_order_relaxed) % num_threads_);
        schedule_on(target, h);
    }

    void schedule_stealable(std::coroutine_handle<> h) {
        const unsigned target = static_cast<unsigned>(
            rr_.fetch_add(1, std::memory_order_relaxed) % num_threads_);
        schedule_on(target, h);
    }

    void schedule_on(unsigned target, std::coroutine_handle<> h) {
        auto& s = *shards_[target % num_threads_];
        {
            std::lock_guard lock(s.mtx);
            s.queue.push_back(h);
        }
        s.notify();
    }

    void arm_io(int fd, bool write, std::coroutine_handle<> h) {
        const unsigned owner = static_cast<unsigned>(fd) % num_threads_;
        auto& s = *shards_[owner];
#if defined(__APPLE__)
        struct kevent ev{};
        EV_SET(&ev, static_cast<uintptr_t>(fd), write ? EVFILT_WRITE : EVFILT_READ,
               EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0, h.address());
        check(::kevent(s.poll_fd, &ev, 1, nullptr, 0, nullptr) == 0);
        if (tls_rt_ != this || tls_worker_ != owner) s.notify();
#elif defined(__linux__)
        std::lock_guard lock(s.fd_mtx);
        if (static_cast<std::size_t>(fd) >= s.fds.size()) s.fds.resize(static_cast<std::size_t>(fd) + 64);
        auto& slot = s.fds[static_cast<std::size_t>(fd)];
        if (write) slot.wr = h;
        else slot.rd = h;
        epoll_event ev{};
        ev.data.fd = fd;
        ev.events = EPOLLONESHOT | (slot.rd ? EPOLLIN : 0u) | (slot.wr ? EPOLLOUT : 0u);
        const int op = slot.added ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
        if (::epoll_ctl(s.poll_fd, op, fd, &ev) != 0 && errno == ENOENT) {
            check(::epoll_ctl(s.poll_fd, EPOLL_CTL_ADD, fd, &ev) == 0);
        }
        slot.added = true;
        if (tls_rt_ != this || tls_worker_ != owner) s.notify();
#endif
    }

    void arm_timer(clock_type::time_point due, std::coroutine_handle<> h) {
        const unsigned target = (tls_rt_ == this)
            ? tls_worker_
            : static_cast<unsigned>(rr_.fetch_add(1, std::memory_order_relaxed) % num_threads_);
        auto& s = *shards_[target];
        {
            std::lock_guard lock(s.mtx);
            s.timers.push(timer_item{due, h});
        }
        if (tls_rt_ != this || tls_worker_ != target) s.notify();
    }

    template<class Factory>
    void block_on_lanes(std::size_t count, Factory&& make_task) {
        if (count == 0) return;
        std::latch latch(static_cast<std::ptrdiff_t>(count));
        auto launch = [](task<void> inner) -> detached_root {
            co_await inner;
        };
        for (std::size_t i = 0; i < count; ++i) {
            auto root = launch(make_task(i));
            root.handle.promise().latch = &latch;
            schedule_on(static_cast<unsigned>((i / 2) % num_threads_), root.handle);
        }
        latch.wait();
    }
};

struct yield_awaitable {
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) const {
        runtime::current()->schedule_stealable(h);
    }
    void await_resume() const noexcept {}
};

struct sleep_awaitable {
    clock_type::time_point due;
    bool await_ready() const noexcept { return clock_type::now() >= due; }
    void await_suspend(std::coroutine_handle<> h) const {
        runtime::current()->arm_timer(due, h);
    }
    void await_resume() const noexcept {}
};

inline sleep_awaitable sleep_for(clock_type::duration d) {
    return sleep_awaitable{clock_type::now() + d};
}

inline sleep_awaitable sleep_until(clock_type::time_point tp) {
    return sleep_awaitable{tp};
}

inline task<bool> read_exact(int fd, std::span<std::byte> buf) {
    std::size_t offset = 0;
    while (offset < buf.size()) {
        const ssize_t n = ::recv(fd, buf.data() + offset, buf.size() - offset, 0);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) co_return false;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) co_return false;
        struct wait_readable {
            int sock;
            bool await_ready() const noexcept { return false; }
            void await_suspend(std::coroutine_handle<> h) const {
                runtime::current()->arm_io(sock, false, h);
            }
            void await_resume() const noexcept {}
        };
        co_await wait_readable{fd};
    }
    co_return true;
}

inline task<bool> write_all(int fd, std::span<const std::byte> buf) {
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags = MSG_NOSIGNAL;
#endif
    std::size_t offset = 0;
    while (offset < buf.size()) {
        const ssize_t n = ::send(fd, buf.data() + offset, buf.size() - offset, flags);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct wait_writable {
                int sock;
                bool await_ready() const noexcept { return false; }
                void await_suspend(std::coroutine_handle<> h) const {
                    runtime::current()->arm_io(sock, true, h);
                }
                void await_resume() const noexcept {}
            };
            co_await wait_writable{fd};
            continue;
        }
        co_return false;
    }
    co_return true;
}

template<class Fn>
task<std::invoke_result_t<Fn&>> compute(Fn fn) {
    co_await yield_awaitable{};
    co_return fn();
}

template<class T, class Bulk>
T parallel_reduce(runtime& rt, std::size_t n, std::size_t grain, const Bulk& bulk) {
    const std::size_t tiles = std::max<std::size_t>(1, (n + grain - 1) / grain);
    const std::size_t lanes = std::min<std::size_t>(tiles, rt.num_threads() * 4);
    std::atomic<std::size_t> next_tile{0};
    std::vector<T> partials(lanes, T{});
    std::latch latch(static_cast<std::ptrdiff_t>(lanes));
    auto worker_coro = [](std::size_t slot, std::size_t total_n, std::size_t tile_grain,
                          std::size_t total_tiles, std::atomic<std::size_t>* cursor,
                          std::vector<T>* out, const Bulk* fn) -> detached_root {
        T local{};
        for (;;) {
            const auto t = cursor->fetch_add(1, std::memory_order_relaxed);
            if (t >= total_tiles) break;
            const auto lo = t * tile_grain;
            const auto hi = std::min(total_n, lo + tile_grain);
            local += (*fn)(lo, hi);
        }
        (*out)[slot] = local;
        co_return;
    };
    for (std::size_t s = 0; s < lanes; ++s) {
        auto root = worker_coro(s, n, grain, tiles, &next_tile, &partials, &bulk);
        root.handle.promise().latch = &latch;
        rt.schedule_on(static_cast<unsigned>(s % rt.num_threads()), root.handle);
    }
    latch.wait();
    T sum{};
    for (const auto& p : partials) sum += p;
    return sum;
}

template<class Job>
void parallel_for(runtime& rt, std::size_t count, std::size_t grain, const Job& job) {
    if (count == 0) return;
    const std::size_t tiles = std::max<std::size_t>(1, (count + grain - 1) / grain);
    const std::size_t lanes = std::min<std::size_t>(tiles, rt.num_threads() * 4);
    std::atomic<std::size_t> next_tile{0};
    std::latch latch(static_cast<std::ptrdiff_t>(lanes));
    auto worker_coro = [](std::size_t total_n, std::size_t tile_grain, std::size_t total_tiles,
                          std::atomic<std::size_t>* cursor, const Job* fn) -> detached_root {
        for (;;) {
            const auto t = cursor->fetch_add(1, std::memory_order_relaxed);
            if (t >= total_tiles) break;
            const auto lo = t * tile_grain;
            const auto hi = std::min(total_n, lo + tile_grain);
            for (auto i = lo; i < hi; ++i) (*fn)(i);
        }
        co_return;
    };
    for (std::size_t s = 0; s < lanes; ++s) {
        auto root = worker_coro(count, grain, tiles, &next_tile, &job);
        root.handle.promise().latch = &latch;
        rt.schedule_on(static_cast<unsigned>(s % rt.num_threads()), root.handle);
    }
    latch.wait();
}

} // namespace std_coro
