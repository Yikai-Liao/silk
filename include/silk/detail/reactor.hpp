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

enum class io_kind { read, write, timer };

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
    bool timer_cancelled = false;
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

class reactor {
    static constexpr std::uintptr_t wake_id = 1;
    static constexpr std::uintptr_t cancel_id = 0;
    std::uintptr_t sequence_ = wake_id;
    std::mutex inbox_mutex_;
    io_request* inbox_ = nullptr;
    io_request** tail_ = &inbox_;
    deadline_queue deadlines_;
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
    inline static std::atomic<std::vector<std::unique_ptr<reactor>>*> heartbeat_ports_{nullptr};
#endif
    int port_ = ::epoll_create1(EPOLL_CLOEXEC);
    int event_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
#elif defined(__APPLE__)
    int port_ = ::kqueue();
#endif
    std::jthread thread_;

    static void finish(io_request& request, result<std::size_t> value) {
        request.value = std::move(value);
        executor::get().post(request.handle);
    }

    void retire(io_request& request, result<std::size_t> value) {
        if (!request.expired && request.deadline != clock::time_point::max()) {
            deadlines_.erase(request.alarm);
        }
        if (request.id) active_.erase(request.id);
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
        if (request.expired && (request.kind != io_kind::timer || request.timer_cancelled)) {
            value = error{fault_kind::timed_out};
        }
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

    io_request* take_inbox() {
        std::lock_guard lock(inbox_mutex_);
        auto* requests = std::exchange(inbox_, nullptr);
        tail_ = &inbox_;
        return requests;
    }

    void admit(io_request& request) {
        if (request.deadline <= clock::now()) {
            if (request.kind == io_kind::timer && !request.timer_cancelled) finish(request, std::size_t{});
            else finish(request, error{fault_kind::timed_out});
            return;
        }
        if (request.deadline != clock::time_point::max()) {
            request.alarm = deadlines_.emplace(request.deadline, &request);
        }
        if (request.kind == io_kind::timer) return;
        request.id = ++sequence_;
        active_.emplace(request.id, &request);
        begin(request);
    }

    std::chrono::nanoseconds next_wait() const noexcept {
        if (deadlines_.empty()) return std::chrono::nanoseconds::max();
        return std::max(std::chrono::nanoseconds(1),
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            deadlines_.begin()->first - clock::now()));
    }

    void expire() {
        const auto now = clock::now();
        while (!deadlines_.empty() && deadlines_.begin()->first <= now) {
            auto* request = deadlines_.begin()->second;
            deadlines_.erase(deadlines_.begin());
            request->expired = true;
            if (request->kind == io_kind::timer) retire(*request, std::size_t{});
            else cancel(*request);
        }
    }

    std::chrono::nanoseconds prepare_wait() {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        std::unique_lock lock(ring_state_, std::defer_lock);
        if (ring_.available()) lock.lock();
#endif
        auto* requests = take_inbox();
        while (requests) {
            auto* request = requests;
            requests = request->next;
            admit(*request);
        }
        expire();
        return next_wait();
    }

    void loop() {
        while (!stopping_.load(std::memory_order_acquire)) wait(prepare_wait());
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
    void readiness(io_request& request) {
        const auto fd = request.watched == -1 ? request.fd : request.watched;
        ssize_t transferred;
        do {
            if (request.socket) {
                transferred = request.kind == io_kind::read
                    ? ::recv(fd, request.buffer, request.size, MSG_DONTWAIT)
                    : ::send(fd, request.buffer, request.size, MSG_DONTWAIT
#if defined(MSG_NOSIGNAL)
                             | MSG_NOSIGNAL
#endif
                    );
            } else {
                transferred = request.kind == io_kind::read
                    ? ::read(fd, request.buffer, request.size)
                    : ::write(fd, request.buffer, request.size);
            }
        } while (transferred < 0 && errno == EINTR);
        if (transferred >= 0) {
            retire(request, static_cast<std::size_t>(transferred));
        } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
            retire(request, error{fault_kind::io_error, errno});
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

    void drain_ring(bool heartbeat = false) {
        ring_.drain([&](std::uintptr_t id, int output) {
            // The dedicated waiter owns wake and cancel control records.
            // Leaving them in the CQ keeps its blocking wait observable.
            if (heartbeat && id <= wake_id) return false;
            if (id == wake_id) {
                drain_wake();
                wake_armed_ = false;
            } else if (id != cancel_id) {
                const auto entry = active_.find(id);
                if (entry == active_.end()) std::terminate();
                auto& request = *entry->second;
                if (output >= 0) retire(request, static_cast<std::size_t>(output));
                else retire(request, error{fault_kind::io_error, -output});
            }
            return true;
        });
    }

    static void heartbeat(unsigned worker) noexcept {
        auto* ports = heartbeat_ports_.load(std::memory_order_acquire);
        if (!ports) return;
        auto& port = *(*ports)[worker];
        if (!port.ring_.available() || !port.ring_.ready()) return;
        std::unique_lock lock(port.ring_state_, std::try_to_lock);
        if (lock) port.drain_ring(true);
    }
#endif

    void begin(io_request& request) {
        int type = 0;
        socklen_t len = sizeof(type);
        if (!request.socket) {
            request.socket = ::getsockopt(request.fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0;
        }
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (ring_.available()) {
            auto& sqe = acquire_sqe();
            if (request.socket) {
                sqe.opcode = request.kind == io_kind::read ? IORING_OP_RECV : IORING_OP_SEND;
                if (request.kind == io_kind::write) sqe.msg_flags = MSG_NOSIGNAL;
            } else {
                sqe.opcode = request.kind == io_kind::read ? IORING_OP_READ : IORING_OP_WRITE;
                sqe.off = static_cast<__u64>(-1);
            }
            sqe.fd = request.fd;
            sqe.addr = reinterpret_cast<std::uintptr_t>(request.buffer);
            sqe.len = static_cast<unsigned>(std::min<std::size_t>(request.size, INT_MAX));
            sqe.user_data = request.id;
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
        if (ring_.available()) {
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
#if !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (ring_.available()) {
            {
                std::lock_guard lock(ring_state_);
                if (!wake_armed_) {
                    auto& sqe = acquire_sqe();
                    sqe.opcode = IORING_OP_POLL_ADD;
                    sqe.fd = event_;
                    sqe.poll32_events = POLLIN;
                    sqe.user_data = wake_id;
                    wake_armed_ = true;
                }
            }
            const auto status = ring_.enter(delay);
            if (status < 0 && status != -EINTR && status != -ETIME &&
                status != -EBUSY && status != -EAGAIN) std::terminate();
            std::lock_guard lock(ring_state_);
            drain_ring();
            return;
        }
#endif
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
        if (port_ == -1 || event_ == -1) return;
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

    static reactor& instance(native_handle fd = 0) {
        // Stable descriptor routing keeps every operation for the same
        // descriptor on the same completion port throughout its lifetime.
        auto count = executor::get().size();
        struct service_bank {
            std::vector<std::unique_ptr<reactor>> ports;

            explicit service_bank(unsigned count) {
                for (unsigned i = 0; i < count; ++i) ports.push_back(std::make_unique<reactor>());
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
                heartbeat_ports_.store(&ports, std::memory_order_release);
                executor::install_heartbeat(&heartbeat);
#endif
            }

            ~service_bank() {
#if defined(__linux__) && !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
                executor::install_heartbeat(nullptr);
                heartbeat_ports_.store(nullptr, std::memory_order_release);
#endif
            }
        };
        static service_bank services(count);
        const auto hash = static_cast<std::uintptr_t>(fd);
        return *services.ports[hash % services.ports.size()];
    }

    static const char* backend() {
#if defined(_WIN32)
        return "IOCP";
#elif defined(__APPLE__)
        return "kqueue";
#elif defined(__linux__)
#if !(defined(SILK_FORCE_EPOLL) && SILK_FORCE_EPOLL)
        if (instance().ring_.available()) return "io_uring";
#endif
        return "epoll";
#endif
    }

    bool enqueue(io_request& request) {
        if (!thread_.joinable()) {
            request.value = error{fault_kind::resource_exhausted};
            return false;
        }
        bool notify;
        {
            std::lock_guard lock(inbox_mutex_);
            notify = inbox_ == nullptr;
            *tail_ = &request;
            tail_ = &request.next;
        }
        if (notify) wake();
        return true;
    }
};

} // namespace detail
} // namespace silk
