#pragma once

#ifndef HWY_COMPILE_ONLY_STATIC
#define HWY_COMPILE_ONLY_STATIC 1
#endif
#include <hwy/highway.h>

#include <cstddef>
#include <span>
#include <type_traits>

HWY_BEFORE_NAMESPACE();
namespace silk::detail {

namespace hn = hwy::HWY_NAMESPACE;

struct square_fn {
    template<class T>
    constexpr T operator()(T value) const noexcept { return value * value; }

    template<class D, class V>
    V vector(D, V value) const noexcept { return hn::Mul(value, value); }
};

template<class T>
struct greater_than_fn {
    T limit;

    template<class U>
    constexpr bool operator()(U value) const noexcept { return value > limit; }

    template<class D, class V>
    auto vector(D d, V value) const noexcept {
        return hn::Lt(hn::Set(d, static_cast<hn::TFromD<D>>(limit)), value);
    }
};

template<class Fn> inline constexpr bool vector_map = std::is_same_v<Fn, square_fn>;
template<class Fn, class T> inline constexpr bool vector_filter = false;
template<class U, class T> inline constexpr bool vector_filter<greater_than_fn<U>, T> =
    std::is_same_v<U, T>;

template<class T, class Vector, class Scalar>
T simd_loop(std::size_t n, const Vector& vector, const Scalar& scalar) {
    const hn::ScalableTag<T> d;
    const auto lanes = hn::Lanes(d);
    auto a = hn::Zero(d);
    auto b = hn::Zero(d);
    auto c = hn::Zero(d);
    auto e = hn::Zero(d);
    std::size_t i = 0;
    for (; n - i >= 4 * lanes; i += 4 * lanes) {
        a = vector(d, a, i);
        b = vector(d, b, i + lanes);
        c = vector(d, c, i + 2 * lanes);
        e = vector(d, e, i + 3 * lanes);
    }
    a = hn::Add(hn::Add(a, b), hn::Add(c, e));
    for (; n - i >= lanes; i += lanes) a = vector(d, a, i);
    auto result = hn::GetLane(hn::SumOfLanes(d, a));
    for (; i < n; ++i) result += scalar(i);
    return result;
}

template<class T, bool Product>
T simd_sum(const T* first, const T* second, std::size_t n) noexcept {
    return simd_loop<T>(n,
        [&](auto d, auto sum, std::size_t index) {
            auto value = hn::LoadU(d, first + index);
            if constexpr (Product) return hn::MulAdd(value, hn::LoadU(d, second + index), sum);
            else return hn::Add(value, sum);
        },
        [&](std::size_t index) {
            if constexpr (Product) return first[index] * second[index];
            else return first[index];
        });
}

} // namespace silk::detail
HWY_AFTER_NAMESPACE();

namespace silk {

inline constexpr detail::square_fn square{};
template<class T>
constexpr auto greater_than(T value) { return detail::greater_than_fn<T>{value}; }

} // namespace silk
