// SPDX-License-Identifier: MIT
#pragma once

#include "io.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace unipar {

// Specialize only for trivially copyable records whose members are all
// address independent and whose representation is valid in the same binary.
template<class T>
inline constexpr bool enable_shm_type = false;

template<class T>
concept shm_safe = !std::is_reference_v<T> && !std::is_pointer_v<T> &&
    std::is_trivially_copyable_v<std::remove_cv_t<T>> &&
    (std::is_arithmetic_v<std::remove_cv_t<T>> || std::is_enum_v<std::remove_cv_t<T>> ||
     enable_shm_type<std::remove_cv_t<T>>);

template<shm_safe T> class shm_buffer;

// A shared region identity and element bounds, with no process-local pointer.
// The originating buffer must outlive every use of the descriptor.
template<shm_safe T>
class shm_span {
    detail::shm_name name_{};
    std::size_t offset_ = 0;
    std::size_t count_ = 0;

    shm_span(detail::shm_name name, std::size_t offset, std::size_t count) noexcept
        : name_(name), offset_(offset), count_(count) {}
    template<shm_safe U> friend class shm_buffer;
    template<shm_safe U> friend class shm_span;

public:
    shm_span() = default;
    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] T* data() const {
        if (name_[0] == '\0') return nullptr;
        return static_cast<T*>(detail::resolve_region(name_, offset_ * sizeof(T), count_ * sizeof(T)));
    }
    [[nodiscard]] std::span<T> local() const { return {data(), count_}; }
    [[nodiscard]] shm_span<const T> as_const() const noexcept { return {name_, offset_, count_}; }
    [[nodiscard]] shm_span subspan(std::size_t offset, std::size_t count) const noexcept {
        if (offset > count_ || count > count_ - offset) std::terminate();
        return {name_, offset_ + offset, count};
    }
};

template<shm_safe T>
inline constexpr bool enable_shm_type<shm_span<T>> = true;

// Move-only ownership of an OS shared mapping. Call create() to observe
// allocation failure. The buffer is zero-initialized by the operating system.
template<shm_safe T>
class shm_buffer {
    std::unique_ptr<detail::shared_region> region_;
    std::size_t count_ = 0;

    void reset() noexcept {
        if (!region_) return;
        detail::unregister_local_region(region_->name);
        region_.reset();
    }

public:
    shm_buffer(const shm_buffer&) = delete;
    shm_buffer& operator=(const shm_buffer&) = delete;
    shm_buffer(shm_buffer&& other) noexcept
        : region_(std::move(other.region_)), count_(std::exchange(other.count_, 0)) {}
    shm_buffer& operator=(shm_buffer&& other) noexcept {
        if (this == &other) return *this;
        reset();
        region_ = std::move(other.region_);
        count_ = std::exchange(other.count_, 0);
        return *this;
    }
    ~shm_buffer() { reset(); }

    [[nodiscard]] static result<shm_buffer> create(std::size_t count) {
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            return error{fault_kind::resource_exhausted};
        }
        auto region = std::make_unique<detail::shared_region>();
        if (!region->create(std::max<std::size_t>(1, count * sizeof(T)))) {
            return error{fault_kind::resource_exhausted};
        }
        detail::register_local_region(region->name, region.get());
        return shm_buffer(std::move(region), count);
    }

    [[nodiscard]] std::span<T> local() noexcept {
        return {region_ ? static_cast<T*>(region_->data()) : nullptr, count_};
    }
    [[nodiscard]] shm_span<T> span() const noexcept {
        if (!region_) return {};
        return {region_->name, 0, count_};
    }

private:
    explicit shm_buffer(std::unique_ptr<detail::shared_region> region, std::size_t count) noexcept
        : region_(std::move(region)), count_(count) {}
};

namespace detail {

template<auto Fn>
inline constexpr char kernel_identity = 0;

template<class>
struct kernel_signature;

template<class Out, class In>
struct kernel_signature<Out(*)(In)> {
    using input = std::remove_cv_t<In>;
    using output = Out;
};

template<class Out, class In>
struct kernel_signature<Out(*)(In) noexcept> : kernel_signature<Out(*)(In)> {};

template<auto Fn>
struct kernel_layout {
    using input = typename kernel_signature<decltype(Fn)>::input;
    using output = typename kernel_signature<decltype(Fn)>::output;
    using wire_output = std::conditional_t<std::is_void_v<output>, std::byte, output>;
    static_assert(shm_safe<input>);
    static_assert(shm_safe<wire_output>);

    struct slot {
        std::array<std::byte, sizeof(input)> in;
        std::array<std::byte, sizeof(wire_output)> out;
    };
    static constexpr std::size_t capacity = std::clamp<std::size_t>(16384 / sizeof(slot), 1, 64);
    static_assert(std::atomic_ref<std::uint32_t>::is_always_lock_free);

    std::uint32_t end;
    alignas(std::atomic_ref<std::uint32_t>::required_alignment) std::uint32_t completed;
    std::array<slot, capacity> work;
};

template<auto Fn>
bool register_kernel(const char* name) {
    using layout = kernel_layout<Fn>;
    register_kernel_entry(kernel_entry{
        name,
        &kernel_identity<Fn>,
        sizeof(layout),
        [](void* memory) {
            auto& wire = *static_cast<layout*>(memory);
            auto progress = std::atomic_ref(wire.completed);
            const auto first = progress.load(std::memory_order_acquire);
            const auto limit = wire.end;
            if (first > limit || limit > layout::capacity) std::terminate();
            for (auto i = first; i < limit; ++i) {
                auto& slot = wire.work[i];
                auto input = std::bit_cast<typename layout::input>(slot.in);
                if constexpr (std::is_void_v<typename layout::output>) {
                    std::invoke(Fn, input);
                } else {
                    const auto output = std::invoke(Fn, input);
                    std::memcpy(slot.out.data(), &output, sizeof(output));
                }
                progress.store(i + 1, std::memory_order_release);
            }
        }
    });
    return true;
}

template<auto Fn>
class isolated_pool {
    using layout = kernel_layout<Fn>;
    using In = typename layout::input;
    using Out = typename layout::output;

    struct lane {
        std::mutex mutex;
        shared_region region;
        worker_process process;
    };

    std::vector<std::unique_ptr<lane>> lanes_;
    const char* name_ = nullptr;

public:
    isolated_pool() {
        if (const auto* entry = find_kernel_by_identity(&kernel_identity<Fn>)) {
            name_ = entry->name;
        }
        const auto count = executor::worker_count();
        lanes_.reserve(count);
        for (unsigned i = 0; i < count; ++i) lanes_.push_back(std::make_unique<lane>());
    }

    static isolated_pool& instance() {
        static isolated_pool pool;
        return pool;
    }

    result<Out> run(std::size_t index, const In& input) {
        auto& lane = *lanes_[index % lanes_.size()];
        std::lock_guard lock(lane.mutex);
        result<Out> output(error{fault_kind::resource_exhausted});
        const auto bytes = std::as_bytes(std::span{&input, std::size_t{1}});
        dispatch(lane, bytes, 'w', [&](std::size_t, result<Out> value) { output = std::move(value); });
        return output;
    }

    template<class Input, class Emit>
    void collect(std::size_t count, Input input, Emit emit) {
        const auto active = std::min(count, lanes_.size());
        parallel_for_chunks(active, 1, [&](unsigned, std::size_t first, std::size_t last) {
            for (auto index = first; index < last; ++index) {
                collect_lane(index, count, input, emit);
            }
        });
    }

private:
    template<class Input, class Emit>
    void collect_lane(std::size_t index, std::size_t count, const Input& input, const Emit& emit) {
        auto& lane = *lanes_[index];
        const auto stride = lanes_.size();
        std::array<std::byte, layout::capacity * sizeof(In)> inputs{};
        std::array<std::optional<result<Out>>, layout::capacity> outputs{};
        while (index < count) {
            const auto length = std::min(layout::capacity, 1 + (count - 1 - index) / stride);
            for (std::size_t i = 0; i < length; ++i) {
                // Range dereference may execute user code and reenter this pool.
                const In& value = input(index + i * stride);
                std::memcpy(inputs.data() + i * sizeof(In), &value, sizeof(In));
            }
            {
                std::lock_guard lock(lane.mutex);
                // 'B' executes the full batch and drops transient worker mappings
                // in a single IPC round-trip.
                dispatch(lane, std::span<const std::byte>(inputs.data(), length * sizeof(In)), 'B',
                         [&](std::size_t i, result<Out> value) { outputs[i].emplace(std::move(value)); });
            }
            for (std::size_t i = 0; i < length; ++i) {
                emit(index + i * stride, std::move(*outputs[i]));
                outputs[i].reset();
            }
            index += length * stride;
        }
    }

    template<class Emit>
    void dispatch(lane& lane, std::span<const std::byte> input, char command, Emit emit) {
        const auto length = static_cast<std::uint32_t>(input.size() / sizeof(In));
        if (!name_ || (!lane.region.data() && !lane.region.create(sizeof(layout)))) {
            for (std::size_t i = 0; i < length; ++i) emit(i, error{fault_kind::resource_exhausted});
            return;
        }
        auto& wire = *static_cast<layout*>(lane.region.data());
        for (std::size_t i = 0; i < length; ++i) {
            std::memcpy(wire.work[i].in.data(), input.data() + i * sizeof(In), sizeof(In));
        }
        wire.end = length;
        auto progress = std::atomic_ref(wire.completed);
        std::uint32_t next = 0;
        while (next < length) {
            if (!lane.process.running() && !lane.process.spawn(name_, lane.region.name)) {
                for (; next < length; ++next) emit(next, error{fault_kind::resource_exhausted});
                return;
            }
            progress.store(next, std::memory_order_release);
            const bool acknowledged = lane.process.exchange(command);
            if (!acknowledged) lane.process.reset();
            const auto completed = progress.load(std::memory_order_acquire);
            if (completed < next || completed > length || (acknowledged && completed != length)) {
                lane.process.reset();
                for (; next < length; ++next) emit(next, error{fault_kind::worker_crashed});
                return;
            }
            for (; next < completed; ++next) {
                if constexpr (std::is_void_v<Out>) emit(next, result<Out>{});
                else emit(next, result<Out>::success(std::bit_cast<Out>(wire.work[next].out)));
            }
            if (next < length) {
                emit(next++, error{fault_kind::worker_crashed});
            }
            if (!lane.process.running()) (void)lane.process.spawn(name_, lane.region.name);
        }
    }
};

} // namespace detail

// Call at the start of main() and return the supplied code in worker mode.
[[nodiscard]] inline std::optional<int> worker_main(int argc, char** argv) {
    return detail::run_worker_main(argc, argv);
}

#define UNIPAR_DETAIL_CAT_IMPL(a, b) a##b
#define UNIPAR_DETAIL_CAT(a, b) UNIPAR_DETAIL_CAT_IMPL(a, b)
#define UNIPAR_ISOLATED_KERNEL(fn) \
    [[maybe_unused]] static const bool UNIPAR_DETAIL_CAT(unipar_kernel_, __COUNTER__) = \
        ::unipar::detail::register_kernel<&fn>(#fn)

} // namespace unipar
