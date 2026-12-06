// SPDX-License-Identifier: MIT
#pragma once

#include "flow.hpp"

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <utility>

namespace unipar::io {

// Borrows a socket handle for native non-blocking stream I/O. The descriptor
// and caller buffer must remain valid until the operation completes.
struct socket_ref {
    native_handle handle;
};

namespace impl {

template<class Value, bool Capture>
class io_awaiter {
    detail::io_waiter waiter_{};
    detail::clock::duration budget_ = detail::clock::duration::max();
    bool eager_done_ = false;

public:
    io_awaiter(native_handle fd, std::byte* buf1, std::size_t len1,
               std::byte* buf2, std::size_t len2, std::uint8_t flags,
               detail::clock::duration budget) noexcept
        : budget_(budget) {
        waiter_.fd = fd;
        waiter_.buf1 = buf1;
        waiter_.len1 = len1;
        waiter_.buf2 = buf2;
        waiter_.len2 = len2;
        waiter_.flags = flags;
    }

    io_awaiter(const io_awaiter&) = delete;
    io_awaiter(io_awaiter&&) = default;

    void inherit_deadline_ns(std::int64_t deadline_ns) noexcept {
        waiter_.deadline_ns = std::min(waiter_.deadline_ns, deadline_ns);
    }

    bool await_ready() noexcept {
        if (budget_ != detail::clock::duration::max()) {
            waiter_.deadline_ns = std::min(waiter_.deadline_ns, detail::deadline_after_ns(budget_));
        }
        if (waiter_.len1 == 0 && !(waiter_.flags & detail::io_flag_has_phase2)) {
            if (detail::deadline_elapsed_ns(waiter_.deadline_ns)) {
                waiter_.flags |= detail::io_flag_failed;
                waiter_.fault = fault_kind::timed_out;
                waiter_.native_err = 0;
                if constexpr (!Capture) {
                    eager_done_ = true;
                    return false;
                }
            }
            return true;
        }
        const auto status = detail::io_try_transfer(waiter_);
        if (status == detail::io_try_status::completed) {
            return true;
        }
        if (status == detail::io_try_status::failed) {
            eager_done_ = true;
            return Capture;
        }
        return false;
    }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
            waiter_.deadline_ns = std::min(waiter_.deadline_ns, handle.promise().deadline_ns);
        }
        if (eager_done_) {
            if constexpr (Capture) {
                return handle;
            } else {
                return handle.promise().reject(error{waiter_.fault, waiter_.native_err});
            }
        }
        if (detail::deadline_elapsed_ns(waiter_.deadline_ns)) {
            waiter_.flags |= detail::io_flag_failed;
            waiter_.fault = fault_kind::timed_out;
            waiter_.native_err = 0;
            if constexpr (Capture) return handle;
            else return handle.promise().reject(error{fault_kind::timed_out});
        }
        waiter_.continuation = handle;
        if constexpr (!Capture) {
            waiter_.reject_target = &handle.promise();
        }
        if (!detail::io_submit_waiter(waiter_)) {
            if constexpr (Capture) return handle;
            else return handle.promise().reject(error{waiter_.fault, waiter_.native_err});
        }
        return std::noop_coroutine();
    }

    auto await_resume() noexcept {
        if constexpr (Capture) {
            if (waiter_.flags & detail::io_flag_failed) {
                return result<Value>{error{waiter_.fault, waiter_.native_err}};
            }
            if constexpr (std::is_void_v<Value>) return result<>{};
            else return result<Value>::success(waiter_.transferred);
        } else {
            if constexpr (!std::is_void_v<Value>) return waiter_.transferred;
        }
    }
};

template<bool Capture>
class timer_awaiter {
    detail::timer_waiter waiter_{};

public:
    explicit timer_awaiter(std::int64_t when_ns) noexcept {
        waiter_.when_ns = when_ns;
    }

    timer_awaiter(const timer_awaiter&) = delete;
    timer_awaiter(timer_awaiter&&) = default;

    bool await_ready() const noexcept { return false; }

    template<class Promise>
    std::coroutine_handle<> await_suspend(std::coroutine_handle<Promise> handle) noexcept {
        waiter_.continuation = handle;
        bool deadline_wins = false;
        if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
            auto& state = handle.promise();
            if (state.deadline_ns < waiter_.when_ns) {
                waiter_.when_ns = state.deadline_ns;
                deadline_wins = true;
                if constexpr (!Capture) waiter_.reject_target = &state;
            }
        }
        if (waiter_.when_ns <= detail::now_ns()) {
            if (deadline_wins) {
                if constexpr (Capture) {
                    waiter_.when_ns = -1; // mark timed_out for Capture resume
                    return handle;
                } else {
                    return waiter_.reject_target->reject(error{fault_kind::timed_out});
                }
            }
            waiter_.when_ns = 0;
            return handle;
        }
        if constexpr (Capture) {
            if (deadline_wins) waiter_.when_ns = -waiter_.when_ns; // encode deadline flag
        }
        if (!detail::io_submit_timer(waiter_)) {
            if constexpr (Capture) {
                waiter_.when_ns = -2;
                return handle;
            } else if constexpr (std::derived_from<Promise, detail::flow_promise_base>) {
                return handle.promise().reject(error{fault_kind::resource_exhausted});
            } else {
                return handle;
            }
        }
        return std::noop_coroutine();
    }

    auto await_resume() const noexcept {
        if constexpr (Capture) {
            if (waiter_.when_ns == -1) return result<>{error{fault_kind::timed_out}};
            if (waiter_.when_ns == -2) return result<>{error{fault_kind::resource_exhausted}};
            return result<>{};
        }
    }
};

} // namespace impl

// Zero-allocation value-type async stream operation descriptor.
// Directly `co_await`-ing or wrapping with `unipar::attempt(...)` runs the
// speculative user-space loop and shard poller in the caller's coroutine frame
// without allocating a child `flow<T>` frame; implicit conversion to `flow<T>`
// preserves full composability when stored or returned.
template<class Value>
class [[nodiscard]] op {
    native_handle fd_{};
    std::byte* buf1_ = nullptr;
    std::size_t len1_ = 0;
    std::byte* buf2_ = nullptr;
    std::size_t len2_ = 0;
    std::uint8_t flags_ = 0;
    detail::clock::duration budget_ = detail::clock::duration::max();

public:
    using value_type = Value;
    static constexpr bool is_suspending = true;
    static constexpr bool is_unipar_async_op = true;

    op(native_handle fd, std::byte* buf1, std::size_t len1,
       std::byte* buf2, std::size_t len2, std::uint8_t flags,
       detail::clock::duration budget = detail::clock::duration::max()) noexcept
        : fd_(fd), buf1_(buf1), len1_(len1), buf2_(buf2), len2_(len2),
          flags_(flags), budget_(budget) {}

    template<class Rep, class Period>
    [[nodiscard]] op timeout(std::chrono::duration<Rep, Period> wait) && noexcept {
        budget_ = std::min(budget_, std::chrono::duration_cast<detail::clock::duration>(wait));
        return *this;
    }

    template<class Rep, class Period>
    [[nodiscard]] op timeout(std::chrono::duration<Rep, Period> wait) const& noexcept {
        auto copy = *this;
        copy.budget_ = std::min(copy.budget_, std::chrono::duration_cast<detail::clock::duration>(wait));
        return copy;
    }

    [[nodiscard]] auto operator co_await() const noexcept {
        return impl::io_awaiter<Value, false>(fd_, buf1_, len1_, buf2_, len2_, flags_, budget_);
    }

    [[nodiscard]] auto make_capturing_awaiter() const noexcept {
        return impl::io_awaiter<Value, true>(fd_, buf1_, len1_, buf2_, len2_, flags_, budget_);
    }

    operator flow<Value>() const {
        auto self = *this;
        if constexpr (std::is_void_v<Value>) {
            co_await self;
        } else {
            co_return co_await self;
        }
    }
};

[[nodiscard]] inline op<std::size_t> read(native_handle fd, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(fd, bytes.data(), bytes.size(), nullptr, 0, 0);
}

[[nodiscard]] inline op<std::size_t> read_exact(native_handle fd, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(fd, bytes.data(), bytes.size(), nullptr, 0, detail::io_flag_exact);
}

[[nodiscard]] inline op<std::size_t> write(native_handle fd, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(fd, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write);
}

[[nodiscard]] inline op<std::size_t> write_all(native_handle fd, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(fd, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_exact);
}

[[nodiscard]] inline op<std::size_t> read(socket_ref socket, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, bytes.data(), bytes.size(),
                           nullptr, 0, detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> read_exact(socket_ref socket, std::span<std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, bytes.data(), bytes.size(),
                           nullptr, 0, detail::io_flag_exact | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> write(socket_ref socket, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<std::size_t> write_all(socket_ref socket, std::span<const std::byte> bytes) noexcept {
    return op<std::size_t>(socket.handle, const_cast<std::byte*>(bytes.data()), bytes.size(),
                           nullptr, 0, detail::io_flag_write | detail::io_flag_exact | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<void> write_then_read(socket_ref socket, std::span<const std::byte> outgoing,
                                              std::span<std::byte> incoming) noexcept {
    return op<void>(socket.handle,
                    const_cast<std::byte*>(outgoing.data()), outgoing.size(),
                    incoming.data(), incoming.size(),
                    detail::io_flag_write | detail::io_flag_exact |
                    detail::io_flag_has_phase2 | detail::io_flag_known_socket);
}

[[nodiscard]] inline op<void> read_then_write(socket_ref socket, std::span<std::byte> incoming,
                                              std::span<const std::byte> outgoing) noexcept {
    return op<void>(socket.handle,
                    incoming.data(), incoming.size(),
                    const_cast<std::byte*>(outgoing.data()), outgoing.size(),
                    detail::io_flag_exact | detail::io_flag_has_phase2 |
                    detail::io_flag_phase2_write | detail::io_flag_known_socket);
}

[[nodiscard]] inline flow<> sleep_until(detail::clock::time_point when) {
    co_await impl::timer_awaiter<false>(detail::time_point_to_ns(when));
}

template<class Rep, class Period>
[[nodiscard]] flow<> sleep_for(std::chrono::duration<Rep, Period> time) {
    co_await impl::timer_awaiter<false>(
        detail::deadline_after_ns(std::chrono::duration_cast<detail::clock::duration>(time)));
}

[[nodiscard]] inline const char* backend() noexcept {
    return detail::io_backend_name();
}

} // namespace unipar::io



namespace unipar::co {

// Direct capturing forms reuse the calling coroutine frame with zero allocation.
[[nodiscard]] inline auto write_then_read(io::socket_ref socket, std::span<const std::byte> outgoing,
                                          std::span<std::byte> incoming) noexcept {
    return io::write_then_read(socket, outgoing, incoming).make_capturing_awaiter();
}

[[nodiscard]] inline auto read_then_write(io::socket_ref socket, std::span<std::byte> incoming,
                                          std::span<const std::byte> outgoing) noexcept {
    return io::read_then_write(socket, incoming, outgoing).make_capturing_awaiter();
}

[[nodiscard]] inline auto sleep_until(detail::clock::time_point when) noexcept {
    return io::impl::timer_awaiter<false>(detail::time_point_to_ns(when));
}

template<class Rep, class Period>
[[nodiscard]] auto sleep_for(std::chrono::duration<Rep, Period> delay) noexcept {
    return io::impl::timer_awaiter<false>(
        detail::deadline_after_ns(std::chrono::duration_cast<detail::clock::duration>(delay)));
}

} // namespace unipar::co
