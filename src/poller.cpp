#include "internal.hpp"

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
