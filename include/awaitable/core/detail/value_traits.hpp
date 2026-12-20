#pragma once

#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

#include "awaitable/core/config.hpp"

// 使用者的类型里有总是抛出的操作（构造、析构、await_resume 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {
namespace detail {

// MSVC 的 __is_nothrow_constructible 在构造函数自身标了 noexcept、但默认实参的临时对象析构是
// noexcept(false) 时会误判为 true，导致外层包装标上过强的 noexcept 而在临时对象析构抛出时触发
// std::terminate。在标准特征为真时再用 placement new 的 noexcept 运算符复核完整表达式。
template <class T, bool NothrowTrait = false,
          bool IsRef = std::is_reference<T>::value, class... Args>
struct IsNothrowConstructibleImpl : std::false_type {};

template <class T, class... Args>
struct IsNothrowConstructibleImpl<T, true, true, Args...> : std::true_type {};

template <class T, class... Args>
struct IsNothrowConstructibleImpl<T, true, false, Args...>
    : std::integral_constant<
          bool, noexcept(::new (static_cast<void*>(nullptr))
                             T(std::declval<Args>()...))> {};

template <class T, class... Args>
struct IsNothrowConstructible
    : IsNothrowConstructibleImpl<
          T, std::is_nothrow_constructible<T, Args...>::value,
          std::is_reference<T>::value, Args...> {};

template <class T>
using IsNothrowMoveConstructible = IsNothrowConstructible<
    T, typename std::add_rvalue_reference<T>::type>;

template <class T>
using IsNothrowCopyConstructible = IsNothrowConstructible<
    T, typename std::add_lvalue_reference<typename std::add_const<T>::type>::type>;

template <class T> void acceptCopyInit(T) noexcept;

template <class Target, class Arg,
          bool CanPassByValue = not std::is_void<Target>::value &&
                                not std::is_array<Target>::value &&
                                not std::is_function<Target>::value,
          class = void>
struct IsCopyInitializable : std::false_type {};

template <class Target, class Arg>
struct IsCopyInitializable<
    Target, Arg, true,
    decltype(::co2::detail::acceptCopyInit<Target>(std::declval<Arg>()))>
    : std::true_type {};

template <class Target, class Arg,
          bool Valid = IsCopyInitializable<Target, Arg>::value>
struct IsNothrowCopyInitializable : std::false_type {};

template <class Target, class Arg>
struct IsNothrowCopyInitializable<Target, Arg, true>
    : std::integral_constant<
          bool, noexcept(::co2::detail::acceptCopyInit<Target>(std::declval<Arg>()))> {};

template <bool...> struct BoolPack {};

template <bool... Values>
using AllTrue = std::is_same<BoolPack<Values..., true>, BoolPack<true, Values...>>;

// libstdc++ 的 std::_Head_base 带有无约束转发构造函数模板：元素显式删除移动构造时，默认移动
// 构造虽被隐式删除，std::is_move_constructible<std::tuple<...>> 仍为 true，实例化时才在头内部
// 硬报错。对 std::tuple 递归核验每个元素，让容器与结果传递在含 CopyOnly 元素的 tuple 上正确
// 回退到 const& 复制。
template <class T> struct CanMoveConstruct : std::is_move_constructible<T> {};

template <class... Ts>
struct CanMoveConstruct<std::tuple<Ts...>>
    : std::integral_constant<bool, std::is_move_constructible<std::tuple<Ts...>>::value &&
                                       AllTrue<CanMoveConstruct<Ts>::value...>::value> {};

// 直接构造可行性判定：当目标为 std::tuple<Ts...> 且来源为同型非 const 右值时，额外要求
// CanMoveConstruct，屏蔽 libstdc++ _Head_base 的 is_constructible 假阳性；其余同型或异型
// 构造（如 ExplicitMoveOnly、unique_ptr -> CopyOnly）原样委托给 std::is_constructible。
template <class Target, class Arg>
struct CanDirectConstructFrom : std::is_constructible<Target, Arg> {};

template <class... Ts>
struct CanDirectConstructFrom<std::tuple<Ts...>, std::tuple<Ts...>>
    : CanMoveConstruct<std::tuple<Ts...>> {};

template <class... Ts>
struct CanDirectConstructFrom<std::tuple<Ts...>, std::tuple<Ts...>&&>
    : CanMoveConstruct<std::tuple<Ts...>> {};

template <class... Ts>
struct CanDirectConstructFrom<std::tuple<Ts...> const, std::tuple<Ts...>>
    : CanMoveConstruct<std::tuple<Ts...>> {};

template <class... Ts>
struct CanDirectConstructFrom<std::tuple<Ts...> const, std::tuple<Ts...>&&>
    : CanMoveConstruct<std::tuple<Ts...>> {};

template <class T>
using IsCopyOnly =
    std::integral_constant<bool, not CanMoveConstruct<T>::value &&
                                     std::is_copy_constructible<T>::value>;

// 多层取值辅助链路的内部返回类型：可移动类型（及 void、引用、C++17 起不可移动也不可复制的直接物化
// 类型）保持原类型；仅可复制（删除了移动构造）的值类型返回 Plain const 纯右值——类类型纯右值保留顶层
// const，C++14 下外层 return 从它初始化返回槽时命中 T(T const&)，不会选中已删除的 T(T&&)。
template <class T, bool = std::is_void<T>::value || std::is_reference<T>::value>
struct TakenValueImpl {
    using type = T;
};

template <class T> struct TakenValueImpl<T, false> {
    using Plain = typename std::remove_cv<T>::type;
    using type =
        typename std::conditional<IsCopyOnly<Plain>::value, Plain const, T>::type;
};

template <class T> using TakenValue = typename TakenValueImpl<T>::type;

// 包装 awaiter（AwaiterRef、UnstoppableAwaiter）转发内层 await_resume()：保持外层公开返回类型
// 与内层一致；C++17 起直接原样返回以保留混合元组等纯右值强制复制消除，C++14 下对按值返回
// CopyOnly 的内层先绑定 const& 再拷贝返回。
#if CO2_CPLUSPLUS >= 201703L
template <class Result> struct ForwardAwaitResume {
    template <class Awaiter> static Result call(Awaiter& awaiter) {
        return awaiter.await_resume();
    }
};
#else
template <class Result,
          bool = std::is_void<Result>::value || std::is_reference<Result>::value ||
                 not IsCopyOnly<typename std::remove_cv<Result>::type>::value>
struct ForwardAwaitResume {
    template <class Awaiter> static Result call(Awaiter& awaiter) {
        return awaiter.await_resume();
    }
};

template <class Result> struct ForwardAwaitResume<Result, false> {
    using Plain = typename std::remove_cv<Result>::type;
    template <class Awaiter> static TakenValue<Result> call(Awaiter& awaiter) {
        Plain const& bound = awaiter.await_resume();
        return bound;
    }
};
#endif

} // namespace detail
} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
