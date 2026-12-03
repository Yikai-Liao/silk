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

// include/silk/silk.hpp


// include/silk/result.hpp

#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>

namespace silk {

enum class fault_kind : std::uint8_t {
    io_error, end_of_stream, timed_out, worker_crashed, resource_exhausted, exception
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
        requires (!std::is_void_v<T> && !std::is_same_v<std::remove_cvref_t<U>, result>
                  && !std::is_same_v<std::remove_cvref_t<U>, E>
                  && std::is_constructible_v<T, U>)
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

} // namespace silk

// include/silk/flow.hpp


// include/silk/detail/executor.hpp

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

// include/silk/detail/slab.hpp

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SILK_DETAIL_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
#include <sanitizer/asan_interface.h>
#endif

namespace silk::detail {

class frame_slab {
    static constexpr std::size_t block_size = 65536;
    static constexpr std::array<std::size_t, 5> sizes{96, 192, 320, 576, 1088};
    struct slot { slot* next; };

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

    inline static std::atomic<std::uint64_t> next_cache_id{1};

    struct cache {
        const std::uint64_t id = next_cache_id.fetch_add(1, std::memory_order_relaxed);
        frame_slab* owner = nullptr;
        std::array<block*, sizes.size()> blocks{};
        ~cache() { retire(); }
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

    static cache& local_cache() {
        thread_local cache local;
        return local;
    }

    static std::size_t size_class(std::size_t size) noexcept {
        std::size_t index = 0;
        while (index < sizes.size() && size > sizes[index]) ++index;
        return index;
    }

    block* acquire(std::size_t index) {
        std::lock_guard lock(mutex_);
        if (auto* b = available_[index]) {
            available_[index] = b->next_owned;
            return b;
        }
        auto* b = new (::operator new(block_size, std::align_val_t(block_size))) block;
        b->next = blocks_;
        blocks_ = b;
        return b;
    }

    static slot* take(block& b, std::size_t size) {
        if (!b.local) b.local = b.remote.exchange(nullptr, std::memory_order_acquire);
        if (auto* item = b.local) {
            b.local = item->next;
            return item;
        }
        if (b.used + size > block_size) return nullptr;
        auto* item = reinterpret_cast<slot*>(reinterpret_cast<std::byte*>(&b) + b.used);
        b.used += size;
        return item;
    }

public:
    ~frame_slab() {
        while (auto* b = blocks_) {
            blocks_ = b->next;
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
            __asan_unpoison_memory_region(b, block_size);
#endif
            b->~block();
            ::operator delete(b, std::align_val_t(block_size));
        }
    }

    static frame_slab& instance() {
        static frame_slab arena;
        return arena;
    }

    static void retire_cache() noexcept { local_cache().retire(); }

    void* allocate(std::size_t size) {
        const auto index = size_class(size);
        if (index == sizes.size()) return ::operator new(size, std::align_val_t(32));
        auto& local = local_cache();
        local.owner = this;
        auto*& first = local.blocks[index];
        auto* link = &first;
        slot* item = nullptr;
        while (*link) {
            if ((item = take(**link, sizes[index]))) break;
            link = &(*link)->next_owned;
        }
        if (!item) {
            do {
                auto* b = acquire(index);
                b->owning_cache.store(local.id, std::memory_order_relaxed);
                b->next_owned = first;
                first = b;
                item = take(*b, sizes[index]);
            } while (!item);
        } else if (link != &first) {
            auto* b = *link;
            *link = b->next_owned;
            b->next_owned = first;
            first = b;
        }
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
        __asan_unpoison_memory_region(item, sizes[index]);
#endif
        return item;
    }

    static void release(void* address, std::size_t size) noexcept {
        const auto index = size_class(size);
        if (index == sizes.size()) {
            ::operator delete(address, std::align_val_t(32));
            return;
        }
        auto* b = reinterpret_cast<block*>(reinterpret_cast<std::uintptr_t>(address)
                                          & ~std::uintptr_t(block_size - 1));
        auto* item = ::new (address) slot;
#if defined(__SANITIZE_ADDRESS__) || defined(SILK_DETAIL_ASAN)
        __asan_poison_memory_region(reinterpret_cast<std::byte*>(address) + sizeof(slot),
                                    sizes[index] - sizeof(slot));
#endif
        if (b->owning_cache.load(std::memory_order_relaxed) == local_cache().id) {
            item->next = b->local;
            b->local = item;
            return;
        }
        // Only the current owner drains this list. A cross-thread free can
        // publish after its original owner exits.
        auto* head = b->remote.load(std::memory_order_relaxed);
        do { item->next = head; }
        while (!b->remote.compare_exchange_weak(head, item, std::memory_order_release,
                                                 std::memory_order_relaxed));
    }
};

} // namespace silk::detail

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

// include/silk/io.hpp


// include/silk/detail/reactor.hpp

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
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#elif defined(__APPLE__)
#include <sys/event.h>
#endif
#endif


// include/silk/detail/uring.hpp

#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <linux/io_uring.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace silk::detail {

class uring {
    struct mapping {
        void* address = MAP_FAILED;
        std::size_t size = 0;

        bool open(int fd, std::size_t bytes, off_t offset) noexcept {
            size = bytes;
            address = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
            return address != MAP_FAILED;
        }
        ~mapping() { if (address != MAP_FAILED) ::munmap(address, size); }

        template<class T>
        T* at(unsigned offset) const noexcept {
            return reinterpret_cast<T*>(static_cast<std::byte*>(address) + offset);
        }
    };

    int fd_ = -1;
    mapping sq_ring_;
    mapping cq_ring_;
    mapping submissions_;
    unsigned* sq_head_ = nullptr;
    unsigned* sq_tail_ = nullptr;
    unsigned* sq_mask_ = nullptr;
    unsigned* sq_flags_ = nullptr;
    unsigned* sq_array_ = nullptr;
    unsigned* cq_head_ = nullptr;
    unsigned* cq_tail_ = nullptr;
    unsigned* cq_mask_ = nullptr;
    io_uring_cqe* cqes_ = nullptr;
    unsigned written_ = 0;
    unsigned entered_ = 0;
    unsigned capacity_ = 0;
    bool cooperative_ = false;

    static unsigned acquire(unsigned* value) noexcept {
        return std::atomic_ref<unsigned>(*value).load(std::memory_order_acquire);
    }
    static void publish(unsigned* value, unsigned next) noexcept {
        std::atomic_ref<unsigned>(*value).store(next, std::memory_order_release);
    }

public:
    uring() noexcept {
        io_uring_params p{};
#if defined(IORING_SETUP_COOP_TASKRUN) && defined(IORING_SETUP_TASKRUN_FLAG)
        p.flags = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
#if defined(IORING_SETUP_NO_SQARRAY)
        p.flags |= IORING_SETUP_NO_SQARRAY;
#endif
        fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
#if defined(IORING_SETUP_NO_SQARRAY)
        if (fd_ < 0 && errno == EINVAL) {
            p = {};
            p.flags = IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
            fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
        }
#endif
        cooperative_ = fd_ >= 0;
#endif
        if (fd_ < 0) {
            p = {};
            fd_ = static_cast<int>(::syscall(SYS_io_uring_setup, 512u, &p));
        }
        if (fd_ < 0) return;
        const auto sq_bytes = p.sq_off.array ? p.sq_off.array + p.sq_entries * sizeof(unsigned) :
                                              p.sq_off.dropped + sizeof(unsigned);
        const auto cq_bytes = p.cq_off.cqes + p.cq_entries * sizeof(io_uring_cqe);
        const bool shared = (p.features & IORING_FEAT_SINGLE_MMAP) != 0;
        if (!(p.features & IORING_FEAT_EXT_ARG) ||
            !sq_ring_.open(fd_, shared && cq_bytes > sq_bytes ? cq_bytes : sq_bytes,
                           IORING_OFF_SQ_RING) ||
            (!shared && !cq_ring_.open(fd_, cq_bytes, IORING_OFF_CQ_RING)) ||
            !submissions_.open(fd_, p.sq_entries * sizeof(io_uring_sqe), IORING_OFF_SQES)) {
            ::close(fd_);
            fd_ = -1;
            return;
        }
        auto& cq = shared ? sq_ring_ : cq_ring_;
        sq_head_ = sq_ring_.at<unsigned>(p.sq_off.head);
        sq_tail_ = sq_ring_.at<unsigned>(p.sq_off.tail);
        sq_mask_ = sq_ring_.at<unsigned>(p.sq_off.ring_mask);
        sq_flags_ = sq_ring_.at<unsigned>(p.sq_off.flags);
        if (p.sq_off.array) sq_array_ = sq_ring_.at<unsigned>(p.sq_off.array);
        cq_head_ = cq.at<unsigned>(p.cq_off.head);
        cq_tail_ = cq.at<unsigned>(p.cq_off.tail);
        cq_mask_ = cq.at<unsigned>(p.cq_off.ring_mask);
        cqes_ = cq.at<io_uring_cqe>(p.cq_off.cqes);
        capacity_ = p.sq_entries;
    }

    ~uring() {
        if (fd_ < 0) return;
        ::close(fd_);
    }
    uring(const uring&) = delete;
    [[nodiscard]] bool available() const noexcept { return fd_ >= 0; }

    io_uring_sqe* stage() noexcept {
        if (written_ - acquire(sq_head_) >= capacity_) return nullptr;
        const auto index = written_++ & *sq_mask_;
        if (sq_array_) sq_array_[index] = index;
        auto* sqe = submissions_.at<io_uring_sqe>(0) + index;
        std::memset(sqe, 0, sizeof(*sqe));
        return sqe;
    }

    [[nodiscard]] bool supports_poll_first() const noexcept { return cooperative_; }

    [[nodiscard]] bool kernel_work() const noexcept {
#if defined(IORING_SQ_TASKRUN)
        if (cooperative_) return acquire(sq_flags_) & IORING_SQ_TASKRUN;
#endif
        return false;
    }

    [[nodiscard]] bool ready() const noexcept {
        return acquire(cq_tail_) != acquire(cq_head_);
    }

    template<class Done>
    void drain(Done&& done) {
        auto head = std::atomic_ref<unsigned>(*cq_head_).load(std::memory_order_relaxed);
        const auto tail = acquire(cq_tail_);
        while (head != tail) {
            const auto completion = cqes_[head & *cq_mask_];
            ++head;
            done(completion.user_data, completion.res);
        }
        publish(cq_head_, head);
    }

    // EXT_ARG consumes the timeout during the syscall. No SQE references it.
    int enter(std::chrono::nanoseconds delay) noexcept {
        publish(sq_tail_, written_);
        const bool service = kernel_work();
        unsigned flags = service ? IORING_ENTER_GETEVENTS : 0u;
        io_uring_getevents_arg arg{};
        __kernel_timespec timeout{};
        const bool blocking = delay != std::chrono::nanoseconds::zero();
        if (blocking) {
            flags = IORING_ENTER_GETEVENTS;
            if (delay != std::chrono::nanoseconds::max()) {
                flags |= IORING_ENTER_EXT_ARG;
                const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(delay);
                timeout.tv_sec = seconds.count();
                timeout.tv_nsec = (delay - seconds).count();
                arg.ts = static_cast<__u64>(reinterpret_cast<std::uintptr_t>(&timeout));
            }
        }
        if (entered_ == written_ && !blocking && !service) return 0;
        const auto status = ::syscall(SYS_io_uring_enter, fd_, written_ - entered_,
                                      blocking ? 1u : 0u, flags,
                                      flags & IORING_ENTER_EXT_ARG ? &arg : nullptr,
                                      flags & IORING_ENTER_EXT_ARG ? sizeof(arg) : 0u);
        if (status >= 0) entered_ += static_cast<unsigned>(status);
        else entered_ = acquire(sq_head_);
        return status < 0 ? -errno : 0;
    }
};

} // namespace silk::detail
#endif

#include <array>
#include <cerrno>
#include <climits>
#include <map>
#include <span>
#include <unordered_map>
#if defined(_WIN32)
#include <unordered_set>
#endif

namespace silk {

#if defined(_WIN32)
using native_handle = std::uintptr_t;
#else
using native_handle = int;
#endif

namespace detail {

enum class io_kind { read, write };

struct timer_request {
    clock::time_point when;
    std::coroutine_handle<> handle;
    flow_state* failure_target = nullptr;
    timer_request* next = nullptr;
};

struct socket_step {
    io_kind kind;
    std::byte* buffer;
    std::size_t size;
};

struct io_request;
using deadline_queue = std::multimap<clock::time_point, io_request*>;

struct io_request {
    io_kind kind;
    native_handle fd;
    std::byte* buffer;
    std::size_t size;
    std::coroutine_handle<> handle;
    clock::time_point deadline = clock::time_point::max();
    deadline_queue::iterator alarm;
    result<std::size_t> value{error{fault_kind::io_error}};
    io_request* next = nullptr;
    std::uintptr_t id = 0;
    bool expired = false;
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
    bool socket_would_block = false;
    socket_step* following = nullptr;
    bool kernel_pending = false;
#endif
#if defined(_WIN32)
    struct completion_record {
        OVERLAPPED ov{};
        io_request* owner = nullptr;
    } completion;
    WSABUF socket_buffer{};
    DWORD socket_flags = 0;
    bool socket = false;
#else
    int watched = -1;
    bool socket = false;
#endif

    io_request(io_kind kind, native_handle fd, std::byte* buffer, std::size_t size) noexcept
        : kind(kind), fd(fd), buffer(buffer), size(size) {}
};

#if !defined(_WIN32)
inline ssize_t socket_transfer(const io_request& request, int fd) noexcept {
    ssize_t count;
    do {
        count = request.kind == io_kind::read
            ? ::recv(fd, request.buffer, request.size, MSG_DONTWAIT)
            : ::send(fd, request.buffer, request.size, MSG_DONTWAIT
#if defined(MSG_NOSIGNAL)
                       | MSG_NOSIGNAL
#endif
            );
    } while (count < 0 && errno == EINTR);
    return count < 0 ? -errno : count;
}
#endif

#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
// An exact socket exchange holds one request through all its short transfers
// and changes direction only after the first buffer is complete.
inline std::optional<result<std::size_t>> advance_exchange(io_request& request, std::size_t bytes) {
    if (!bytes) return error{fault_kind::end_of_stream};
    if (bytes < request.size) {
        request.buffer += bytes;
        request.size -= bytes;
    } else if (request.following->size) {
        auto step = *request.following;
        request.following->size = 0;
        request.kind = step.kind;
        request.buffer = step.buffer;
        request.size = step.size;
    } else {
        return std::size_t{0};
    }
    return std::nullopt;
}

inline std::optional<result<std::size_t>> try_exchange(io_request& request) {
    for (;;) {
        if (deadline_elapsed(request.deadline)) return error{fault_kind::timed_out};
        const auto count = socket_transfer(request, request.fd);
        if (count >= 0) {
            if (auto value = advance_exchange(request, static_cast<std::size_t>(count))) return value;
            continue;
        }
        const auto status = static_cast<int>(-count);
        if (status != EAGAIN && status != EWOULDBLOCK) return error{fault_kind::io_error, status};
        request.socket_would_block = true;
        return std::nullopt;
    }
}
#endif

class reactor {
    static constexpr std::uintptr_t wake_id = 1;
    static constexpr std::uintptr_t cancel_id = 0;
    std::uintptr_t sequence_ = wake_id;
    std::atomic<io_request*> inbox_{nullptr};
    std::atomic<timer_request*> timer_inbox_{nullptr};
    deadline_queue deadlines_;
    std::vector<timer_request*> timers_;
    static constexpr auto later = [](const timer_request* a, const timer_request* b) {
        return a->when > b->when;
    };
    std::unordered_map<std::uintptr_t, io_request*> active_;
    std::atomic<bool> stopping_{false};
#if defined(_WIN32)
    HANDLE port_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    std::unordered_set<native_handle> attached_;
#elif defined(__linux__)
#if !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
    uring ring_;
    std::mutex ring_state_;
    bool wake_armed_ = false;
    std::atomic<bool> sleeping_{false};
    std::atomic<bool> timers_pending_{false};
    std::atomic<bool> restages_pending_{false};
    io_request* restages_ = nullptr;
#endif
    int port_ = -1;
    int event_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#elif defined(__APPLE__)
    int port_ = ::kqueue();
#endif
    std::jthread thread_;

    void ready(std::coroutine_handle<> handle) {
        auto& pool = executor::get();
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (uses_uring()) {
            pool.post_on(*executor::current_worker(), handle);
            return;
        }
#endif
        pool.post(handle);
    }

    void finish(io_request& request, result<std::size_t> value) {
        request.value = std::move(value);
        ready(request.handle);
    }

    void retire(io_request& request, result<std::size_t> value) {
        if (!request.expired && request.deadline != clock::time_point::max()) {
            deadlines_.erase(request.alarm);
        }
        if (request.id & 1u) active_.erase(request.id);
#if !defined(_WIN32)
        if (request.watched != -1) {
#if defined(__linux__)
            ::epoll_ctl(port_, EPOLL_CTL_DEL, request.watched, nullptr);
#elif defined(__APPLE__)
            struct kevent change;
            EV_SET(&change, request.watched,
                   request.kind == io_kind::read ? EVFILT_READ : EVFILT_WRITE,
                   EV_DELETE, 0, 0, nullptr);
            ::kevent(port_, &change, 1, nullptr, 0, nullptr);
#endif
            ::close(request.watched);
        }
#endif
        if (request.expired) value = error{fault_kind::timed_out};
        finish(request, std::move(value));
    }

    void wake() noexcept {
#if defined(_WIN32)
        PostQueuedCompletionStatus(port_, 0, wake_id, nullptr);
#elif defined(__linux__)
        const std::uint64_t one = 1;
        while (::write(event_, &one, sizeof(one)) < 0 && errno == EINTR) {}
#elif defined(__APPLE__)
        struct kevent change;
        EV_SET(&change, wake_id, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        ::kevent(port_, &change, 1, nullptr, 0, nullptr);
#endif
    }

    template<class Request, class Accept>
    static void consume_inbox(std::atomic<Request*>& inbox, Accept accept) {
        if (!inbox.load(std::memory_order_relaxed)) return;
        auto* incoming = inbox.exchange(nullptr, std::memory_order_acquire);
        Request* ordered = nullptr;
        while (incoming) {
            auto* request = incoming;
            incoming = request->next;
            request->next = ordered;
            ordered = request;
        }
        while (ordered) {
            auto* request = ordered;
            ordered = request->next;
            accept(*request);
        }
    }

    void accept_inbox() {
        consume_inbox(inbox_, [&](io_request& request) { admit(request); });
        consume_inbox(timer_inbox_, [&](timer_request& request) {
            timers_.push_back(&request);
            std::push_heap(timers_.begin(), timers_.end(), later);
        });
    }

    void admit(io_request& request) {
        if (deadline_elapsed(request.deadline)) {
            finish(request, error{fault_kind::timed_out});
            return;
        }
        if (request.deadline != clock::time_point::max()) {
            request.alarm = deadlines_.emplace(request.deadline, &request);
        }
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (uses_uring() && request.deadline == clock::time_point::max()) {
            // No cancel operation can outlive a request without a deadline.
            // Its CQE can refer directly to the suspended frame.
            request.id = reinterpret_cast<std::uintptr_t>(&request);
        } else
#endif
        {
            request.id = (++sequence_ << 1) | 1;
            active_.emplace(request.id, &request);
        }
        begin(request);
    }

    std::chrono::nanoseconds next_wait() const noexcept {
        const auto io_deadline = deadlines_.empty() ? clock::time_point::max() : deadlines_.begin()->first;
        const auto timer_deadline = timers_.empty() ? clock::time_point::max() : timers_.front()->when;
        const auto first = std::min(io_deadline, timer_deadline);
        if (first == clock::time_point::max()) return std::chrono::nanoseconds::max();
        return std::max(std::chrono::nanoseconds(1),
                        std::chrono::duration_cast<std::chrono::nanoseconds>(first - clock::now()));
    }

    static detached reject_timer(flow_state* failure_target) {
        const auto handle = failure_target->reject(error{fault_kind::timed_out});
        if (handle != std::noop_coroutine()) handle.resume();
        co_return;
    }

    void expire() {
        if (deadlines_.empty() && timers_.empty()) return;
        const auto now = clock::now();
        while (!deadlines_.empty() && deadlines_.begin()->first <= now) {
            auto* request = deadlines_.begin()->second;
            deadlines_.erase(deadlines_.begin());
            request->expired = true;
            cancel(*request);
        }
        while (!timers_.empty() && timers_.front()->when <= now) {
            std::pop_heap(timers_.begin(), timers_.end(), later);
            auto* request = timers_.back();
            timers_.pop_back();
            if (request->failure_target) {
                // The error can destroy arbitrary protocol locals. Resume
                // after leaving the reactor's critical section.
                reject_timer(request->failure_target).submit_to([&](auto handle) { ready(handle); });
            } else {
                ready(request->handle);
            }
        }
    }

    void loop() {
        while (!stopping_.load(std::memory_order_acquire)) {
            accept_inbox();
            expire();
            wait(next_wait());
        }
    }

#if defined(_WIN32)
    void begin(io_request& request) {
        const auto fd = reinterpret_cast<HANDLE>(request.fd);
        if (CreateIoCompletionPort(fd, port_, 0, 0)) {
            attached_.insert(request.fd);
        } else {
            const auto failure = GetLastError();
            // A handle can only be associated once. Reattempt the association
            // so recycled handle values can attach their new kernel object.
            if (failure != ERROR_INVALID_PARAMETER || !attached_.contains(request.fd)) {
                retire(request, error{fault_kind::io_error, static_cast<int>(failure)});
                return;
            }
        }
        int type = 0;
        int len = sizeof(type);
        request.socket = ::getsockopt(request.fd, SOL_SOCKET, SO_TYPE,
                                      reinterpret_cast<char*>(&type), &len) == 0;
        request.completion.owner = &request;
        auto* ov = &request.completion.ov;
        auto amount = static_cast<DWORD>(std::min<std::size_t>(request.size, MAXDWORD));
        if (request.socket) {
            request.socket_buffer = WSABUF{amount, reinterpret_cast<char*>(request.buffer)};
            const auto status = request.kind == io_kind::read
                ? ::WSARecv(request.fd, &request.socket_buffer, 1, nullptr, &request.socket_flags, ov, nullptr)
                : ::WSASend(request.fd, &request.socket_buffer, 1, nullptr, 0, ov, nullptr);
            if (status == 0) return;
            const auto failure = WSAGetLastError();
            if (failure != WSA_IO_PENDING) retire(request, error{fault_kind::io_error, failure});
            return;
        }
        const bool done = request.kind == io_kind::read
            ? ReadFile(fd, request.buffer, amount, nullptr, ov)
            : WriteFile(fd, request.buffer, amount, nullptr, ov);
        if (!done) {
            const auto failure = GetLastError();
            if (failure != ERROR_IO_PENDING) {
                retire(request, error{fault_kind::io_error, static_cast<int>(failure)});
            }
        }
    }

    void cancel(io_request& request) noexcept {
        // Only the packet for the original OVERLAPPED proves buffer quiescence.
        CancelIoEx(reinterpret_cast<HANDLE>(request.fd), &request.completion.ov);
    }

    void wait(std::chrono::nanoseconds delay) {
        const auto millis = delay == std::chrono::nanoseconds::max() ? INFINITE :
            static_cast<DWORD>(std::min<long long>(INFINITE - 1, std::chrono::ceil<std::chrono::milliseconds>(delay).count()));
        DWORD transferred = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* ov = nullptr;
        const bool ok = GetQueuedCompletionStatus(port_, &transferred, &key, &ov, millis);
        if (!ov) return;
        auto* request = reinterpret_cast<io_request::completion_record*>(ov)->owner;
        if (ok) retire(*request, static_cast<std::size_t>(transferred));
        else retire(*request, error{fault_kind::io_error, static_cast<int>(GetLastError())});
    }
#else
    static ssize_t file_transfer(const io_request& request, int fd) noexcept {
        ssize_t count;
        do {
            count = request.kind == io_kind::read
                ? ::read(fd, request.buffer, request.size)
                : ::write(fd, request.buffer, request.size);
        } while (count < 0 && errno == EINTR);
        return count < 0 ? -errno : count;
    }

    void readiness(io_request& request) {
        const auto fd = request.watched == -1 ? request.fd : request.watched;
        auto transferred = request.socket ? socket_transfer(request, fd) : file_transfer(request, fd);
        if (transferred >= 0) {
            retire(request, static_cast<std::size_t>(transferred));
        } else if (transferred != -EAGAIN && transferred != -EWOULDBLOCK) {
            retire(request, error{fault_kind::io_error, static_cast<int>(-transferred)});
        } else if (request.watched == -1) {
            watch(request);
        }
    }

    void watch(io_request& request) {
        request.watched = ::fcntl(request.fd, F_DUPFD_CLOEXEC, 0);
        if (request.watched < 0) {
            retire(request, error{fault_kind::io_error, errno});
            return;
        }
#if defined(__linux__)
        epoll_event event{};
        event.events = request.kind == io_kind::read ? EPOLLIN : EPOLLOUT;
        event.data.u64 = request.id;
        if (::epoll_ctl(port_, EPOLL_CTL_ADD, request.watched, &event) == 0) return;
        if (errno == EPERM) {
            // epoll has no regular-file readiness. Regular files use a
            // blocking fallback syscall on this reactor.
            readiness(request);
            return;
        }
#elif defined(__APPLE__)
        struct kevent change;
        EV_SET(&change, request.watched,
               request.kind == io_kind::read ? EVFILT_READ : EVFILT_WRITE, EV_ADD,
               0, 0, reinterpret_cast<void*>(request.id));
        if (::kevent(port_, &change, 1, nullptr, 0, nullptr) == 0) return;
#endif
        retire(request, error{fault_kind::io_error, errno});
    }

#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
    io_uring_sqe& acquire_sqe() {
        while (true) {
            if (auto* sqe = ring_.stage()) return *sqe;
            (void)ring_.enter(std::chrono::nanoseconds::zero());
            drain_ring();
        }
    }

    void drain_wake() noexcept {
        std::uint64_t count;
        while (::read(event_, &count, sizeof(count)) < 0 && errno == EINTR) {}
    }

    void drain_ring() {
        ring_.drain([&](std::uintptr_t id, int output) {
            if (id == wake_id) {
                drain_wake();
                wake_armed_ = false;
            } else if (id != cancel_id) {
                auto* request = id & 1u ? active_.at(id) : reinterpret_cast<io_request*>(id);
                complete_transfer(*request, output);
            }
        });
    }

    void complete_transfer(io_request& request, int output) {
        request.kernel_pending = false;
        if (output < 0) {
            retire(request, error{fault_kind::io_error, -output});
        } else if (!request.following || request.expired) {
            retire(request, static_cast<std::size_t>(output));
        } else {
            if (auto value = advance_exchange(request, static_cast<std::size_t>(output))) {
                retire(request, *value);
                return;
            }
            if (auto value = try_exchange(request)) {
                retire(request, *value);
                return;
            }
            // The SQ can be full during CQ iteration. Restage only after
            // publishing the consumed CQEs, and before expiring deadlines.
            request.next = restages_;
            restages_ = &request;
            restages_pending_.store(true, std::memory_order_relaxed);
        }
    }

    void interrupt() noexcept {
        if (sleeping_.load(std::memory_order_seq_cst) &&
            sleeping_.exchange(false, std::memory_order_seq_cst)) wake();
    }

    bool poll_ring(unsigned index, bool block, const std::atomic<std::uint64_t>& epoch,
                   std::uint64_t observed) {
        if (!uses_uring()) return false;
        if (!block && !ring_.ready() && !ring_.kernel_work() &&
            !inbox_.load(std::memory_order_relaxed) && !timer_inbox_.load(std::memory_order_relaxed) &&
            !timers_pending_.load(std::memory_order_relaxed) &&
            !restages_pending_.load(std::memory_order_relaxed)) {
            return true;
        }
        std::unique_lock lock(ring_state_, std::try_to_lock);
        if (!lock) return false;
        accept_inbox();
        if (ring_.ready()) drain_ring();
        while (auto* request = restages_) {
            restages_ = request->next;
            if (request->expired || deadline_elapsed(request->deadline)) {
                retire(*request, error{fault_kind::timed_out});
            }
            else begin(*request);
        }
        restages_pending_.store(false, std::memory_order_relaxed);
        expire();
        timers_pending_.store(!deadlines_.empty() || !timers_.empty(), std::memory_order_relaxed);
        auto delay = std::chrono::nanoseconds::zero();
        if (block) {
            if (!wake_armed_) {
                auto& sqe = acquire_sqe();
                sqe.opcode = IORING_OP_POLL_ADD;
                sqe.fd = event_;
                sqe.poll32_events = POLLIN;
                sqe.user_data = wake_id;
                wake_armed_ = true;
            }
            sleeping_.store(true, std::memory_order_seq_cst);
            if (epoch.load(std::memory_order_seq_cst) == observed && !executor::get().has_mail(index)
                && !inbox_.load(std::memory_order_seq_cst) && !timer_inbox_.load(std::memory_order_seq_cst)
                && !restages_) {
                delay = next_wait();
            }
        }
        const auto status = ring_.enter(delay);
        sleeping_.store(false, std::memory_order_seq_cst);
        if (status < 0 && status != -EINTR && status != -ETIME &&
            status != -EBUSY && status != -EAGAIN) std::terminate();
        if (ring_.ready()) drain_ring();
        return true;
    }
#endif

    void begin(io_request& request) {
        int type = 0;
        socklen_t len = sizeof(type);
        if (!request.socket) {
            request.socket = ::getsockopt(request.fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0;
        }
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (uses_uring()) {
            auto& sqe = acquire_sqe();
            if (request.socket) {
                sqe.opcode = request.kind == io_kind::read ? IORING_OP_RECV : IORING_OP_SEND;
                if (request.kind == io_kind::write) sqe.msg_flags = MSG_NOSIGNAL;
#if defined(IORING_RECVSEND_POLL_FIRST)
                if (request.socket_would_block && ring_.supports_poll_first()) {
                    sqe.ioprio |= IORING_RECVSEND_POLL_FIRST;
                }
#endif
            } else {
                sqe.opcode = request.kind == io_kind::read ? IORING_OP_READ : IORING_OP_WRITE;
                sqe.off = static_cast<__u64>(-1);
            }
            sqe.fd = request.fd;
            sqe.addr = reinterpret_cast<std::uintptr_t>(request.buffer);
            sqe.len = static_cast<unsigned>(std::min<std::size_t>(request.size, INT_MAX));
            sqe.user_data = request.id;
            request.kernel_pending = true;
            return;
        }
#endif
#if defined(__APPLE__) && defined(SO_NOSIGPIPE) && !defined(MSG_NOSIGNAL)
        if (request.socket && request.kind == io_kind::write) {
            int one = 1;
            if (::setsockopt(request.fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0) {
                retire(request, error{fault_kind::io_error, errno});
                return;
            }
        }
#endif
        if (request.socket) readiness(request);
        else watch(request);
    }

    void cancel(io_request& request) {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (uses_uring()) {
            if (!request.kernel_pending) return;
            // Acquiring an SQE may drain the original CQE. Capture the ID
            // first and never touch the request after acquiring the SQE.
            const auto target = request.id;
            auto& sqe = acquire_sqe();
            sqe.opcode = IORING_OP_ASYNC_CANCEL;
            sqe.addr = target;
            sqe.user_data = cancel_id;
            return;
        }
#endif
        retire(request, error{fault_kind::timed_out});
    }

    void wait(std::chrono::nanoseconds delay) {
#if defined(__linux__)
        const auto millis = delay == std::chrono::nanoseconds::max() ? -1 :
            static_cast<int>(std::min<long long>(INT_MAX, std::chrono::ceil<std::chrono::milliseconds>(delay).count()));
        std::array<epoll_event, 64> events{};
        const auto n = ::epoll_wait(port_, events.data(), static_cast<int>(events.size()), millis);
        for (int i = 0; i < n; ++i) {
            const auto id = events[i].data.u64;
            if (id == wake_id) {
                std::uint64_t count;
                while (::read(event_, &count, sizeof(count)) < 0 && errno == EINTR) {}
            } else if (auto entry = active_.find(id); entry != active_.end()) {
                readiness(*entry->second);
            }
        }
#elif defined(__APPLE__)
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(delay);
        timespec timeout{seconds.count(), (delay - seconds).count()};
        std::array<struct kevent, 64> events{};
        auto n = ::kevent(port_, nullptr, 0, events.data(), static_cast<int>(events.size()),
                          delay == std::chrono::nanoseconds::max() ? nullptr : &timeout);
        for (int i = 0; i < n; ++i) {
            const auto id = reinterpret_cast<std::uintptr_t>(events[i].udata);
            if (auto entry = active_.find(id); entry != active_.end()) readiness(*entry->second);
        }
#endif
    }
#endif

public:
    reactor() {
#if defined(_WIN32)
        if (!port_) return;
#elif defined(__linux__)
        if (event_ == -1 || uses_uring()) return;
        port_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (port_ == -1) return;
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = wake_id;
        if (::epoll_ctl(port_, EPOLL_CTL_ADD, event_, &event) < 0) return;
#elif defined(__APPLE__)
        if (port_ == -1) return;
        struct kevent change;
        EV_SET(&change, wake_id, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
        if (::kevent(port_, &change, 1, nullptr, 0, nullptr) < 0) return;
#endif
        thread_ = std::jthread([this] { loop(); });
    }

    ~reactor() {
        if (thread_.joinable()) {
            stopping_.store(true, std::memory_order_release);
            wake();
            thread_.join();
        }
#if defined(_WIN32)
        if (port_) CloseHandle(port_);
#else
#if defined(__linux__)
        if (event_ != -1) ::close(event_);
#endif
        if (port_ != -1) ::close(port_);
#endif
    }

    struct service_bank;

    static reactor& instance(native_handle fd = 0);
    static reactor& for_request(native_handle fd);
    
    [[nodiscard]] bool uses_uring() const noexcept {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        return event_ >= 0 && ring_.available();
#else
        return false;
#endif
    }

    static const char* backend() {
#if defined(_WIN32)
        return "IOCP";
#elif defined(__APPLE__)
        return "kqueue";
#elif defined(__linux__)
#if !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (instance().uses_uring()) return "io_uring";
#endif
        return "epoll";
#endif
    }

    template<class Request>
    bool publish(std::atomic<Request*>& inbox, Request& request) {
        const auto integrated = uses_uring();
        if (!integrated && !thread_.joinable()) return false;
        auto* head = inbox.load(std::memory_order_relaxed);
        do {
            request.next = head;
        } while (!inbox.compare_exchange_weak(head, &request, std::memory_order_seq_cst,
                                              std::memory_order_relaxed));
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (integrated) {
            interrupt();
            return true;
        }
#endif
        if (!head) wake();
        return true;
    }

    bool enqueue(io_request& request) {
        if (publish(inbox_, request)) return true;
        request.value = error{fault_kind::resource_exhausted};
        return false;
    }

    bool enqueue(timer_request& request) { return publish(timer_inbox_, request); }

};

struct reactor::service_bank : worker_events {
    std::vector<std::unique_ptr<reactor>> ports;

    explicit service_bank(unsigned count) {
        for (unsigned i = 0; i < count; ++i) ports.push_back(std::make_unique<reactor>());
    }

    static service_bank& get() {
        static service_bank* bank = [] {
            auto& pool = executor::get();
            auto service = std::make_unique<service_bank>(pool.size());
            auto* result = service.get();
            pool.install_events(std::move(service));
            return result;
        }();
        return *bank;
    }

    bool poll(unsigned index, bool block, const std::atomic<std::uint64_t>& epoch,
              std::uint64_t observed) override {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        return ports[index]->poll_ring(index, block, epoch, observed);
#else
        (void)index;
        (void)block;
        (void)epoch;
        (void)observed;
        return false;
#endif
    }

    void interrupt(unsigned index) noexcept override {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        ports[index]->interrupt();
#else
        (void)index;
#endif
    }
};

inline reactor& reactor::instance(native_handle fd) {
    const auto& ports = service_bank::get().ports;
    return *ports[static_cast<std::uintptr_t>(fd) % ports.size()];
}

inline reactor& reactor::for_request(native_handle fd) {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
    if (auto index = executor::current_worker()) {
        auto& port = *service_bank::get().ports[*index];
        if (port.uses_uring()) return port;
    }
#endif
    return instance(fd);
}

} // namespace detail
} // namespace silk

#include <span>

namespace silk::io {

// Borrows a socket for batched native I/O. The descriptor stays valid
// until the operation completes, including after a timeout requests cancellation.
struct socket_ref {
    native_handle handle;
};

namespace impl {

struct transfer {
    detail::io_request request;

    transfer(detail::io_kind kind, native_handle fd, std::byte* buffer, std::size_t size,
             bool socket = false) noexcept
        : request(kind, fd, buffer, size) {
        request.socket = socket;
    }

    bool await_ready() const noexcept { return false; }

#if defined(__linux__)
    bool socket_ready() noexcept {
        if (detail::deadline_elapsed(request.deadline)) {
            request.value = error{fault_kind::timed_out};
            return true;
        }
        const auto transferred = detail::socket_transfer(request, request.fd);
        if (transferred >= 0) {
            request.value = static_cast<std::size_t>(transferred);
            return true;
        }
        const auto code = static_cast<int>(-transferred);
        if (code == ENOTSOCK) return false;
        request.socket = true;
        if (code == EAGAIN || code == EWOULDBLOCK) {
#if !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
            request.socket_would_block = true;
#endif
            return false;
        }
        request.value = error{fault_kind::io_error, code};
        return true;
    }
#endif

    template<class Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        request.handle = handle;
        const auto deadline = handle.promise().deadline;
        request.deadline = deadline;
#if defined(__linux__)
        // A ready socket completes in the current frame. The nonblocking
        // syscall never transfers buffer ownership to the kernel.
        if (request.socket) {
            auto& port = detail::reactor::for_request(request.fd);
            if (port.uses_uring()) return port.enqueue(request);
        }
        if (socket_ready()) return false;
#endif
        return detail::reactor::for_request(request.fd).enqueue(request);
    }

    result<std::size_t> await_resume() noexcept { return request.value; }
};

inline flow<std::size_t> transfer_some(detail::io_kind kind, native_handle fd,
                                       std::byte* buffer, std::size_t size, bool socket = false) {
    if (size == 0) co_return std::size_t{};
    auto count = co_await transfer(kind, fd, buffer, size, socket);
    if (!count) co_await fail(count.error());
    co_return count.value();
}

inline flow<std::size_t> transfer_exact(detail::io_kind kind, native_handle fd,
                                        std::byte* buffer, std::size_t size, bool socket = false) {
    std::size_t position = 0;
    while (position != size) {
        auto outcome = co_await transfer(kind, fd, buffer + position, size - position, socket);
        if (!outcome) co_await fail(outcome.error());
        const auto count = outcome.value();
        if (!count) co_await fail(error{fault_kind::end_of_stream});
        position += count;
    }
    co_return position;
}

inline flow<> exchange_fallback(native_handle fd, detail::socket_step first,
                                detail::socket_step second) {
    (void)co_await transfer_exact(first.kind, fd, first.buffer, first.size);
    (void)co_await transfer_exact(second.kind, fd, second.buffer, second.size);
}

struct exchange_await {
    detail::io_request request;
    detail::socket_step following;
    std::optional<detail::flow_await<void, true>> fallback;

    exchange_await(native_handle fd, detail::socket_step first, detail::socket_step second) noexcept
        : request(first.kind, fd, first.buffer, first.size), following(second) {}

    bool await_ready() const noexcept { return false; }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        auto& reactor = detail::reactor::for_request(request.fd);
        if (request.size && following.size && reactor.uses_uring()) {
            request.handle = handle;
            request.deadline = handle.promise().deadline;
            request.socket = true;
            request.following = &following;
            if (auto outcome = detail::try_exchange(request)) {
                request.value = *outcome;
                return handle;
            }
            if (reactor.enqueue(request)) return std::noop_coroutine();
            return handle;
        }
#endif
        fallback.emplace(attempt(exchange_fallback(request.fd,
            {request.kind, request.buffer, request.size}, following)));
        return fallback->await_suspend(handle);
    }

    result<> await_resume() noexcept {
        if (fallback) return fallback->await_resume();
        if (!request.value) return request.value.error();
        return {};
    }
};

inline exchange_await socket_exchange(socket_ref socket, std::span<std::byte> incoming,
                                      std::span<const std::byte> outgoing, bool write_first) noexcept {
    const detail::socket_step read{detail::io_kind::read, incoming.data(), incoming.size()};
    const detail::socket_step write{detail::io_kind::write, const_cast<std::byte*>(outgoing.data()), outgoing.size()};
    return exchange_await(socket.handle, write_first ? write : read, write_first ? read : write);
}

struct timer_await {
    detail::timer_request request;

    explicit timer_await(detail::clock::time_point when) noexcept : request{when, {}, nullptr, nullptr} {}
    bool await_ready() const noexcept { return false; }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) {
        auto& state = handle.promise();
        request.handle = handle;
        if (state.deadline < request.when) {
            request.when = state.deadline;
            request.failure_target = &state;
        }
        if (request.when <= detail::clock::now()) {
            return request.failure_target ? state.reject(error{fault_kind::timed_out}) : handle;
        }
        const auto shard = static_cast<native_handle>(reinterpret_cast<std::uintptr_t>(handle.address()) >> 5);
        if (!detail::reactor::for_request(shard).enqueue(request)) {
            return state.reject(error{fault_kind::resource_exhausted});
        }
        return std::noop_coroutine();
    }

    void await_resume() const noexcept {}
};

} // namespace impl

// The buffer and descriptor stay valid until the flow finishes. A timeout
// finishes only after the readiness registration or kernel operation retires.
[[nodiscard]] inline flow<std::size_t> read(native_handle fd, std::span<std::byte> bytes) {
    return impl::transfer_some(detail::io_kind::read, fd, bytes.data(), bytes.size());
}

[[nodiscard]] inline flow<std::size_t> read_exact(native_handle fd, std::span<std::byte> bytes) {
    return impl::transfer_exact(detail::io_kind::read, fd, bytes.data(), bytes.size());
}

[[nodiscard]] inline flow<std::size_t> write(native_handle fd, std::span<const std::byte> bytes) {
    return impl::transfer_some(detail::io_kind::write, fd,
                               const_cast<std::byte*>(bytes.data()), bytes.size());
}

[[nodiscard]] inline flow<std::size_t> write_all(native_handle fd, std::span<const std::byte> bytes) {
    return impl::transfer_exact(detail::io_kind::write, fd,
                                const_cast<std::byte*>(bytes.data()), bytes.size());
}

[[nodiscard]] inline flow<std::size_t> read(socket_ref socket, std::span<std::byte> bytes) {
    return impl::transfer_some(detail::io_kind::read, socket.handle, bytes.data(), bytes.size(), true);
}

[[nodiscard]] inline flow<std::size_t> read_exact(socket_ref socket, std::span<std::byte> bytes) {
    return impl::transfer_exact(detail::io_kind::read, socket.handle, bytes.data(), bytes.size(), true);
}

[[nodiscard]] inline flow<std::size_t> write(socket_ref socket, std::span<const std::byte> bytes) {
    return impl::transfer_some(detail::io_kind::write, socket.handle,
                               const_cast<std::byte*>(bytes.data()), bytes.size(), true);
}

[[nodiscard]] inline flow<std::size_t> write_all(socket_ref socket, std::span<const std::byte> bytes) {
    return impl::transfer_exact(detail::io_kind::write, socket.handle,
                                const_cast<std::byte*>(bytes.data()), bytes.size(), true);
}

// Transfer both exact buffers while retaining one suspended operation. The
// buffers may alias, and the second operation starts after the first completes.
[[nodiscard]] inline flow<> write_then_read(socket_ref socket, std::span<const std::byte> outgoing,
                                            std::span<std::byte> incoming) {
    auto outcome = co_await impl::socket_exchange(socket, incoming, outgoing, true);
    if (!outcome) co_await fail(outcome.error());
}

[[nodiscard]] inline flow<> read_then_write(socket_ref socket, std::span<std::byte> incoming,
                                            std::span<const std::byte> outgoing) {
    auto outcome = co_await impl::socket_exchange(socket, incoming, outgoing, false);
    if (!outcome) co_await fail(outcome.error());
}

[[nodiscard]] inline flow<> sleep_until(detail::clock::time_point when) {
    co_await impl::timer_await(when);
}

template<class Rep, class Period>
[[nodiscard]] flow<> sleep_for(std::chrono::duration<Rep, Period> time) {
    return sleep_until(detail::deadline_after(std::chrono::duration_cast<detail::clock::duration>(time)));
}

[[nodiscard]] inline const char* backend() { return detail::reactor::backend(); }

} // namespace silk::io


namespace silk::co {

// The direct form reuses the calling frame and returns the operation result.
[[nodiscard]] inline auto write_then_read(io::socket_ref socket, std::span<const std::byte> outgoing,
                                          std::span<std::byte> incoming) noexcept {
    return io::impl::socket_exchange(socket, incoming, outgoing, true);
}

[[nodiscard]] inline auto read_then_write(io::socket_ref socket, std::span<std::byte> incoming,
                                          std::span<const std::byte> outgoing) noexcept {
    return io::impl::socket_exchange(socket, incoming, outgoing, false);
}


// Parks the calling flow directly and propagates its deadline as a flow error.
[[nodiscard]] inline auto sleep_until(detail::clock::time_point when) noexcept {
    return io::impl::timer_await(when);
}

template<class Rep, class Period>
[[nodiscard]] auto sleep_for(std::chrono::duration<Rep, Period> delay) noexcept {
    return ::silk::co::sleep_until(
        detail::deadline_after(std::chrono::duration_cast<detail::clock::duration>(delay)));
}

} // namespace silk::co

// include/silk/process.hpp


#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

#if !defined(_WIN32)
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace silk {

// Specialize only for trivially copyable records whose members are all
// address independent and whose representation is valid in the same binary.
template<class T>
inline constexpr bool enable_shm_type = false;

template<class T>
concept shm_safe = !std::is_reference_v<T> && !std::is_pointer_v<T> &&
    std::is_trivially_copyable_v<std::remove_cv_t<T>> &&
    (std::is_arithmetic_v<std::remove_cv_t<T>> || std::is_enum_v<std::remove_cv_t<T>> ||
     enable_shm_type<std::remove_cv_t<T>>);

namespace detail {

using shm_name = std::array<char, 64>;

class shared_region {
    void* address_ = nullptr;
    std::size_t size_ = 0;
    bool creator_ = false;
#if defined(_WIN32)
    HANDLE mapping_ = nullptr;
#endif

public:
    shm_name name{};

    shared_region() = default;
    shared_region(const shared_region&) = delete;

    ~shared_region() {
#if defined(_WIN32)
        if (address_) UnmapViewOfFile(address_);
        if (mapping_) CloseHandle(mapping_);
#else
        if (address_) ::munmap(address_, size_);
        if (creator_) ::shm_unlink(name.data());
#endif
    }

    bool create(std::size_t bytes) {
        static std::atomic<unsigned long long> number{0};
#if defined(_WIN32)
        auto key = std::string("Local\\silk-") + std::to_string(GetCurrentProcessId());
#else
        auto key = std::string("/silk-") + std::to_string(::getpid());
#endif
        key += "-" + std::to_string(clock::now().time_since_epoch().count()) +
            "-" + std::to_string(number.fetch_add(1, std::memory_order_relaxed));
        std::copy(key.begin(), key.end(), name.begin());
        size_ = bytes;
#if defined(_WIN32)
        const auto total = static_cast<std::uint64_t>(bytes);
        mapping_ = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                      static_cast<DWORD>(total >> 32), static_cast<DWORD>(total),
                                      name.data());
        if (!mapping_ || GetLastError() == ERROR_ALREADY_EXISTS) return false;
        address_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
#else
        const int fd = ::shm_open(name.data(), O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd == -1) return false;
        creator_ = true;
        if (::ftruncate(fd, static_cast<off_t>(bytes)) == 0) {
            auto* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr != MAP_FAILED) address_ = ptr;
        }
        ::close(fd);
#endif
        return address_ != nullptr;
    }

    bool open(shm_name key, std::size_t minimum = 1) {
        name = key;
#if defined(_WIN32)
        mapping_ = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name.data());
        if (!mapping_) return false;
        address_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, 0);
        MEMORY_BASIC_INFORMATION info{};
        if (address_ && VirtualQuery(address_, &info, sizeof(info))) size_ = info.RegionSize;
#else
        const int fd = ::shm_open(name.data(), O_RDWR, 0);
        if (fd == -1) return false;
        struct stat info{};
        if (::fstat(fd, &info) == 0 && info.st_size > 0) {
            size_ = static_cast<std::size_t>(info.st_size);
            auto* ptr = ::mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr != MAP_FAILED) address_ = ptr;
        }
        ::close(fd);
#endif
        return address_ && size_ >= minimum;
    }

    void* data() const noexcept { return address_; }
    std::size_t size() const noexcept { return size_; }
};

inline std::mutex region_mutex;
inline std::unordered_map<std::string, shared_region*> local_regions;
inline thread_local std::vector<std::unique_ptr<shared_region>> worker_regions;

inline void* resolve_region(shm_name name, std::size_t offset, std::size_t size) {
    auto resolve = [&](shared_region& region) -> void* {
        if (offset > region.size() || size > region.size() - offset) std::terminate();
        return static_cast<std::byte*>(region.data()) + offset;
    };
    {
        std::lock_guard lock(region_mutex);
        if (auto item = local_regions.find(name.data()); item != local_regions.end()) {
            return resolve(*item->second);
        }
    }
    for (auto& region : worker_regions) {
        if (region->name == name) return resolve(*region);
    }
    auto region = std::make_unique<shared_region>();
    if (!region->open(name)) std::terminate();
    auto* data = resolve(*region);
    worker_regions.push_back(std::move(region));
    return data;
}

} // namespace detail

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
        std::lock_guard lock(detail::region_mutex);
        detail::local_regions.erase(region_->name.data());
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
        {
            std::lock_guard lock(detail::region_mutex);
            detail::local_regions.emplace(region->name.data(), region.get());
        }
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

struct kernel {
    const char* name;
    const void* identity;
    std::size_t size;
    void (*invoke)(void*);
};

inline auto& kernels() {
    static std::vector<kernel> table;
    return table;
}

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
    auto& entries = kernels();
    for (auto& entry : entries) {
        if (std::string_view(entry.name) == name) {
            if (entry.identity != &kernel_identity<Fn>) std::terminate();
            return true;
        }
    }
    entries.push_back({name, &kernel_identity<Fn>, sizeof(layout), [](void* memory) {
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
            // The host can recover this prefix even if the next kernel
            // faults before the process sends an acknowledgement.
            progress.store(i + 1, std::memory_order_release);
        }
    }});
    return true;
}

inline std::string executable;
inline constexpr char worker_flag[] = "--silk-worker";

#if defined(_WIN32)
inline bool byte_read(HANDLE handle, char& byte) noexcept {
    DWORD size = 0;
    return ReadFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
inline bool byte_write(HANDLE handle, char byte) noexcept {
    DWORD size = 0;
    return WriteFile(handle, &byte, 1, &size, nullptr) && size == 1;
}
#else
inline constexpr int worker_socket = 3;

inline bool byte_read(int socket, char& byte) noexcept {
    ssize_t size;
    do { size = ::recv(socket, &byte, 1, 0); } while (size < 0 && errno == EINTR);
    return size == 1;
}
inline bool byte_write(int socket, char byte) noexcept {
    ssize_t size;
#if defined(MSG_NOSIGNAL)
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    do { size = ::send(socket, &byte, 1, flags); } while (size < 0 && errno == EINTR);
    return size == 1;
}
#endif

class worker_process {
#if defined(_WIN32)
    HANDLE pid_ = nullptr;
    HANDLE input_ = nullptr;
    HANDLE output_ = nullptr;
#else
    pid_t pid_ = -1;
    int socket_ = -1;
#endif

public:
    ~worker_process() { reset(); }

    bool running() const noexcept {
#if defined(_WIN32)
        return pid_ != nullptr;
#else
        return pid_ != -1;
#endif
    }

    void reset() noexcept {
#if defined(_WIN32)
        if (input_) CloseHandle(std::exchange(input_, nullptr));
        if (output_) CloseHandle(std::exchange(output_, nullptr));
        if (pid_) {
            WaitForSingleObject(pid_, INFINITE);
            CloseHandle(std::exchange(pid_, nullptr));
        }
#else
        if (socket_ != -1) ::close(std::exchange(socket_, -1));
        if (pid_ != -1) {
            int status;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
            pid_ = -1;
        }
#endif
    }

    bool exchange(char command) noexcept {
#if defined(_WIN32)
        return byte_write(input_, command) && receive('d');
#else
        return byte_write(socket_, command) && receive('d');
#endif
    }

    bool spawn(std::string_view name, const shm_name& region) {
        if (launch(name, region) && receive('r')) return true;
        reset();
        return false;
    }

private:
    bool receive(char marker) noexcept {
        char reply = 0;
#if defined(_WIN32)
        return byte_read(output_, reply) && reply == marker;
#else
        return byte_read(socket_, reply) && reply == marker;
#endif
    }

    bool launch(std::string_view name, const shm_name& region) {
#if defined(_WIN32)
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE child_input = nullptr;
        HANDLE child_output = nullptr;
        const bool pipes = CreatePipe(&child_input, &input_, &sa, 0) &&
            CreatePipe(&output_, &child_output, &sa, 0) &&
            SetHandleInformation(input_, HANDLE_FLAG_INHERIT, 0) &&
            SetHandleInformation(output_, HANDLE_FLAG_INHERIT, 0);
        if (pipes) {
            std::array<wchar_t, 32768> path{};
            const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (length && length < path.size()) {
                auto ascii = [](std::string_view value) { return std::wstring(value.begin(), value.end()); };
                auto cli = L"\"" + std::wstring(path.data(), length) + L"\" " + ascii(worker_flag) +
                    L" " + ascii(name) + L" " + ascii(region.data());
                HANDLE sink = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                          &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                SIZE_T bytes = 0;
                InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
                auto storage = std::make_unique_for_overwrite<std::byte[]>(bytes);
                auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
                if (sink != INVALID_HANDLE_VALUE && InitializeProcThreadAttributeList(attributes, 1, 0, &bytes)) {
                    HANDLE inherited[]{child_input, child_output, sink};
                    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                  inherited, sizeof(inherited), nullptr, nullptr)) {
                        STARTUPINFOEXW startup{};
                        startup.StartupInfo.cb = sizeof(startup);
                        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
                        startup.StartupInfo.hStdInput = child_input;
                        startup.StartupInfo.hStdOutput = child_output;
                        startup.StartupInfo.hStdError = sink;
                        startup.lpAttributeList = attributes;
                        PROCESS_INFORMATION process{};
                        const auto flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
                        if (CreateProcessW(path.data(), cli.data(), nullptr, nullptr, TRUE, flags,
                                           nullptr, nullptr, &startup.StartupInfo, &process)) {
                            CloseHandle(process.hThread);
                            pid_ = process.hProcess;
                        }
                    }
                    DeleteProcThreadAttributeList(attributes);
                }
                if (sink != INVALID_HANDLE_VALUE) CloseHandle(sink);
            }
        }
        if (child_input) CloseHandle(child_input);
        if (child_output) CloseHandle(child_output);
        if (!running()) reset();
        return running();
#else
        if (executable.empty()) return false;
        int pair[2];
#if defined(__linux__)
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return false;
#else
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) return false;
        for (int socket : pair) {
            int one = 1;
            ::fcntl(socket, F_SETFD, FD_CLOEXEC);
            ::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        }
#endif
        // The child descriptor must differ from dup2's destination. Otherwise
        // its close-on-exec flag could survive on the control channel.
        const int inherited = ::fcntl(pair[1], F_DUPFD_CLOEXEC, worker_socket + 1);
        ::close(pair[1]);
        if (inherited < 0) {
            ::close(pair[0]);
            return false;
        }
        posix_spawn_file_actions_t actions;
        int code = ::posix_spawn_file_actions_init(&actions);
        if (code == 0) {
            code = ::posix_spawn_file_actions_adddup2(&actions, inherited, worker_socket);
            auto flag = std::string(worker_flag);
            auto key = std::string(name);
            auto mapping = std::string(region.data());
            auto path = executable;
            char* launcher = std::getenv("SILK_WORKER_LAUNCHER");
            std::array<char*, 6> argv{};
            std::size_t next = 0;
            if (launcher && *launcher) argv[next++] = launcher;
            argv[next++] = path.data();
            argv[next++] = flag.data();
            argv[next++] = key.data();
            argv[next++] = mapping.data();
#if defined(__APPLE__)
            auto** env = *_NSGetEnviron();
#else
            auto** env = ::environ;
#endif
            pid_t child = -1;
            if (code == 0) code = ::posix_spawnp(&child, argv[0], &actions, nullptr, argv.data(), env);
            if (code == 0) pid_ = child;
            ::posix_spawn_file_actions_destroy(&actions);
        }
        ::close(inherited);
        if (code != 0) ::close(pair[0]);
        else socket_ = pair[0];
        return code == 0;
#endif
    }
};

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
        for (auto& entry : kernels()) {
            if (entry.identity == &kernel_identity<Fn>) name_ = entry.name;
        }
        auto count = executor::get().size();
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
        for_ranges(pool_for(active, 1), 0, active, 1, [&](auto first, auto last) {
            for (auto index = first; index < last; ++index) collect_lane(index, count, input, emit);
        }, true);
    }

private:
    template<class Input, class Emit>
    void collect_lane(std::size_t index, std::size_t count, const Input& input, const Emit& emit) {
        auto& lane = *lanes_[index];
        const auto stride = lanes_.size();
        const auto capacity = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
        std::vector<std::byte> inputs(capacity * sizeof(In));
        std::vector<std::optional<result<Out>>> outputs(capacity);
        while (index < count) {
            const auto length = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
            for (std::size_t i = 0; i < length; ++i) {
                // Range dereference may execute user code and reenter this pool.
                const In& value = input(index + i * stride);
                std::memcpy(inputs.data() + i * sizeof(In), &value, sizeof(In));
            }
            {
                std::lock_guard lock(lane.mutex);
                dispatch(lane, std::span(inputs).first(length * sizeof(In)), 'b',
                         [&](std::size_t i, result<Out> value) { outputs[i].emplace(std::move(value)); });
                if (lane.process.running() && !lane.process.exchange('u')) lane.process.reset();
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
    detail::executable = argv[0];
    if (argc < 2 || std::string_view(argv[1]) != detail::worker_flag) return std::nullopt;
    if (argc != 4) return 127;
#if defined(_WIN32)
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    auto in = GetStdHandle(STD_INPUT_HANDLE);
    auto out = GetStdHandle(STD_OUTPUT_HANDLE);
#else
    const struct rlimit limit{0, 0};
    if (::setrlimit(RLIMIT_CORE, &limit) != 0) return 127;
#if defined(__linux__)
    // core_pattern can pipe a dump to a helper even with a zero rlimit.
    struct disable_core_helper {
        int previous = ::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0);
        ~disable_core_helper() {
            if (previous == 1) (void)::prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
        }
    } dumpability;
    if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) return 127;
#endif
    const auto in = detail::worker_socket;
    const auto out = detail::worker_socket;
#endif
    detail::shm_name name{};
    const auto key = std::string_view(argv[3]);
    if (key.size() >= name.size()) return 127;
    std::copy(key.begin(), key.end(), name.begin());
    for (const auto& entry : detail::kernels()) {
        if (std::string_view(argv[2]) != entry.name) continue;
        detail::shared_region region;
        if (!region.open(name, entry.size) || !detail::byte_write(out, 'r')) return 127;
        char command;
        while (detail::byte_read(in, command)) {
            if (command == 'b' || command == 'w') entry.invoke(region.data());
            else if (command != 'u') return 127;
            // A batch keeps mappings valid across its commands. The parent
            // drops the batch lease before returning from collect().
            if (command != 'b') detail::worker_regions.clear();
            if (!detail::byte_write(out, 'd')) break;
        }
        return 0;
    }
    return 127;
}

#define SILK_DETAIL_CAT_IMPL(a, b) a##b
#define SILK_DETAIL_CAT(a, b) SILK_DETAIL_CAT_IMPL(a, b)
#define SILK_ISOLATED_KERNEL(fn) \
    [[maybe_unused]] static const bool SILK_DETAIL_CAT(silk_kernel_, __COUNTER__) = \
        ::silk::detail::register_kernel<&fn>(#fn)

} // namespace silk

// include/silk/pipeline.hpp


// include/silk/detail/simd.hpp

#ifndef HWY_COMPILE_ONLY_STATIC
#define HWY_COMPILE_ONLY_STATIC 1
#endif
#include <hwy/highway.h>

#include <cstddef>
#include <span>
#include <type_traits>

HWY_BEFORE_NAMESPACE();
namespace silk::detail {

namespace hn = hwy::HWY_NAMESPACE;

struct square_fn {
    template<class T>
    constexpr T operator()(T value) const noexcept { return value * value; }

    template<class D, class V>
    V vector(D, V value) const noexcept { return hn::Mul(value, value); }
};

template<class T>
struct greater_than_fn {
    T limit;

    template<class U>
    constexpr bool operator()(U value) const noexcept { return value > limit; }

    template<class D, class V>
    auto vector(D d, V value) const noexcept {
        return hn::Lt(hn::Set(d, static_cast<hn::TFromD<D>>(limit)), value);
    }
};

template<class Fn> inline constexpr bool vector_map = std::is_same_v<Fn, square_fn>;
template<class Fn, class T> inline constexpr bool vector_filter = false;
template<class U, class T> inline constexpr bool vector_filter<greater_than_fn<U>, T> =
    std::is_same_v<U, T>;

template<class T, class Vector, class Scalar>
T simd_loop(std::size_t n, const Vector& vector, const Scalar& scalar) {
    const hn::ScalableTag<T> d;
    const auto lanes = hn::Lanes(d);
    auto a = hn::Zero(d);
    auto b = hn::Zero(d);
    auto c = hn::Zero(d);
    auto e = hn::Zero(d);
    std::size_t i = 0;
    for (; n - i >= 4 * lanes; i += 4 * lanes) {
        a = vector(d, a, i);
        b = vector(d, b, i + lanes);
        c = vector(d, c, i + 2 * lanes);
        e = vector(d, e, i + 3 * lanes);
    }
    a = hn::Add(hn::Add(a, b), hn::Add(c, e));
    for (; n - i >= lanes; i += lanes) a = vector(d, a, i);
    auto result = hn::GetLane(hn::SumOfLanes(d, a));
    for (; i < n; ++i) result += scalar(i);
    return result;
}

template<class T, bool Product>
T simd_sum(const T* first, const T* second, std::size_t n) noexcept {
    return simd_loop<T>(n,
        [&](auto d, auto sum, std::size_t index) {
            auto value = hn::LoadU(d, first + index);
            if constexpr (Product) return hn::MulAdd(value, hn::LoadU(d, second + index), sum);
            else return hn::Add(value, sum);
        },
        [&](std::size_t index) {
            if constexpr (Product) return first[index] * second[index];
            else return first[index];
        });
}

} // namespace silk::detail
HWY_AFTER_NAMESPACE();

namespace silk {

inline constexpr detail::square_fn square{};
template<class T>
constexpr auto greater_than(T value) { return detail::greater_than_fn<T>{value}; }

} // namespace silk

#include <cstddef>
#include <exception>
#include <functional>
#include <iterator>
#include <ranges>
#include <tuple>
#include <vector>

namespace silk {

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

template<class S, class T> inline constexpr bool vector_stage = false;
template<class Fn, class T> inline constexpr bool vector_stage<map_stage<Fn>, T> = vector_map<Fn>;
template<class Fn, class T> inline constexpr bool vector_stage<filter_stage<Fn>, T> = vector_filter<Fn, T>;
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
    using type = typename std::invoke_result_t<const Fn&, Input>::value_type;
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

struct lane_completion : flow_terminal, completion_group {
    explicit lane_completion(std::size_t count) noexcept
        : flow_terminal{&complete}, completion_group(count) {}

    static std::coroutine_handle<> complete(flow_terminal& terminal, flow_state& state) noexcept {
        auto& group = static_cast<lane_completion&>(terminal);
        const auto error = state.failure;
        auto root = std::coroutine_handle<flow_promise<void>>::from_promise(
            static_cast<flow_promise<void>&>(state));
        root.destroy();
        if (error) group.record(*error);
        return group.arrive();
    }
};

template<class Fn>
struct start_lanes {
    Fn& fn;
    std::size_t count;
    lane_completion& completion;
    std::size_t affinity_group;

    bool await_ready() const noexcept { return count == 0; }

    template<class Parent>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Parent> parent) {
        group_admission admission(completion, parent, count);
        const auto deadline = parent.promise().deadline;
        {
            // Prepare the descriptors before any worker can claim them.
            std::vector<flow<>> tasks;
            tasks.reserve(count);
            for (std::size_t i = 0; i < count; ++i) tasks.push_back(fn(i));
            const auto workers = executor::get().size();
            for (std::size_t i = 0; i < tasks.size(); ++i) {
                const std::optional<unsigned> worker = affinity_group ?
                    std::optional(static_cast<unsigned>((i / affinity_group) % workers)) : std::nullopt;
                if (!admission.send([&] { flow_start::submit(tasks[i], completion, deadline, worker); })) break;
            }
        }
        return admission.finish();
    }

    void await_resume() const noexcept {}
};

template<class Fn>
flow<> lanes(Fn& fn, std::size_t count, std::size_t affinity_group = 0) {
    lane_completion completion(count);
    co_await start_lanes<Fn>{fn, count, completion, affinity_group};
    if (auto failure = completion.failure()) co_await fail(*failure);
}

template<class R>
concept indexed = std::ranges::random_access_range<R> && std::ranges::sized_range<R>;

} // namespace detail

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
            const auto active = std::min(count, detail::default_window);
            auto terms = std::make_unique<Acc[]>(active);
            auto failure = async_scan(0, count, active,
                [&](std::size_t lane, std::size_t, auto&& value) {
                    std::invoke(modify, terms[lane], std::forward<decltype(value)>(value));
                });
            for (std::size_t i = 0; i < active; ++i) initial = std::move(initial) + std::move(terms[i]);
            return async_result(std::move(initial), failure);
        } else if constexpr (detail::indexed<R>) {
            const auto count = size();
            const auto grain = detail::grain_size();
            auto* pool = detail::pool_for(count, grain);
            const auto work = [&](auto first, auto last) {
                Acc part{};
                scan_indexed(first, last, [&](auto&& value) {
                    std::invoke(modify, part, std::forward<decltype(value)>(value));
                });
                return part;
            };
            if constexpr (std::is_arithmetic_v<Acc>) return detail::sum_ranges<Acc>(pool, count, grain, work);
            else return detail::sum_contiguous<Acc>(pool, count, grain, work);
        } else {
            scan([&](auto&& value) {
                std::invoke(modify, initial, std::forward<decltype(value)>(value));
            });
            return initial;
        }
    }

    detail::clock::duration budget() const noexcept {
        auto budget = detail::clock::duration::max();
        std::apply([&](const auto&... stage) {
            ([&] {
                if constexpr (std::same_as<std::remove_cvref_t<decltype(stage)>, detail::timeout_stage>) {
                    budget = std::min(budget, stage.budget);
                }
            }(), ...);
        }, stages_);
        return budget;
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
        struct failure {
            std::size_t index;
            error value;
        };
        std::atomic<std::size_t> next{0};
        std::mutex failure_mutex;
        std::optional<failure> earliest;
        auto start = std::ranges::begin(range_);
        const auto wait = budget();
        auto lane = [&](std::size_t lane_index) -> flow<> {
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
                        if (!earliest || i < earliest->index) earliest = failure{i, *failure_for_item};
                    }
                }
            }
        };
        auto outcome = run(detail::lanes(lane, active));
        if (!outcome) return outcome.error();
        if (earliest) return earliest->value;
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

    template<std::size_t I, class D, class V, class Mask>
    HWY_ATTR auto vector_apply(D d, V value, Mask live) const {
        if constexpr (I == end) {
            return detail::hn::IfThenElseZero(live, value);
        } else {
            const auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                return vector_apply<I + 1>(d, stage.fn.vector(d, value), live);
            } else {
                return vector_apply<I + 1>(d, value, detail::hn::And(live, stage.fn.vector(d, value)));
            }
        }
    }

    HWY_ATTR element vector_sum(const element* data, std::size_t n) const {
        return detail::simd_loop<element>(n,
            [this, data](auto d, auto sum, std::size_t i) HWY_ATTR {
                const auto value = detail::hn::LoadU(d, data + i);
                const auto zero = detail::hn::Zero(d);
                return detail::hn::Add(sum, vector_apply<0>(d, value, detail::hn::Eq(zero, zero)));
            },
            [this, data](std::size_t i) {
                element value{};
                apply<0, end>(data[i], [&](element x) { value = x; }, i);
                return value;
            });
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
        if constexpr (detail::is_flow<std::remove_cvref_t<value>>::value) {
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
            auto* data = std::ranges::data(range_);
            const auto count = size();
            const auto grain = detail::grain_size();
            return detail::sum_contiguous<element>(detail::pool_for(count, grain), count, grain,
                [this, data](auto first, auto last) {
                    if (first == last) return element{};
                    return vector_sum(data + first, last - first);
                });
        } else {
            return total(element{}, [](auto& part, auto&& value) {
                part += std::forward<decltype(value)>(value);
            });
        }
    }

    [[nodiscard]] auto count() {
        return total(std::size_t{}, [](auto& part, auto&&) { ++part; });
    }

    // An ordered async terminal retains each projection beyond its stage.
    // A projection must own its data or borrow storage that outlives consumption.
    // A collected element's borrowed storage must also outlive that element.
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
            const auto width = std::min(n, detail::default_window);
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
            auto failure = async_scan(0, n, std::min(n, detail::default_window),
                [&](std::size_t, std::size_t, auto&& value) {
                    std::invoke(fn, std::forward<decltype(value)>(value));
                });
            if constexpr (!ignores_errors) {
                if (failure) return result<>(*failure);
                return result<>{};
            }
        } else if constexpr (detail::indexed<R>) {
            const auto n = size();
            const auto grain = detail::grain_size();
            detail::for_ranges(detail::pool_for(n, grain), 0, n, grain,
                [&](auto first, auto last) { scan_indexed(first, last, std::as_const(fn)); }, true);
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
    const auto grain = detail::grain_size();
    return detail::sum_contiguous<T>(detail::pool_for(n, grain), n, grain, [&](auto low, auto high) {
        if (low == high) return T{};
        return detail::simd_sum<T, true>(first.data() + low, second.data() + low, high - low);
    });
}

} // namespace silk
