#pragma once

#include "detail/simd.hpp"
#include "process.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <iterator>
#include <ranges>
#include <tuple>
#include <vector>

namespace silk {

// A single read's buffer owns its bytes, including when collected directly.
class byte_buffer {
    std::unique_ptr<std::byte[]> bytes_;
    std::size_t size_;

public:
    explicit byte_buffer(std::size_t capacity)
        : bytes_(std::make_unique_for_overwrite<std::byte[]>(capacity)), size_(capacity) {}
    std::size_t size() const noexcept { return size_; }
    std::byte* data() const noexcept { return bytes_.get(); }
    std::span<std::byte> writable() noexcept { return {data(), size_}; }
    void truncate(std::size_t count) noexcept { size_ = count; }
    operator std::span<const std::byte>() const noexcept { return {data(), size_}; }
};

namespace detail {

struct sync_stage { static constexpr bool is_suspending = false; };
struct map_tag : sync_stage {};
struct filter_tag : sync_stage {};
template<class Fn> struct map_stage : map_tag { Fn fn; };
template<class Fn> struct filter_stage : filter_tag { Fn fn; };
template<class Fn> struct async_map_stage {
    static constexpr bool is_suspending = true;
    Fn fn;
};
template<class S> inline constexpr bool is_async_map = false;
template<class Fn> inline constexpr bool is_async_map<async_map_stage<Fn>> = true;

template<class S, class T> inline constexpr bool vector_stage = false;
template<class Fn, class T> inline constexpr bool vector_stage<map_stage<Fn>, T> = vector_map<Fn>;
template<class Fn, class T> inline constexpr bool vector_stage<filter_stage<Fn>, T> = vector_filter<Fn, T>;
struct read_stage {
    static constexpr bool is_suspending = true;
    std::size_t bytes;
};
struct skip_errors_stage : sync_stage {};
struct timeout_stage : sync_stage { clock::duration budget; };

template<auto Fn>
struct isolated_stage : sync_stage {
    static constexpr auto kernel = Fn;
};
template<class> inline constexpr bool is_isolated = false;
template<auto Fn> inline constexpr bool is_isolated<isolated_stage<Fn>> = true;

template<class Stage, class Input> struct project { using type = Input; };
template<class Fn, class Input>
struct project<map_stage<Fn>, Input> { using type = std::invoke_result_t<const Fn&, Input>; };
template<class Fn, class Input>
struct project<async_map_stage<Fn>, Input> {
    using type = typename std::invoke_result_t<const Fn&, Input>::value_type;
    static_assert(!std::is_void_v<type>, "an asynchronous map must produce an element");
};
template<class Input>
struct project<read_stage, Input> { using type = byte_buffer; };
template<auto Fn, class Input>
struct project<isolated_stage<Fn>, Input> {
    using type = result<typename kernel_layout<Fn>::output>;
};
template<class Input, class... Stage> struct projection { using type = Input; };
template<class Input, class First, class... Rest>
struct projection<Input, First, Rest...> : projection<
    typename project<First, Input>::type, Rest...> {};

template<class Input, class Tuple, std::size_t Index>
struct prefix_projection;
template<class Input, class... S>
struct prefix_projection<Input, std::tuple<S...>, 0> { using type = Input; };
template<class Input, class First, class... Rest, std::size_t Index> requires (Index > 0)
struct prefix_projection<Input, std::tuple<First, Rest...>, Index>
    : prefix_projection<typename project<First, Input>::type, std::tuple<Rest...>, Index - 1> {};

template<class T>
struct pipe_item {
    using storage = std::conditional_t<std::is_lvalue_reference_v<T>, T, std::remove_reference_t<T>>;
    storage value;
    decltype(auto) consume() { return std::forward<T>(value); }
};

template<class T>
auto hold_item(T&& value) {
    return pipe_item<T>{std::forward<T>(value)};
}

template<class Work>
void for_ranges(executor* pool, std::size_t first, std::size_t last,
                std::size_t grain, const Work& work, bool force_split = false) {
    if (pool && !force_split) {
        while (last - first > grain && !pool->has_idle_worker()) {
            work(first, first + grain);
            first += grain;
            executor::heartbeat();
        }
    }
    if (!pool || last - first <= grain) {
        work(first, last);
        if (pool) executor::heartbeat();
        return;
    }
    const auto middle = first + (last - first) / 2;
    pool->fork_join(
        [&] { for_ranges(pool, first, middle, grain, work); },
        [&] { for_ranges(pool, middle, last, grain, work); });
}

template<class T, class Work>
T sum_workers(executor& pool, std::size_t first, std::size_t last, const Work& work) {
    if (last - first == 1) return work(first);
    const auto middle = first + (last - first) / 2;
    T left{};
    T right{};
    pool.fork_join(
        [&] { left = sum_workers<T>(pool, first, middle, work); },
        [&] { right = sum_workers<T>(pool, middle, last, work); });
    return std::move(left) + std::move(right);
}

template<class T, class Work>
T sum_ranges(executor* pool, std::size_t n, std::size_t grain, const Work& work) {
    if (!pool) return work(std::size_t(0), n);
    const auto workers = std::min<std::size_t>(pool->size(), 1 + (n - 1) / grain);
    std::atomic<std::size_t> next{0};
    return sum_workers<T>(*pool, 0, workers, [&](std::size_t) {
        T result{};
        for (;;) {
            const auto tile = next.fetch_add(1, std::memory_order_relaxed);
            if (tile > (n - 1) / grain) break;
            const auto first = tile * grain;
            result = std::move(result) + work(first, first + std::min(grain, n - first));
            executor::heartbeat();
        }
        return result;
    });
}

template<class T, class Work>
T sum_contiguous(executor* pool, std::size_t n, std::size_t grain, const Work& work) {
    if (!pool) return work(std::size_t(0), n);
    const auto workers = std::min<std::size_t>(pool->size(), 1 + (n - 1) / grain);
    const auto width = n / workers;
    const auto remainder = n % workers;
    return sum_workers<T>(*pool, 0, workers, [&](std::size_t index) {
        const auto first = index * width + std::min(index, remainder);
        auto result = work(first, first + width + (index < remainder));
        executor::heartbeat();
        return result;
    });
}

inline std::size_t grain_size() noexcept { return default_grain; }

inline executor* pool_for(std::size_t n, std::size_t grain) {
    if (n <= grain) return nullptr;
    auto& pool = executor::get();
    return pool.size() > 1 ? &pool : nullptr;
}

struct lane_completion : flow_terminal {
    std::atomic<std::size_t> remaining;
    std::coroutine_handle<> parent;
    std::mutex mutex;
    std::optional<error> failure;

    explicit lane_completion(std::size_t count) noexcept : flow_terminal{&complete}, remaining(count) {}

    static std::coroutine_handle<> complete(flow_terminal& terminal, flow_state& state) noexcept {
        auto& group = static_cast<lane_completion&>(terminal);
        const auto error = state.failure;
        auto root = std::coroutine_handle<flow_promise<void>>::from_promise(
            static_cast<flow_promise<void>&>(state));
        root.destroy();
        if (error) {
            std::lock_guard lock(group.mutex);
            if (!group.failure) group.failure = *error;
        }
        if (group.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) return group.parent;
        return std::noop_coroutine();
    }
};

template<class Fn>
struct start_lanes {
    Fn& fn;
    std::size_t count;
    lane_completion& completion;
    std::size_t affinity_group;

    bool await_ready() const noexcept { return count == 0; }

    void await_suspend(std::coroutine_handle<> parent) {
        const auto group = affinity_group;
        auto& sink = completion;
        auto& pool = executor::get();
        // Allocate before handing any frame to workers. A failed allocation
        // leaves all already-created tasks owned here.
        std::vector<flow<>> tasks;
        tasks.reserve(count);
        for (std::size_t i = 0; i < count; ++i) tasks.push_back(fn(i));
        sink.parent = parent;
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            const auto handle = flow_start::attach(std::move(tasks[i]), sink);
            if (group) pool.post_on(static_cast<unsigned>((i / group) % pool.size()), handle);
            else pool.post(handle);
        }
    }

    void await_resume() const noexcept {}
};

template<class Fn>
flow<> lanes(Fn& fn, std::size_t count, std::size_t affinity_group = 0) {
    lane_completion completion(count);
    co_await start_lanes<Fn>{fn, count, completion, affinity_group};
    if (completion.failure) co_await fail(*completion.failure);
}

template<class R>
concept indexed = std::ranges::random_access_range<R> && std::ranges::sized_range<R>;

} // namespace detail

// A lazy expression owning its stages and owning or borrowing the source view.
// Dotted methods and adaptor objects construct the same specialization.
template<class R, class... Stages>
class pipe_chain {
    R range_;
    std::tuple<Stages...> stages_;

    template<class, class...> friend class pipe_chain;

    static constexpr std::size_t end = sizeof...(Stages);
    static constexpr std::size_t reads = (std::size_t{0} + ... +
                                         std::size_t(std::same_as<Stages, detail::read_stage>));
    static constexpr bool has_async_map = (detail::is_async_map<Stages> || ...);
    static constexpr std::size_t isolated_stages = (std::size_t{0} + ... +
                                                    std::size_t(detail::is_isolated<Stages>));
    static constexpr bool suspends = (Stages::is_suspending || ...);
    static constexpr bool ignores_errors = (std::same_as<Stages, detail::skip_errors_stage> || ...);
    using input_type = std::ranges::range_reference_t<R>;
    using output = typename detail::projection<input_type, Stages...>::type;
    using element = std::remove_cvref_t<output>;

    template<class Tag, std::size_t... I>
    static consteval std::size_t index_of(std::index_sequence<I...>) {
        std::size_t index = end;
        ((std::same_as<Stages, Tag> ? static_cast<void>(index = I) : void()), ...);
        return index;
    }

    static constexpr std::size_t read_index = index_of<detail::read_stage>(std::index_sequence_for<Stages...>{});

    static_assert(reads <= 1);
    static_assert(isolated_stages <= 1 && !(suspends && isolated_stages));

    template<class Stage>
    auto append(Stage stage) && {
        return pipe_chain<R, Stages..., Stage>(
            std::move(range_), std::tuple_cat(std::move(stages_), std::tuple{std::move(stage)}));
    }

    template<std::size_t I, std::size_t Stop, class V, class Emit>
    void apply(V&& value, const Emit& emit, std::size_t index) const {
        if constexpr (I == Stop) {
            std::invoke(emit, std::forward<V>(value));
        } else {
            const auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                apply<I + 1, Stop>(std::invoke(stage.fn, std::forward<V>(value)), emit, index);
            } else if constexpr (std::derived_from<S, detail::filter_tag>) {
                if (std::invoke(stage.fn, value)) apply<I + 1, Stop>(std::forward<V>(value), emit, index);
            } else if constexpr (detail::is_isolated<S>) {
                auto outcome = detail::isolated_pool<S::kernel>::instance().run(index, value);
                apply<I + 1, Stop>(std::move(outcome), emit, index);
            } else {
                apply<I + 1, Stop>(std::forward<V>(value), emit, index);
            }
        }
    }

    template<class Emit>
    void scan(const Emit& emit) {
        std::size_t index = 0;
        for (auto&& value : range_) {
            apply<0, end>(std::forward<decltype(value)>(value), emit, index++);
        }
    }

    template<class Emit>
    void scan_indexed(std::size_t first, std::size_t last, const Emit& emit) {
        auto start = std::ranges::begin(range_);
        for (auto i = first; i < last; ++i) {
            apply<0, end>(start[static_cast<std::ranges::range_difference_t<R>>(i)], emit, i);
        }
    }

    template<class Acc, class Modify>
    auto total(Acc initial, const Modify& modify) {
        if constexpr (suspends) {
            const auto count = size();
            const auto active = std::min(count, detail::default_window);
            auto terms = std::make_unique<Acc[]>(active);
            auto failure = async_scan(0, count, active,
                [&](std::size_t lane, std::size_t, auto&& value) {
                    std::invoke(modify, terms[lane], std::forward<decltype(value)>(value));
                });
            for (std::size_t i = 0; i < active; ++i) initial = std::move(initial) + std::move(terms[i]);
            return async_result(std::move(initial), failure);
        } else if constexpr (detail::indexed<R>) {
            const auto count = size();
            const auto grain = detail::grain_size();
            auto* pool = detail::pool_for(count, grain);
            return detail::sum_ranges<Acc>(pool, count, grain, [&](auto first, auto last) {
                Acc part{};
                scan_indexed(first, last, [&](auto&& value) {
                    std::invoke(modify, part, std::forward<decltype(value)>(value));
                });
                return part;
            });
        } else {
            scan([&](auto&& value) {
                std::invoke(modify, initial, std::forward<decltype(value)>(value));
            });
            return initial;
        }
    }

    detail::clock::duration budget() const noexcept {
        auto budget = detail::clock::duration::max();
        std::apply([&](const auto&... stage) {
            ([&] {
                if constexpr (std::same_as<std::remove_cvref_t<decltype(stage)>, detail::timeout_stage>) {
                    budget = std::min(budget, stage.budget);
                }
            }(), ...);
        }, stages_);
        return budget;
    }

    std::size_t size() {
        static_assert(detail::indexed<R>, "async and isolated pipelines require a sized random access range");
        return static_cast<std::size_t>(std::ranges::size(range_));
    }

    template<std::size_t First>
    static consteval std::size_t next_suspending() {
        constexpr std::array flags{Stages::is_suspending...};
        for (auto i = First; i < end; ++i) if (flags[i]) return i;
        return end;
    }

    template<std::size_t First, class Item, class Emit>
    flow<> async_apply(Item item, const Emit& emit, std::size_t index,
                       detail::clock::duration wait) const {
        constexpr auto stop = next_suspending<First>();
        if constexpr (stop == end) {
            apply<First, end>(item.consume(), emit, index);
        } else if constexpr (stop == read_index) {
            std::optional<native_handle> fd;
            apply<First, stop>(item.consume(),
                [&](auto&& value) { fd.emplace(static_cast<native_handle>(value)); }, index);
            if (fd) {
                byte_buffer buffer(std::get<stop>(stages_).bytes);
                const auto count = co_await io::read(*fd, buffer.writable()).timeout(wait);
                buffer.truncate(count);
                co_await async_apply<stop + 1>(detail::hold_item(std::move(buffer)), emit, index, wait);
            }
        } else {
            using projected = typename detail::prefix_projection<input_type,
                std::tuple<Stages...>, stop>::type;
            std::optional<detail::pipe_item<projected>> input;
            apply<First, stop>(item.consume(), [&](auto&& value) {
                input.emplace(detail::pipe_item<projected>{std::forward<decltype(value)>(value)});
            }, index);
            if (input) {
                auto mapped = co_await std::invoke(std::get<stop>(stages_).fn, input->consume()).timeout(wait);
                co_await async_apply<stop + 1>(detail::hold_item(std::move(mapped)), emit, index, wait);
            }
        }
        co_return;
    }

    template<class Emit>
    std::optional<error> async_scan(std::size_t first, std::size_t count, std::size_t active,
                                    const Emit& emit) {
        if (!active) return std::nullopt;
        struct failure {
            std::size_t index;
            error value;
        };
        std::atomic<std::size_t> next{0};
        std::mutex failure_mutex;
        std::optional<failure> earliest;
        auto start = std::ranges::begin(range_);
        const auto wait = budget();
        auto lane = [&](std::size_t lane_index) -> flow<> {
            for (;;) {
                const auto offset = next.fetch_add(1, std::memory_order_relaxed);
                if (offset >= count) break;
                const auto i = first + offset;
                const auto position = static_cast<std::ranges::range_difference_t<R>>(i);
                auto forward = [&](auto&& value) {
                    std::invoke(emit, lane_index, i, std::forward<decltype(value)>(value));
                };
                std::optional<error> failure_for_item;
                if constexpr (has_async_map) {
                    auto outcome = co_await attempt(async_apply<0>(
                        detail::hold_item(start[position]), forward, i, wait));
                    if (!outcome) failure_for_item = outcome.error();
                } else {
                    std::optional<native_handle> fd;
                    apply<0, read_index>(start[position],
                        [&](auto&& value) { fd.emplace(static_cast<native_handle>(value)); }, i);
                    if (!fd) continue;
                    byte_buffer buffer(std::get<read_index>(stages_).bytes);
                    auto outcome = co_await attempt(io::read(*fd, buffer.writable()).timeout(wait));
                    if (outcome) {
                        buffer.truncate(outcome.value());
                        apply<read_index + 1, end>(std::move(buffer), forward, i);
                    } else {
                        failure_for_item = outcome.error();
                    }
                }
                if constexpr (!ignores_errors) {
                    if (failure_for_item) {
                        std::lock_guard lock(failure_mutex);
                        if (!earliest || i < earliest->index) earliest = failure{i, *failure_for_item};
                    }
                }
            }
        };
        auto outcome = run(detail::lanes(lane, active));
        if (!outcome) return outcome.error();
        if (earliest) return earliest->value;
        return std::nullopt;
    }

    template<class T>
    static auto async_result(T value, std::optional<error> failure) {
        if constexpr (ignores_errors) return value;
        else {
            if (failure) return result<T>(*failure);
            return result<T>::success(std::move(value));
        }
    }

    template<std::size_t I, class D, class V, class Mask>
    HWY_ATTR auto vector_apply(D d, V value, Mask live) const {
        if constexpr (I == end) {
            return detail::hn::IfThenElseZero(live, value);
        } else {
            const auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                return vector_apply<I + 1>(d, stage.fn.vector(d, value), live);
            } else {
                return vector_apply<I + 1>(d, value, detail::hn::And(live, stage.fn.vector(d, value)));
            }
        }
    }

    HWY_ATTR element vector_sum(const element* data, std::size_t n) const {
        return detail::simd_loop<element>(n,
            [this, data](auto d, auto sum, std::size_t i) HWY_ATTR {
                const auto value = detail::hn::LoadU(d, data + i);
                const auto zero = detail::hn::Zero(d);
                return detail::hn::Add(sum, vector_apply<0>(d, value, detail::hn::Eq(zero, zero)));
            },
            [this, data](std::size_t i) {
                element value{};
                apply<0, end>(data[i], [&](element x) { value = x; }, i);
                return value;
            });
    }

    template<std::size_t I, class View>
    auto make_view(View view) && {
        if constexpr (I == end) {
            return view;
        } else {
            auto& stage = std::get<I>(stages_);
            using S = std::remove_cvref_t<decltype(stage)>;
            if constexpr (std::derived_from<S, detail::map_tag>) {
                return std::move(*this).template make_view<I + 1>(
                    std::views::transform(std::move(view), std::move(stage.fn)));
            } else if constexpr (std::derived_from<S, detail::filter_tag>) {
                return std::move(*this).template make_view<I + 1>(
                    std::views::filter(std::move(view), std::move(stage.fn)));
            } else {
                return std::move(*this).template make_view<I + 1>(std::move(view));
            }
        }
    }

public:
    static constexpr bool is_suspending = suspends;

    explicit pipe_chain(R range, std::tuple<Stages...> stages = {})
        : range_(std::move(range)), stages_(std::move(stages)) {}

    template<class Fn> auto map(Fn fn) && {
        using value = std::invoke_result_t<const Fn&, output>;
        if constexpr (detail::is_flow<std::remove_cvref_t<value>>::value) {
            return std::move(*this).append(detail::async_map_stage<Fn>{std::move(fn)});
        } else {
            return std::move(*this).append(detail::map_stage<Fn>{{}, std::move(fn)});
        }
    }

    template<class Fn> auto filter(Fn fn) && {
        return std::move(*this).append(detail::filter_stage<Fn>{{}, std::move(fn)});
    }

    auto read(std::size_t bytes) && {
        return std::move(*this).append(detail::read_stage{bytes});
    }

    template<class Rep, class Period>
    auto timeout(std::chrono::duration<Rep, Period> wait) && {
        return std::move(*this).append(detail::timeout_stage{
            {}, std::chrono::duration_cast<detail::clock::duration>(wait)});
    }

    auto ignore_errors() && { return std::move(*this).append(detail::skip_errors_stage{}); }

    template<auto Fn>
    auto isolated() && {
        return std::move(*this).append(detail::isolated_stage<Fn>{});
    }

    auto as_view() && requires (!is_suspending && isolated_stages == 0) {
        return std::move(*this).template make_view<0>(std::move(range_));
    }

    [[nodiscard]] auto sum() {
        if constexpr (std::ranges::contiguous_range<R> && std::ranges::sized_range<R> &&
                      (std::same_as<element, float> || std::same_as<element, double>) &&
                      std::same_as<element, std::remove_cvref_t<input_type>> &&
                      (detail::vector_stage<Stages, element> && ...)) {
            auto* data = std::ranges::data(range_);
            const auto count = size();
            const auto grain = detail::grain_size();
            return detail::sum_contiguous<element>(detail::pool_for(count, grain), count, grain,
                [this, data](auto first, auto last) {
                    if (first == last) return element{};
                    return vector_sum(data + first, last - first);
                });
        } else {
            return total(element{}, [](auto& part, auto&& value) {
                part += std::forward<decltype(value)>(value);
            });
        }
    }

    [[nodiscard]] auto count() {
        return total(std::size_t{}, [](auto& part, auto&&) { ++part; });
    }

    template<class Acc, class Fn>
    [[nodiscard]] auto reduce(Acc initial, Fn fn) {
        auto fold = [&](auto&& value) {
            initial = std::invoke(fn, std::move(initial), std::forward<decltype(value)>(value));
        };
        if constexpr (suspends) {
            const auto n = size();
            const auto width = std::min(n, detail::default_window);
            auto entries = std::make_unique<std::optional<element>[]>(width);
            for (std::size_t first = 0; first < n; first += width) {
                const auto count = std::min(width, n - first);
                auto failure = async_scan(first, count, count,
                    [&](std::size_t, std::size_t i, auto&& value) {
                        entries[i - first].emplace(std::forward<decltype(value)>(value));
                    });
                if constexpr (!ignores_errors) {
                    if (failure) return async_result(std::move(initial), failure);
                }
                for (std::size_t i = 0; i < count; ++i) {
                    if (entries[i]) fold(std::move(*entries[i]));
                    entries[i].reset();
                }
            }
            return async_result(std::move(initial), std::nullopt);
        } else {
            scan(fold);
            return initial;
        }
    }

    [[nodiscard]] auto collect() {
        std::vector<element> output;
        if constexpr (suspends) {
            return reduce(std::move(output), [](auto values, auto&& value) {
                values.push_back(std::forward<decltype(value)>(value));
                return values;
            });
        } else if constexpr (isolated_stages != 0 && sizeof...(Stages) == 1) {
            const auto n = size();
            output.resize(n, error{fault_kind::resource_exhausted});
            if (n == 0) return output;
            using stage = std::tuple_element_t<0, std::tuple<Stages...>>;
            auto& processes = detail::isolated_pool<stage::kernel>::instance();
            const auto active = std::min(n, processes.size());
            const auto grain = std::size_t(1);
            auto start = std::ranges::begin(range_);
            detail::for_ranges(detail::pool_for(active, grain), 0, active, grain, [&](auto first, auto last) {
                for (auto lane = first; lane < last; ++lane) {
                    processes.run_batch(lane, n,
                        [&](std::size_t i) -> decltype(auto) {
                            return start[static_cast<std::ranges::range_difference_t<R>>(i)];
                        },
                        [&](std::size_t i, element value) { output[i] = std::move(value); });
                }
            }, true);
            return output;
        } else {
            if constexpr (std::ranges::sized_range<R>) output.reserve(std::ranges::size(range_));
            scan([&](auto&& value) { output.emplace_back(std::forward<decltype(value)>(value)); });
            return output;
        }
    }

    template<class Fn>
    auto for_each(Fn fn) {
        if constexpr (suspends) {
            const auto n = size();
            auto failure = async_scan(0, n, std::min(n, detail::default_window),
                [&](std::size_t, std::size_t, auto&& value) {
                    std::invoke(fn, std::forward<decltype(value)>(value));
                });
            if constexpr (!ignores_errors) {
                if (failure) return result<>(*failure);
                return result<>{};
            }
        } else if constexpr (detail::indexed<R>) {
            const auto n = size();
            const auto grain = detail::grain_size();
            detail::for_ranges(detail::pool_for(n, grain), 0, n, grain,
                [&](auto first, auto last) { scan_indexed(first, last, std::as_const(fn)); }, true);
        } else {
            scan(fn);
        }
    }
};

namespace detail {

struct par_adaptor {
    template<std::ranges::viewable_range R>
    auto operator()(R&& range) const {
        auto source = std::views::all(std::forward<R>(range));
        return pipe_chain<decltype(source)>(std::move(source));
    }

    template<std::ranges::viewable_range R>
    friend auto operator|(R&& range, par_adaptor op) { return op(std::forward<R>(range)); }
};

template<class Op>
struct pipe_adaptor {
    Op operation;

    template<class Value>
        requires std::invocable<Op, Value>
    friend decltype(auto) operator|(Value&& value, pipe_adaptor adaptor) {
        return std::invoke(std::move(adaptor.operation), std::forward<Value>(value));
    }
};

template<class Op>
pipe_adaptor(Op) -> pipe_adaptor<Op>;

} // namespace detail

inline constexpr detail::par_adaptor par{};

template<class R, class... Stages, class Adaptor>
    requires requires(pipe_chain<R, Stages...>&& chain, Adaptor&& adaptor) {
        std::invoke(std::forward<Adaptor>(adaptor), std::move(chain).as_view());
    }
auto operator|(pipe_chain<R, Stages...>&& chain, Adaptor&& adaptor) {
    return std::invoke(std::forward<Adaptor>(adaptor), std::move(chain).as_view());
}

template<class Fn> auto map(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return std::move(chain).map(std::move(fn));
    }};
}

template<class Fn> auto filter(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return std::move(chain).filter(std::move(fn));
    }};
}

inline auto read(std::size_t bytes) {
    return detail::pipe_adaptor{[bytes](auto&& chain) { return std::move(chain).read(bytes); }};
}

template<class Rep, class Period>
auto timeout(std::chrono::duration<Rep, Period> wait) {
    return detail::pipe_adaptor{[wait](auto&& operation) {
        return std::move(operation).timeout(wait);
    }};
}

inline auto ignore_errors() {
    return detail::pipe_adaptor{[](auto&& chain) { return std::move(chain).ignore_errors(); }};
}

template<auto Fn> auto isolated() {
    return detail::pipe_adaptor{[](auto&& chain) { return std::move(chain).template isolated<Fn>(); }};
}

inline auto sum() { return detail::pipe_adaptor{[](auto&& chain) { return chain.sum(); }}; }
inline auto count() { return detail::pipe_adaptor{[](auto&& chain) { return chain.count(); }}; }
inline auto collect() { return detail::pipe_adaptor{[](auto&& chain) { return chain.collect(); }}; }

template<class Acc, class Fn> auto reduce(Acc acc, Fn fn) {
    return detail::pipe_adaptor{[acc = std::move(acc), fn = std::move(fn)](auto&& chain) mutable {
        return chain.reduce(std::move(acc), std::move(fn));
    }};
}

template<class Fn> auto for_each(Fn fn) {
    return detail::pipe_adaptor{[fn = std::move(fn)](auto&& chain) mutable {
        return chain.for_each(std::move(fn));
    }};
}

template<class T> requires (std::same_as<T, float> || std::same_as<T, double>)
[[nodiscard]] T dot(std::span<const T> first, std::span<const T> second) {
    if (first.size() != second.size()) std::terminate();
    const auto n = first.size();
    const auto grain = detail::grain_size();
    return detail::sum_contiguous<T>(detail::pool_for(n, grain), n, grain, [&](auto low, auto high) {
        if (low == high) return T{};
        return detail::simd_sum<T, true>(first.data() + low, second.data() + low, high - low);
    });
}

} // namespace silk
