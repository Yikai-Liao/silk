#include <silk/silk.hpp>

#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string_view>

using namespace std::chrono_literals;

#define CHECK(expression) do { \
    if (!(expression)) { \
        std::cerr << __FILE__ << ':' << __LINE__ << " check failed: " #expression "\n"; \
        std::abort(); \
    } \
} while (false)

template<class T> concept boolean_testable = requires(T value) { static_cast<bool>(value); };
static_assert(boolean_testable<silk::result<>>);
static_assert(!boolean_testable<silk::error>);
static_assert(!silk::shm_safe<int*>);
static_assert(!silk::shm_safe<int&>);
static_assert(!silk::shm_safe<std::span<int>>);
static_assert(!silk::shm_safe<std::string_view>);
static_assert(silk::shm_safe<silk::shm_span<float>>);

class sockets {
public:
    std::array<silk::native_handle, 2> fd{};

    sockets() {
#if defined(_WIN32)
        auto listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(listener != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        CHECK(::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        CHECK(::listen(listener, 1) == 0);
        int len = sizeof(addr);
        CHECK(::getsockname(listener, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        fd[0] = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
        CHECK(fd[0] != INVALID_SOCKET);
        CHECK(::connect(fd[0], reinterpret_cast<sockaddr*>(&addr), len) == 0);
        fd[1] = ::accept(listener, nullptr, nullptr);
        CHECK(fd[1] != INVALID_SOCKET);
        ::closesocket(listener);
#else
        CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fd.data()) == 0);
        for (auto socket : fd) CHECK(::fcntl(socket, F_SETFD, FD_CLOEXEC) == 0);
#endif
    }

    ~sockets() {
        for (auto socket : fd) {
#if defined(_WIN32)
            ::closesocket(socket);
#else
            ::close(socket);
#endif
        }
    }

    void send_byte() const {
        const auto marker = char{5};
        CHECK(::send(fd[1], &marker, 1, 0) == 1);
    }
};

void synchronous() {
    std::vector<float> values(100003);
    for (std::size_t i = 0; i < values.size(); ++i) values[i] = static_cast<float>(i % 7);
    const auto square = [](float value) { return value * value; };
    const auto above = [](float value) { return value > 1.0f; };
    auto plain = std::accumulate(values.begin(), values.end(), 0.0f);
    float expected = 0;
    for (const auto value : values) if (above(square(value))) expected += square(value);
    using a = decltype(silk::par(values).map(square).filter(above));
    using b = decltype(values | silk::par | silk::map(square) | silk::filter(above));
    static_assert(std::same_as<a, b>);
    static_assert(!a::is_suspending);
    CHECK(silk::par(values).sum() == plain);
    CHECK((values | silk::par | silk::sum()) == plain);
    CHECK(silk::par(values).map(square).filter(above).sum() == expected);
    CHECK((values | silk::par | silk::map(square) | silk::filter(above) | silk::sum()) == expected);
    CHECK(silk::par(values).map(silk::square).filter(silk::greater_than(1.0f)).sum() == expected);
    CHECK((values | silk::par | silk::map(silk::square) | silk::filter(silk::greater_than(1.0f)) |
           silk::sum()) == expected);
    CHECK(silk::dot<float>(values, values) == silk::par(values).map(square).sum());
    CHECK((values | std::views::take(15) | silk::par | silk::count()) == 15);
    CHECK((values | silk::par | silk::map(square) | std::views::take(5) | silk::par | silk::sum()) == 30);
    CHECK((values | silk::par | silk::map(square) | silk::reduce(0.0f, std::plus<>{})) ==
          silk::par(values).map(square).sum());
    const std::array small{1, 2, 3};
    CHECK(silk::par(small).map([](int x) { return x + 1; }).collect() == (std::vector{2, 3, 4}));
    std::atomic<int> sum{0};
    values | silk::par | silk::for_each([&](float x) { sum += static_cast<int>(x); });
    CHECK(sum == static_cast<int>(plain));
    std::vector<std::string> strings(8193);
    for (std::size_t i = 0; i < strings.size(); ++i) strings[i] = static_cast<char>('a' + i % 26);
    const auto ordered = std::accumulate(strings.begin(), strings.end(), std::string{});
    CHECK(silk::par(strings).sum() == ordered);
}

silk::flow<unsigned> async_plus_one(unsigned value) {
    co_await silk::io::sleep_for(1ms);
    co_return value + 1;
}

silk::flow<unsigned> async_packet_size(std::span<const std::byte> packet) {
    co_await silk::io::sleep_for(1ms);
    CHECK(packet[0] == std::byte{5});
    co_return static_cast<unsigned>(packet.size());
}

void asynchronous() {
    std::array<sockets, 24> pairs;
    std::array<silk::native_handle, pairs.size()> fds{};
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        pairs[i].send_byte();
        fds[i] = pairs[i].fd[0];
    }
    auto parse = [](std::span<const std::byte> buf) {
        CHECK(buf.size() == 1);
        return std::to_integer<unsigned>(buf.front());
    };
    auto bytes = silk::par(fds).read(4096).timeout(1s).map(parse)
        .filter([](unsigned value) { return value > 0; }).sum();
    CHECK(bytes && bytes.value() == 120);
    for (std::size_t i = 1; i < pairs.size(); ++i) pairs[i].send_byte();
    auto ignored = fds | silk::par | silk::read(1) | silk::timeout(150ms) |
        silk::map(parse) | silk::ignore_errors() | silk::sum();
    CHECK(ignored == 115);
    auto failure = silk::par(fds).read(1).timeout(2ms).count();
    CHECK(!failure && failure.error().kind == silk::fault_kind::timed_out);

    std::array<std::byte, 1> bytes_in{};
    pairs[0].send_byte();
    auto [read, answer] = silk::all(silk::io::read_exact(fds[0], bytes_in).timeout(1s), [] { return 42; });
    CHECK(read && read.value() == 1 && answer == 42);

    const std::array<unsigned, 5> inputs{1, 2, 3, 4, 5};
    using custom_ast = decltype(silk::par(inputs).map(async_plus_one));
    static_assert(custom_ast::is_suspending);
    auto replies = inputs | silk::par | silk::map(async_plus_one) | silk::map(async_plus_one) |
        silk::filter([](unsigned value) { return value % 2 != 0; }) | silk::collect();
    CHECK(replies && replies.value() == (std::vector<unsigned>{3, 5, 7}));
    for (auto& pair : pairs) pair.send_byte();
    auto custom_reads = silk::par(fds).read(32).map(async_packet_size).timeout(1s).sum();
    CHECK(custom_reads && custom_reads.value() == fds.size());
}

struct guard {
    std::vector<int>& trace;
    int id;
    ~guard() { trace.push_back(id); }
};

silk::flow<> inner_error(std::vector<int>& trace) {
    guard first{trace, 1};
    guard second{trace, 2};
    co_await silk::fail(silk::error{silk::fault_kind::io_error, 412});
    CHECK(false);
}

silk::flow<> outer_error(std::vector<int>& trace) {
    guard first{trace, 3};
    co_await inner_error(trace);
    CHECK(false);
}

silk::flow<> catch_error(std::vector<int>& trace) {
    auto observed = co_await silk::attempt(outer_error(trace));
    CHECK(!observed && observed.error().native_code == 412);
    trace.push_back(4);
}

silk::flow<> cancel_stack(silk::native_handle fd) {
    std::array<std::byte, 128> buffer{};
    const auto pending = co_await silk::attempt(silk::io::read(fd, buffer) | silk::timeout(3ms));
    CHECK(!pending && pending.error().kind == silk::fault_kind::timed_out);
}

silk::flow<> joined_deadline() {
    auto [timer, value] = co_await silk::co::all(silk::io::sleep_for(2s), [] { return 7; });
    CHECK(!timer && timer.error().kind == silk::fault_kind::timed_out);
    CHECK(value == 7);
}

silk::flow<> compact_timer(bool expire, std::atomic<unsigned>& reached) {
    const auto answer = co_await silk::co::compute([]() noexcept { return 42; });
    CHECK(answer == 42);
    co_await silk::co::sleep_for(expire ? 500ms : 1ms);
    reached.fetch_add(1, std::memory_order_relaxed);
}

silk::flow<> send_in_two_parts(silk::native_handle socket, std::span<std::byte> data) {
    (void)co_await silk::io::write_all(socket, data.first(1));
    co_await silk::co::sleep_for(5ms);
    (void)co_await silk::io::write_all(socket, data.last(1));
    (void)co_await silk::io::read_exact(socket, data);
}

void batched_paths() {
    std::atomic<unsigned> reached{0};
    auto task = [&](std::size_t i) {
        auto flow = compact_timer(i == 4, reached);
        return std::move(flow).timeout(i == 4 ? 30ms : 500ms);
    };
    auto outcome = silk::run(silk::detail::lanes(task, 8, 2));
    CHECK(!outcome && outcome.error().kind == silk::fault_kind::timed_out);
    CHECK(reached.load() == 7);

    sockets pair;
    pair.send_byte();
    std::array<std::byte, 1> input{};
    auto bytes = silk::run(silk::io::read_exact(silk::io::socket_ref{pair.fd[0]}, input).timeout(1s));
    CHECK(bytes && bytes.value() == 1 && input.front() == std::byte{5});

    std::array server_data{std::byte{0}, std::byte{0}};
    std::array client_data{std::byte{9}, std::byte{13}};
    auto [echo, received] = silk::all(
        silk::io::read_then_write({pair.fd[0]}, server_data, server_data).timeout(1s),
        silk::io::write_then_read({pair.fd[1]}, client_data, client_data).timeout(1s));
    CHECK(echo && received && client_data[0] == std::byte{9} && client_data[1] == std::byte{13});

    auto [assembled, returned] = silk::all(
        silk::io::read_then_write({pair.fd[0]}, server_data, server_data).timeout(1s),
        send_in_two_parts(pair.fd[1], client_data).timeout(1s));
    CHECK(assembled && returned && server_data == client_data);

    auto send_only = silk::run(silk::io::write_then_read({pair.fd[1]}, client_data, client_data).timeout(3ms));
    CHECK(!send_only && send_only.error().kind == silk::fault_kind::timed_out);
    CHECK(silk::run(silk::io::read_exact(pair.fd[0], server_data).timeout(1s)).value() == 2);
}

#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
struct fragile_value {
    int remaining;

    explicit fragile_value(int moves) : remaining(moves) {}
    fragile_value(fragile_value&& other) : remaining(other.remaining - 1) {
        if (remaining == 0) throw std::runtime_error("result move");
    }
};

silk::flow<fragile_value> fragile(int moves) {
    co_return fragile_value(moves);
}

void exception_boundaries() {
    for (int moves : {2, 3, 4}) {
        auto outcome = silk::run(fragile(moves));
        CHECK(!outcome && outcome.error().kind == silk::fault_kind::exception);
    }
    auto [child] = silk::all(fragile(2));
    CHECK(!child && child.error().kind == silk::fault_kind::exception);

    sockets pair;
    pair.send_byte();
    const auto items = std::array{0, 1};
    auto collected = silk::par(items).map([&](int index) -> silk::native_handle {
        if (index == 0) throw std::runtime_error("descriptor");
        return pair.fd[0];
    }).read(1).timeout(50ms).ignore_errors().count();
    CHECK(collected == 1);
}
#endif

void protocols() {
    CHECK(silk::run(joined_deadline().timeout(20ms)));
    std::vector<int> trace;
    CHECK(silk::run(catch_error(trace)));
    CHECK(trace == (std::vector{2, 1, 3, 4}));
    sockets pair;
    for (int i = 0; i < 48; ++i) {
        CHECK(silk::run(cancel_stack(pair.fd[0])));
        pair.send_byte();
        std::array<std::byte, 1> value{};
        auto read = silk::run(silk::io::read_exact(pair.fd[0], value).timeout(1s));
        CHECK(read && value[0] == std::byte{5});
    }
    auto failing = [](silk::native_handle fd) -> silk::flow<> {
        std::array<std::byte, 1> storage{};
        const auto received = co_await silk::io::read(fd, storage);
        (void)received;
        CHECK(false);
    };
    auto bad = silk::run(failing(static_cast<silk::native_handle>(-1)));
    CHECK(!bad && bad.error().kind == silk::fault_kind::io_error);
}

struct callback_ctx {
    std::atomic<unsigned> entered{0};
};
silk::flow<int> callback_protocol(callback_ctx* owner) {
    while (owner->entered.load() != 8) co_await silk::io::sleep_for(1ms);
    co_return 7;
}

extern "C" int opaque_callback(void* raw) {
    auto* ctx = static_cast<callback_ctx*>(raw);
    ++ctx->entered;
    return silk::run(callback_protocol(ctx)).value();
}

void reentrant() {
    callback_ctx ctx;
    int (*callback)(void*) = &opaque_callback;
    auto call = [&] { return callback(&ctx); };
    auto [a, b, c, d, e, f, g, h] = silk::all(call, call, call, call, call, call, call, call);
    CHECK(a + b + c + d + e + f + g + h == 56);
}

silk::flow<> wait_on_shard(std::atomic<unsigned>& entered, std::size_t index) {
    while (entered.load(std::memory_order_acquire) < 2) co_await silk::co::sleep_for(1ms);
    auto timers = [index](std::size_t lane) -> silk::flow<> {
        if (lane == index) co_await silk::co::sleep_for(index == 0 ? 5ms : 40ms);
    };
    co_await silk::detail::lanes(timers, 2, 1);
}

silk::flow<> pin_shard(std::atomic<unsigned>& entered, std::size_t index) {
    CHECK(silk::detail::executor::current_worker() == index);
    entered.fetch_add(1, std::memory_order_release);
    CHECK(silk::run(wait_on_shard(entered, index)));
    co_return;
}

void independent_pins(unsigned threads) {
    if (threads < 2) return;
    for (int i = 0; i < 6; ++i) {
        std::atomic<unsigned> entered{0};
        auto create = [&](std::size_t index) { return pin_shard(entered, index); };
        CHECK(silk::run(silk::detail::lanes(create, 2, 1)));
    }
}

extern "C" int unsafe_kernel(silk::shm_span<const int> shard) {
    auto values = shard.local();
    if (values[0] < 0) {
        std::signal(SIGSEGV, SIG_DFL);
        std::raise(SIGSEGV);
    }
    return std::accumulate(values.begin(), values.end(), 0);
}
SILK_ISOLATED_KERNEL(unsafe_kernel);

void isolation() {
    auto allocated = silk::shm_buffer<int>::create(5);
    CHECK(allocated);
    auto data = std::move(allocated).value();
    auto* values = data.local().data();
    values[0] = 1;
    values[1] = -1;
    values[2] = 3;
    values[3] = -2;
    values[4] = 9;
    std::array<silk::shm_span<const int>, 5> shards;
    for (std::size_t i = 0; i < shards.size(); ++i) shards[i] = data.span().as_const().subspan(i, 1);
    auto output = shards | silk::par | silk::isolated<&unsafe_kernel>() | silk::collect();
    CHECK(output.size() == 5 && output[0].value() == 1);
    CHECK(!output[1] && output[1].error().kind == silk::fault_kind::worker_crashed);
    CHECK(output[2].value() == 3);
    CHECK(!output[3] && output[3].error().kind == silk::fault_kind::worker_crashed);
    CHECK(output[4].value() == 9);
    auto again = silk::par(shards | std::views::drop(4)).isolated<&unsafe_kernel>().collect();
    CHECK(again[0].value() == 9);
    auto reenter = shards | std::views::transform([&](auto shard) {
        auto inside = silk::par(shards | std::views::take(1)).isolated<&unsafe_kernel>().collect();
        CHECK(inside.front().value() == 1);
        return shard;
    });
    auto composed = silk::par(reenter).isolated<&unsafe_kernel>().collect();
    CHECK(!composed[1] && composed.back().value() == 9);
}

silk::flow<int> recurse(int n) {
    if (n == 0) co_return 0;
    const auto next = co_await recurse(n - 1);
    co_return next + 1;
}

int main(int argc, char** argv) {
    if (const auto child = silk::worker_main(argc, argv)) return *child;
#if defined(_WIN32)
    WSADATA sockets_api{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &sockets_api) == 0);
#endif
    const auto nthreads = argc > 1 ? static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10)) : 1;
    silk::configure({.num_threads = nthreads, .min_grain = 4096, .max_concurrency = 8});
    synchronous();
    asynchronous();
    protocols();
    batched_paths();
    reentrant();
    independent_pins(nthreads);
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    exception_boundaries();
#endif
    isolation();
    CHECK(silk::run(recurse(1024)).value() == 1024);
    std::cout << "PASS test_all backend=" << silk::io::backend()
        << " workers=" << nthreads << " hwy=" << hwy::TargetName(HWY_TARGET) << '\n';
#if defined(_WIN32)
    WSACleanup();
#endif
}
