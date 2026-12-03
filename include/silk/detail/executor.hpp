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
#include <optional>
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

// The runtime owns installed event sources until all workers have stopped.
struct worker_events {
    virtual ~worker_events() = default;
    virtual bool poll(unsigned worker, bool block, const std::atomic<std::uint64_t>& epoch,
                      std::uint64_t observed) = 0;
    virtual void interrupt(unsigned worker) noexcept = 0;
};

class executor {
    struct worker_context {
        executor* owner;
        work_deque* local;
        unsigned index;
        static constexpr unsigned capacity = 1024;
        std::array<std::uintptr_t, capacity> ready;
        unsigned head = 0;
        unsigned tail = 0;

        worker_context(executor* pool, work_deque* queue, unsigned index) noexcept
            : owner(pool), local(queue), index(index) {}

        bool has_ready() const noexcept { return head != tail; }
        bool push_ready(std::uintptr_t item) noexcept {
            if (tail - head == capacity) return false;
            ready[tail++ % capacity] = item;
            return true;
        }
        std::uintptr_t pop_ready() noexcept {
            return has_ready() ? ready[head++ % capacity] : 0;
        }
    };

    struct alignas(128) mailbox {
        std::mutex mutex;
        std::deque<std::uintptr_t> items;
        std::atomic<bool> pending{false};

        void push(std::uintptr_t item) {
            std::lock_guard lock(mutex);
            items.push_back(item);
            pending.store(true, std::memory_order_release);
        }

        std::uintptr_t pop() {
            if (!pending.load(std::memory_order_acquire)) return 0;
            std::lock_guard lock(mutex);
            if (items.empty()) return 0;
            const auto item = items.front();
            items.pop_front();
            if (items.empty()) pending.store(false, std::memory_order_relaxed);
            return item;
        }
    };

    struct worker_slot {
        work_deque queue;
        mailbox completed;
        unsigned pins = 0;
        unsigned substitutes = 0;
    };

    inline static thread_local worker_context* current_ = nullptr;
    std::vector<std::unique_ptr<worker_slot>> slots_;
    std::unique_ptr<worker_events> event_owner_;
    std::atomic<worker_events*> events_{nullptr};
    std::vector<std::jthread> cores_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::uintptr_t> incoming_;
    unsigned living_substitutes_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<unsigned> idle_{0};
    std::atomic<std::uint64_t> epoch_{0};

    static void execute(std::uintptr_t item) noexcept {
        if (item & 1u) {
            auto* slice = reinterpret_cast<cpu_slice*>(item & ~std::uintptr_t(1));
            slice->invoke(slice);
            heartbeat();
        } else {
            std::coroutine_handle<>::from_address(reinterpret_cast<void*>(item)).resume();
        }
    }

    std::uintptr_t next(bool prioritize_shared = false) {
        if (!prioritize_shared) {
            if (const auto item = current_->pop_ready()) return item;
        }
        if (const auto item = slots_[current_->index]->completed.pop()) return item;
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
        for (auto& slot : slots_) {
            if (&slot->queue != current_->local) {
                if (const auto item = slot->queue.steal()) return item;
            }
        }
        return prioritize_shared ? current_->pop_ready() : 0;
    }

    void worker(work_deque* local, unsigned index) {
        worker_context context{this, local, index};
        current_ = &context;
        unsigned consecutive = 0;
        bool prioritize_shared = false;
        bool substitute_slot_released = false;
        auto& slot = *slots_[index];
        std::chrono::steady_clock::time_point end_of_batch;
        while (!stopping_.load(std::memory_order_acquire)) {
            auto* events = events_.load(std::memory_order_acquire);
            const auto epoch = epoch_.load(std::memory_order_seq_cst);
            if (const auto item = next(std::exchange(prioritize_shared, false))) {
                if (events && consecutive == 0) end_of_batch = std::chrono::steady_clock::now() +
                                                           std::chrono::microseconds(70);
                execute(item);
                ++consecutive;
                if (events && (consecutive == 32 || (consecutive % 8 == 0 &&
                        std::chrono::steady_clock::now() >= end_of_batch))) {
                    events->poll(index, false, epoch_, epoch);
                    consecutive = 0;
                    prioritize_shared = true;
                }
                continue;
            }
            consecutive = 0;
            idle_.fetch_add(1, std::memory_order_seq_cst);
            bool polled = false;
            if (events && local && !stopping_.load(std::memory_order_acquire)) {
                polled = events->poll(index, true, epoch_, epoch);
            } else if (events && !local) {
                // A substitute can drive the same shard as the pinned worker.
                // Its bounded CV wait allows it to retire after the pin ends.
                events->poll(index, false, epoch_, epoch);
            }
            if (polled) {
                idle_.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            std::unique_lock lock(mutex_);
            auto changed = [&] {
                return stopping_.load(std::memory_order_acquire) || !incoming_.empty() ||
                       has_mail(index) || epoch_.load(std::memory_order_seq_cst) != epoch;
            };
            const bool awake = ready_.wait_for(lock, std::chrono::milliseconds(1), changed);
            idle_.fetch_sub(1, std::memory_order_relaxed);
            if (!local && !awake && slot.substitutes > slot.pins) {
                --slot.substitutes;
                substitute_slot_released = true;
                break;
            }
        }
        current_ = nullptr;
        if (!local) {
            frame_slab::retire_cache();
            std::lock_guard lock(mutex_);
            if (!substitute_slot_released) --slot.substitutes;
            --living_substitutes_;
            ready_.notify_all();
        }
    }

    void interrupt_all() noexcept {
        if (auto* events = events_.load(std::memory_order_acquire)) {
            for (unsigned i = 0; i < size(); ++i) events->interrupt(i);
        }
    }

    void enqueue(std::uintptr_t item) {
        {
            std::lock_guard lock(mutex_);
            incoming_.push_back(item);
        }
        changed();
    }

    void changed() noexcept {
        epoch_.fetch_add(1, std::memory_order_seq_cst);
        if (idle_.load(std::memory_order_seq_cst)) {
            ready_.notify_all();
            interrupt_all();
        }
    }

public:
    explicit executor(unsigned size) {
        for (unsigned i = 0; i < size; ++i) {
            slots_.push_back(std::make_unique<worker_slot>());
        }
        cores_.reserve(size);
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        try {
#endif
            for (unsigned i = 0; i < size; ++i) {
                cores_.emplace_back([this, i] { worker(&slots_[i]->queue, i); });
            }
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        } catch (...) {
            stop_cores();
            throw;
        }
#endif
    }

private:
    void stop_cores() noexcept {
        {
            std::lock_guard lock(mutex_);
            stopping_.store(true, std::memory_order_release);
        }
        epoch_.fetch_add(1, std::memory_order_seq_cst);
        interrupt_all();
        ready_.notify_all();
        cores_.clear();
    }

public:
    ~executor() {
        stop_cores();
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [&] { return living_substitutes_ == 0; });
        lock.unlock();
        event_owner_.reset();
    }

    static executor& get(unsigned first_thread_count = 0) {
        static executor pool([first_thread_count] {
            // Worker caches must retire before the allocator releases its blocks.
            (void)frame_slab::instance();
            const auto count = first_thread_count ? first_thread_count : std::thread::hardware_concurrency();
            return std::max(1u, count);
        }());
        return pool;
    }

    [[nodiscard]] unsigned size() const noexcept { return static_cast<unsigned>(slots_.size()); }
    [[nodiscard]] bool on_worker() const noexcept { return current_ && current_->owner == this; }
    [[nodiscard]] bool has_idle_worker() const noexcept {
        return idle_.load(std::memory_order_relaxed) != 0;
    }

    static std::optional<unsigned> current_worker() noexcept {
        if (current_) return current_->index;
        return std::nullopt;
    }

    void install_events(std::unique_ptr<worker_events> events) noexcept {
        event_owner_ = std::move(events);
        events_.store(event_owner_.get(), std::memory_order_release);
        changed();
    }

    static void heartbeat() noexcept {
        if (!current_) return;
        auto& pool = *current_->owner;
        if (auto* events = pool.events_.load(std::memory_order_acquire)) {
            events->poll(current_->index, false, pool.epoch_, 0);
        }
    }

    bool has_mail(unsigned index) const noexcept {
        return (current_ && current_->index == index && current_->has_ready()) ||
               slots_[index]->completed.pending.load(std::memory_order_acquire);
    }

    void post_on(unsigned index, std::coroutine_handle<> handle) {
        const auto item = reinterpret_cast<std::uintptr_t>(handle.address());
        const auto local = current_ && current_->local && current_->index == index;
        if (local && current_->push_ready(item)) return;
        slots_[index]->completed.push(item);
        if (local) return;
        epoch_.fetch_add(1, std::memory_order_seq_cst);
        if (auto* events = events_.load(std::memory_order_acquire)) events->interrupt(index);
        ready_.notify_all();
    }

    void post(cpu_slice& slice, bool wake_thieves = true) {
        const auto item = reinterpret_cast<std::uintptr_t>(&slice) | 1u;
        if (on_worker() && current_->local && current_->local->push(item)) {
            if (wake_thieves) changed();
        } else {
            enqueue(item);
        }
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
        unsigned index_ = 0;

    public:
        explicit blocked_worker(executor& pool) : pool_(pool.on_worker() ? &pool : nullptr) {
            if (!pool_) return;
            index_ = current_->index;
            auto& slot = *pool_->slots_[index_];
            // Move affine completions before the original thread enters its
            // native wait. The substitute keeps the same logical shard.
            while (current_->has_ready()) {
                slot.completed.push(current_->ready[current_->head % worker_context::capacity]);
                ++current_->head;
            }
            std::lock_guard lock(pool_->mutex_);
            if (slot.substitutes <= slot.pins) {
                const auto index = index_;
                std::thread([owner = pool_, index] { owner->worker(nullptr, index); }).detach();
                ++slot.substitutes;
                ++pool_->living_substitutes_;
            }
            ++slot.pins;
        }

        ~blocked_worker() {
            if (!pool_) return;
            std::lock_guard lock(pool_->mutex_);
            --pool_->slots_[index_]->pins;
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
        post(slice);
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

template<class Work>
void for_ranges(executor* pool, std::size_t first, std::size_t last,
                std::size_t grain, const Work& work, bool force_split = false) {
    if (pool && !force_split) {
        while (last - first > grain && !pool->has_idle_worker()) {
            work(first, first + grain);
            first += grain;
            executor::heartbeat();
        }
    }
    if (!pool || last - first <= grain) {
        work(first, last);
        if (pool) executor::heartbeat();
        return;
    }
    const auto middle = first + (last - first) / 2;
    pool->fork_join(
        [&] { for_ranges(pool, first, middle, grain, work); },
        [&] { for_ranges(pool, middle, last, grain, work); });
}

template<class T, class Work>
T sum_workers(executor& pool, std::size_t first, std::size_t last, const Work& work) {
    if (last - first == 1) return work(first);
    const auto middle = first + (last - first) / 2;
    T left{};
    T right{};
    pool.fork_join(
        [&] { left = sum_workers<T>(pool, first, middle, work); },
        [&] { right = sum_workers<T>(pool, middle, last, work); });
    return std::move(left) + std::move(right);
}

template<class T, class Work>
T sum_ranges(executor* pool, std::size_t n, std::size_t grain, const Work& work) {
    if (!pool) return work(std::size_t(0), n);
    const auto workers = std::min<std::size_t>(pool->size(), 1 + (n - 1) / grain);
    std::atomic<std::size_t> next{0};
    return sum_workers<T>(*pool, 0, workers, [&](std::size_t) {
        T result{};
        for (;;) {
            const auto tile = next.fetch_add(1, std::memory_order_relaxed);
            if (tile > (n - 1) / grain) break;
            const auto first = tile * grain;
            result = std::move(result) + work(first, first + std::min(grain, n - first));
            executor::heartbeat();
        }
        return result;
    });
}

template<class T, class Work>
T sum_contiguous(executor* pool, std::size_t n, std::size_t grain, const Work& work) {
    if (!pool) return work(std::size_t(0), n);
    const auto workers = std::min<std::size_t>(pool->size(), 1 + (n - 1) / grain);
    const auto width = n / workers;
    const auto remainder = n % workers;
    return sum_workers<T>(*pool, 0, workers, [&](std::size_t index) {
        const auto first = index * width + std::min(index, remainder);
        auto result = work(first, first + width + (index < remainder));
        executor::heartbeat();
        return result;
    });
}

inline std::size_t grain_size() noexcept { return default_grain; }

inline executor* pool_for(std::size_t n, std::size_t grain) {
    if (n <= grain) return nullptr;
    auto& pool = executor::get();
    return pool.size() > 1 ? &pool : nullptr;
}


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
