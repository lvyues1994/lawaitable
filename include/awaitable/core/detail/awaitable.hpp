#pragma once

#include <memory>
#include <type_traits>
#include <utility>

#include "awaitable/core/config.hpp"
#include "awaitable/core/coroutine_handle.hpp"
#include "awaitable/core/detail/value_traits.hpp"

// [expr.await] 的库内实现：operator co_await 查找、await_transform、以及按
// await_suspend 返回类型分派的挂起。

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {
namespace detail {

template <class T> struct IsCoroutineHandle : std::false_type {};
template <class P> struct IsCoroutineHandle<coroutine_handle<P>> : std::true_type {};

// ---- operator co_await 查找 ----
//
// C++14 没有 co_await 关键字，`operator co_await` 无法拼写；co2 以 `operator_co_await`
// 作为同义拼写（成员或 ADL 非成员）。C++20 构建下两种拼写都会被查找，因此为 std::
// 写的、带 operator co_await 的 awaitable 也能直接等待。

// 重载优先级标签：Rank<N> 派生自 Rank<N-1>，重载决议选择最派生的可行候选。
template <int N> struct Rank : Rank<N - 1> {};
template <> struct Rank<0> {};

#if CO2_CPLUSPLUS >= 201703L
template <class Result, bool ExprNoexcept>
struct IsNothrowReturn : std::integral_constant<bool, ExprNoexcept> {};
#else
template <class Result, bool ExprNoexcept,
          bool ByValue = not std::is_void<Result>::value &&
                         not std::is_reference<Result>::value>
struct IsNothrowReturn : std::integral_constant<bool, ExprNoexcept> {};

template <class Result, bool ExprNoexcept>
struct IsNothrowReturn<Result, ExprNoexcept, true>
    : std::integral_constant<
          bool, ExprNoexcept && IsNothrowCopyInitializable<Result, Result>::value> {};
#endif

template <class Awaitable>
auto toAwaiter(Awaitable&& awaitable, Rank<4>) noexcept(
    IsNothrowReturn<decltype(std::forward<Awaitable>(awaitable).operator_co_await()),
                    noexcept(std::forward<Awaitable>(awaitable).operator_co_await())>::value)
    -> decltype(std::forward<Awaitable>(awaitable).operator_co_await()) {
    return std::forward<Awaitable>(awaitable).operator_co_await();
}

#if defined(__cpp_impl_coroutine)
template <class Awaitable>
auto toAwaiter(Awaitable&& awaitable, Rank<3>) noexcept(
    IsNothrowReturn<decltype(std::forward<Awaitable>(awaitable).operator co_await()),
                    noexcept(std::forward<Awaitable>(awaitable).operator co_await())>::value)
    -> decltype(std::forward<Awaitable>(awaitable).operator co_await()) {
    return std::forward<Awaitable>(awaitable).operator co_await();
}
#endif

template <class Awaitable>
auto toAwaiter(Awaitable&& awaitable, Rank<2>) noexcept(
    IsNothrowReturn<decltype(operator_co_await(std::forward<Awaitable>(awaitable))),
                    noexcept(operator_co_await(std::forward<Awaitable>(awaitable)))>::value)
    -> decltype(operator_co_await(std::forward<Awaitable>(awaitable))) {
    return operator_co_await(std::forward<Awaitable>(awaitable));
}

#if defined(__cpp_impl_coroutine)
template <class Awaitable>
auto toAwaiter(Awaitable&& awaitable, Rank<1>) noexcept(
    IsNothrowReturn<decltype(operator co_await(std::forward<Awaitable>(awaitable))),
                    noexcept(operator co_await(std::forward<Awaitable>(awaitable)))>::value)
    -> decltype(operator co_await(std::forward<Awaitable>(awaitable))) {
    return operator co_await(std::forward<Awaitable>(awaitable));
}
#endif

template <class Awaitable>
Awaitable&& toAwaiter(Awaitable&& awaitable, Rank<0>) noexcept {
    return std::forward<Awaitable>(awaitable);
}

// 两种拼写各自检查。co2 无法合并成员与 ADL 的重载集，同一拼写两者都可行时拒绝。
// 跨拼写仍按上面的 Rank 优先选成员。
template <class A, class = void> struct HasAmbiguousCoAwait : std::false_type {};
template <class A>
struct HasAmbiguousCoAwait<
    A, decltype(static_cast<void>(std::declval<A>().operator_co_await()),
                static_cast<void>(operator_co_await(std::declval<A>())))>
    : std::true_type {};

#if defined(__cpp_impl_coroutine)
template <class A, class = void> struct HasAmbiguousNativeCoAwait : std::false_type {};
template <class A>
struct HasAmbiguousNativeCoAwait<
    A, decltype(static_cast<void>(std::declval<A>().operator co_await()),
                static_cast<void>(operator co_await(std::declval<A>())))>
    : std::true_type {};
#endif

// awaitable → awaiter。先找成员，再找非成员，否则 awaitable 本身就是 awaiter。
//
// 库里调用 getAwaiter / toAwaiter 一律写全限定名（codex3#2）：不限定的调用会做参数
// 依赖查找，awaitable 所在命名空间里碰巧同名的函数会混进候选，甚至胜出，等待的结果
// 就变了。非成员 operator_co_await 是有意经 ADL 查找的扩展点，不在此列。
template <class Awaitable>
auto getAwaiter(Awaitable&& awaitable) noexcept(
    IsNothrowReturn<
        decltype(::co2::detail::toAwaiter(std::forward<Awaitable>(awaitable), Rank<4>{})),
        noexcept(::co2::detail::toAwaiter(std::forward<Awaitable>(awaitable),
                                          Rank<4>{}))>::value)
    -> decltype(::co2::detail::toAwaiter(std::forward<Awaitable>(awaitable), Rank<4>{})) {
    static_assert(not HasAmbiguousCoAwait<Awaitable&&>::value,
                  "co2: both member and non-member operator_co_await are viable");
#if defined(__cpp_impl_coroutine)
    static_assert(not HasAmbiguousNativeCoAwait<Awaitable&&>::value,
                  "co2: both member and non-member operator co_await are viable");
#endif
    return ::co2::detail::toAwaiter(std::forward<Awaitable>(awaitable), Rank<4>{});
}

// ---- awaiter 在帧里的形式 ----
//
// getAwaiter 的结果是右值（纯右值或将亡值）时按值保存：宏展开里的临时对象活不过挂起点
// （设计稿 D10），只能搬进帧。结果是左值时与标准一样就地使用那个对象（[expr.await]/3）：
// 帧里只记它的地址，协议调用全部转发过去。于是它的状态变化落在原对象上，不可复制、不可
// 移动的 awaiter 也能等待——只要它活过这次挂起，比如它是帧局部或引用参数。

// 左值 awaiter 的帧内形式。const 左值的 Awaiter 带 const，调用的是 const 成员函数。
template <class Awaiter> struct AwaiterRef {
    explicit AwaiterRef(Awaiter& awaiter) noexcept : target{std::addressof(awaiter)} {}

    auto await_ready() noexcept(
        noexcept(static_cast<bool>(std::declval<Awaiter&>().await_ready())))
        -> decltype(static_cast<bool>(std::declval<Awaiter&>().await_ready())) {
        return static_cast<bool>(target->await_ready());
    }

    template <class Handle>
    auto await_suspend(Handle const handle) noexcept(
        IsNothrowReturn<decltype(std::declval<Awaiter&>().await_suspend(handle)),
                        noexcept(std::declval<Awaiter&>().await_suspend(handle))>::value)
        -> decltype(std::declval<Awaiter&>().await_suspend(handle)) {
        return target->await_suspend(handle);
    }

    auto await_resume() -> decltype(std::declval<Awaiter&>().await_resume()) {
        using Result = decltype(std::declval<Awaiter&>().await_resume());
        return ForwardAwaitResume<Result>::call(*target);
    }

    // 可选成员也要转发：没有它，按左值等待的 awaiter 会悄悄丢掉"出错 / 已停止"这两种
    // 结果。原对象没有这个成员时，这里也没有。
    template <class A = Awaiter>
    auto await_completion() -> decltype(std::declval<A&>().await_completion()) {
        return target->await_completion();
    }

  private:
    Awaiter* target;
};

// ---- await_completion()：co2 对 awaiter 协议的扩展 ----
//
// awaiter 可以多提供一个成员 `co2::Completion await_completion() noexcept`，报告这次等待
// 是怎么结束的：有值、出错、还是已停止。宏生成的代码对每次等待恰好调用它一次，先于
// await_resume()；只有"有值"才接着调用 await_resume()。没有这个成员的 awaiter——标准
// 写法的所有 awaiter——在编译期就没有这段检查。
template <class Awaiter> struct HasAwaitCompletion {
    template <class A>
    static auto probe(int)
        -> decltype(static_cast<void>(std::declval<A&>().await_completion()),
                    std::true_type{});
    template <class> static std::false_type probe(long);
    using type = decltype(probe<Awaiter>(0));
};

template <class AwaiterExpression> struct AwaiterStorage {
    using type = typename std::decay<AwaiterExpression>::type;
};

template <class Awaiter> struct AwaiterStorage<Awaiter&> {
    using type = AwaiterRef<Awaiter>;
};

template <class Awaitable>
using AwaiterOf =
    typename AwaiterStorage<decltype(::co2::detail::getAwaiter(
        std::declval<Awaitable>()))>::type;

// 按值交出 await_resume() 结果的地方（syncWait、asResult）用的值类型：decay，但拒绝
// 内置数组的引用。decay 会把数组引用变成指向 awaiter 成员的指针，而 awaiter 在结果
// 交出之前就析构了（syncWait 在返回前、asResult 在 await_resume 之后），指针必然悬空。
// 数组也不能按值放进 optional / Result，所以编译期拒绝，而不是悄悄换成 std::array。
template <class Awaited> struct AwaitedValue {
    static_assert(not std::is_array<typename std::remove_reference<Awaited>::type>::value,
                  "co2: await_resume() returns a reference to a built-in array; "
                  "syncWait / asResult would hand out a pointer into the awaiter, which "
                  "is destroyed before the result is used. Return a std::array instead");
    using type = typename std::decay<Awaited>::type;
};
template <> struct AwaitedValue<void> { using type = void; };

// ---- await_transform ----

template <class Promise, class Awaitable>
auto awaitTransform(Promise& promise, Awaitable&& awaitable, int)
    -> decltype(promise.await_transform(std::forward<Awaitable>(awaitable))) {
    return promise.await_transform(std::forward<Awaitable>(awaitable));
}

template <class Promise, class Awaitable>
Awaitable&& awaitTransform(Promise&, Awaitable&& awaitable, long) {
    return std::forward<Awaitable>(awaitable);
}

// 由 co_await 表达式产生的 awaitable 先经过 await_transform（若 promise 提供）。
// yield/initial/final 隐式产生的 awaitable 不经过它，见 [expr.await]/3.2。
template <class Promise, class Awaitable>
auto transformAwaitable(Promise& promise, Awaitable&& awaitable)
    -> decltype(::co2::detail::awaitTransform(promise, std::forward<Awaitable>(awaitable),
                                              0)) {
    return ::co2::detail::awaitTransform(promise, std::forward<Awaitable>(awaitable), 0);
}

template <class Promise, class Awaitable>
using TransformedAwaitable =
    decltype(::co2::detail::transformAwaitable(std::declval<Promise&>(),
                                               std::declval<Awaitable>()));

// `co_await e` 最终使用的 awaiter 类型。
template <class Promise, class Awaitable>
using AwaiterFor = AwaiterOf<TransformedAwaitable<Promise, Awaitable>>;

// ---- 按 await_suspend 返回类型分派 ----

struct SuspendOutcome {
    bool suspended;
    FrameHeader* next; // 对称转移目标；空表示把控制交回 resumer
};

template <class Result> struct SuspendKind;

template <> struct SuspendKind<void> {
    template <class Awaiter, class Promise>
    static SuspendOutcome apply(Awaiter& awaiter,
                                coroutine_handle<Promise> const handle) noexcept(
        noexcept(awaiter.await_suspend(handle))) {
        awaiter.await_suspend(handle);
        return SuspendOutcome{true, nullptr};
    }
};

template <> struct SuspendKind<bool> {
    template <class Awaiter, class Promise>
    static SuspendOutcome apply(Awaiter& awaiter,
                                coroutine_handle<Promise> const handle) noexcept(
        noexcept(awaiter.await_suspend(handle))) {
        // 返回 false：不算挂起，协程立即恢复。
        return SuspendOutcome{awaiter.await_suspend(handle), nullptr};
    }
};

template <class Target> struct SuspendKind<coroutine_handle<Target>> {
    template <class Awaiter, class Promise>
    static SuspendOutcome apply(Awaiter& awaiter,
                                coroutine_handle<Promise> const handle) noexcept(
        noexcept(awaiter.await_suspend(handle))) {
        coroutine_handle<> const next = awaiter.await_suspend(handle);
        // 对空句柄 resume() 是未定义行为，这里报告为契约违规。
        CO2_CONTRACT_CHECK(next);
        return SuspendOutcome{true, HandleAccess::header(next)};
    }
};

// C++20 [expr.await]/5.1：await_suspend 返回 void、bool 或（可带顶层 const 的）
// coroutine_handle<Z>。类类型纯右值保留顶层 const（GCC / Clang 均接受
// coroutine_handle<Z> const，而拒绝引用、volatile 句柄与 cv void）。
template <class Raw>
using NormalizedSuspendResult =
    typename std::conditional<std::is_void<Raw>::value, Raw,
                              typename std::remove_const<Raw>::type>::type;

template <class Raw, class Normalized = NormalizedSuspendResult<Raw>>
struct IsValidSuspendResult
    : std::integral_constant<bool, std::is_same<Raw, void>::value ||
                                       std::is_same<Raw, bool>::value ||
                                       IsCoroutineHandle<Normalized>::value> {};

// 调用 await_suspend 并解释其返回值。返回类型只能是 void、bool 或 coroutine_handle<Z>。
template <class Awaiter, class Promise>
SuspendOutcome suspendWith(Awaiter& awaiter,
                           coroutine_handle<Promise> const handle) noexcept(
    noexcept(awaiter.await_suspend(handle))) {
    using RawResult = decltype(awaiter.await_suspend(handle));
    static_assert(IsValidSuspendResult<RawResult>::value,
                  "await_suspend must return void, bool, or coroutine_handle<Z>");
    return SuspendKind<NormalizedSuspendResult<RawResult>>::apply(awaiter, handle);
}

} // namespace detail
} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
