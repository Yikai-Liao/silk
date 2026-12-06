// SPDX-License-Identifier: MIT
#include <unipar/detail/core.hpp>

#ifndef HWY_COMPILE_ONLY_STATIC
#define HWY_COMPILE_ONLY_STATIC 1
#endif
#include <hwy/highway.h>

#include <cstddef>

HWY_BEFORE_NAMESPACE();
namespace unipar::detail::hwy_kernels {

namespace hn = hwy::HWY_NAMESPACE;

template<class T, class VectorBody, class ScalarBody>
HWY_ATTR T reduce_4way(std::size_t n, const VectorBody& vec_fn, const ScalarBody& scalar_fn) noexcept {
    const hn::ScalableTag<T> d;
    const std::size_t lanes = hn::Lanes(d);
    auto a0 = hn::Zero(d);
    auto a1 = hn::Zero(d);
    auto a2 = hn::Zero(d);
    auto a3 = hn::Zero(d);
    std::size_t i = 0;
    for (; n - i >= 4 * lanes; i += 4 * lanes) {
        a0 = vec_fn(d, a0, i);
        a1 = vec_fn(d, a1, i + lanes);
        a2 = vec_fn(d, a2, i + 2 * lanes);
        a3 = vec_fn(d, a3, i + 3 * lanes);
    }
    a0 = hn::Add(hn::Add(a0, a1), hn::Add(a2, a3));
    for (; n - i >= lanes; i += lanes) {
        a0 = vec_fn(d, a0, i);
    }
    T total = hn::ReduceSum(d, a0);
    for (; i < n; ++i) {
        total += scalar_fn(i);
    }
    return total;
}

template<class T>
HWY_ATTR T sum_impl(const T* data, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            return hn::Add(acc, hn::LoadU(d, data + idx));
        },
        [&](std::size_t idx) { return data[idx]; });
}

template<class T>
HWY_ATTR T dot_impl(const T* a, const T* b, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            return hn::MulAdd(hn::LoadU(d, a + idx), hn::LoadU(d, b + idx), acc);
        },
        [&](std::size_t idx) { return a[idx] * b[idx]; });
}

template<class T>
HWY_ATTR T square_sum_impl(const T* data, std::size_t n) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            return hn::MulAdd(v, v, acc);
        },
        [&](std::size_t idx) { return data[idx] * data[idx]; });
}

template<class T>
HWY_ATTR T gt_sum_impl(const T* data, std::size_t n, T limit) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            const auto mask = hn::Gt(v, hn::Set(d, limit));
            return hn::Add(acc, hn::IfThenElseZero(mask, v));
        },
        [&](std::size_t idx) { return data[idx] > limit ? data[idx] : T{0}; });
}

template<class T>
HWY_ATTR T square_gt_sum_impl(const T* data, std::size_t n, T limit) noexcept {
    return reduce_4way<T>(
        n,
        [&](auto d, auto acc, std::size_t idx) HWY_ATTR {
            const auto v = hn::LoadU(d, data + idx);
            const auto sq = hn::Mul(v, v);
            const auto mask = hn::Gt(sq, hn::Set(d, limit));
            return hn::Add(acc, hn::IfThenElseZero(mask, sq));
        },
        [&](std::size_t idx) {
            const T sq = data[idx] * data[idx];
            return sq > limit ? sq : T{0};
        });
}

} // namespace unipar::detail::hwy_kernels
HWY_AFTER_NAMESPACE();

namespace unipar {

UNIPAR_API const char* simd_target() noexcept {
    return hwy::TargetName(HWY_TARGET);
}

namespace detail {

UNIPAR_API float simd_sum_f32(const float* data, std::size_t n) noexcept {
    return hwy_kernels::sum_impl<float>(data, n);
}

UNIPAR_API double simd_sum_f64(const double* data, std::size_t n) noexcept {
    return hwy_kernels::sum_impl<double>(data, n);
}

UNIPAR_API float simd_dot_f32(const float* a, const float* b, std::size_t n) noexcept {
    return hwy_kernels::dot_impl<float>(a, b, n);
}

UNIPAR_API double simd_dot_f64(const double* a, const double* b, std::size_t n) noexcept {
    return hwy_kernels::dot_impl<double>(a, b, n);
}

UNIPAR_API float simd_square_sum_f32(const float* data, std::size_t n) noexcept {
    return hwy_kernels::square_sum_impl<float>(data, n);
}

UNIPAR_API double simd_square_sum_f64(const double* data, std::size_t n) noexcept {
    return hwy_kernels::square_sum_impl<double>(data, n);
}

UNIPAR_API float simd_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept {
    return hwy_kernels::gt_sum_impl<float>(data, n, limit);
}

UNIPAR_API double simd_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept {
    return hwy_kernels::gt_sum_impl<double>(data, n, limit);
}

UNIPAR_API float simd_square_gt_sum_f32(const float* data, std::size_t n, float limit) noexcept {
    return hwy_kernels::square_gt_sum_impl<float>(data, n, limit);
}

UNIPAR_API double simd_square_gt_sum_f64(const double* data, std::size_t n, double limit) noexcept {
    return hwy_kernels::square_gt_sum_impl<double>(data, n, limit);
}

} // namespace detail
} // namespace unipar
