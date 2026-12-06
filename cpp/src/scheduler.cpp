// SPDX-License-Identifier: MIT
#include "internal.hpp"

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
        unsigned compute_cadence = 0;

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

        if (((++ctx.deque_cadence & 7u) == 0u) && ctx.local_deque && !ctx.local_deque->empty()) {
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

                if ((gen_ticks & 7u) == 0u) {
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
            if ((idle_mask_.load(std::memory_order_relaxed) & bit) != 0) {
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
            if (s.poller->sweep_timers(tls_->shard_index) > 0) {
                return false;
            }
        }
        if (idle_mask_.load(std::memory_order_relaxed) != 0 ||
            extra_idle_.load(std::memory_order_relaxed) != 0) {
            return false;
        }
        if (tls_->has_aff() || !s.mailbox.empty()) {
            return false;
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
        if (idle_mask_.load(std::memory_order_relaxed) == 0 &&
            extra_idle_.load(std::memory_order_relaxed) == 0) {
            return;
        }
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
