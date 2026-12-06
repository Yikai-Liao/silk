// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <type_traits>
#include <utility>
#include <variant>

namespace unipar {

enum class fault_kind : std::uint8_t {
    io_error,
    end_of_stream,
    timed_out,
    worker_crashed,
    resource_exhausted,
    exception
};

struct error {
    fault_kind kind = fault_kind::io_error;
    int native_code = 0;
    friend constexpr bool operator==(error, error) = default;
};

// Access value() or error() only after checking which alternative is active.
template<class T = void, class E = error>
class [[nodiscard]] result {
    struct unit {};
    using storage_type = std::conditional_t<std::is_void_v<T>, unit, T>;
    std::variant<storage_type, E> state_;

public:
    constexpr result() requires std::is_default_constructible_v<storage_type>
        : state_(std::in_place_index<0>) {}

    template<class U>
        requires (!std::is_void_v<T> && !std::is_same_v<std::remove_cvref_t<U>, result> &&
                  !std::is_same_v<std::remove_cvref_t<U>, E> &&
                  std::is_constructible_v<T, U>)
    constexpr result(U&& value) : state_(std::in_place_index<0>, std::forward<U>(value)) {}

    constexpr result(E failure) : state_(std::in_place_index<1>, std::move(failure)) {}

    template<class... U>
    [[nodiscard]] static constexpr result success(U&&... value) {
        return result(std::in_place_index<0>, std::forward<U>(value)...);
    }

    [[nodiscard]] constexpr bool has_value() const noexcept { return state_.index() == 0; }
    constexpr explicit operator bool() const noexcept { return has_value(); }

    constexpr decltype(auto) value() & {
        if constexpr (!std::is_void_v<T>) return std::get<0>(state_);
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr decltype(auto) value() const& {
        if constexpr (!std::is_void_v<T>) return std::get<0>(state_);
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr decltype(auto) value() && {
        if constexpr (!std::is_void_v<T>) return std::get<0>(std::move(state_));
        else static_cast<void>(std::get<0>(state_));
    }

    constexpr E& error() & { return std::get<1>(state_); }
    constexpr const E& error() const& { return std::get<1>(state_); }
    constexpr E&& error() && { return std::get<1>(std::move(state_)); }

private:
    template<class... U>
    explicit constexpr result(std::in_place_index_t<0> slot, U&&... value)
        : state_(slot, std::forward<U>(value)...) {}
};

} // namespace unipar
