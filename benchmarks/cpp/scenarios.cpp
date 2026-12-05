#include <unipar/unipar.hpp>

#include "support.hpp"
#include "std_coro.hpp"

#if __has_include(<boost/asio.hpp>)
#define UNIPAR_BENCH_HAS_ASIO 1
#include <boost/asio.hpp>
namespace asio = boost::asio;
#endif

#if defined(_OPENMP)
#include <omp.h>
#endif

#if __has_include(<oneapi/tbb/parallel_for.h>)
#define UNIPAR_BENCH_HAS_TBB 1
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#endif

#if __has_include(<taskflow/algorithm/for_each.hpp>)
#define UNIPAR_BENCH_HAS_TASKFLOW 1
#include <taskflow/algorithm/for_each.hpp>
#endif

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <numeric>
#include <sys/mman.h>
#include <thread>

using namespace std::chrono_literals;

namespace {

template<class Job>
void parallel_for(engine which, tf::Executor* taskflow, std_coro::runtime* coro_rt,
                  std::size_t count, const Job& job) {
    (void)taskflow;
    if (which == engine::unipar) {
        unipar::par(std::views::iota(std::size_t{0}, count)).for_each(job);
    } else if (which == engine::std_coro) {
        check(coro_rt != nullptr);
        std_coro::parallel_for(*coro_rt, count, 4, job);
#if defined(UNIPAR_BENCH_HAS_TBB)
    } else if (which == engine::tbb) {
        tbb::parallel_for(tbb::blocked_range<std::size_t>(0, count, 4), [&](const auto& range) {
            for (auto i = range.begin(); i < range.end(); ++i) job(i);
        });
#endif
#if defined(UNIPAR_BENCH_HAS_TASKFLOW)
    } else if (which == engine::taskflow) {
        tf::Taskflow graph;
        graph.for_each_index(std::size_t{0}, count, std::size_t{1}, job, tf::DynamicPartitioner(4));
        taskflow->run(graph).get();
#endif
#if defined(_OPENMP)
    } else if (which == engine::omp_guided) {
        #pragma omp parallel for schedule(guided, 4)
        for (std::size_t i = 0; i < count; ++i) job(i);
    } else if (which == engine::omp_static) {
        #pragma omp parallel for schedule(static)
        for (std::size_t i = 0; i < count; ++i) job(i);
#endif
    } else {
        std::abort();
    }
}

struct event {
    std::uint32_t key;
    std::uint32_t delta;
};

struct aggregate {
    std::uint64_t count = 0;
    std::uint64_t sum = 0;

    void add(const aggregate& other) noexcept {
        count += other.count;
        sum += other.sum;
    }

    friend bool operator==(const aggregate&, const aggregate&) = default;
};

void aggregate_event(aggregate& bucket, event row) noexcept {
    if ((row.delta & 7u) == 0) return;
    ++bucket.count;
    bucket.sum += (row.delta % 31u == 0) ? hashes(row.delta, 80) & 0xffffu : row.delta;
}

measurement group_top(engine which, tf::Executor* taskflow, std_coro::runtime* coro_rt) {
    constexpr std::size_t records = 1u << 20;
    constexpr std::size_t buckets = 2048;
    constexpr std::size_t shards = 128;
    constexpr std::size_t top = 32;
    std::vector<event> rows(records);
    std::vector<aggregate> expected(buckets), output(buckets), partials(buckets * shards);
    std::array<std::size_t, buckets> order{};
    std::iota(order.begin(), order.end(), 0);
    for (std::size_t i = 0; i < records; ++i) {
        const auto value = mix(i);
        const auto key = static_cast<std::uint32_t>((value & 7) == 0 ? (value >> 20) % buckets
                                                                  : (value >> 20) % 16);
        rows[i] = {key, static_cast<std::uint32_t>(value >> 32)};
        aggregate_event(expected[key], rows[i]);
    }
    std::vector<double> shard_latency(shards);
    const auto start = clock_type::now();
    parallel_for(which, taskflow, coro_rt, shards, [&](std::size_t i) {
        const auto began = clock_type::now();
        auto partition = std::span(partials).subspan(i * buckets, buckets);
        for (auto row : std::span(rows).subspan(i * (records / shards), records / shards)) {
            aggregate_event(partition[row.key], row);
        }
        shard_latency[i] = nanoseconds(began) / 1000;
    });
    constexpr std::size_t tile = 16;
    parallel_for(which, taskflow, coro_rt, buckets / tile, [&](std::size_t block) {
        for (std::size_t shard = 0; shard < shards; ++shard) {
            const auto first = block * tile;
            for (std::size_t i = first; i < first + tile; ++i) {
                output[i].add(partials[shard * buckets + i]);
            }
        }
    });
    auto higher = [](const auto& values, auto a, auto b) {
        return values[a].count != values[b].count ? values[a].count > values[b].count : a < b;
    };
    std::partial_sort(order.begin(), order.begin() + top, order.end(),
                      [&](auto a, auto b) { return higher(output, a, b); });
    const auto elapsed = nanoseconds(start);

    check(output == expected);
    std::vector<std::size_t> reference(buckets);
    std::iota(reference.begin(), reference.end(), 0);
    std::sort(reference.begin(), reference.end(), [&](auto a, auto b) { return higher(expected, a, b); });
    check(std::equal(order.begin(), order.begin() + top, reference.begin()));
    std::uint64_t checksum = 0;
    for (std::size_t i = 0; i < top; ++i) checksum = mix(checksum ^ output[order[i]].sum ^ order[i]);
    return {1e9 * records / elapsed, percentile(std::move(shard_latency), .95), checksum, shards};
}

constexpr std::size_t rpc_streams = 64;
constexpr std::size_t rpc_heartbeats = 8;
constexpr std::size_t rpc_broken = 4;
constexpr std::size_t rpc_turns = 64;
constexpr std::size_t heartbeat_turns = 64;
constexpr std::size_t credits = 8;
constexpr std::size_t rpc_links = rpc_streams + rpc_heartbeats + rpc_broken;
constexpr std::size_t max_payload = 8192;

struct fd_owner {
    int value;
    fd_owner() noexcept : value(-1) {}
    explicit fd_owner(int fd) noexcept : value(fd) {}
    fd_owner(const fd_owner&) = delete;
    fd_owner& operator=(const fd_owner&) = delete;
    ~fd_owner() { if (value >= 0) ::close(value); }
    int release() noexcept { return std::exchange(value, -1); }
};

void fill_tcp_pairs(std::span<std::array<fd_owner, 2>> sockets) {
    fd_owner listener{::socket(AF_INET, SOCK_STREAM, 0)};
    check(listener.value >= 0);
    check(::fcntl(listener.value, F_SETFD, FD_CLOEXEC) == 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    check(::bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    check(::listen(listener.value, 128) == 0);
    socklen_t length = sizeof(address);
    check(::getsockname(listener.value, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    for (auto& pair : sockets) {
        pair[0].value = ::socket(AF_INET, SOCK_STREAM, 0);
        check(pair[0].value >= 0);
        check(::connect(pair[0].value, reinterpret_cast<sockaddr*>(&address), length) == 0);
        pair[1].value = ::accept(listener.value, nullptr, nullptr);
        for (auto& endpoint : pair) {
            int one = 1;
            configure_nonblocking_socket(endpoint.value);
            check(::setsockopt(endpoint.value, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
        }
    }
}

using wire_word = std::array<std::byte, 4>;
using wire_header = std::array<std::byte, 8>;

void encode_word(std::span<std::byte> out, std::uint32_t value) noexcept {
    const auto network = htonl(value);
    std::memcpy(out.data(), &network, sizeof(network));
}

std::uint32_t decode_word(std::span<const std::byte> in) noexcept {
    std::uint32_t word;
    std::memcpy(&word, in.data(), sizeof(word));
    return ntohl(word);
}

std::size_t payload_length(std::uint32_t id) noexcept {
    constexpr std::array<std::size_t, 8> lengths{128, 192, 512, 1024, 2048, 4096, 1024, max_payload};
    return lengths[mix(id) & 7];
}

std::byte payload_marker(std::uint32_t id, std::size_t offset) noexcept {
    return static_cast<std::byte>(offset * 3 + id * 19);
}

std::uint32_t process_request(std::uint32_t id, std::span<const std::byte> bytes) noexcept {
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        check(bytes[i] == payload_marker(id, i));
        sum += std::to_integer<unsigned>(bytes[i]);
    }
    return static_cast<std::uint32_t>(hashes(sum ^ id, mix(id) % 11 == 0 ? 12000 : 400));
}

struct rpc_work {
    std::array<std::array<fd_owner, 2>, rpc_links> sockets;
    std::array<std::uint32_t, rpc_streams * rpc_turns> expected{};
    std::array<std::array<double, heartbeat_turns>, rpc_heartbeats> latency{};
    std::atomic<std::size_t> completed{0};
    std::atomic<std::size_t> rejected{0};
    clock_type::time_point started;
    double elapsed = 0;

    rpc_work() {
        fill_tcp_pairs(sockets);
        std::array<std::byte, max_payload> body;
        for (std::uint32_t id = 0; id < expected.size(); ++id) {
            auto bytes = std::span(body).first(payload_length(id));
            for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = payload_marker(id, i);
            expected[id] = process_request(id, bytes);
        }
    }

    void finished() {
        if (completed.fetch_add(1, std::memory_order_relaxed) + 1 == rpc_streams + rpc_broken)
            elapsed = nanoseconds(started);
    }
};

struct unipar_stream {
    template<class T> using task = unipar::flow<T>;
    int fd;

    task<bool> read(std::span<std::byte> bytes) const {
        auto count = co_await unipar::attempt(unipar::io::read_exact(fd, bytes));
        check(count || count.error().kind == unipar::fault_kind::end_of_stream);
        co_return count.has_value();
    }

    auto write(std::span<const std::byte> bytes) const { return unipar::io::write_all(fd, bytes); }
    auto timer(clock_type::time_point when) const { return unipar::co::sleep_until(when); }
    void shutdown_write() const { check(::shutdown(fd, SHUT_WR) == 0); }

    template<class Fn>
    auto compute(Fn fn) const { return unipar::co::compute(std::move(fn)); }
};

struct std_coro_stream {
    template<class T> using task = std_coro::task<T>;
    int fd;

    task<bool> read(std::span<std::byte> bytes) const {
        co_return co_await std_coro::read_exact(fd, bytes);
    }

    task<bool> write(std::span<const std::byte> bytes) const {
        co_return co_await std_coro::write_all(fd, bytes);
    }

    auto timer(clock_type::time_point when) const { return std_coro::sleep_until(when); }
    void shutdown_write() const { check(::shutdown(fd, SHUT_WR) == 0); }

    template<class Fn>
    auto compute(Fn fn) const { return std_coro::compute(std::move(fn)); }
};

#if defined(UNIPAR_BENCH_HAS_ASIO)
struct asio_stream {
    template<class T> using task = asio::awaitable<T>;
    asio::posix::stream_descriptor fd;

    task<bool> read(std::span<std::byte> bytes) {
        boost::system::error_code error;
        (void)co_await asio::async_read(fd, asio::buffer(bytes.data(), bytes.size()),
                                        asio::redirect_error(asio::use_awaitable, error));
        check(!error || error == asio::error::eof);
        co_return !error;
    }

    auto write(std::span<const std::byte> bytes) {
        return asio::async_write(fd, asio::buffer(bytes.data(), bytes.size()), asio::use_awaitable);
    }

    task<void> timer(clock_type::time_point when) {
        asio::steady_timer timer(fd.get_executor(), when);
        co_await timer.async_wait(asio::use_awaitable);
    }

    void shutdown_write() { check(::shutdown(fd.native_handle(), SHUT_WR) == 0); }

    template<class Fn>
    task<std::invoke_result_t<Fn&>> compute(Fn fn) { co_return std::invoke(fn); }
};
#endif

template<class Stream>
auto rpc_send(Stream& stream, std::uint32_t id, std::span<std::byte> storage, bool truncated)
    -> typename Stream::template task<void> {
    auto body = storage.first(payload_length(id));
    wire_header header{};
    encode_word(header, id);
    encode_word(std::span(header).subspan(4), static_cast<std::uint32_t>(body.size()));
    for (std::size_t i = 0; i < body.size(); ++i) body[i] = payload_marker(id, i);
    (void)co_await stream.write(std::span(header).first(3));
    (void)co_await stream.write(std::span(header).subspan(3));
    (void)co_await stream.write(body.first(body.size() / 3));
    if (!truncated) (void)co_await stream.write(body.subspan(body.size() / 3));
}

template<class Stream>
auto rpc_server(Stream stream, rpc_work* work, std::size_t link) -> typename Stream::template task<void> {
    const bool broken = link >= rpc_streams + rpc_heartbeats;
    if (link >= rpc_streams && !broken) {
        wire_word heartbeat{};
        for (std::size_t i = 0; i < heartbeat_turns; ++i) {
            check((co_await stream.read(heartbeat)));
            (void)co_await stream.write(heartbeat);
        }
        co_return;
    }

    std::array<std::byte, max_payload> body;
    for (std::size_t i = 0; i < rpc_turns; ++i) {
        wire_header header{};
        check((co_await stream.read(header)));
        const auto id = decode_word(header);
        const auto length = decode_word(std::span(header).subspan(4));
        check(id == link * rpc_turns + i && length == payload_length(id));
        auto bytes = std::span(body).first(length);
        const auto complete = co_await stream.read(bytes);
        if (broken) {
            check(!complete && i == 0);
            work->rejected.fetch_add(1, std::memory_order_relaxed);
            work->finished();
            co_return;
        }
        check(complete);
        auto marker = co_await stream.compute([id, bytes] { return process_request(id, bytes); });
        wire_word reply{};
        encode_word(reply, marker);
        (void)co_await stream.write(reply);
    }
}

template<class Stream>
auto rpc_client(Stream stream, rpc_work* work, std::size_t link) -> typename Stream::template task<void> {
    if (link >= rpc_streams && link < rpc_streams + rpc_heartbeats) {
        auto& times = work->latency[link - rpc_streams];
        for (std::size_t i = 0; i < times.size(); ++i) {
            const auto release = work->started + 1ms * i;
            co_await stream.timer(release);
            wire_word heartbeat{};
            encode_word(heartbeat, static_cast<std::uint32_t>(i));
            (void)co_await stream.write(heartbeat);
            check((co_await stream.read(heartbeat)));
            check(decode_word(heartbeat) == i);
            times[i] = nanoseconds(release) / 1000;
        }
        co_return;
    }

    std::array<std::byte, max_payload> body;
    if (link >= rpc_streams + rpc_heartbeats) {
        co_await rpc_send(stream, static_cast<std::uint32_t>(link * rpc_turns), body, true);
        stream.shutdown_write();
        co_return;
    }

    for (std::size_t first = 0; first < rpc_turns; first += credits) {
        for (auto i = first; i < first + credits; ++i) {
            co_await rpc_send(stream, static_cast<std::uint32_t>(link * rpc_turns + i), body, false);
        }
        for (auto i = first; i < first + credits; ++i) {
            wire_word reply{};
            check((co_await stream.read(reply)));
            check(decode_word(reply) == work->expected[link * rpc_turns + i]);
        }
    }
    work->finished();
}

measurement fragmented_rpc(engine which, unsigned threads, std_coro::runtime* coro_rt) {
    (void)threads;
    rpc_work work;
    if (which == engine::unipar) {
        (void)unipar::io::backend();
        auto endpoint = [&](std::size_t index) {
            const auto link = index / 2;
            const auto side = index % 2;
            unipar_stream stream{work.sockets[link][side].value};
            return side ? rpc_server(stream, &work, link) : rpc_client(stream, &work, link);
        };
        work.started = clock_type::now();
        check(unipar::run(unipar::detail::lanes(endpoint, rpc_links * 2, 2)).has_value());
    } else if (which == engine::std_coro) {
        check(coro_rt != nullptr);
        work.started = clock_type::now();
        coro_rt->block_on_lanes(rpc_links * 2, [&](std::size_t index) {
            const auto link = index / 2;
            const auto side = index % 2;
            std_coro_stream stream{work.sockets[link][side].value};
            return side ? rpc_server(stream, &work, link) : rpc_client(stream, &work, link);
        });
#if defined(UNIPAR_BENCH_HAS_ASIO)
    } else if (which == engine::asio) {
        asio::io_context context(threads);
        auto keep_open = asio::make_work_guard(context);
        std::vector<std::jthread> workers;
        for (unsigned i = 0; i < threads; ++i) workers.emplace_back([&] { context.run(); });
        work.started = clock_type::now();
        for (std::size_t link = 0; link < rpc_links; ++link) {
            asio_stream client{asio::posix::stream_descriptor(context, work.sockets[link][0].release())};
            asio_stream server{asio::posix::stream_descriptor(context, work.sockets[link][1].release())};
            auto completed = [](std::exception_ptr error) { if (error) std::rethrow_exception(error); };
            asio::co_spawn(context, rpc_client(std::move(client), &work, link), completed);
            asio::co_spawn(context, rpc_server(std::move(server), &work, link), completed);
        }
        keep_open.reset();
#endif
    } else {
        std::abort();
    }
    check(work.completed.load() == rpc_streams + rpc_broken &&
          work.rejected.load() == rpc_broken && work.elapsed > 0);
    std::vector<double> timings;
    const auto active_ticks = std::min(heartbeat_turns,
        static_cast<std::size_t>(std::ceil(work.elapsed / 1e6)));
    for (const auto& link : work.latency) {
        check(std::all_of(link.begin(), link.end(), [](double value) { return value > 0; }));
        timings.insert(timings.end(), link.begin(), link.begin() + static_cast<std::ptrdiff_t>(active_ticks));
    }
    constexpr auto count = rpc_streams * rpc_turns;
    return {1e9 * count / work.elapsed, percentile(std::move(timings), .99),
            count, rpc_heartbeats * active_ticks};
}

constexpr std::size_t ingest_files = 128;
constexpr std::size_t largest_file = 128u * 1024u;

bool crash_file(std::size_t index) noexcept { return index == 13 || index == 77; }

std::uint64_t file_digest(std::span<const std::byte> bytes) noexcept {
    if (bytes.front() == std::byte{0xff}) {
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
    }
    std::array<std::uint64_t, 4> sums{};
    for (std::size_t i = 0; i < bytes.size(); ++i) sums[i % sums.size()] += std::to_integer<unsigned>(bytes[i]);
    return mix(sums[0]) ^ mix(sums[1] + 1) ^ mix(sums[2] + 2) ^ mix(sums[3] + 3);
}

std::uint64_t digest_shared(unipar::shm_span<const std::byte> shard) { return file_digest(shard.local()); }
UNIPAR_ISOLATED_KERNEL(digest_shared);

int create_temp_fd() {
#if defined(__linux__)
    return ::memfd_create("unipar-fixture", MFD_CLOEXEC);
#else
    char tmpl[] = "/tmp/unipar-fixture-XXXXXX";
    const int fd = ::mkstemp(tmpl);
    if (fd >= 0) {
        (void)::unlink(tmpl);
        (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
#endif
}

struct ingest_work {
    std::array<fd_owner, ingest_files> files;
    std::array<std::size_t, ingest_files + 1> offsets{};
    std::array<std::uint64_t, ingest_files> expected{};

    ingest_work() {
        std::array<std::byte, largest_file> scratch;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto size = 4096u * (1 + mix(i) % (largest_file / 4096u));
            offsets[i + 1] = offsets[i] + size;
            auto bytes = std::span(scratch).first(size);
            for (std::size_t j = 0; j < size; ++j) bytes[j] = payload_marker(static_cast<std::uint32_t>(i), j);
            bytes.front() = std::byte{1};
            expected[i] = file_digest(bytes);
            if (crash_file(i)) bytes.front() = std::byte{0xff};
            files[i].value = create_temp_fd();
            check(files[i].value >= 0 && write_all_fd(files[i].value, bytes));
            check(::lseek(files[i].value, 0, SEEK_SET) == 0);
        }
    }
};

constexpr std::size_t wave_files = 16;
constexpr std::size_t ingest_waves = ingest_files / wave_files;

struct ingest_wave {
    const ingest_work& work;
    unipar::shm_buffer<std::byte>& buffer;
    std::size_t first;

    std::size_t size(std::size_t i) const noexcept {
        return work.offsets[first + i + 1] - work.offsets[first + i];
    }
    std::size_t offset(std::size_t i) const noexcept {
        return work.offsets[first + i] - work.offsets[first];
    }
    std::span<std::byte> target(std::size_t i) const noexcept { return buffer.local().subspan(offset(i), size(i)); }
};

template<class Job>
void blocking_workers(unsigned threads, const Job& job) {
    std::vector<std::jthread> workers;
    for (unsigned lane = 0; lane < std::min<std::size_t>(threads, wave_files); ++lane) {
        workers.emplace_back([&, lane] {
            for (std::size_t i = lane; i < wave_files; i += threads) job(i);
        });
    }
}

void read_wave(engine which, unsigned threads, ingest_wave wave) {
    if (which == engine::unipar) {
        auto fetch = [&](std::size_t i) -> unipar::flow<> {
            (void)co_await unipar::io::read_exact(wave.work.files[wave.first + i].value, wave.target(i));
        };
        check(unipar::run(unipar::detail::lanes(fetch, wave_files)).has_value());
    } else {
        check(which == engine::fork_pipe);
        blocking_workers(threads, [&](std::size_t i) {
            check(read_all_fd(wave.work.files[wave.first + i].value, wave.target(i)));
        });
    }
}

void digest_wave(engine which, unsigned threads, ingest_wave wave,
                 std::span<std::optional<std::uint64_t>, wave_files> outputs) {
    if (which == engine::unipar) {
        std::array<unipar::shm_span<const std::byte>, wave_files> spans;
        const auto contents = wave.buffer.span().as_const();
        for (std::size_t i = 0; i < spans.size(); ++i) spans[i] = contents.subspan(wave.offset(i), wave.size(i));
        auto computed = unipar::par(spans).isolated<&digest_shared>().collect();
        for (std::size_t i = 0; i < computed.size(); ++i) {
            if (computed[i]) outputs[i] = computed[i].value();
            else check(computed[i].error().kind == unipar::fault_kind::worker_crashed);
        }
    } else {
        check(which == engine::fork_pipe);
        blocking_workers(threads, [&](std::size_t i) {
            std::array<std::byte, largest_file> scratch;
            outputs[i] = fork_worker<std::byte>(wave.target(i), scratch, file_digest);
        });
    }
}

class ingest_window {
public:
    explicit ingest_window(std::size_t capacity) : capacity_(capacity) {}

    bool acquire(std::size_t index) {
        std::unique_lock lock(mutex_);
        if (index - consumed_ == capacity_) ++stalls_;
        changed_.wait(lock, [&] { return failure_ || index - consumed_ < capacity_; });
        if (failure_) return false;
        peak_ = std::max(peak_, 1 + index - consumed_);
        return true;
    }

    void publish() {
        {
            std::lock_guard lock(mutex_);
            ++published_;
        }
        changed_.notify_one();
    }

    bool await_wave(std::size_t index) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return failure_ || index < published_; });
        return !failure_;
    }

    void consume() {
        {
            std::lock_guard lock(mutex_);
            ++consumed_;
        }
        changed_.notify_one();
    }

    void abort(std::exception_ptr error) {
        {
            std::lock_guard lock(mutex_);
            if (!failure_) failure_ = error;
        }
        changed_.notify_all();
    }

    void rethrow_failure() const { if (failure_) std::rethrow_exception(failure_); }
    std::size_t stalls() const noexcept { return stalls_; }
    std::size_t peak() const noexcept { return peak_; }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    const std::size_t capacity_;
    std::exception_ptr failure_;
    std::size_t published_ = 0;
    std::size_t consumed_ = 0;
    std::size_t stalls_ = 0;
    std::size_t peak_ = 0;
};

measurement isolated_ingest(engine which, unsigned threads) {
    ingest_work work;
    auto make_slot = [] { return unipar::shm_buffer<std::byte>::create(wave_files * largest_file).value(); };
    std::array buffers{make_slot(), make_slot()};
    auto select = [&](std::size_t wave) -> ingest_wave {
        return {work, buffers[wave % buffers.size()], wave * wave_files};
    };
    std::array<std::optional<std::uint64_t>, ingest_files> outputs;
    std::array<clock_type::time_point, ingest_waves> admitted;
    std::vector<double> latency;
    latency.reserve(ingest_waves);
    ingest_window window(buffers.size());
    if (which == engine::unipar) (void)unipar::io::backend();
    const auto start = clock_type::now();
    std::jthread producer([&] {
        try {
            for (std::size_t wave = 0; wave < ingest_waves && window.acquire(wave); ++wave) {
                admitted[wave] = clock_type::now();
                read_wave(which, threads, select(wave));
                window.publish();
            }
        } catch (...) {
            window.abort(std::current_exception());
        }
    });
    try {
        for (std::size_t wave = 0; wave < ingest_waves && window.await_wave(wave); ++wave) {
            auto slice = std::span(outputs).subspan(wave * wave_files, wave_files);
            digest_wave(which, threads, select(wave), std::span<std::optional<std::uint64_t>, wave_files>(slice));
            latency.push_back(nanoseconds(admitted[wave]) / 1e6);
            window.consume();
        }
    } catch (...) {
        window.abort(std::current_exception());
    }
    producer.join();
    window.rethrow_failure();
    const auto elapsed = nanoseconds(start);
    std::size_t succeeded = 0;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (crash_file(i)) check(!outputs[i].has_value());
        else {
            check(outputs[i] && *outputs[i] == work.expected[i]);
            ++succeeded;
        }
    }
    check(window.peak() > 0 && window.peak() <= buffers.size());
    return {elapsed / 1e6, percentile(std::move(latency), .95), succeeded, ingest_waves,
            window.stalls(), window.peak()};
}

} // namespace

measurement run_scenario(int workload, engine which, unsigned threads,
                         tf::Executor* taskflow, std_coro::runtime* coro_rt) {
    switch (workload) {
        case 8: return group_top(which, taskflow, coro_rt);
        case 9: return fragmented_rpc(which, threads, coro_rt);
        case 10: return isolated_ingest(which, threads);
        default: std::abort();
    }
}
