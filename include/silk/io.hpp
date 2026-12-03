#pragma once

#include "detail/reactor.hpp"

#include <span>

namespace silk::io {

namespace impl {

struct transfer {
    detail::io_request request;

    transfer(detail::io_kind kind, native_handle fd, std::byte* buffer, std::size_t size) noexcept
        : request(kind, fd, buffer, size) {}

    bool await_ready() const noexcept { return false; }

#if defined(__linux__)
    bool socket_ready() noexcept {
        if (request.kind == detail::io_kind::timer) return false;
        if (request.deadline != detail::clock::time_point::max() &&
            request.deadline <= detail::clock::now()) {
            request.value = error{fault_kind::timed_out};
            return true;
        }
        ssize_t transferred;
        do {
            transferred = request.kind == detail::io_kind::read
                ? ::recv(request.fd, request.buffer, request.size, MSG_DONTWAIT)
                : ::send(request.fd, request.buffer, request.size, MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (transferred < 0 && errno == EINTR);
        if (transferred >= 0) {
            request.value = static_cast<std::size_t>(transferred);
            return true;
        }
        const auto code = errno;
        if (code == ENOTSOCK) return false;
        request.socket = true;
        if (code == EAGAIN || code == EWOULDBLOCK) return false;
        request.value = error{fault_kind::io_error, code};
        return true;
    }
#endif

    template<class Promise>
    bool await_suspend(std::coroutine_handle<Promise> handle) {
        request.handle = handle;
        const auto deadline = handle.promise().state.deadline;
        request.timer_cancelled = request.kind == detail::io_kind::timer && deadline < request.deadline;
        request.deadline = std::min(request.deadline, deadline);
#if defined(__linux__)
        // A ready socket completes in the current frame. The nonblocking
        // syscall never transfers buffer ownership to the kernel.
        if (socket_ready()) return false;
#endif
        return detail::reactor::instance(request.kind == detail::io_kind::timer ?
                                                   reinterpret_cast<std::uintptr_t>(handle.address()) >> 5
                                                   : request.fd).enqueue(request);
    }

    result<std::size_t> await_resume() noexcept { return request.value; }
};

inline flow<std::size_t> transfer_some(detail::io_kind kind, native_handle fd,
                                       std::byte* buffer, std::size_t size) {
    if (size == 0) co_return std::size_t{};
    auto count = co_await transfer(kind, fd, buffer, size);
    if (!count) co_await fail(count.error());
    co_return count.value();
}

inline flow<std::size_t> transfer_exact(detail::io_kind kind, native_handle fd,
                                        std::byte* buffer, std::size_t size) {
    std::size_t position = 0;
    while (position != size) {
        auto outcome = co_await transfer(kind, fd, buffer + position, size - position);
        if (!outcome) co_await fail(outcome.error());
        const auto count = outcome.value();
        if (!count) co_await fail(error{fault_kind::end_of_stream});
        position += count;
    }
    co_return position;
}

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

[[nodiscard]] inline flow<> sleep_until(detail::clock::time_point when) {
    impl::transfer timer(detail::io_kind::timer, 0, nullptr, 0);
    timer.request.deadline = when;
    auto outcome = co_await timer;
    if (!outcome) co_await fail(outcome.error());
}

template<class Rep, class Period>
[[nodiscard]] flow<> sleep_for(std::chrono::duration<Rep, Period> time) {
    return sleep_until(detail::deadline_after(std::chrono::duration_cast<detail::clock::duration>(time)));
}

[[nodiscard]] inline const char* backend() { return detail::reactor::backend(); }

} // namespace silk::io
