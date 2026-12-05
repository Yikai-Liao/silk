#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#include <fcntl.h>
#include <csignal>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

namespace tf { class Executor; }
namespace std_coro { class runtime; }

using clock_type = std::chrono::steady_clock;

enum class engine {
    unipar,
    std_coro,
    tbb,
    taskflow,
    omp_static,
    omp_guided,
    asio,
    liburing,
    fork_pipe
};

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

inline void configure_nonblocking_socket(int fd) {
    check(fd >= 0);
    check(::fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
    const int flags = ::fcntl(fd, F_GETFL, 0);
    check(flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
#if defined(SO_NOSIGPIPE)
    int one = 1;
    check(::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0);
#endif
}

inline void make_socketpair(int fds[2]) {
#if defined(SOCK_NONBLOCK) && defined(SOCK_CLOEXEC)
    check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds) == 0);
#else
    check(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    configure_nonblocking_socket(fds[0]);
    configure_nonblocking_socket(fds[1]);
#endif
}

inline void raise_nofile_limit() {
    struct rlimit cur{};
    if (::getrlimit(RLIMIT_NOFILE, &cur) == 0) {
#if defined(__APPLE__)
        constexpr rlim_t cap = 10240;
#else
        constexpr rlim_t cap = 65536;
#endif
        const rlim_t target = (cur.rlim_max == RLIM_INFINITY) ? cap : std::min<rlim_t>(cur.rlim_max, cap);
        if (cur.rlim_cur < target) {
            cur.rlim_cur = target;
            (void)::setrlimit(RLIMIT_NOFILE, &cur);
        }
    }
}

inline std::int64_t current_rss() {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    check(::task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                      reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS);
    return static_cast<std::int64_t>(info.resident_size);
#else
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with("VmRSS:")) return std::stoll(line.substr(6)) * 1024;
    }
    std::abort();
#endif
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

inline void make_cloexec_pipe(int fds[2]) {
#if defined(__linux__)
    check(::pipe2(fds, O_CLOEXEC) == 0);
#else
    check(::pipe(fds) == 0);
    check(::fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0);
    check(::fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0);
#endif
}

template<class T, class Kernel>
auto fork_worker(std::span<T> input, std::span<T> scratch, const Kernel& kernel) {
    using value_type = decltype(kernel(std::span<const T>{}));
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_copyable_v<value_type>);
    int to_child[2];
    int from_child[2];
    check(scratch.size() >= input.size());
    scratch = scratch.first(input.size());
    make_cloexec_pipe(to_child);
    make_cloexec_pipe(from_child);
    static const auto fd_limit = ::sysconf(_SC_OPEN_MAX);
    const auto child = ::fork();
    check(child >= 0);
    if (child == 0) {
        const auto in = ::fcntl(to_child[0], F_DUPFD_CLOEXEC, 5);
        const auto out = ::fcntl(from_child[1], F_DUPFD_CLOEXEC, 5);
        if (in < 0 || out < 0 || ::dup2(in, 3) < 0 || ::dup2(out, 4) < 0) _exit(127);
        for (int fd = 0; fd < 3; ++fd) ::close(fd);
#if defined(SYS_close_range)
        if (::syscall(SYS_close_range, 5u, UINT_MAX, 0u) != 0)
#endif
        {
            for (int fd = 5; fd < fd_limit; ++fd) ::close(fd);
        }
        const struct rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0) _exit(127);
#if defined(PR_SET_DUMPABLE)
        if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) _exit(127);
#endif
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

measurement run_scenario(int workload, engine which, unsigned threads,
                         tf::Executor* taskflow, std_coro::runtime* coro_rt);
