// SPDX-License-Identifier: MIT
#pragma once

#include <unipar/detail/core.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace unipar::detail {

class shard_poller {
public:
    virtual ~shard_poller() = default;

    virtual bool submit_io(io_waiter& waiter, bool on_owner_shard) noexcept = 0;
    virtual bool submit_timer(timer_waiter& waiter, bool on_owner_shard) noexcept = 0;

    // True only when newly submitted cross-thread waiters sit in lock-free inboxes.
    [[nodiscard]] virtual bool has_inbox_work() const noexcept = 0;

    // True when inboxes or active waiters/timers exist.
    [[nodiscard]] virtual bool has_any_work() const noexcept = 0;

    // True when at least one descriptor is currently armed in the OS kernel poller.
    [[nodiscard]] virtual bool has_kernel_work() const noexcept = 0;

    // Lock-free earliest timer deadline (`no_deadline_ns` if empty).
    [[nodiscard]] virtual std::int64_t next_timer_deadline_ns() const noexcept = 0;

    // Fast user-space timer expiration without kernel syscalls (safe from any worker).
    virtual unsigned sweep_timers(unsigned shard_index) noexcept = 0;

    // Generation-aligned speculative user-space I/O sweep; promotes twice-aged
    // waiters to the OS multiplexer when `allow_kernel_promote` is true.
    virtual unsigned sweep_user_space(unsigned shard_index, bool allow_kernel_promote) noexcept = 0;

    // Full kernel multiplexer + timer expiration poll.
    virtual bool poll(unsigned shard_index, bool block, std::int64_t max_block_ns) noexcept = 0;

    virtual void wake() noexcept = 0;
};

[[nodiscard]] UNIPAR_API std::unique_ptr<shard_poller> make_shard_poller();

UNIPAR_API void scheduler_publish_ready(unsigned shard_index, std::coroutine_handle<> handle,
                                      bool urgent = false) noexcept;

[[nodiscard]] UNIPAR_API bool scheduler_shard_has_runnable(unsigned shard_index) noexcept;

[[nodiscard]] UNIPAR_API shard_poller* scheduler_poller_for(std::uintptr_t affinity_key) noexcept;

} // namespace unipar::detail
