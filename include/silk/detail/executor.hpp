#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>
#include "slab.hpp"

namespace silk {

struct execution_options {
    unsigned num_threads = 0;
    std::size_t min_grain = 4096;
    std::size_t max_concurrency = 64;
};

namespace detail {

struct alignas(8) cpu_slice {
    void (*invoke)(cpu_slice*) noexcept;
};

// Only the owning worker modifies bottom. Thieves claim from top. The
// sequentially consistent fence orders the last-item pop/steal race.
// Memory orders follow Lê et al., PPoPP 2013, §2.3.
class work_deque {
    static constexpr std::int64_t capacity = 1024;
    alignas(128) std::atomic<std::int64_t> top_{0};
    alignas(128) std::atomic<std::int64_t> bottom_{0};
    alignas(128) std::array<std::atomic<std::uintptr_t>, capacity> items_{};

public:
    bool push(std::uintptr_t item) noexcept {
        auto bottom = bottom_.load(std::memory_order_relaxed);
        const auto top = top_.load(std::memory_order_acquire);
        if (bottom - top >= capacity) return false;
        items_[bottom % capacity].store(item, std::memory_order_relaxed);
        bottom_.store(bottom + 1, std::memory_order_release);
        return true;
    }

    std::uintptr_t pop() noexcept {
        const auto bottom = bottom_.load(std::memory_order_relaxed) - 1;
        bottom_.store(bottom, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        auto top = top_.load(std::memory_order_relaxed);
        if (top > bottom) {
            bottom_.store(bottom + 1, std::memory_order_release);
            return 0;
        }
        auto item = items_[bottom % capacity].load(std::memory_order_relaxed);
        if (top == bottom) {
            if (!top_.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst,
                                               std::memory_order_relaxed)) item = 0;
            bottom_.store(bottom + 1, std::memory_order_release);
        }
        return item;
    }

    std::uintptr_t steal() noexcept {
        auto top = top_.load(std::memory_order_acquire);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (top >= bottom_.load(std::memory_order_acquire)) return 0;
        const auto item = items_[top % capacity].load(std::memory_order_relaxed);
        return top_.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst,
                                            std::memory_order_relaxed) ? item : 0;
    }
};

class executor {
    struct worker_context {
        executor* owner;
        work_deque* local;
        unsigned index;
    };

    using heartbeat_fn = void(*)(unsigned) noexcept;
    inline static thread_local worker_context* current_ = nullptr;
    inline static std::atomic<heartbeat_fn> heartbeat_hook_{nullptr};
    std::vector<std::unique_ptr<work_deque>> queues_;
    std::vector<std::jthread> cores_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::uintptr_t> incoming_;
    unsigned pinned_ = 0;
    unsigned substitutes_ = 0;
    bool stopping_ = false;
    std::atomic<unsigned> idle_{0};
    std::atomic<std::uint64_t> epoch_{0};

    static void execute(std::uintptr_t item) noexcept {
        if (item & 1u) {
            auto* slice = reinterpret_cast<cpu_slice*>(item & ~std::uintptr_t(1));
            slice->invoke(slice);
        } else {
            std::coroutine_handle<>::from_address(reinterpret_cast<void*>(item)).resume();
        }
    }

    std::uintptr_t next() {
        if (current_->local) {
            if (const auto item = current_->local->pop()) return item;
        }
        {
            std::lock_guard lock(mutex_);
            if (!incoming_.empty()) {
                const auto item = incoming_.front();
                incoming_.pop_front();
                return item;
            }
        }
        for (auto& queue : queues_) {
            if (queue.get() != current_->local) {
                if (const auto item = queue->steal()) return item;
            }
        }
        return 0;
    }

    void worker(work_deque* local, unsigned index) {
        worker_context context{this, local, index};
        current_ = &context;
        for (;;) {
            const auto epoch = epoch_.load(std::memory_order_acquire);
            if (const auto item = next()) {
                execute(item);
                continue;
            }
            std::unique_lock lock(mutex_);
            if (stopping_) break;
            auto changed = [&] {
                return stopping_ || !incoming_.empty() ||
                       epoch_.load(std::memory_order_acquire) != epoch;
            };
            idle_.fetch_add(1, std::memory_order_relaxed);
            bool awake = true;
            if (local) {
                // Bounded backoff also covers a local-queue notification racing
                // with entry into the condition-variable wait.
                ready_.wait_for(lock, std::chrono::milliseconds(1), changed);
            } else {
                awake = ready_.wait_for(lock, std::chrono::milliseconds(25), changed);
            }
            idle_.fetch_sub(1, std::memory_order_relaxed);
            if (!local && !awake && substitutes_ > pinned_) {
                frame_slab::retire_cache();
                --substitutes_;
                ready_.notify_all();
                current_ = nullptr;
                return;
            }
        }
        current_ = nullptr;
        if (!local) {
            frame_slab::retire_cache();
            std::lock_guard lock(mutex_);
            --substitutes_;
            ready_.notify_all();
        }
    }

    void enqueue(std::uintptr_t item) {
        {
            std::lock_guard lock(mutex_);
            incoming_.push_back(item);
        }
        ready_.notify_one();
    }

    void changed() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
        ready_.notify_all();
    }

public:
    explicit executor(unsigned size) {
        for (unsigned i = 0; i < size; ++i) queues_.push_back(std::make_unique<work_deque>());
        cores_.reserve(size);
        for (unsigned i = 0; i < size; ++i) {
            cores_.emplace_back([this, i] { worker(queues_[i].get(), i); });
        }
    }

    ~executor() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_all();
        cores_.clear();
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return substitutes_ == 0; });
    }

    static executor& get(unsigned first_thread_count = 0) {
        // Construct the allocator before workers so their thread caches and
        // queued coroutine frames retire before the superblocks are released.
        (void)frame_slab::instance();
        auto count = first_thread_count ? first_thread_count : std::thread::hardware_concurrency();
        static executor pool(std::max(1u, count));
        return pool;
    }

    [[nodiscard]] unsigned size() const noexcept { return static_cast<unsigned>(queues_.size()); }
    [[nodiscard]] bool on_worker() const noexcept { return current_ && current_->owner == this; }
    [[nodiscard]] bool has_idle_worker() const noexcept {
        return idle_.load(std::memory_order_relaxed) != 0;
    }

    static void install_heartbeat(heartbeat_fn fn) noexcept {
        heartbeat_hook_.store(fn, std::memory_order_release);
    }

    static void heartbeat() noexcept {
        if (!current_) return;
        if (const auto pump = heartbeat_hook_.load(std::memory_order_acquire)) pump(current_->index);
    }

    void post(std::coroutine_handle<> handle) {
        // Publicly scheduled handles are created by Silk's aligned promise allocator.
        const auto item = reinterpret_cast<std::uintptr_t>(handle.address());
        if (on_worker() && current_->local && current_->local->push(item)) {
            changed();
        } else {
            enqueue(item);
        }
    }

    class blocked_worker {
        executor* pool_;

    public:
        explicit blocked_worker(executor& pool) : pool_(pool.on_worker() ? &pool : nullptr) {
            if (!pool_) return;
            std::lock_guard lock(pool_->mutex_);
            if (pool_->substitutes_ <= pool_->pinned_) {
                ++pool_->substitutes_;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
                try {
                    std::thread([owner = pool_] { owner->worker(nullptr, 0); }).detach();
                } catch (...) {
                    --pool_->substitutes_;
                    throw;
                }
#else
                std::thread([owner = pool_] { owner->worker(nullptr, 0); }).detach();
#endif
            }
            ++pool_->pinned_;
        }

        ~blocked_worker() {
            if (!pool_) return;
            std::lock_guard lock(pool_->mutex_);
            --pool_->pinned_;
            pool_->ready_.notify_all();
        }
        blocked_worker(const blocked_worker&) = delete;
    };


    template<class Left, class Right>
    void fork_join(Left&& left, Right&& right) {
        struct job : cpu_slice {
            Left&& work;
            executor& pool;
            std::atomic<bool> done{false};
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
            std::exception_ptr failure;
#endif

            job(Left&& fn, executor& executor)
                : cpu_slice{&call}, work(std::forward<Left>(fn)), pool(executor) {}

            static void call(cpu_slice* raw) noexcept {
                auto& self = *static_cast<job*>(raw);
                auto& owner = self.pool;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
                try { self.work(); }
                catch (...) { self.failure = std::current_exception(); }
#else
                self.work();
#endif
                self.done.store(true, std::memory_order_release);
                owner.changed();
            }
        } slice(std::forward<Left>(left), *this);
        const auto item = reinterpret_cast<std::uintptr_t>(&slice) | 1u;
        if (on_worker() && current_->local && current_->local->push(item)) {
            changed();
        } else {
            enqueue(item);
        }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        std::exception_ptr right_failure;
        try { std::forward<Right>(right)(); }
        catch (...) { right_failure = std::current_exception(); }
#else
        std::forward<Right>(right)();
#endif
        while (!slice.done.load(std::memory_order_acquire)) {
            // A worker joining CPU work may help. run() uses a separate wait
            // that never executes a native stack slice from a C callback.
            if (on_worker()) {
                if (const auto task = next()) {
                    execute(task);
                    continue;
                }
            }
            std::unique_lock lock(mutex_);
            ready_.wait_for(lock, std::chrono::milliseconds(1), [&] {
                return slice.done.load(std::memory_order_acquire) || (on_worker() && !incoming_.empty());
            });
        }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        if (slice.failure) std::rethrow_exception(slice.failure);
        if (right_failure) std::rethrow_exception(right_failure);
#endif
    }
};

inline std::size_t default_grain = 4096;
inline std::size_t default_window = 64;

} // namespace detail

// Select settings before first use. The first executor initialization fixes
// the native worker count for the process.
inline void configure(execution_options options) {
    auto& pool = detail::executor::get(options.num_threads);
    if (options.num_threads && options.num_threads != pool.size()) std::terminate();
    detail::default_grain = std::max(std::size_t(1), options.min_grain);
    detail::default_window = std::max(std::size_t(1), options.max_concurrency);
}

} // namespace silk
