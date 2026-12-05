#include <unipar/unipar.hpp>

#include "support.hpp"
#include "std_coro.hpp"

#if __has_include(<boost/asio.hpp>)
#define UNIPAR_BENCH_HAS_ASIO 1
#include <boost/asio.hpp>
namespace asio = boost::asio;
#endif

#if defined(__linux__) && __has_include(<liburing.h>)
#define UNIPAR_BENCH_HAS_URING 1
#include <liburing.h>
#endif

#if defined(_OPENMP)
#include <omp.h>
#endif

#if __has_include(<oneapi/tbb/parallel_reduce.h>)
#define UNIPAR_BENCH_HAS_TBB 1
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/global_control.h>
#include <oneapi/tbb/parallel_reduce.h>
#endif

#if __has_include(<taskflow/algorithm/reduce.hpp>)
#define UNIPAR_BENCH_HAS_TASKFLOW 1
#include <taskflow/algorithm/reduce.hpp>
#endif

#include <barrier>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <latch>
#include <numeric>
#include <random>

using namespace std::chrono_literals;

constexpr auto w0_tasks = 50000u;
constexpr auto w1_repeats = 100000u;
constexpr auto w4_cycles = 200000u;
constexpr auto w5_per_flow = 128u;
constexpr auto probe_per_flow = 128u;

template<class T>
static void escape(const T& value) {
    asm volatile("" : : "g"(&value) : "memory");
}

struct unipar_yield {
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) const { unipar::detail::executor::post(h); }
    void await_resume() const noexcept {}
};

static unipar::flow<std::uint64_t> unipar_coro_leaf(std::uint64_t x) {
    co_await unipar_yield{};
    co_return mix(x);
}

static unipar::flow<std::uint64_t> unipar_coro_step(std::uint64_t x) {
    const auto a = co_await unipar_coro_leaf(x);
    co_return co_await unipar_coro_leaf(a ^ UINT64_C(0x55aa55aa));
}

static std_coro::task<std::uint64_t> std_coro_leaf(std::uint64_t x) {
    co_await std_coro::yield_awaitable{};
    co_return mix(x);
}

static std_coro::task<std::uint64_t> std_coro_step(std::uint64_t x) {
    const auto a = co_await std_coro_leaf(x);
    co_return co_await std_coro_leaf(a ^ UINT64_C(0x55aa55aa));
}

static measurement coro_micro(engine which, std_coro::runtime* coro_rt) {
    std::vector<std::uint64_t> results(w0_tasks, 0);
    const auto start = clock_type::now();
    if (which == engine::unipar) {
        auto lane = [&](std::size_t i) -> unipar::flow<> {
            results[i] = co_await unipar_coro_step(i);
        };
        check(unipar::run(unipar::detail::lanes(lane, w0_tasks)).has_value());
    } else {
        check(which == engine::std_coro && coro_rt != nullptr);
        coro_rt->block_on_lanes(w0_tasks, [&](std::size_t i) -> std_coro::task<void> {
            results[i] = co_await std_coro_step(i);
        });
    }
    const auto elapsed = nanoseconds(start);
    std::uint64_t checksum = 0;
    for (auto v : results) checksum += v;
    return {elapsed / w0_tasks, 1e9 * w0_tasks / elapsed, checksum, w0_tasks};
}

template<class T, class Map, class Bulk>
T cpu_reduce(engine which, tf::Executor* taskflow, std_coro::runtime* coro_rt, std::size_t n,
             std::size_t grain, const Map& map, const Bulk& bulk) {
    (void)taskflow;
    switch (which) {
        case engine::unipar:
            return unipar::par(std::views::iota(std::size_t{0}, n)).map(map).sum();
        case engine::std_coro:
            check(coro_rt != nullptr);
            return std_coro::parallel_reduce<T>(*coro_rt, n, grain, bulk);
#if defined(UNIPAR_BENCH_HAS_TBB)
        case engine::tbb:
            return tbb::parallel_reduce(tbb::blocked_range<std::size_t>(0, n, grain), T{},
                [&](const auto& range, T sum) { return sum + bulk(range.begin(), range.end()); },
                std::plus<T>{});
#endif
#if defined(UNIPAR_BENCH_HAS_TASKFLOW)
        case engine::taskflow: {
            T sum{};
            tf::Taskflow graph;
            graph.transform_reduce(std::views::iota(std::size_t{}, (n + grain - 1) / grain).begin(),
                                   std::views::iota(std::size_t{}, (n + grain - 1) / grain).end(),
                                   sum, std::plus<T>{}, [&](std::size_t tile) {
                                       return bulk(tile * grain, std::min(n, (tile + 1) * grain));
                                   }, tf::DynamicPartitioner(1));
            taskflow->run(graph).get();
            return sum;
        }
#endif
#if defined(_OPENMP)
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
#endif
        default:
            std::abort();
    }
}

static measurement cpu_work(int workload, engine which, tf::Executor* taskflow, std_coro::runtime* coro_rt) {
    if (workload == 1) {
        std::vector<float> x(512);
        for (std::size_t i = 0; i < x.size(); ++i) x[i] = static_cast<float>(i % 17) / 16;
        const auto each = [&](std::size_t i) { return x[i] * x[i]; };
        const auto bulk = [&](std::size_t lo, std::size_t hi) {
            float total = 0;
#if defined(_OPENMP)
            #pragma omp simd reduction(+:total)
#endif
            for (auto i = lo; i < hi; ++i) total += x[i] * x[i];
            return total;
        };
        const auto expected = bulk(0, x.size());
        const auto start = clock_type::now();
        double total = 0;
        for (unsigned i = 0; i < w1_repeats; ++i) {
            escape(x[0]);
            auto value = which == engine::unipar
                ? unipar::par(x).map(unipar::square).sum()
                : cpu_reduce<float>(which, taskflow, coro_rt, x.size(), x.size(), each, bulk);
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
            float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
            std::size_t i = lo;
            for (; i + 4 <= hi; i += 4) {
                s0 += x[i] * y[i];
                s1 += x[i + 1] * y[i + 1];
                s2 += x[i + 2] * y[i + 2];
                s3 += x[i + 3] * y[i + 3];
            }
            float tail = 0;
            for (; i < hi; ++i) tail += x[i] * y[i];
            return (s0 + s1) + (s2 + s3) + tail;
        };
        const auto start = clock_type::now();
        const auto sum = which == engine::unipar
            ? unipar::dot<float>(x, y)
            : cpu_reduce<float>(which, taskflow, coro_rt, n, 65536, each, bulk);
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
    const auto sum = cpu_reduce<std::uint64_t>(which, taskflow, coro_rt, n, 16, each, bulk);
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
            make_socketpair(link.fd.data());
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

static unipar::flow<> unipar_endpoint(io_work* work, std::size_t task) {
    auto& link = work->connections[task / 2];
    const bool server = task % 2 != 0;
    const auto fd = link.fd[server];
    const unipar::io::socket_ref socket{fd};
    std::array<std::byte, 128> buffer{};
    const auto req = std::span(buffer).first(work->request_bytes(link));
    const auto reply = std::span(buffer).first(64);
    for (std::size_t i = 0; i < link.turns; ++i) {
        if (server) {
            if (!work->needs_compute(link)) {
                check((co_await unipar::co::read_then_write(socket, req, reply)).has_value());
            } else {
                (void)co_await unipar::io::read_exact(socket, req);
                const auto seed = buffer.front();
                buffer.front() = co_await unipar::co::compute(
                    [work, seed] { return work->response_marker(seed); });
                (void)co_await unipar::io::write_all(socket, reply);
            }
        } else {
            if (link.probe) co_await unipar::co::sleep_for(1ms);
            buffer[0] = static_cast<std::byte>(i);
            const auto measured = work->measure(link);
            const auto started = clock_type::now();
            check((co_await unipar::co::write_then_read(socket, req, reply)).has_value());
            work->recorded(link, i, buffer[0], started, measured);
        }
    }
    if (!server) work->client_finished(link);
}

static std_coro::task<void> std_coro_endpoint(io_work* work, std::size_t task) {
    auto& link = work->connections[task / 2];
    const bool server = task % 2 != 0;
    const auto fd = link.fd[server];
    std::array<std::byte, 128> buffer{};
    const auto req = std::span(buffer).first(work->request_bytes(link));
    const auto reply = std::span<const std::byte>(buffer).first(64);
    for (std::size_t i = 0; i < link.turns; ++i) {
        if (server) {
            check(co_await std_coro::read_exact(fd, req));
            if (work->needs_compute(link)) {
                const auto seed = buffer.front();
                buffer.front() = co_await std_coro::compute(
                    [work, seed] { return work->response_marker(seed); });
            }
            check(co_await std_coro::write_all(fd, reply));
        } else {
            if (link.probe) co_await std_coro::sleep_for(1ms);
            buffer[0] = static_cast<std::byte>(i);
            const auto measured = work->measure(link);
            const auto started = clock_type::now();
            check(co_await std_coro::write_all(fd, std::span<const std::byte>(req)));
            check(co_await std_coro::read_exact(fd, std::span(buffer).first(64)));
            work->recorded(link, i, buffer[0], started, measured);
        }
    }
    if (!server) work->client_finished(link);
}

#if defined(UNIPAR_BENCH_HAS_ASIO)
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
#endif

#if defined(UNIPAR_BENCH_HAS_URING)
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
#endif

static measurement networking(int workload, engine which, unsigned threads, unsigned hash_count,
                              std_coro::runtime* coro_rt) {
    (void)threads;
    io_work work(workload, hash_count);
    if (which == engine::unipar) {
        auto endpoint = [&](std::size_t i) { return unipar_endpoint(&work, i); };
        (void)unipar::io::backend();
        work.start = clock_type::now();
        check(unipar::run(unipar::detail::lanes(endpoint, work.count * 2, 2)).has_value());
    } else if (which == engine::std_coro) {
        check(coro_rt != nullptr);
        work.start = clock_type::now();
        coro_rt->block_on_lanes(work.count * 2, [&](std::size_t i) {
            return std_coro_endpoint(&work, i);
        });
#if defined(UNIPAR_BENCH_HAS_ASIO)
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
#endif
#if defined(UNIPAR_BENCH_HAS_URING)
    } else if (which == engine::liburing) {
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
#endif
    } else {
        std::abort();
    }
    return work.statistics();
}

static float shard_sum(std::span<const float> input) {
    if (input.front() < 0) {
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
    }
    float sum = 0;
#if defined(_OPENMP)
    #pragma omp simd reduction(+:sum)
#endif
    for (std::size_t i = 0; i < input.size(); ++i) sum += input[i];
    return sum;
}

static float shard_kernel(unipar::shm_span<const float> input) { return shard_sum(input.local()); }
UNIPAR_ISOLATED_KERNEL(shard_kernel);

static measurement isolated(engine which, unsigned threads) {
    constexpr auto n = 256u;
    constexpr auto width = 65536u;
    auto buffer = unipar::shm_buffer<float>::create(n * width).value();
    std::fill(buffer.local().begin(), buffer.local().end(), 1.0f);
    buffer.local()[7 * width] = -1;
    buffer.local()[101 * width] = -1;
    std::vector<unipar::shm_span<const float>> shards;
    auto const_buffer = buffer.span().as_const();
    for (std::size_t i = 0; i < n; ++i) shards.push_back(const_buffer.subspan(i * width, width));
    const auto start = clock_type::now();
    unsigned survived = 0;
    if (which == engine::unipar) {
        auto outcomes = unipar::par(shards).isolated<&shard_kernel>().collect();
        for (std::size_t i = 0; i < n; ++i) {
            if (outcomes[i]) {
                check(outcomes[i].value() == width && i != 7 && i != 101);
                ++survived;
            } else {
                check(outcomes[i].error().kind == unipar::fault_kind::worker_crashed && (i == 7 || i == 101));
            }
        }
    } else {
        std::atomic<unsigned> successes{0};
        std::atomic<unsigned> next{0};
        std::vector<std::jthread> workers;
        for (unsigned lane = 0; lane < threads; ++lane) {
            workers.emplace_back([&] {
                std::array<float, width> scratch;
                for (;;) {
                    const auto i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= n) break;
                    auto outcome = fork_worker<float>(buffer.local().subspan(i * width, width), scratch, shard_sum);
                    if (outcome) {
                        check(*outcome == width && i != 7 && i != 101);
                        ++successes;
                    } else {
                        check(i == 7 || i == 101);
                    }
                }
            });
        }
        workers.clear();
        survived = successes;
    }
    const auto elapsed = nanoseconds(start);
    check(survived == 254);
    return {elapsed / 1e6, 100.0 * survived / n, survived};
}

[[noreturn]] static void memory(engine which, unsigned threads, std_coro::runtime* coro_rt) {
    (void)threads;
    constexpr auto count = 50000;
    std::latch registered(count);
    std::int64_t baseline = 0;
#if defined(UNIPAR_BENCH_HAS_URING)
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
        baseline = current_rss();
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
        std::cout << std::setprecision(12) << (current_rss() - baseline) / static_cast<double>(count)
                  << ",0," << count << ',' << count << ",0,0" << std::endl;
        std::_Exit(0);
    }
#endif
    if (which == engine::unipar) {
        check(unipar::run(unipar::io::sleep_for(1ms)).has_value());
        baseline = current_rss();
        auto timer = [&](std::size_t) -> unipar::flow<> {
            registered.count_down();
            co_await unipar::co::sleep_for(1h);
        };
        std::thread driver([&] { (void)unipar::run(unipar::detail::lanes(timer, count)); });
        driver.detach();
        registered.wait();
    } else if (which == engine::std_coro) {
        check(coro_rt != nullptr);
        coro_rt->block_on_lanes(1, [](std::size_t) -> std_coro::task<void> {
            co_await std_coro::sleep_for(1ms);
        });
        baseline = current_rss();
        std::thread driver([&] {
            coro_rt->block_on_lanes(count, [&](std::size_t) -> std_coro::task<void> {
                registered.count_down();
                co_await std_coro::sleep_for(1h);
            });
        });
        driver.detach();
        registered.wait();
#if defined(UNIPAR_BENCH_HAS_ASIO)
    } else if (which == engine::asio) {
        asio::io_context context;
        auto guard = asio::make_work_guard(context);
        std::vector<std::jthread> workers;
        for (unsigned i = 0; i < threads; ++i) workers.emplace_back([&] { context.run(); });
        baseline = current_rss();
        for (int i = 0; i < count; ++i) {
            asio::co_spawn(context, [&]() -> asio::awaitable<void> {
                asio::steady_timer timer(co_await asio::this_coro::executor);
                timer.expires_after(1h);
                registered.count_down();
                co_await timer.async_wait(asio::use_awaitable);
            }, asio::detached);
        }
        registered.wait();
#endif
    } else {
        std::abort();
    }
    std::this_thread::sleep_for(100ms);
    std::cout << std::setprecision(12) << (current_rss() - baseline) / static_cast<double>(count)
              << ",0," << count << ',' << count << ",0,0" << std::endl;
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
    if (const auto child = unipar::worker_main(argc, argv)) return *child;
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
    const auto which = (name == "unipar" || name == "silk") ? engine::unipar :
        name == "std-coro" ? engine::std_coro :
        name == "tbb" ? engine::tbb :
        name == "taskflow" ? engine::taskflow :
        name == "omp-static" ? engine::omp_static :
        name == "omp-guided" ? engine::omp_guided :
        name == "asio" ? engine::asio :
        name == "liburing" ? engine::liburing : engine::fork_pipe;
    if (which == engine::unipar) {
        const auto grain = w == 3 ? 1u : w == 8 ? 2u : 4096u;
        unipar::configure({.num_threads = threads, .min_grain = grain});
    }
    if (w == 4 || w == 5 || w >= 9) {
        raise_nofile_limit();
    }
#if defined(_OPENMP)
    omp_set_dynamic(0);
    omp_set_num_threads(static_cast<int>(threads));
#endif
#if defined(UNIPAR_BENCH_HAS_TBB)
    tbb::global_control tbb_limit(tbb::global_control::max_allowed_parallelism, threads);
#endif
    tf::Executor* taskflow_ptr = nullptr;
#if defined(UNIPAR_BENCH_HAS_TASKFLOW)
    std::unique_ptr<tf::Executor> taskflow;
    if (which == engine::taskflow) {
        taskflow = std::make_unique<tf::Executor>(threads);
        taskflow_ptr = taskflow.get();
    }
#endif
    std::unique_ptr<std_coro::runtime> coro_rt;
    if (which == engine::std_coro) coro_rt = std::make_unique<std_coro::runtime>(threads);
    if (w == 7) memory(which, threads, coro_rt.get());
    for (int i = 0; i < runs; ++i) {
        const auto sample = w == 0 ? coro_micro(which, coro_rt.get()) :
            w <= 3 ? cpu_work(w, which, taskflow_ptr, coro_rt.get()) :
            w <= 5 ? networking(w, which, threads, hash_count, coro_rt.get()) :
            w == 6 ? isolated(which, threads) :
            run_scenario(w, which, threads, taskflow_ptr, coro_rt.get());
        std::cout << std::setprecision(12) << sample.primary << ',' << sample.secondary << ','
                  << sample.checksum << ',' << sample.observations << ',' << sample.credit_stalls << ','
                  << sample.peak_in_flight << std::endl;
    }
}
