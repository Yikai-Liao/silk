#pragma once

#include "detail/reactor.hpp"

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
            if (port.batches_sockets()) return port.enqueue(request);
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
        if (request.size && following.size && reactor.batches_sockets()) {
            request.handle = handle;
            request.deadline = handle.promise().deadline;
            request.socket = true;
            request.following = &following;
            if (request.deadline != detail::clock::time_point::max() &&
                request.deadline <= detail::clock::now()) {
                request.value = error{fault_kind::timed_out};
                return handle;
            }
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
