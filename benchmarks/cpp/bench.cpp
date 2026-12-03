#include <silk/silk.hpp>

#include <boost/asio.hpp>
#include <liburing.h>
#include <omp.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/parallel_reduce.h>
#include <taskflow/algorithm/reduce.hpp>

#include <barrier>
#include <charconv>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <latch>
#include <numeric>
#include <random>

using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
namespace asio = boost::asio;

constexpr auto w1_repeats = 100000u;
constexpr auto w4_cycles = 200000u;
constexpr auto w5_per_flow = 128u;
constexpr auto probe_per_flow = 128u;

enum class engine { silk, tbb, taskflow, omp_static, omp_guided, asio, liburing, fork_pipe };

struct measurement {
    double primary;
    double secondary = 0;
    std::uint64_t checksum = 0;
    std::size_t observations = 0;
};

static double nanoseconds(clock_type::time_point start) {
    return std::chrono::duration<double, std::nano>(clock_type::now() - start).count();
}

static std::uint64_t mix(std::uint64_t x) noexcept {
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

[[gnu::noinline]] static std::uint64_t hashes(std::uint64_t value, unsigned n) noexcept {
    for (unsigned i = 0; i < n; ++i) value = mix(value);
    return value;
}

static void check(bool condition) {
    if (!condition) std::abort();
}

template<class T>
static void escape(const T& value) {
    asm volatile("" : : "g"(&value) : "memory");
}

static double percentile(std::vector<double> values, double p) {
    check(!values.empty());
    const auto i = static_cast<std::size_t>(std::ceil(p * values.size())) - 1;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(i), values.end());
    return values[i];
}

template<class T, class Map, class Bulk>
T cpu_reduce(engine which, tf::Executor* taskflow, std::size_t n,
             std::size_t grain, const Map& map, const Bulk& bulk) {
    switch (which) {
        case engine::silk:
            return silk::par(std::views::iota(std::size_t{0}, n)).map(map).sum();
        case engine::tbb:
            return tbb::parallel_reduce(tbb::blocked_range<std::size_t>(0, n, grain), T{},
                [&](const auto& range, T sum) { return sum + bulk(range.begin(), range.end()); },
                std::plus<T>{});
        case engine::taskflow: {
            T sum{};
            tf::Taskflow graph;
            // Independent tiles allow the bulk loop to use the compiler's SIMD reduction.
            graph.transform_reduce(std::views::iota(std::size_t{}, (n + grain - 1) / grain).begin(),
                                   std::views::iota(std::size_t{}, (n + grain - 1) / grain).end(),
                                   sum, std::plus<T>{}, [&](std::size_t tile) {
                                       return bulk(tile * grain, std::min(n, (tile + 1) * grain));
                                   }, tf::DynamicPartitioner(1));
            taskflow->run(graph).get();
            return sum;
        }
        case engine::omp_static: {
            T sum{};
            #pragma omp parallel for schedule(static) reduction(+:sum) if(n > grain)
            for (std::size_t i = 0; i < n; i += grain) sum += bulk(i, std::min(n, i + grain));
            return sum;
        }
        case engine::omp_guided: {
            T sum{};
            #pragma omp parallel for schedule(guided) reduction(+:sum) if(n > grain)
            for (std::size_t i = 0; i < n; i += grain) sum += bulk(i, std::min(n, i + grain));
            return sum;
        }
        default:
            std::abort();
    }
}

static measurement cpu_work(int workload, engine which, tf::Executor* taskflow) {
    if (workload == 1) {
        std::vector<float> x(512);
        for (std::size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(i % 17) / 16;
        const auto each = [&](std::size_t i) { return x[i] * x[i]; };
        const auto bulk = [&](std::size_t lo, std::size_t hi) {
            float total = 0;
            #pragma omp simd reduction(+:total)
            for (auto i = lo; i < hi; ++i) total += x[i] * x[i];
            return total;
        };
        const auto expected = bulk(0, x.size());
        const auto start = clock_type::now();
        double total = 0;
        for (unsigned i = 0; i < w1_repeats; ++i) {
            escape(x[0]);
            auto value = which == engine::silk ? silk::par(x).map(silk::square).sum()
                                               : cpu_reduce<float>(which, taskflow, x.size(), x.size(), each, bulk);
            total += value;
        }
        const auto elapsed = nanoseconds(start);
        check(total == static_cast<double>(expected) * w1_repeats);
        return {elapsed / w1_repeats, 0, static_cast<std::uint64_t>(total * 256)};
    }
    if (workload == 2) {
        constexpr std::size_t n = 1u << 24;
        std::vector<float> x(n), y(n);
        for (std::size_t i = 0; i < n; ++i) {
            x[i] = static_cast<float>(i % 17) / 16;
            y[i] = static_cast<float>(i % 13) / 16;
        }
        const auto each = [&](std::size_t i) { return x[i] * y[i]; };
        const auto bulk = [&](std::size_t lo, std::size_t hi) {
            float total = 0;
            #pragma omp simd reduction(+:total)
            for (auto i = lo; i < hi; ++i) total += x[i] * y[i];
            return total;
        };
        const auto start = clock_type::now();
        const auto sum = which == engine::silk ? silk::dot<float>(x, y) :
                         cpu_reduce<float>(which, taskflow, n, 65536, each, bulk);
        const auto elapsed = nanoseconds(start);
        check(std::abs(static_cast<double>(sum) - 3145727.8125) <= 2.0);
        return {elapsed / 1e6, 2.0 * n * sizeof(float) / elapsed, static_cast<std::uint64_t>(sum)};
    }
    constexpr std::size_t n = 4096;
    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), 0);
    std::uint64_t rng = 817426;
    for (std::size_t i = n - 1; i > 0; --i) {
        rng = mix(rng);
        std::swap(order[i], order[rng % (i + 1)]);
    }
    std::vector<unsigned> work(n, 20);
    for (unsigned i = 0; i < 205; ++i) work[order[i]] = 50000;
    const auto each = [&](std::size_t i) { return hashes(i, work[i]); };
    const auto bulk = [&](auto lo, auto hi) {
        std::uint64_t total = 0;
        for (auto i = lo; i < hi; ++i) total += each(i);
        return total;
    };
    const auto start = clock_type::now();
    const auto sum = cpu_reduce<std::uint64_t>(which, taskflow, n, 16, each, bulk);
    return {nanoseconds(start) / 1e6, 0, sum};
}

struct connection {
    std::array<int, 2> fd{-1, -1};
    std::size_t turns = 0;
    bool probe = false;
    std::vector<double> samples;

    ~connection() { for (auto sock : fd) if (sock >= 0) ::close(sock); }
};

struct io_work {
    std::unique_ptr<connection[]> connections;
    int workload;
    unsigned hashes_per_request;
    std::size_t count;
    std::size_t load_streams;
    std::array<std::byte, 256> expected{};
    std::atomic<std::size_t> finished{0};
    clock_type::time_point start;
    double elapsed = 0;

    io_work(int kind, unsigned hash_count) : workload(kind), hashes_per_request(hash_count),
        count(kind == 4 ? 512 : 264), load_streams(kind == 4 ? 512 : 256) {
        if (kind == 5) {
            for (std::size_t i = 0; i < expected.size(); ++i) {
                expected[i] = response_marker(static_cast<std::byte>(i));
            }
        }
        connections = std::make_unique<connection[]>(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto& link = connections[i];
            check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, link.fd.data()) == 0);
            link.probe = i >= load_streams;
            link.turns = kind == 4 ? w4_cycles / count + (i < w4_cycles % count) :
                         link.probe ? probe_per_flow : w5_per_flow;
            if (kind == 4 || link.probe) link.samples.resize(link.turns);
        }
    }

    std::size_t request_bytes(const connection& link) const noexcept {
        return workload == 4 || link.probe ? 64 : 128;
    }

    bool needs_compute(const connection& link) const noexcept {
        return workload == 5 && !link.probe;
    }

    std::byte response_marker(std::byte marker) const noexcept {
        return static_cast<std::byte>(hashes(std::to_integer<std::uint64_t>(marker), hashes_per_request));
    }

    void respond(const connection& link, std::span<std::byte> payload) const noexcept {
        if (needs_compute(link)) payload.front() = response_marker(payload.front());
    }

    bool measure(const connection& link) const noexcept {
        return workload == 4 || (link.probe && finished.load(std::memory_order_relaxed) < load_streams);
    }

    void recorded(connection& link, std::size_t i, std::byte reply, clock_type::time_point started,
                  bool measured) const {
        const auto elapsed = nanoseconds(started);
        const auto marker = static_cast<std::byte>(i);
        check(reply == (needs_compute(link) ? expected[static_cast<unsigned char>(marker)] : marker));
        if (measured) link.samples[i] = elapsed;
    }

    void client_finished(const connection& link) {
        if (!link.probe && finished.fetch_add(1, std::memory_order_relaxed) + 1 == load_streams) {
            elapsed = nanoseconds(start);
        }
    }

    measurement statistics() {
        std::vector<double> samples;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& entries = connections[i].samples;
            std::copy_if(entries.begin(), entries.end(), std::back_inserter(samples),
                         [](double latency) { return latency > 0; });
        }
        const auto total = workload == 4 ? w4_cycles : load_streams * w5_per_flow;
        check(finished.load() == load_streams && elapsed > 0);
        const auto observations = samples.size();
        check(workload == 4 ? observations == total : observations > 0);
        return {static_cast<double>(total) * 1e9 / elapsed,
                percentile(std::move(samples), workload == 4 ? 0.5 : 0.99) / 1000, total, observations};
    }
};

static silk::flow<> silk_endpoint(io_work* work, std::size_t task) {
    auto& link = work->connections[task / 2];
    const bool server = task % 2 != 0;
    const auto fd = link.fd[server];
    std::array<std::byte, 128> buffer{};
    const auto req = std::span(buffer).first(work->request_bytes(link));
    const auto reply = std::span(buffer).first(64);
    for (std::size_t i = 0; i < link.turns; ++i) {
        if (server) {
            if (!work->needs_compute(link)) {
                check((co_await silk::co::read_then_write({fd}, req, reply)).has_value());
            } else {
                (void)co_await silk::io::read_exact(fd, req);
                const auto seed = buffer.front();
                buffer.front() = co_await silk::co::compute(
                    [work, seed] { return work->response_marker(seed); });
                (void)co_await silk::io::write_all(fd, reply);
            }
        } else {
            if (link.probe) co_await silk::co::sleep_for(1ms);
            buffer[0] = static_cast<std::byte>(i);
            const auto measured = work->measure(link);
            const auto started = clock_type::now();
            check((co_await silk::co::write_then_read({fd}, req, reply)).has_value());
            work->recorded(link, i, buffer[0], started, measured);
        }
    }
    if (!server) work->client_finished(link);
}

static asio::awaitable<void> asio_endpoint(io_work* work, std::size_t task,
                                          asio::posix::stream_descriptor socket) {
    auto& link = work->connections[task / 2];
    const bool server = task % 2 != 0;
    std::array<std::byte, 128> buffer{};
    const auto req = asio::buffer(buffer.data(), work->request_bytes(link));
    const auto reply = asio::buffer(buffer.data(), 64);
    asio::steady_timer timer(co_await asio::this_coro::executor);
    for (std::size_t i = 0; i < link.turns; ++i) {
        if (server) {
            (void)co_await asio::async_read(socket, req, asio::use_awaitable);
            work->respond(link, buffer);
            (void)co_await asio::async_write(socket, reply, asio::use_awaitable);
        } else {
            if (link.probe) {
                timer.expires_after(1ms);
                co_await timer.async_wait(asio::use_awaitable);
            }
            buffer[0] = static_cast<std::byte>(i);
            const auto measured = work->measure(link);
            const auto started = clock_type::now();
            (void)co_await asio::async_write(socket, req, asio::use_awaitable);
            (void)co_await asio::async_read(socket, reply, asio::use_awaitable);
            work->recorded(link, i, buffer[0], started, measured);
        }
    }
    if (!server) work->client_finished(link);
}

struct ring_endpoint {
    connection* link;
    bool server;
    bool second_phase = false;
    bool delay = false;
    std::size_t i = 0;
    std::size_t copied = 0;
    clock_type::time_point started{};
    __kernel_timespec pause{0, 1000000};
    std::array<std::byte, 128> bytes{};
    bool measured = false;
};

class ring_runner {
    io_uring ring_{};
    io_work& work_;
    std::vector<ring_endpoint> endpoints_;

    void stage(ring_endpoint& endpoint) {
        auto* sqe = io_uring_get_sqe(&ring_);
        check(sqe != nullptr);
        if (endpoint.delay) {
            io_uring_prep_timeout(sqe, &endpoint.pause, 0, 0);
        } else {
            const auto request = endpoint.server != endpoint.second_phase;
            const auto size = (endpoint.second_phase ? 64 : work_.request_bytes(*endpoint.link));
            const auto fd = endpoint.link->fd[endpoint.server];
            auto* data = endpoint.bytes.data() + endpoint.copied;
            if (request) io_uring_prep_recv(sqe, fd, data, size - endpoint.copied, 0);
            else io_uring_prep_send(sqe, fd, data, size - endpoint.copied, MSG_NOSIGNAL);
            if (!endpoint.server && !endpoint.second_phase && endpoint.copied == 0) {
                endpoint.measured = work_.measure(*endpoint.link);
                endpoint.started = clock_type::now();
            }
        }
        io_uring_sqe_set_data(sqe, &endpoint);
    }

    bool progress(ring_endpoint& endpoint, int value) {
        if (endpoint.delay) {
            check(value == -ETIME);
            endpoint.delay = false;
            stage(endpoint);
            return true;
        }
        check(value > 0);
        endpoint.copied += static_cast<std::size_t>(value);
        const auto bytes = endpoint.second_phase ? 64 : work_.request_bytes(*endpoint.link);
        if (endpoint.copied != bytes) {
            stage(endpoint);
            return true;
        }
        endpoint.copied = 0;
        if (!endpoint.second_phase) {
            if (endpoint.server) work_.respond(*endpoint.link, endpoint.bytes);
            endpoint.second_phase = true;
        } else {
            endpoint.second_phase = false;
            if (!endpoint.server) {
                work_.recorded(*endpoint.link, endpoint.i, endpoint.bytes[0], endpoint.started, endpoint.measured);
            }
            if (++endpoint.i == endpoint.link->turns) {
                if (!endpoint.server) work_.client_finished(*endpoint.link);
                return false;
            }
            if (!endpoint.server) {
                endpoint.bytes[0] = static_cast<std::byte>(endpoint.i);
                endpoint.delay = endpoint.link->probe;
            }
        }
        stage(endpoint);
        return true;
    }

public:
    ring_runner(io_work& work, unsigned worker, unsigned threads) : work_(work) {
        const auto endpoints = 2 * ((work.count + threads - 1) / threads);
        check(io_uring_queue_init(static_cast<unsigned>(std::max<std::size_t>(512, endpoints)), &ring_, 0) == 0);
        for (std::size_t i = worker; i < work.count; i += threads) {
            auto* link = &work.connections[i];
            endpoints_.push_back({link, false, false, link->probe});
            endpoints_.push_back({link, true});
        }
    }

    ~ring_runner() { io_uring_queue_exit(&ring_); }

    void run() {
        for (auto& endpoint : endpoints_) stage(endpoint);
        auto live = endpoints_.size();
        while (live) {
            const auto pending = io_uring_submit_and_wait(&ring_, 1);
            if (pending == -EINTR) continue;
            check(pending >= 0);
            unsigned head;
            unsigned completed = 0;
            io_uring_cqe* cqe;
            io_uring_for_each_cqe(&ring_, head, cqe) {
                auto* endpoint = static_cast<ring_endpoint*>(io_uring_cqe_get_data(cqe));
                if (!progress(*endpoint, cqe->res)) --live;
                ++completed;
            }
            io_uring_cq_advance(&ring_, completed);
        }
    }
};

static measurement networking(int workload, engine which, unsigned threads, unsigned hash_count) {
    io_work work(workload, hash_count);
    if (which == engine::silk) {
        auto endpoint = [&](std::size_t i) { return silk_endpoint(&work, i); };
        (void)silk::io::backend();
        work.start = clock_type::now();
        check(silk::run(silk::detail::lanes(endpoint, work.count * 2, 2)).has_value());
    } else if (which == engine::asio) {
        asio::io_context context(threads);
        auto keep_open = asio::make_work_guard(context);
        std::vector<std::jthread> workers;
        for (unsigned i = 0; i < threads; ++i) workers.emplace_back([&] { context.run(); });
        work.start = clock_type::now();
        for (std::size_t i = 0; i < work.count * 2; ++i) {
            const auto fd = std::exchange(work.connections[i / 2].fd[i % 2], -1);
            asio::co_spawn(context, asio_endpoint(&work, i, asio::posix::stream_descriptor(context, fd)),
                            [](std::exception_ptr failure) { if (failure) std::rethrow_exception(failure); });
        }
        keep_open.reset();
    } else {
        std::vector<std::unique_ptr<ring_runner>> rings;
        for (unsigned i = 0; i < threads; ++i) {
            rings.push_back(std::make_unique<ring_runner>(work, i, threads));
        }
        std::barrier gate(static_cast<std::ptrdiff_t>(threads + 1));
        std::vector<std::jthread> workers;
        for (auto& ring : rings) workers.emplace_back([&gate, runner = ring.get()] {
            gate.arrive_and_wait();
            runner->run();
        });
        work.start = clock_type::now();
        gate.arrive_and_wait();
    }
    return work.statistics();
}

static float shard_sum(std::span<const float> input) {
    if (input.front() < 0) {
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
    }
    float sum = 0;
    #pragma omp simd reduction(+:sum)
    for (std::size_t i = 0; i < input.size(); ++i) sum += input[i];
    return sum;
}

static float shard_kernel(silk::shm_span<const float> input) { return shard_sum(input.local()); }
SILK_ISOLATED_KERNEL(shard_kernel);

static bool pipe_copy(int fd, void* buffer, std::size_t bytes, bool write) {
    auto* start = static_cast<char*>(buffer);
    while (bytes) {
        const auto done = write ? ::write(fd, start, bytes) : ::read(fd, start, bytes);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return false;
        start += done;
        bytes -= static_cast<std::size_t>(done);
    }
    return true;
}

static bool fork_worker(std::span<float> shard) {
    int in[2];
    int out[2];
    check(::pipe2(in, O_CLOEXEC) == 0 && ::pipe2(out, O_CLOEXEC) == 0);
    const auto pid = ::fork();
    check(pid >= 0);
    if (pid == 0) {
        ::close(in[1]);
        ::close(out[0]);
        const struct rlimit limit{0, 0};
        if (::setrlimit(RLIMIT_CORE, &limit) != 0 || ::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) _exit(127);
        std::array<float, 65536> input;
        if (!pipe_copy(in[0], input.data(), shard.size_bytes(), false)) _exit(127);
        auto output = shard_sum(input);
        const bool ok = pipe_copy(out[1], &output, sizeof(output), true);
        _exit(ok ? 0 : 127);
    }
    ::close(in[0]);
    ::close(out[1]);
    check(pipe_copy(in[1], shard.data(), shard.size_bytes(), true));
    ::close(in[1]);
    float result = 0;
    const bool read = pipe_copy(out[0], &result, sizeof(result), false);
    ::close(out[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    check((read && result == shard.size()) || (WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV));
    return read;
}

static measurement isolated(engine which, unsigned threads) {
    constexpr auto n = 256u;
    constexpr auto width = 65536u;
    auto buffer = silk::shm_buffer<float>::create(n * width).value();
    std::fill(buffer.local().begin(), buffer.local().end(), 1.0f);
    buffer.local()[7 * width] = -1;
    buffer.local()[101 * width] = -1;
    std::vector<silk::shm_span<const float>> shards;
    auto const_buffer = buffer.span().as_const();
    for (std::size_t i = 0; i < n; ++i) shards.push_back(const_buffer.subspan(i * width, width));
    const auto start = clock_type::now();
    unsigned survived = 0;
    if (which == engine::silk) {
        auto outcomes = silk::par(shards).isolated<&shard_kernel>().collect();
        for (std::size_t i = 0; i < n; ++i) {
            if (outcomes[i]) {
                check(outcomes[i].value() == width && i != 7 && i != 101);
                ++survived;
            } else {
                check(outcomes[i].error().kind == silk::fault_kind::worker_crashed && (i == 7 || i == 101));
            }
        }
    } else {
        std::atomic<unsigned> successes{0};
        std::atomic<unsigned> next{0};
        std::vector<std::jthread> workers;
        for (unsigned lane = 0; lane < threads; ++lane) {
            workers.emplace_back([&] {
                for (;;) {
                    const auto i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= n) break;
                    if (fork_worker(buffer.local().subspan(i * width, width))) ++successes;
                }
            });
        }
        workers.clear();
        survived = successes;
        // fork-pipe samples run in independent processes.
    }
    const auto elapsed = nanoseconds(start);
    check(survived == 254);
    return {elapsed / 1e6, 100.0 * survived / n, survived};
}

static std::int64_t rss() {
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with("VmRSS:")) return std::stoll(line.substr(6)) * 1024;
    }
    std::abort();
}

[[noreturn]] static void memory(engine which, unsigned threads) {
    constexpr auto count = 50000;
    std::latch registered(count);
    std::int64_t baseline = 0;
    if (which == engine::liburing) {
        std::vector<io_uring> rings(threads);
        for (auto& ring : rings) {
            check(io_uring_queue_init(8192, &ring, 0) == 0);
            auto* entry = io_uring_get_sqe(&ring);
            io_uring_prep_nop(entry);
            check(io_uring_submit(&ring) == 1);
            io_uring_cqe* completed;
            check(io_uring_wait_cqe(&ring, &completed) == 0);
            io_uring_cqe_seen(&ring, completed);
        }
        baseline = rss();
        std::vector<__kernel_timespec> timers(count, {3600, 0});
        for (unsigned i = 0; i < threads; ++i) {
            auto& ring = rings[i];
            int staged = 0;
            for (auto j = i; j < count; j += threads) {
                auto* entry = io_uring_get_sqe(&ring);
                if (!entry) {
                    check(io_uring_submit(&ring) == staged);
                    staged = 0;
                    entry = io_uring_get_sqe(&ring);
                }
                check(entry != nullptr);
                io_uring_prep_timeout(entry, &timers[j], 0, 0);
                ++staged;
            }
            if (staged) check(io_uring_submit(&ring) == staged);
        }
        std::this_thread::sleep_for(100ms);
        std::cout << std::setprecision(12) << (rss() - baseline) / static_cast<double>(count)
                  << ",0," << count << ',' << count << std::endl;
        std::_Exit(0);
    }
    if (which == engine::silk) {
        check(silk::run(silk::io::sleep_for(1ms)).has_value());
        baseline = rss();
        auto timer = [&](std::size_t) -> silk::flow<> {
            registered.count_down();
            co_await silk::co::sleep_for(1h);
        };
        std::thread driver([&] { (void)silk::run(silk::detail::lanes(timer, count)); });
        driver.detach();
        registered.wait();
    } else {
        asio::io_context context;
        auto guard = asio::make_work_guard(context);
        std::vector<std::jthread> workers;
        for (unsigned i = 0; i < threads; ++i) workers.emplace_back([&] { context.run(); });
        baseline = rss();
        for (int i = 0; i < count; ++i) {
            asio::co_spawn(context, [&]() -> asio::awaitable<void> {
                asio::steady_timer timer(co_await asio::this_coro::executor);
                timer.expires_after(1h);
                registered.count_down();
                co_await timer.async_wait(asio::use_awaitable);
            }, asio::detached);
        }
        registered.wait();
        std::this_thread::sleep_for(100ms);
        std::cout << std::setprecision(12) << (rss() - baseline) / static_cast<double>(count)
                  << ",0," << count << ',' << count << std::endl;
        std::_Exit(0);
    }
    std::this_thread::sleep_for(100ms);
    std::cout << std::setprecision(12) << (rss() - baseline) / static_cast<double>(count)
              << ",0," << count << ',' << count << std::endl;
    std::_Exit(0);
}

static unsigned calibrate() {
    std::array<unsigned, 5> estimates{};
    for (auto& estimate : estimates) {
        auto started = clock_type::now();
        std::uint64_t output = 42;
        for (unsigned i = 0; i < 2000; ++i) output = hashes(output, 8192);
        escape(output);
        estimate = static_cast<unsigned>(std::llround(40000 * 8192.0 * 2000 / nanoseconds(started)));
    }
    std::sort(estimates.begin(), estimates.end());
    return estimates[2];
}

int main(int argc, char** argv) {
    if (const auto child = silk::worker_main(argc, argv)) return *child;
    if (argc == 2 && std::string_view(argv[1]) == "calibrate") {
        std::cout << calibrate() << '\n';
        return 0;
    }
    if (argc != 6) return 2;
    const auto w = std::stoi(argv[1]);
    const auto name = std::string_view(argv[2]);
    const auto threads = static_cast<unsigned>(std::stoul(argv[3]));
    const auto runs = std::stoi(argv[4]);
    const auto hash_count = static_cast<unsigned>(std::stoul(argv[5]));
    const auto which = name == "silk" ? engine::silk : name == "tbb" ? engine::tbb :
        name == "taskflow" ? engine::taskflow : name == "omp-static" ? engine::omp_static :
        name == "omp-guided" ? engine::omp_guided : name == "asio" ? engine::asio :
        name == "liburing" ? engine::liburing : engine::fork_pipe;
    if (which == engine::silk) {
        silk::configure({.num_threads = threads, .min_grain = w == 3 ? 16u : 4096u});
    }
    if (w == 4 || w == 5) {
        const struct rlimit limit{65536, 65536};
        check(::setrlimit(RLIMIT_NOFILE, &limit) == 0);
    }
    omp_set_dynamic(0);
    omp_set_num_threads(static_cast<int>(threads));
    tbb::global_control tbb_limit(tbb::global_control::max_allowed_parallelism, threads);
    std::unique_ptr<tf::Executor> taskflow;
    if (which == engine::taskflow) taskflow = std::make_unique<tf::Executor>(threads);
    if (w == 7) memory(which, threads);
    for (int i = 0; i < runs; ++i) {
        const auto sample = w <= 3 ? cpu_work(w, which, taskflow.get()) :
            w <= 5 ? networking(w, which, threads, hash_count) : isolated(which, threads);
        std::cout << std::setprecision(12) << sample.primary << ',' << sample.secondary << ','
                  << sample.checksum << ',' << sample.observations << std::endl;
    }
}
