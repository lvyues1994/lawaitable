#pragma once

#include <exception>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "co2/completion.hpp"
#include "co2/config.hpp"
#include "co2/contract.hpp"
#include "co2/coroutine_handle.hpp"
#include "co2/detail/awaitable.hpp"
#include "co2/detail/exception_pointer_slot.hpp"
#include "co2/detail/value_traits.hpp"
#include "co2/error.hpp"
#include "co2/result.hpp"

// co2::asResult(awaitable)：把一次等待的三种结果都变成值。
//
//   CO2_AWAIT_SET(r, co2::asResult(readHeader(socket)));   // r 是 co2::Result<Header>
//
// 普通的 CO2_AWAIT 遇到错误或已停止会就此结束当前协程；套上 asResult 之后当前协程照常
// 往下执行，自己检查 r.hasValue() / r.hasError() / r.isStopped()。被包住的操作抛出的
// 异常也被接成错误：从取得内层 awaiter（x 的 operator_co_await）、把它搬进帧，到
// await_ready / await_suspend / await_resume，都算在内。不算在内的是求值 x 本身与
// asResult(x) 把右值 x 搬进返回值，它们发生在 asResult 拿到控制之前或之中，照常向外
// 抛出。Result<T> 不能默认构造，而帧局部必须可以：用
// co2::optional<co2::Result<T>> 作为 CO2_AWAIT_SET 的目标。
//
// asResult(x) 要直接写在等待它的地方：它交出的 awaiter 取自一个右值。x 是右值时被搬进
// 等待者的帧；x 是左值时只记它的引用，x 必须活过这次等待。

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {
namespace detail {

template <class Awaited> struct AsResultType {
    using type = Result<typename AwaitedValue<Awaited>::type>; // 拒绝数组引用
};
template <> struct AsResultType<void> { using type = Result<void>; };

// 内层 awaiter 有 await_completion() 就问它——每次等待恰好一次——没有就一定有值。
template <class Awaiter>
Completion completionOf(Awaiter& awaiter, std::true_type) noexcept {
    return awaiter.await_completion();
}

template <class Awaiter> Completion completionOf(Awaiter&, std::false_type) noexcept {
    return Completion::value();
}

#if CO2_HAS_EXCEPTIONS
template <class Inner, class Promise>
using InnerRawSuspendResult = decltype(std::declval<Inner&>().await_suspend(
    std::declval<coroutine_handle<Promise> const&>()));

template <class Inner, class Promise>
using InnerSuspendResult =
    NormalizedSuspendResult<InnerRawSuspendResult<Inner, Promise>>;

// asResult 的 await_suspend 返回类型：内层 void / bool → bool，句柄 → coroutine_handle<>。
template <class Raw, bool = std::is_void<Raw>::value || std::is_same<Raw, bool>::value>
struct AsResultSuspend {
    using type = coroutine_handle<>;
    template <class Promise>
    static coroutine_handle<> resumeSelf(coroutine_handle<Promise> const self) noexcept {
        return self;
    }
};
template <class Raw> struct AsResultSuspend<Raw, true> {
    using type = bool;
    template <class Promise> static bool resumeSelf(coroutine_handle<Promise>) noexcept {
        return false;
    }
};
#endif

// 内层 awaiter 可能没能构造出来（取得它或搬动它时抛出），所以放在联合里，由 engaged
// 记录是否活着。launchFailure 在禁用异常的构建里是同样大小的占位，两种构建布局相同
// （与 Error、Generator 的 promise 一致）；engaged 在那里恒为 true。
#if CO2_HAS_EXCEPTIONS
using LaunchFailure = std::exception_ptr;
#else
using LaunchFailure = ExceptionPointerSlot;
#endif

// 内层平凡析构时（只在禁用异常的构建里成立：exception_ptr 不平凡）保持平凡析构，
// 帧的 awaiter 槽因此不必登记析构函数。
template <class Inner, bool = std::is_trivially_destructible<Inner>::value &&
                              std::is_trivially_destructible<LaunchFailure>::value>
struct AsResultStorage {
    AsResultStorage() noexcept {}
    AsResultStorage(AsResultStorage const&) = delete;
    AsResultStorage& operator=(AsResultStorage const&) = delete;
    ~AsResultStorage() {
        if (engaged) inner.~Inner();
    }

    union {
        Inner inner;
    };
    LaunchFailure launchFailure{};
    bool engaged = false;
};

template <class Inner> struct AsResultStorage<Inner, true> {
    AsResultStorage() noexcept {}
    AsResultStorage(AsResultStorage const&) = delete;
    AsResultStorage& operator=(AsResultStorage const&) = delete;

    union {
        Inner inner;
    };
    LaunchFailure launchFailure{};
    bool engaged = false;
};

struct AsResultLaunch {};

// 自己没有 await_completion()，所以从不向上传播。
template <class Inner> struct AsResultAwaiter : private AsResultStorage<Inner> {
    using Awaited = decltype(std::declval<Inner&>().await_resume());
    using ResultType = typename AsResultType<Awaited>::type;

    // 取得内层 awaiter 也在捕获范围内（codex2#7）：x 的 operator_co_await 抛出时不构造
    // 内层，记下异常，await_ready 直接返回 true，await_resume 交付为错误。
    template <class Awaitable>
    AsResultAwaiter(AsResultLaunch, Awaitable&& awaitable) noexcept {
#if CO2_HAS_EXCEPTIONS
        try {
            launchInner(std::forward<Awaitable>(awaitable));
        } catch (...) {
            launchFailure = std::current_exception();
        }
#else
        launchInner(std::forward<Awaitable>(awaitable));
#endif
    }

    // 宏把 operator_co_await 返回的包装搬进帧的 awaiter 槽：内层的移动构造抛出也接成错误。
    //
    // 来源已经记着发起时的异常就不再搬内层（codex5#1）：C++14 不省略复制时，launchInner
    // 里的临时对象可能在内层构造好之后析构抛出，来源于是同时持有异常和活着的内层。这时
    // 再搬内层，它的移动构造一抛就覆盖了原来的异常；这次 await 反正以那个异常结束，内层
    // 不会再被用到，留给来源的析构函数销毁。
    AsResultAwaiter(AsResultAwaiter&& other) noexcept {
#if CO2_HAS_EXCEPTIONS
        launchFailure = std::move(other.launchFailure);
        if (launchFailure or not other.engaged) return;
        try {
            constructInner(static_cast<InnerSource>(other.inner));
        } catch (...) {
            launchFailure = std::current_exception();
        }
#else
        constructInner(static_cast<InnerSource>(other.inner));
#endif
    }

    AsResultAwaiter& operator=(AsResultAwaiter&&) = delete;

#if CO2_HAS_EXCEPTIONS
    // 发起阶段（await_ready / await_suspend）抛出的异常。按标准它在 co_await 处抛进等待
    // 者，越过 asResult；头部注释承诺"被包住的操作抛出的异常也被接成错误"，所以这里接
    // 住、不挂起，在 await_resume 里交付为错误。launchFailure 非空时内层可能没有构造，
    // 此后不再碰它。
    //
    // 既没有异常也没有内层，只能是被搬走之后又拿来等待，按契约违规报告。写明这一条之后，
    // 优化器也知道往下 inner 一定已构造：GCC 14 在 -O3 下沿移动构造函数里"来源没有内层"
    // 的那条路径推下来，会对 inner 报 -Wmaybe-uninitialized。
    bool await_ready() {
        if (launchFailure) return true;
        CO2_CONTRACT_CHECK(engaged);
        try {
            return static_cast<bool>(inner.await_ready());
        } catch (...) {
            launchFailure = std::current_exception();
            return true;
        }
    }

    // 带类型的句柄原样交给内层：它可能要读等待者的环境。返回类型归一：内层返回 void /
    // bool 时为 bool（抛出时 false：不挂起）；返回句柄时为 coroutine_handle<>（抛出时返回
    // 等待者自己：转移回自己，等价于不挂起）。
    template <class Promise>
    typename AsResultSuspend<InnerSuspendResult<Inner, Promise>>::type
    await_suspend(coroutine_handle<Promise> const awaiting) {
        using Raw = InnerRawSuspendResult<Inner, Promise>;
        static_assert(IsValidSuspendResult<Raw>::value,
                      "await_suspend must return void, bool, or coroutine_handle<Z>");
        using Normalized = NormalizedSuspendResult<Raw>;
        try {
            return suspendInner(awaiting, std::is_void<Normalized>{});
        } catch (...) {
            launchFailure = std::current_exception();
            return AsResultSuspend<Normalized>::resumeSelf(awaiting);
        }
    }
#else
    auto await_ready()
        -> decltype(static_cast<bool>(std::declval<Inner&>().await_ready())) {
        return static_cast<bool>(inner.await_ready());
    }

    // 带类型的句柄原样交给内层：它可能要读等待者的环境。
    template <class Promise>
    auto await_suspend(coroutine_handle<Promise> const awaiting)
        -> decltype(std::declval<Inner&>().await_suspend(awaiting)) {
        return inner.await_suspend(awaiting);
    }
#endif

    // 构造 ResultType 一律用圆括号（codex6#2）：值类型是 std::initializer_list<E> 时
    // 花括号会选中 Result 的 initializer_list 构造函数，把错误包成值，见 result.hpp。
    ResultType await_resume() {
#if CO2_HAS_EXCEPTIONS
        if (launchFailure) return ResultType(Error{std::move(launchFailure)});
#endif
        // 写全限定名（codex4#6）：不限定的调用会经参数依赖查找，把内层 awaiter 所在命名
        // 空间里同名的函数也拉进候选，它更匹配时就顶替了这里的判断。
        auto completion = ::co2::detail::completionOf(
            inner, typename HasAwaitCompletion<Inner>::type{});
        if (completion.isStopped()) return ResultType::stopped();
        if (completion.hasError()) return ResultType(std::move(completion).error());
#if CO2_HAS_EXCEPTIONS
        try {
            return resumeInner(std::is_void<Awaited>{});
        } catch (...) {
            return ResultType(Error{std::current_exception()});
        }
#else
        return resumeInner(std::is_void<Awaited>{});
#endif
    }

  private:
    using AsResultStorage<Inner>::inner;
    using AsResultStorage<Inner>::launchFailure;
    using AsResultStorage<Inner>::engaged;

    // 取内层 awaiter 的调用直接写在 placement new 里（codex3#3）：getAwaiter 交出纯右值
    // 时，C++17 起由它直接初始化内层，不经过移动构造，删除了移动构造、只能复制的
    // awaiter 也能用。若先经转发参数传进 constructInner，纯右值已经物化成临时对象，
    // 就只能再移动一次。
    //
    // engaged 与 placement new 写在同一个完整表达式里（codex4#3）。C++14 允许不省略复制，
    // 这时 getAwaiter 交出的纯右值先物化成临时对象，内层从它移动构造，它在完整表达式末尾
    // 才析构。engaged 若在下一条语句才置位，临时对象的析构一抛异常，已构造的内层就被当成
    // 未构造，漏了析构。放进同一个表达式，析构临时对象时 engaged 已经为真；构造本身抛出时
    // 赋值不会求值，engaged 仍为假。
    template <class Awaitable> void launchInner(Awaitable&& awaitable) {
        engaged = (static_cast<void>(::new (static_cast<void*>(std::addressof(inner)))
                                         Inner(::co2::detail::getAwaiter(
                                             std::forward<Awaitable>(awaitable)))),
                   true);
    }

    // 包装搬进帧时内层能移动就移动，不能移动（删除了移动构造）就复制。
    using InnerSource =
        typename std::conditional<CanMoveConstruct<Inner>::value, Inner&&,
                                  Inner const&>::type;

    // 圆括号直接初始化：AwaiterRef 的构造函数是 explicit。
    // 与 launchInner 同样写成一个完整表达式：实参已是引用，但 Inner 的移动 / 复制构造
    // 函数若带默认实参，那个临时对象也在这里、在内层构造好之后析构。
    template <class Source> void constructInner(Source&& source) {
        engaged = (static_cast<void>(::new (static_cast<void*>(std::addressof(inner)))
                                         Inner(std::forward<Source>(source))),
                   true);
    }

#if CO2_HAS_EXCEPTIONS
    template <class Promise>
    bool suspendInner(coroutine_handle<Promise> const awaiting, std::true_type) {
        inner.await_suspend(awaiting);
        return true;
    }

    template <class Promise>
    typename AsResultSuspend<InnerSuspendResult<Inner, Promise>>::type
    suspendInner(coroutine_handle<Promise> const awaiting, std::false_type) {
        return inner.await_suspend(awaiting);
    }
#endif

    ResultType resumeInner(std::false_type) { return ResultType(inner.await_resume()); }

    ResultType resumeInner(std::true_type) {
        inner.await_resume();
        return ResultType{};
    }
};

} // namespace detail

// asResult(x) 的返回类型。Awaitable 对右值是值类型（拥有 x），对左值是引用类型。
// 保持聚合类型：显式构造 AsResult<Ready const&>{Ready{}} 时保留聚合临时对象生命周期延长，
// 以及 C++20 聚合类模板实参推导、指定成员初始化与 constexpr 性质。
template <class Awaitable> struct AsResult {
    Awaitable awaitable;

    detail::AsResultAwaiter<detail::AwaiterOf<Awaitable>> operator_co_await() && {
        return detail::AsResultAwaiter<detail::AwaiterOf<Awaitable>>{
            detail::AsResultLaunch{}, std::forward<Awaitable>(awaitable)};
    }
};

template <class Awaitable> AsResult<Awaitable> asResult(Awaitable&& awaitable) {
    return AsResult<Awaitable>{std::forward<Awaitable>(awaitable)};
}

} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
