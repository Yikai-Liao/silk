#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <source_location>
#include <span>
#include <type_traits>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <climits>
#include <sys/wait.h>
#include <unistd.h>

namespace tf { class Executor; }

using clock_type = std::chrono::steady_clock;

enum class engine { unipar, tbb, taskflow, omp_static, omp_guided, asio, liburing, fork_pipe };

struct measurement {
    double primary;
    double secondary = 0;
    std::uint64_t checksum = 0;
    std::size_t observations = 0;
    std::size_t credit_stalls = 0;
    std::size_t peak_in_flight = 0;
};

inline void check(bool condition, std::source_location where = std::source_location::current()) {
    if (condition) return;
    std::fprintf(stderr, "%s:%u: benchmark invariant failed\n", where.file_name(), where.line());
    std::abort();
}

inline double nanoseconds(clock_type::time_point start) {
    return std::chrono::duration<double, std::nano>(clock_type::now() - start).count();
}

inline std::uint64_t mix(std::uint64_t x) noexcept {
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

[[gnu::noinline]] inline std::uint64_t hashes(std::uint64_t value, unsigned n) noexcept {
    for (unsigned i = 0; i < n; ++i) value = mix(value);
    return value;
}

inline double percentile(std::vector<double> values, double p) {
    check(!values.empty());
    const auto i = static_cast<std::size_t>(std::ceil(p * values.size())) - 1;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(i), values.end());
    return values[i];
}

template<auto Transfer, class Byte>
bool transfer_all(int fd, std::span<Byte> bytes) {
    while (!bytes.empty()) {
        const auto n = Transfer(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes = bytes.subspan(static_cast<std::size_t>(n));
    }
    return true;
}

inline bool read_all_fd(int fd, std::span<std::byte> bytes) { return transfer_all<::read>(fd, bytes); }
inline bool write_all_fd(int fd, std::span<const std::byte> bytes) { return transfer_all<::write>(fd, bytes); }

// Both process benchmarks share the same crash policy and blocking copy
// baseline. The child uses inherited scratch storage and only runs the kernel.
template<class T, class Kernel>
auto fork_worker(std::span<T> input, std::span<T> scratch, const Kernel& kernel) {
    using value_type = decltype(kernel(std::span<const T>{}));
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_copyable_v<value_type>);
    int to_child[2];
    int from_child[2];
    check(scratch.size() >= input.size());
    scratch = scratch.first(input.size());
    check(::pipe2(to_child, O_CLOEXEC) == 0 && ::pipe2(from_child, O_CLOEXEC) == 0);
    static const auto fd_limit = ::sysconf(_SC_OPEN_MAX);
    const auto child = ::fork();
    check(child >= 0);
    if (child == 0) {
        const auto in = ::fcntl(to_child[0], F_DUPFD_CLOEXEC, 5);
        const auto out = ::fcntl(from_child[1], F_DUPFD_CLOEXEC, 5);
        if (in < 0 || out < 0 || ::dup2(in, 3) < 0 || ::dup2(out, 4) < 0) _exit(127);
        // fork alone retains other lanes' pipe ends. Close them before
        // computing so a peer crash produces EOF without unrelated delay.
        for (int fd = 0; fd < 3; ++fd) ::close(fd);
#if defined(SYS_close_range)
        if (::syscall(SYS_close_range, 5u, UINT_MAX, 0u) != 0)
#endif
        {
            for (int fd = 5; fd < fd_limit; ++fd) ::close(fd);
        }
        const struct rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 || ::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) _exit(127);
        if (!read_all_fd(3, std::as_writable_bytes(scratch))) _exit(127);
        auto value = kernel(std::span<const T>(scratch));
        const auto written = write_all_fd(4, std::as_bytes(std::span{&value, 1u}));
        _exit(written ? 0 : 127);
    }
    ::close(to_child[0]);
    ::close(from_child[1]);
    check(write_all_fd(to_child[1], std::as_bytes(input)));
    ::close(to_child[1]);
    value_type value{};
    const bool read = read_all_fd(from_child[0], std::as_writable_bytes(std::span{&value, 1u}));
    ::close(from_child[0]);
    int status = 0;
    pid_t reaped;
    do { reaped = ::waitpid(child, &status, 0); } while (reaped < 0 && errno == EINTR);
    check(reaped == child);
    if (read) {
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        return std::optional{value};
    }
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    return std::optional<value_type>{};
}

measurement run_scenario(int workload, engine which, unsigned threads, tf::Executor* taskflow);
