#pragma once

#include <cstddef>

#include "awaitable/core/config.hpp"

namespace co2 {
namespace detail {

// std::exception_ptr 的大小：Itanium ABI（GCC、Clang、libc++、libstdc++）是一个指针，
// MSVC 的 STL（以及 clang-cl）是两个指针。禁用异常的构建里拿它给占位定大小；开着异常时
// error.hpp 里的 static_assert 核对它与真实的 exception_ptr 一致。
#if defined(_MSC_VER)
constexpr std::size_t exceptionPointerSize = 2U * sizeof(void*);
#else
constexpr std::size_t exceptionPointerSize = sizeof(void*);
#endif

// 禁用异常时 exception_ptr 所在位置的占位：只占地方，库从不读写。Error 与 Generator 的
// promise 用它让两种构建的布局相同。混用两种构建仍然是 ODR 违规、不受支持；布局相同
// 只是让误用时不至于把别的成员当成 exception_ptr 读（README "禁用异常的构建"）。
struct alignas(void*) ExceptionPointerSlot {
    unsigned char bytes[exceptionPointerSize];
};

} // namespace detail
} // namespace co2
