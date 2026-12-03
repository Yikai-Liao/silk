#pragma once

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

#include "../flow.hpp"
#include "uring.hpp"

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
