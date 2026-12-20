#pragma once

#include <cstddef>
#include <exception>
#include <initializer_list>
#include <memory>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

#include "awaitable/core/completion.hpp"
#include "awaitable/core/contract.hpp"
#include "awaitable/core/coroutine_handle.hpp"
#include "awaitable/core/detail/await_slot.hpp"
#include "awaitable/core/detail/awaitable.hpp"
#include "awaitable/core/detail/over_aligned.hpp"
#include "awaitable/core/detail/value_traits.hpp"

// 帧的恢复/收尾路径把状态机（Body::operator()）内联进来后，MSVC 会把 co_return 之后的
// 收尾判成不可达并报到本文件的行号上；C4702 以函数开括号处的状态为准，见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

// co2 核心：协程帧与 ramp。执行 [dcl.fct.def.coroutine] 规定的协程体变换：
//
//   promise-type promise promise-constructor-arguments;
//   try { co_await promise.initial_suspend(); function-body }
//   catch (...) { if (!initial-await-resume-called) throw;
//   promise.unhandled_exception(); } final-suspend: co_await promise.final_suspend();
//
// 帧是一次分配的标准布局对象：{ header, promise } 前缀、参数副本（Params）、局部与
// 程序计数器（Body）、awaiter 槽、allocator。构造顺序 参数副本 → promise → 局部，
// 销毁顺序 awaiter → 局部 → promise → 参数副本，与标准一致。核心不含任何同步。
//
// 变换里的 try 块分在两处：initial-await-resume-called 为假的那一段（promise 构造到
// initial awaiter 的 await_suspend）在 ramp（runRamp）里，异常销毁帧并抛给调用方；为真
// 的那一段（initial awaiter 的 await_resume 起）在 step 里，异常进入 unhandled_exception。
//
// 禁用异常的构建里（CO2_HAS_EXCEPTIONS 为 0）没有这个 try / catch，promise 也不需要
// unhandled_exception()——与原生编译器在 -fno-exceptions 下的要求一致。前一段的回滚靠
// 守卫对象而不是 catch，所以两种构建下是同一份代码。

namespace co2 {
namespace detail {

// 挂起点编号（程序计数器）：0 是协程体起点，其余取自源码行号。它是没有枚举项的作用域
// 枚举而不是整数：CO2_AWAIT 展开出的 case 标签必须能隐式转换成所在 switch 的条件类型，
// 而作用域枚举不能隐式转换成任何别的类型——挂起点一旦落进协程体里用户自己的 switch，
// 就是编译错误，而不是等到恢复时才发现标签绑错了 switch。
enum class SuspendPoint : unsigned {};

// 帧内 awaiter 槽的内联容量（字节）。默认是 CO2_AWAIT_STORAGE_SIZE；一个 promise 的全部
// awaiter 都是已知的小类型时（例如生成器：体内禁止 co_await）可以特化得更小，省掉每个帧
// 里用不上的缓冲。超出容量的 awaiter 照常回落到堆，所以特化只影响大小，不影响正确性。
template <class Promise>
struct AwaitStorageSize
    : std::integral_constant<std::size_t, CO2_AWAIT_STORAGE_SIZE> {};

// promise 上接收"没有值"的两个入口，都是可选的：
//
//   void return_stopped() noexcept;          // 协程以已停止结束
//   void return_error(co2::Error) noexcept;  // 协程以错误结束
//
// 名字比照 return_value / return_void。它们只记录结果，向等待者转交由随后的
// final_suspend 完成。与 P2300 的 unhandled_stopped() 不同名是有意的：那个成员返回要
// 恢复的句柄，调用它之后协程不再被恢复；这里的入口在协程体收尾之后被调用。
template <class Promise> struct HasReturnStopped {
    template <class P>
    static auto probe(int)
        -> decltype(static_cast<void>(std::declval<P&>().return_stopped()),
                    std::true_type{});
    template <class> static std::false_type probe(long);
    using type = decltype(probe<Promise>(0));
};

template <class Promise> struct HasReturnError {
    template <class P>
    static auto probe(int)
        -> decltype(static_cast<void>(
                        std::declval<P&>().return_error(std::declval<Error>())),
                    std::true_type{});
    template <class> static std::false_type probe(long);
    using type = decltype(probe<Promise>(0));
};

// 帧中与 allocator 无关的部分。Body 的 operator() 以它为上下文，因此每个协程体只
// 实例化一份 step 逻辑，不随 allocator 变化。
template <class Promise, class Params, class Body> struct FrameCore {
    using InitialAwaiter =
        AwaiterOf<decltype(std::declval<Promise&>().initial_suspend())>;
    using FinalAwaiter = AwaiterOf<decltype(std::declval<Promise&>().final_suspend())>;

    // ---- 布局：prefix 必须是第一个成员 ----
    FramePrefix<Promise> prefix;
    alignas(Params) unsigned char paramsStorage[sizeof(Params)];
    alignas(Body) unsigned char bodyStorage[sizeof(Body)];
    // 两个小成员排在 awaiter 槽之前：槽按 max_align_t 对齐，它前面常有一段填充可以容纳
    // 它们；排在槽后面则每个帧都要为这 5 个字节多占一整个对齐单位。
    SuspendPoint suspendPoint;
    // 局部（Body）在离开协程体作用域时就销毁——co_return、掉出末尾或异常逃出——
    // 早于 final_suspend，与标准一致；destroy() 只销毁仍然存活的那一份。
    bool bodyAlive;
    AwaitSlot<AwaitStorageSize<Promise>::value> slot;

    // ---- Body 侧的访问 ----
    //
    // launder 的次数。从字节存储取回用 placement new 构造的对象按标准要经 std::launder
    // （config.hpp 的 launderPointer）。GCC 在 C++17 及以上把它保留为一个直到生成代码
    // 才消失的内部调用，它的结果与原指针之间的关系对存储转发、别名分析不可见：同一次
    // await 里每多一次 launder，GCC 就可能多出重新加载、重复检查和多余的写。热路径因此
    // 只在必要处 launder，取到的引用在对象的生存期内一直复用（标准只要求指针确实指向
    // 那个对象，不要求每次重新 launder）：
    //   - promise 是 PromiseStorage 的 union 成员（标准布局时），按名字访问，不需要
    //     launder；ramp 用构造它的 new 表达式给出的指针。
    //   - Body 每一步在 step 入口 launder 一次，整步只用这一个引用。
    //   - awaiter：emplace 返回 new 表达式给出的引用，await_ready / await_suspend 用它；
    //     恢复点用同一类型从槽里取回 awaiter。

    Promise& promise() noexcept {
        return prefix.promise.get();
    }
    Params& params() noexcept {
        return *::co2::detail::launderPointer(reinterpret_cast<Params*>(paramsStorage));
    }
    Body& body() noexcept {
        return *::co2::detail::launderPointer(reinterpret_cast<Body*>(bodyStorage));
    }

    coroutine_handle<Promise> handle() noexcept {
        return coroutine_handle<Promise>::from_address(&prefix.header);
    }

    template <class Awaitable>
    auto transform(Awaitable&& awaitable)
        -> decltype(::co2::detail::transformAwaitable(
            std::declval<Promise&>(), std::forward<Awaitable>(awaitable))) {
        return ::co2::detail::transformAwaitable(promise(),
                                                 std::forward<Awaitable>(awaitable));
    }

    template <class Awaiter, class Value> Awaiter& emplaceAwaiter(Value&& value) {
        return slot.template emplace<Awaiter>(std::forward<Value>(value));
    }

    template <class Awaiter> Awaiter& awaiter() noexcept {
        return slot.template get<Awaiter>();
    }

    // 类型擦除的复位：异常路径不知道槽里是什么。
    void resetAwaiter() noexcept { slot.reset(); }

    // await 正常结束：awaiter 的类型已知，直接析构（平凡析构的内联 awaiter 是空操作）。
    // 传入的是 emplaceAwaiter() / awaiter() 已经给出的那个对象；无参重载供不知道地址时用。
    template <class Awaiter> void resetAwaiterAs() noexcept {
        slot.template resetAs<Awaiter>();
    }

    template <class Awaiter> void resetAwaiterAs(Awaiter& awaiter) noexcept {
        slot.template resetAs<Awaiter>(awaiter);
    }

    // 一经调用 await_suspend，协程即视为挂起；另一线程可以在 await_suspend 返回前
    // 就 resume()。因此生成的代码在调用 await_suspend 之前就清掉 running。
    void markSuspended() noexcept { prefix.header.state = FrameState::suspended; }
    void markRunning() noexcept { prefix.header.state = FrameState::running; }
    void markDone() noexcept { prefix.header.state = FrameState::done; }

    // 初始挂起点之后的第一条语句：initial awaiter 的 await_resume()。标准在求值它之前
    // 就把 initial-await-resume-called 置真（[dcl.fct.def.coroutine]/5），所以它抛出的
    // 异常与协程体里的异常一样进入 unhandled_exception，帧仍由拥有者销毁。"初始挂起点
    // 之前"的异常（get_return_object、initial_suspend、await_ready、await_suspend）全部
    // 发生在 ramp 里，由 runRamp 销毁帧并抛给调用方。
    void finishInitialSuspend() {
        auto& initial = awaiter<InitialAwaiter>();
        initial.await_resume();
        resetAwaiterAs<InitialAwaiter>(initial);
    }

    // 掉出协程末尾：有 return_void 就调用它；没有时标准是未定义行为，这里报告契约违规。
    void returnVoidAtEnd() { returnVoidAtEnd(0); }

    // CO2_RETURN 的非空实参直接交给 promise，保留花括号、位域和重载决议。
    // 空实参在协程的词法作用域内调用 return_void，再接受宏末尾的空参数列表。
    struct EmptyReturn { void return_value() const noexcept {} };
    template <class F> Promise& returnTarget(std::false_type, F) noexcept {
        return promise();
    }
    template <class F> EmptyReturn returnTarget(std::true_type, F callVoid) {
        callVoid(promise());
        return {};
    }

    // 离开协程体作用域：销毁局部。Body 正在执行自己的成员函数时也可以调用，只要之后
    // 不再访问它的成员。
    void destroyBody() noexcept {
        if (not bodyAlive) return;
        bodyAlive = false;
        body().~Body();
    }

    // co_await promise.final_suspend()。挂起时 done 置真、帧保留到 owner destroy()；
    // 不挂起（await_ready 为真，或 await_suspend 返回 false）时与任何 await 表达式一样
    // 先求值 await_resume()，然后控制流掉出协程末尾，协程状态被销毁，返回后不得再访问帧。
    FrameHeader* enterFinalSuspend() noexcept {
        destroyBody();
        return awaitFinalSuspend();
    }

    // 同上，用在局部已经销毁的路径上（恢复点收尾、step 的 catch）。这两处不能再调用
    // enterFinalSuspend：第二次 destroyBody() 在运行时是空操作，但 GCC 14 -O2/-O3 证明
    // 不了 bodyAlive 已经是 false（中间夹着 promise 的入口调用），于是把"对已结束生命
    // 期的局部再跑一遍析构"当成可能路径，报 -Wmaybe-uninitialized，-Werror 下构建失败。
    //
    // 构造 awaiter 与第一次 await_ready() 写在同一个完整表达式里，与 CO2_AWAIT 的展开相同
    // （codex4#5）：final_suspend() 返回的临时对象（以及取 awaiter 时产生的临时对象）活到
    // await_ready() 之后。awaiter 若借用了它们，问就绪时它们还在。
    FrameHeader* awaitFinalSuspend() noexcept {
        FinalAwaiter* awaiter;
        if ((awaiter = std::addressof(slot.template emplace<FinalAwaiter>(
                 ::co2::detail::getAwaiter(promise().final_suspend()))))
                ->await_ready()) {
            awaiter->await_resume();
            destroySelf();
            return nullptr;
        }
        markDone();
        auto const outcome = ::co2::detail::suspendWith(*awaiter, handle());
        if (not outcome.suspended) {
            markRunning();
            awaiter->await_resume();
            destroySelf();
            return nullptr;
        }
        return outcome.next;
    }

    // 恢复点：在 await_resume() 之前问 awaiter 这次等待是怎么结束的。
    //
    // 返回 false：有值（或者 awaiter 没有 await_completion()，那就一定有值），生成的代码
    // 照常调用 await_resume() 并继续。返回 true：出错或已停止，协程已经就此结束——
    // awaiter 与局部已销毁，promise 已收到结果，final_suspend 已经求值——`next` 是要转移
    // 到的目标，Body 必须立刻返回它，不能再碰自己的任何成员。
    //
    // `awaiter` 是在恢复点上从槽里取出的 awaiter 引用；已停止或出错时，deliver… 直接
    // 用它完成复位，不从槽里再取一次。
    template <class Awaiter> bool finishUnlessValue(Awaiter& awaiter, FrameHeader*& next) {
        return finishUnlessValue(awaiter, next,
                                 typename HasAwaitCompletion<Awaiter>::type{});
    }

  private:
    template <class Awaiter>
    bool finishUnlessValue(Awaiter&, FrameHeader*&, std::false_type) noexcept {
        return false;
    }

    // 收尾的顺序与异常逃出协程体时相同：awaiter → 局部 → promise 的入口 →
    // final_suspend。前三步在 deliver… 里，各有"promise 有入口 / 没有入口"两个版本。
    //
    // 没有入口的版本不返回，所以声明成 [[noreturn]] void，而不是让一个"返回
    // FrameHeader*"的函数带 [[noreturn]]：后一种写法 MSVC 报 C4646。
    //
    // 两条分支各自进入 final_suspend，没有合并成分支之后的一次调用。合并的写法试过：
    // GCC -O2 为协程体生成的指令随之改变，基准的"对称转移"一项从 12.0 变成 12.6 纳秒；
    // 分开写时，GCC 与 Clang 生成的指令都与拆出 deliver… 之前逐条相同。
    template <class Awaiter>
    bool finishUnlessValue(Awaiter& awaiter, FrameHeader*& next, std::true_type) {
        Completion completion = awaiter.await_completion();
        if (completion.isValue()) return false;
        if (completion.isStopped()) {
            deliverStopped(awaiter, typename HasReturnStopped<Promise>::type{});
            next = awaitFinalSuspend();
        } else {
            deliverError(awaiter, std::move(completion).error(),
                         typename HasReturnError<Promise>::type{});
            next = awaitFinalSuspend();
        }
        return true;
    }

    template <class Awaiter>
    void deliverStopped(Awaiter& awaiter, std::true_type) noexcept {
        resetAwaiterAs(awaiter);
        destroyBody();
        promise().return_stopped();
    }

    // promise 没有 return_stopped()：已停止既不是值，也不是能抛进协程体的错误。
    template <class Awaiter>
    [[noreturn]] void deliverStopped(Awaiter&, std::false_type) noexcept {
        CO2_CONTRACT_FAIL("a stopped completion reached a promise that has no "
                          "return_stopped()");
    }

    template <class Awaiter>
    void deliverError(Awaiter& awaiter, Error&& error, std::true_type) noexcept {
        resetAwaiterAs(awaiter);
        destroyBody();
        promise().return_error(std::move(error));
    }

    // promise 没有 return_error()：在协程体内重新抛出，和 await_resume() 抛出一样落进
    // step 的 catch——awaiter 与局部由那里销毁，promise 收到 unhandled_exception()。为
    // 标准写的 promise 因此照常工作。禁用异常时没有这条退路，是契约违规。
    template <class Awaiter>
    [[noreturn]] void deliverError(Awaiter&, Error&& error, std::false_type) {
        CO2_DETAIL_RAISE_OR_FAIL(error, "an error completion reached a promise that has "
                                        "no return_error()");
    }

    template <class P = Promise>
    auto returnVoidAtEnd(int) -> decltype(std::declval<P&>().return_void()) {
        return promise().return_void();
    }

    void returnVoidAtEnd(long) {
        CO2_CONTRACT_FAIL("co2 coroutine flowed off the end without return_void()");
    }

    void destroySelf() noexcept { prefix.header.destroy(&prefix.header); }
};

// 宏生成的 Body 的空基类：让成员初始化列表在没有参数时也有合法的首项。
struct BodyBase {};

// ---- promise 构造：能用参数副本构造就传入，否则默认构造 ----
//
// 都返回 new 表达式给出的指针：它直接指向新建的 promise，ramp 用它而不必再从存储
// launder 一次。

// 宏生成的参数列表以它收尾，这样 0 个参数时也没有悬空逗号。
struct NoMoreParams {};

// promise 的构造函数要经隐式转换取实参时（只接受 Ticket const&，参数副本是能转换成
// Ticket 的 Source），转换出的临时对象在这条 new 表达式所在的完整表达式末尾、promise
// 构造好之后才析构；它抛出时异常离开本函数，ramp 的回滚还不知道 promise 已经构造。
// 所以 new 表达式给出的指针在同一个完整表达式里交给守卫，由它析构 promise（codex5#6）；
// 正常路径上清空守卫。用守卫而不是 try / catch：禁用异常的构建里也能编译，析构体在那里
// 被消去。
template <class Promise, class... Params>
Promise* constructPromiseAt(void* const at, std::true_type, Params&... params) {
    struct DestroyOnFailure {
        Promise* promise;
        ~DestroyOnFailure() {
            if (promise != nullptr) promise->~Promise();
        }
    } guard{nullptr};
    guard.promise = ::new (at) Promise(params...);
    auto* const promise = guard.promise;
    guard.promise = nullptr;
    return promise;
}

// 默认构造同样经过守卫（codex6#3）：默认构造函数的默认实参（promise_type(Ticket const&
// = {})）也是在 promise 构造好之后才析构的临时对象。
template <class Promise, class... Params>
Promise* constructPromiseAt(void* const at, std::false_type, Params&...) {
    return ::co2::detail::constructPromiseAt<Promise>(at, std::true_type{});
}

template <class Promise, class Tuple, std::size_t... Index>
Promise* constructPromiseFromTuple(void* const at, Tuple& params,
                                   std::index_sequence<Index...>) {
    return ::co2::detail::constructPromiseAt<Promise>(
        at, std::is_constructible<Promise, decltype(std::get<Index>(params))...>{},
        std::get<Index>(params)...);
}

// 末尾实参是 NoMoreParams；其余是参数副本的左值。
template <class Promise, class... Args>
Promise* constructPromise(void* const at, Args&&... args) {
    auto params = std::forward_as_tuple(args...);
    return ::co2::detail::constructPromiseFromTuple<Promise>(
        at, params, std::make_index_sequence<sizeof...(Args) - 1U>{});
}

// 宏生成的参数副本类型提供 _co2_construct_promise(void*)（局部类不能有成员模板，
// promise 类型在生成时已知）；手写的（测试）没有时默认构造 promise。
template <class Promise, class Params>
auto constructPromiseFor(Params& params, void* const at, int)
    -> decltype(params._co2_construct_promise(at)) {
    return params._co2_construct_promise(at);
}

template <class Promise, class Params>
Promise* constructPromiseFor(Params&, void* const at, long) {
    return ::co2::detail::constructPromiseAt<Promise>(at, std::true_type{});
}

// ---- 参数副本的构造 ----
//
// 宏生成的 _co2_make_params 是一个按引用捕获函数参数的无参 lambda：create 把帧里参数
// 副本的地址写进 at，lambda 在那里构造参数副本，并在同一个完整表达式里置位 built。
//
// 地址与标志不作 lambda 的形参（codex6#1）：形参与函数参数处在 lambda 体的同一个查找
// 范围里，函数参数恰好同名（_co2_at、_co2_built）时被形参遮蔽，参数副本静默地拿到了
// 地址或标志。它们放在 ramp 最外层块里的一个局部（_co2_params_slot）里，lambda 按引用
// 捕获：那个块里已有的名字不可能再是函数参数的名字（同名即重复声明，编译错误），所以
// 它遮蔽不了任何函数参数。
struct ParamsSlot {
    void* at;
    bool built;
};

struct CaptureInPlace {};

// 协程参数在帧里的单成员包装（[dcl.fct.def.coroutine]/13）：用两元列表 {CaptureInPlace{}, arg}
// 原地调用构造函数（C++14 -fno-elide-constructors 下也不产生中间对象），内部以圆括号直接初始化
// T，保留 explicit 移动构造，也不改变参数成员的名字与函数式宏护栏。
// 非平凡析构的值参数在 placement new 的同一完整表达式里交给守卫（codex5#6）：T 的移动 /
// 复制构造函数若带默认实参，该临时对象在 T 构造好之后析构抛出时，由守卫销毁这个已构造的 T。
template <class T, bool = std::is_trivially_destructible<T>::value>
struct CapturedParam {
    using NonConst = typename std::remove_cv<T>::type;
    union {
        T value;
    };

    template <class Arg>
    CapturedParam(CaptureInPlace, Arg&& arg) noexcept(
        IsNothrowConstructible<T, Arg&&>::value) {
        struct DestroyOnFailure {
            T* built;
            ~DestroyOnFailure() {
                if (built != nullptr) built->~NonConst();
            }
        } guard{nullptr};
        void* const slot = const_cast<void*>(
            static_cast<void const volatile*>(std::addressof(value)));
        guard.built = ::new (slot) T(std::forward<Arg>(arg));
        guard.built = nullptr;
    }

    CapturedParam(CapturedParam const&) = delete;
    CapturedParam& operator=(CapturedParam const&) = delete;

    ~CapturedParam() { value.~NonConst(); }
};

template <class T> struct CapturedParam<T, true> {
    T value;

    template <class Arg>
    CapturedParam(CaptureInPlace, Arg&& arg) noexcept(
        IsNothrowConstructible<T, Arg&&>::value)
        : value(std::forward<Arg>(arg)) {}

    CapturedParam(CapturedParam const&) = delete;
    CapturedParam& operator=(CapturedParam const&) = delete;
};

template <class T> struct CapturedParam<T&, true> {
    T& value;
    CapturedParam(CaptureInPlace, T& arg) noexcept : value{arg} {}
    CapturedParam(CapturedParam const&) = delete;
    CapturedParam& operator=(CapturedParam const&) = delete;
};

template <class T> struct CapturedParam<T&&, true> {
    T&& value;
    CapturedParam(CaptureInPlace, T&& arg) noexcept : value{std::move(arg)} {}
    CapturedParam(CapturedParam const&) = delete;
    CapturedParam& operator=(CapturedParam const&) = delete;
};

// Body 里的参数成员类型：值参数与左值引用参数以左值引用借用帧内副本；右值引用参数保持
// T&&，使协程体内的 decltype(param) 与原生 C++20 协程一致（具名右值引用在表达式中仍为左值）。
template <class T> struct BodyParamRef { using type = T&; };
template <class T> struct BodyParamRef<T&&> { using type = T&&; };

// ---- 分配：promise 的 operator new / operator delete /
// get_return_object_on_allocation_failure ----

template <class Promise> struct HasPromiseOperatorNew {
    template <class P>
    static auto probe(int)
        -> decltype(static_cast<void>(P::operator new(std::size_t{})), std::true_type{});
    template <class> static std::false_type probe(long);
    static constexpr bool value = decltype(probe<Promise>(0))::value;
};

// 任何形式的 promise 类内 operator new（含 operator new(size_t, 参数...)）。借助名字查找
// 二义性探测：派生类同时继承 promise 与一个自带 operator new 的探针基类，promise 只要
// 声明了 operator new，派生类里的查找就二义、表达式无效。
struct OperatorNewProbe {
    static void* operator new(std::size_t, OperatorNewProbe*) noexcept;
};
template <class Promise> struct OperatorNewProbeDerived : Promise, OperatorNewProbe {};

template <class Promise, bool Inheritable> struct HasAnyPromiseOperatorNewImpl {
    template <class D>
    static auto probe(int)
        -> decltype(static_cast<void>(D::operator new(
                        std::size_t{}, static_cast<OperatorNewProbe*>(nullptr))),
                    std::false_type{});
    template <class> static std::true_type probe(long);
    static constexpr bool value =
        decltype(probe<OperatorNewProbeDerived<Promise>>(0))::value;
};
template <class Promise> struct HasAnyPromiseOperatorNewImpl<Promise, false> {
    static constexpr bool value = false;
};
template <class Promise>
struct HasAnyPromiseOperatorNew
    : std::integral_constant<
          bool, HasAnyPromiseOperatorNewImpl<
                    Promise, std::is_class<Promise>::value &&
                                 not std::is_final<Promise>::value>::value> {};

template <class Promise>
auto promiseAllocate(std::size_t const size, int)
    -> decltype(Promise::operator new(size)) {
    return Promise::operator new(size);
}

template <class Promise>
auto promiseDeallocate(void* const pointer, std::size_t const size, Rank<2>)
    -> decltype(Promise::operator delete(pointer, size)) {
    return Promise::operator delete(pointer, size);
}

template <class Promise>
auto promiseDeallocate(void* const pointer, std::size_t, Rank<1>)
    -> decltype(Promise::operator delete(pointer)) {
    return Promise::operator delete(pointer);
}

template <class Promise>
void promiseDeallocate(void* const pointer, std::size_t, Rank<0>) noexcept {
    ::operator delete(pointer); // promise 只提供 operator new 时回落到全局 delete
}

template <class Promise> struct HasAllocationFailureObject {
    template <class P>
    static auto probe(int)
        -> decltype(static_cast<void>(P::get_return_object_on_allocation_failure()),
                    std::true_type{});
    template <class> static std::false_type probe(long);
    static constexpr bool value = decltype(probe<Promise>(0))::value;
};

// ---- 标准判为病式、co2 曾默默接受的 promise（设计稿 D9） ----

// [dcl.fct.def.coroutine]/6 按名字判断：在 promise 类型的作用域里查找 return_void 与
// return_value，两者都找到任何声明（哪怕是被 SFINAE 禁用的模板）即为病式。探测同样借助
// 名字查找二义性：派生类同时继承 promise 与声明了该名字的探针基类。
struct ReturnProbeTag {};
struct ReturnValueProbe {
    void return_value(ReturnProbeTag);
};
struct ReturnVoidProbe {
    void return_void(ReturnProbeTag);
};
template <class Promise, class Probe> struct ReturnProbeDerived : Promise, Probe {};

template <class Promise, class Probe, bool Inheritable> struct DeclaresReturnNameImpl {
    template <class D> static auto probe(int, ReturnValueProbe*)
        -> decltype(std::declval<D&>().return_value(ReturnProbeTag{}), std::false_type{});
    template <class D> static auto probe(int, ReturnVoidProbe*)
        -> decltype(std::declval<D&>().return_void(ReturnProbeTag{}), std::false_type{});
    template <class> static std::true_type probe(long, ...);
    static constexpr bool value = decltype(probe<ReturnProbeDerived<Promise, Probe>>(
        0, static_cast<Probe*>(nullptr)))::value;
};
template <class Promise, class Probe> struct DeclaresReturnNameImpl<Promise, Probe, false> {
    static constexpr bool value = false;
};
template <class Promise, class Probe>
struct DeclaresReturnName
    : std::integral_constant<
          bool, DeclaresReturnNameImpl<Promise, Probe,
                                       std::is_class<Promise>::value &&
                                           not std::is_final<Promise>::value>::value> {};

// co_await promise.final_suspend() 整个表达式不得潜在抛出（[dcl.fct.def.coroutine]/15）。
template <class Promise> struct FinalSuspendIsNoexcept {
    using Expression =
        decltype(::co2::detail::getAwaiter(std::declval<Promise&>().final_suspend()));
    using Stored = typename AwaiterStorage<Expression>::type;
    // 左值在帧里用 AwaiterRef 转发，await_resume 的异常规范要看它指向的原对象。
    using Target = typename std::conditional<std::is_lvalue_reference<Expression>::value,
                                             Expression, Stored&>::type;
    static constexpr bool value =
        noexcept(::co2::detail::getAwaiter(std::declval<Promise&>().final_suspend())) &&
        IsNothrowConstructible<Stored, Expression>::value &&
        noexcept(static_cast<bool>(std::declval<Stored&>().await_ready())) &&
        noexcept(::co2::detail::suspendWith(
            std::declval<Stored&>(),
            std::declval<coroutine_handle<Promise>>())) &&
        noexcept(std::declval<Target>().await_resume());
};

template <class Promise> void checkPromiseRequirements() noexcept {
    static_assert(not(HasAnyPromiseOperatorNew<Promise>::value &&
                      not HasPromiseOperatorNew<Promise>::value),
                  "co2: the promise declares operator new but not operator new(std::size_t); "
                  "co2 cannot pass the coroutine parameters to operator new (design D9), "
                  "so provide operator new(std::size_t) or use an allocator parameter");
    static_assert(not(DeclaresReturnName<Promise, ReturnVoidProbe>::value &&
                      DeclaresReturnName<Promise, ReturnValueProbe>::value),
                  "co2: a promise type must not declare both return_void and return_value "
                  "([dcl.fct.def.coroutine]/6)");
    static_assert(FinalSuspendIsNoexcept<Promise>::value,
                  "co2: co_await promise.final_suspend() must not be potentially-throwing "
                  "([dcl.fct.def.coroutine]/15): mark final_suspend and the final awaiter's "
                  "await_ready / await_suspend / await_resume noexcept");
}

// 帧的原始内存：来源是 promise 的 operator new（若有）或 allocator。
//
// 帧的对齐不超过 alignof(std::max_align_t) 时按帧类型分配一个对象。超对齐的帧（局部或
// 参数里有 alignas 更大的成员）不能指望这两个来源给出足够的对齐，于是按字节多要一些并
// 在块内手工对齐（over_aligned.hpp），释放时归还整块。只在成员函数里实例化——那时
// Frame 已经是完整类型。
template <class Frame, class Promise, class FrameAllocator> struct FrameMemory {
    using Traits = std::allocator_traits<FrameAllocator>;
    using ByteAllocator = typename Traits::template rebind_alloc<unsigned char>;
    using ByteTraits = std::allocator_traits<ByteAllocator>;
    using FromPromise =
        std::integral_constant<bool, HasPromiseOperatorNew<Promise>::value>;
    using OverAligned = IsOverAligned<Frame>;

    // 返回未构造的帧存储。promise 的 operator new 返回空时返回空。
    static Frame* allocate(FrameAllocator& allocator) {
        return place(allocateBlock(allocator, FromPromise{}), OverAligned{});
    }

    static void deallocate(Frame* const frame, FrameAllocator& allocator) noexcept {
        deallocateBlock(blockOf(frame, OverAligned{}), allocator, FromPromise{});
    }

  private:
    static constexpr std::size_t blockSize() noexcept {
        return OverAligned::value
                   ? overAlignedBlockSize(sizeof(Frame), alignof(Frame))
                   : sizeof(Frame);
    }

    static void* allocateBlock(FrameAllocator&, std::true_type) {
        return ::co2::detail::promiseAllocate<Promise>(blockSize(), 0);
    }

    static void* allocateBlock(FrameAllocator& allocator, std::false_type) {
        return allocateFrom(allocator, OverAligned{});
    }

    static void* allocateFrom(FrameAllocator& allocator, std::false_type) {
        return Traits::allocate(allocator, 1);
    }

    static void* allocateFrom(FrameAllocator& allocator, std::true_type) {
        ByteAllocator bytes(allocator);
        return ByteTraits::allocate(bytes, blockSize());
    }

    static Frame* place(void* const block, std::false_type) noexcept {
        return static_cast<Frame*>(block);
    }

    static Frame* place(void* const block, std::true_type) noexcept {
        if (block == nullptr) return nullptr;
        return static_cast<Frame*>(
            placeOverAligned(block, sizeof(Frame), alignof(Frame)));
    }

    static void* blockOf(Frame* const frame, std::false_type) noexcept { return frame; }

    static void* blockOf(Frame* const frame, std::true_type) noexcept {
        return ::co2::detail::overAlignedBlockOf(frame);
    }

    static void deallocateBlock(void* const block, FrameAllocator&,
                                std::true_type) noexcept {
        ::co2::detail::promiseDeallocate<Promise>(block, blockSize(), Rank<2>{});
    }

    static void deallocateBlock(void* const block, FrameAllocator& allocator,
                                std::false_type) noexcept {
        deallocateTo(block, allocator, OverAligned{});
    }

    static void deallocateTo(void* const block, FrameAllocator& allocator,
                             std::false_type) noexcept {
        Traits::deallocate(allocator, static_cast<Frame*>(block), 1);
    }

    static void deallocateTo(void* const block, FrameAllocator& allocator,
                             std::true_type) noexcept {
        ByteAllocator bytes(allocator);
        ByteTraits::deallocate(bytes, static_cast<unsigned char*>(block), blockSize());
    }
};

// ---- 完整的帧 ----

// C++14 的 allocator_traits 可能没有 is_always_equal。此时沿用标准的回退规则，
// 先看分配器自己的声明，再以空类型为默认值。
template <class A>
auto allocatorAlwaysEqual(Rank<2>) -> typename std::allocator_traits<A>::is_always_equal;
template <class A> auto allocatorAlwaysEqual(Rank<1>) -> typename A::is_always_equal;
template <class A> auto allocatorAlwaysEqual(Rank<0>) -> std::is_empty<A>;

template <class A>
using CanRebuildAllocator = std::integral_constant<
    bool, std::is_empty<A>::value && std::is_nothrow_default_constructible<A>::value &&
              decltype(::co2::detail::allocatorAlwaysEqual<A>(Rank<2>{}))::value>;

// 保存调用方的分配器。空分配器可无异常重建且实例可互换时，帧里省去这份副本。
// 此处只看原类型：重绑定类型可能依赖 sizeof(Frame)，要等到帧定义完整后才实例化。
template <class Core, class Allocator, bool Rebuild = CanRebuildAllocator<Allocator>::value>
struct FrameLayout {
    Core core;
    alignas(Allocator) unsigned char allocatorStorage[sizeof(Allocator)];

    void storeAllocator(Allocator const& allocator) noexcept {
        ::new (static_cast<void*>(allocatorStorage)) Allocator(allocator);
    }

    // 取走副本并结束它在帧里的生命周期。
    Allocator takeAllocator() noexcept {
        auto& stored =
            *::co2::detail::launderPointer(reinterpret_cast<Allocator*>(allocatorStorage));
        auto taken = Allocator(std::move(stored));
        stored.~Allocator();
        return taken;
    }
};

template <class Core, class Allocator> struct FrameLayout<Core, Allocator, true> {
    Core core;

    void storeAllocator(Allocator const&) noexcept {}
    Allocator takeAllocator() noexcept { return Allocator(); }
};

#if CO2_HAS_EXCEPTIONS
struct RampUnwindNode {
    FrameHeader** guardSlot;
    RampUnwindNode* prev;
};

inline RampUnwindNode*& activeRampUnwindHead() noexcept {
    thread_local RampUnwindNode* head = nullptr;
    return head;
}

inline FrameHeader* failResumeDuringRampUnwind(FrameHeader*) {
    CO2_CONTRACT_FAIL("co2 coroutine_handle::resume() called while ramp is unwinding");
}
#endif

// 帧本身没有自己的数据成员，全部在 FrameLayout 里：标准布局类与它唯一带数据的基类共用
// 地址，帧头 → 前缀 → 核心 → 帧 这条"首成员"链不变。
template <class Promise, class Params, class Body, class Allocator>
struct CoroutineFrame
    : FrameLayout<FrameCore<Promise, Params, Body>, Allocator> {
    using Core = FrameCore<Promise, Params, Body>;
    using FrameAllocator = typename std::allocator_traits<
        Allocator>::template rebind_alloc<CoroutineFrame>;
    using Memory = FrameMemory<CoroutineFrame, Promise, FrameAllocator>;
    using HasFailureObject =
        std::integral_constant<bool, HasAllocationFailureObject<Promise>::value>;
    // allocator 以 bad_alloc 报告失败；promise 的 operator new 以返回空报告。禁用异常的
    // 构建里前一种无从接住，只剩后一种。
    using CatchesBadAlloc = std::integral_constant<
        bool, CO2_HAS_EXCEPTIONS != 0 && HasAllocationFailureObject<Promise>::value &&
                  not HasPromiseOperatorNew<Promise>::value>;

    // 分配并初始化帧：参数副本 → promise（能用参数副本构造就传入）→ 局部（Body）。
    // `makeParams()` 在 slot.at 上构造参数副本（帧先分配，参数再直接移动进去），并在
    // placement new 所在的同一个完整表达式里把 slot.built 置为真（codex5#6）：形参类型的
    // 移动 / 复制构造函数若带默认实参，那个临时对象在参数副本构造好之后才析构，它抛出时
    // 回滚必须已经知道要析构参数副本。
    // 返回空表示分配失败且 promise 提供了 get_return_object_on_allocation_failure。
    // 成功时 `promise` 是构造 promise 的 new 表达式给出的指针，ramp 直接用它。
    template <class MakeParams>
    static CoroutineFrame* create(MakeParams&& makeParams, ParamsSlot& slot,
                                  Allocator const& allocator, Promise*& promise) {
        static_assert(
            std::is_standard_layout<CoroutineFrame>::value,
            "the coroutine frame must stay standard-layout so that the header, "
            "the prefix and the frame share one address");
        // 圆括号（codex6 扫描）：Allocator 与 FrameAllocator 不是同一个类型时，花括号会在
        // FrameAllocator 带 initializer_list 构造函数时选中它，而不是 allocator 要求的
        // 转换构造 A(a)。
        auto frameAllocator = FrameAllocator(allocator);
        // 返回空：分配来源以返回空报告了失败，由 startCoroutineWith 决定交出失败对象还是
        // 报告契约违规。
        auto* const storage = allocate(frameAllocator);
        if (storage == nullptr) return nullptr;

        // 默认初始化：只构造 AwaitSlot，字节数组保持未初始化。
        // ramp 期间协程处于运行态（尚未挂起）：get_return_object / initial_suspend /
        // await_ready 里若误调 resume() 或 destroy()，由契约检查当场拦截。
        auto* const frame = ::new (static_cast<void*>(storage)) CoroutineFrame;
        frame->storeAllocator(allocator);
        frame->core.prefix.header = FrameHeader{&destroy, &step, FrameState::running};
        frame->core.suspendPoint = SuspendPoint{};
        frame->core.bodyAlive = false;

        // 三步构造中的任何一步抛出：按相反的顺序撤销已经完成的部分，释放帧，异常继续
        // 向外。用守卫而不是 try / catch：同一份代码在禁用异常的构建里也能编译。
        struct Rollback {
            CoroutineFrame* frame;
            ParamsSlot& params;
            bool promiseBuilt;
            ~Rollback() {
                if (frame == nullptr) return;
                frame->core.destroyBody();
                if (promiseBuilt) frame->core.promise().~Promise();
                if (params.built) frame->core.params().~Params();
                release(frame);
            }
        } rollback{frame, slot, false};

        slot.at = static_cast<void*>(frame->core.paramsStorage);
        slot.built = false;
        makeParams();
        auto& params = frame->core.params();
        promise = ::co2::detail::constructPromiseFor<Promise>(
            params, frame->core.prefix.promise.address(), 0);
        rollback.promiseBuilt = true;
        // 与 ParamsSlot 同理：Body 的构造函数若带默认实参，其临时对象在 Body 构造好之后
        // 才析构，它抛出时 bodyAlive 必须已置真，Rollback 才能先销毁 Body 再销毁 promise。
        frame->core.bodyAlive =
            (static_cast<void>(::new (static_cast<void*>(frame->core.bodyStorage))
                                   Body(params)),
             true);
        rollback.frame = nullptr;
        return frame;
    }

    // 运行到下一个挂起点。catch 块就是标准协程体变换里的那个 catch；step 只在初始挂起点
    // 之后运行（第一条语句是 initial awaiter 的 await_resume），此时
    // initial-await-resume-called 恒为真，所以这里没有"重新抛出"的分支。
    // Body 在这里 launder 一次（core.body()），整步复用这个引用。
    static FrameHeader* step(FrameHeader* const header) {
        auto* const frame = fromHeader(header);
        auto& core = frame->core;
        core.markRunning();
#if CO2_HAS_EXCEPTIONS
        try {
            return core.body()(core);
        } catch (...) {
            // 异常离开协程体：等待中的 awaiter 临时对象与局部先于 catch 处理销毁。
            core.resetAwaiter();
            core.destroyBody();
            // unhandled_exception 再抛出时，协程停在 final suspend point。
            core.markDone();
            core.promise().unhandled_exception();
            core.markRunning();
            return core.awaitFinalSuspend();
        }
#else
        return core.body()(core);
#endif
    }

    // 销毁协程状态：等待中的 awaiter、仍存活的局部（Body）、promise、参数副本，然后
    // 释放帧。
    static void destroy(FrameHeader* const header) noexcept {
        auto* const frame = fromHeader(header);
        frame->core.slot.reset();
        frame->core.destroyBody();
        frame->core.promise().~Promise();
        frame->core.params().~Params();
        release(frame);
    }

#if CO2_HAS_EXCEPTIONS
    static void destroyDuringUnwind(FrameHeader* const header) noexcept {
        for (auto* node = ::co2::detail::activeRampUnwindHead(); node != nullptr;
             node = node->prev) {
            if (*node->guardSlot == header) {
                *node->guardSlot = nullptr;
                break;
            }
        }
        destroy(header);
    }

    static bool isSafeToDestroyParked(FrameHeader const* const header) noexcept {
        auto const st = header->state;
        if (st == FrameState::done) return true;
        if (st != FrameState::suspended) return false;
        return fromHeader(const_cast<FrameHeader*>(header))->core.suspendPoint ==
               SuspendPoint{};
    }
#endif

  private:
    static CoroutineFrame* fromHeader(FrameHeader* const header) noexcept {
        // header 是 core.prefix 的首成员，core.prefix 是 core 的首成员，core 是
        // FrameLayout 的首成员，FrameLayout 是帧唯一的基类；标准布局保证它们地址相同。
        return reinterpret_cast<CoroutineFrame*>(header);
    }

    static CoroutineFrame* allocate(FrameAllocator& frameAllocator) {
        return allocateOrNull(frameAllocator, CatchesBadAlloc{});
    }

    static CoroutineFrame* allocateOrNull(FrameAllocator& frameAllocator,
                                          std::false_type) {
        return Memory::allocate(frameAllocator);
    }

#if CO2_HAS_EXCEPTIONS
    static CoroutineFrame* allocateOrNull(FrameAllocator& frameAllocator,
                                          std::true_type) {
        try {
            return Memory::allocate(frameAllocator);
        } catch (std::bad_alloc const&) {
            return nullptr;
        }
    }
#endif

    // 结束帧对象自身的生命周期并释放内存。
    static void release(CoroutineFrame* const frame) noexcept {
        auto const allocator = frame->takeAllocator();
        FrameAllocator frameAllocator(allocator);
        frame->~CoroutineFrame();
        Memory::deallocate(frame, frameAllocator);
    }
};

using DefaultFrameAllocator = std::allocator<unsigned char>;

// ---- ramp ----
//
// 分配帧 → 构造 promise → get_return_object → co_await initial_suspend。不挂起的
// 协程在这里直接运行；初始挂起点之前的异常销毁帧并抛给调用方。

struct FastRampGuard {
    FrameHeader* header;
    ~FastRampGuard() {
        if (header != nullptr) header->destroy(header);
    }
};

// 驱动 initial_suspend（快路径）：不挂起则直接进入 case 0，挂起则执行对称转移或返回调用方。
template <class Promise, class Params, class Body, class Allocator>
void driveInitialSuspend(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                         Promise& promise, FastRampGuard& guard) {
    using Core = FrameCore<Promise, Params, Body>;
    auto& core = frame.core;
    // 与 awaitFinalSuspend 相同，构造 awaiter 与第一次 await_ready() 在同一个完整表达式
    // 里，initial_suspend() 返回的临时对象活到问完就绪（codex4#5）。
    using InitialAwaiter = typename Core::InitialAwaiter;
    InitialAwaiter* initial;
    if ((initial = std::addressof(core.slot.template emplace<InitialAwaiter>(
             ::co2::detail::getAwaiter(promise.initial_suspend()))))
            ->await_ready()) {
        guard.header = nullptr;
        core.markSuspended();
        core.handle()
            .resume(); // 不挂起：直接进入 case 0（await_resume 之后是用户代码）
        return;
    }
    core.markSuspended();
    auto const outcome = ::co2::detail::suspendWith(*initial, core.handle());
    guard.header = nullptr;
    if (not outcome.suspended) {
        core.handle().resume();
    } else if (outcome.next != nullptr) {
        // 初始挂起点上的对称转移：驱动目标，本协程保持挂起。
        coroutine_handle<>::from_address(outcome.next).resume();
    }
}

#if CO2_HAS_EXCEPTIONS
template <class Frame, bool KeepParked> struct ExtendedRampGuard {
    FrameHeader* header;
    RampUnwindNode unwindNode;
    bool linked;
    bool parkedAfterInitial;
    bool failed;

    explicit ExtendedRampGuard(FrameHeader* const h) noexcept
        : header{h}, unwindNode{&header, nullptr}, linked{false},
          parkedAfterInitial{false}, failed{false} {}

    void linkUnwind() noexcept {
        if (not linked) {
            auto*& head = ::co2::detail::activeRampUnwindHead();
            unwindNode.prev = head;
            head = &unwindNode;
            linked = true;
        }
    }

    void unlinkUnwind() noexcept {
        if (linked) {
            ::co2::detail::activeRampUnwindHead() = unwindNode.prev;
            linked = false;
        }
    }

    ~ExtendedRampGuard() {
        unlinkUnwind();
        if (not failed || header == nullptr) return;
        if (parkedAfterInitial && not Frame::isSafeToDestroyParked(header)) return;
        Frame::destroy(header);
    }
};

template <class Frame>
void releaseOrParkRampGuard(Frame&, ExtendedRampGuard<Frame, false>& guard) noexcept {
    guard.header = nullptr;
}

template <class Frame>
void releaseOrParkRampGuard(Frame& frame,
                            ExtendedRampGuard<Frame, true>& guard) noexcept {
    frame.core.prefix.header.destroy = &Frame::destroyDuringUnwind;
    guard.parkedAfterInitial = true;
    guard.linkUnwind();
}

template <class Promise, class Params, class Body, class Allocator, bool KeepParked>
void driveInitialSuspend(
    CoroutineFrame<Promise, Params, Body, Allocator>& frame, Promise& promise,
    ExtendedRampGuard<CoroutineFrame<Promise, Params, Body, Allocator>, KeepParked>&
        guard) {
    using Frame = CoroutineFrame<Promise, Params, Body, Allocator>;
    using Core = FrameCore<Promise, Params, Body>;
    auto& core = frame.core;

    struct InitialSuspendUnwind {
        Frame& frameRef;
        ExtendedRampGuard<Frame, KeepParked>& guardRef;
        bool active;
        ~InitialSuspendUnwind() {
            if (not active || guardRef.header == nullptr) return;
            frameRef.core.markSuspended();
            frameRef.core.prefix.header.step =
                &::co2::detail::failResumeDuringRampUnwind;
            frameRef.core.prefix.header.destroy = &Frame::destroyDuringUnwind;
            guardRef.linkUnwind();
        }
    } unwind{frame, guard, true};

    using InitialAwaiter = typename Core::InitialAwaiter;
    InitialAwaiter* initial;
    if ((initial = std::addressof(core.slot.template emplace<InitialAwaiter>(
             ::co2::detail::getAwaiter(promise.initial_suspend()))))
            ->await_ready()) {
        unwind.active = false;
        guard.header = nullptr;
        core.markSuspended();
        core.handle().resume();
        return;
    }
    core.markSuspended();
    auto const outcome = ::co2::detail::suspendWith(*initial, core.handle());
    unwind.active = false;
    if (not outcome.suspended) {
        guard.header = nullptr;
        core.handle().resume();
    } else if (outcome.next != nullptr) {
        guard.header = nullptr;
        coroutine_handle<>::from_address(outcome.next).resume();
    } else {
        ::co2::detail::releaseOrParkRampGuard(frame, guard);
    }
}
#endif

// 按协程声明的返回类型 Return 区分 void、引用与对象：
//   - 引用返回类型：在 initial_suspend 之前以隐式引用初始化绑定 get_return_object() 的结果
//     （不误选代理上的 explicit 转换，且支持代理引用、纯右值代理与右值引用代理，不在协程体运行后
//     或自销毁帧释放后再访问代理）；
//   - 对象返回类型：
//     * get_return_object() 返回引用（含 promise_type 自身、基类或成员的 &、const&、&&，以及
//       数组引用、函数引用）：先以独立语句求值引用，隔离 get_return_object() 默认实参临时对象析构；
//       当满足安全当场构造条件（Return 可搬出、交付搬运 noexcept，且平凡析构或构造与初始挂起前各步
//       均 noexcept 且内联入槽）时，在 initial_suspend 之前直接以该引用构造 Return（同型非显式移动
//       走 NRVO）；异型可快照代理在不满足上述无异常条件（或 Return 不可移动）时回退保存快照并在
//       initial_suspend 后原位构造 Return；promise_type/基类引用、同型非平凡引用及不可拷贝/仅前置
//       声明代理则由编译期断言强制满足无异常条件；
//     * get_return_object() 返回纯右值：在 initial_suspend 之前物化保存该纯右值，挂起处理结束后
//       再构造 Return（同型可隐式移动时同样走 NRVO，异型保留不可移动 Return 的零移动构造与异常语义）。
enum class RampKind {
    voidReturn,
    reference,
    nrvoValue,
    nrvoRef,
    directValue,
    directRef,
    copySnapshotNrvo,
    copySnapshotDirect,
    c14CopyReturnValue,
    c14CopyReturnRef,
    c14CopySnapshotAndReturn
};

template <class T, class = void> struct IsCompleteObject : std::false_type {};

template <class T>
struct IsCompleteObject<T, decltype(static_cast<void>(sizeof(T)))> : std::true_type {};

template <class Base, class Derived, bool Same = std::is_same<Base, Derived>::value,
          bool BothComplete =
              IsCompleteObject<Base>::value && IsCompleteObject<Derived>::value>
struct IsCompleteBaseOf : std::false_type {};

template <class Base, class Derived, bool BothComplete>
struct IsCompleteBaseOf<Base, Derived, true, BothComplete> : std::true_type {};

template <class Base, class Derived>
struct IsCompleteBaseOf<Base, Derived, false, true> : std::is_base_of<Base, Derived> {};

template <class Promise> struct IsNothrowInitialSuspend {
    using InitialAwaitable = decltype(std::declval<Promise&>().initial_suspend());
    using InitialAwaiterExpr =
        decltype(::co2::detail::getAwaiter(std::declval<InitialAwaitable>()));
    using InitialAwaiter = typename AwaiterStorage<InitialAwaiterExpr>::type;

    static constexpr bool value =
        noexcept(std::declval<Promise&>().initial_suspend()) &&
        noexcept(::co2::detail::getAwaiter(std::declval<Promise&>().initial_suspend())) &&
        IsNothrowConstructible<InitialAwaiter, InitialAwaiterExpr>::value &&
        AwaitSlotInline<AwaitStorageSize<Promise>::value, InitialAwaiter>::value &&
        noexcept(static_cast<bool>(std::declval<InitialAwaiter&>().await_ready())) &&
        noexcept(::co2::detail::suspendWith(
            std::declval<InitialAwaiter&>(),
            std::declval<coroutine_handle<Promise>>()));
};

template <class Promise> struct IsPureSuspendAlwaysInitial {
    using RawInitial = decltype(std::declval<Promise&>().initial_suspend());
    using PlainInitial =
        typename std::remove_cv<typename std::remove_reference<RawInitial>::type>::type;
    static constexpr bool value =
        std::is_same<PlainInitial, ::co2::suspend_always>::value;
};

template <class Promise, bool Enforce>
struct CheckPromiseRefInitialSuspend : std::true_type {};

template <class Promise>
struct CheckPromiseRefInitialSuspend<Promise, true> : IsNothrowInitialSuspend<Promise> {};

template <class T>
struct IsAggregateReturn
#if CO2_CPLUSPLUS >= 201703L
    : std::is_aggregate<T> {
};
#elif (defined(__GNUC__) && __GNUC__ >= 7) || defined(__clang__) ||                      \
    (defined(_MSC_VER) && _MSC_VER >= 1915)
    : std::integral_constant<bool, __is_aggregate(T)> {
};
#else
    : std::false_type {
};
#endif

struct UnrelatedConversionProbe {
    UnrelatedConversionProbe() = delete;
    UnrelatedConversionProbe(UnrelatedConversionProbe const&) = delete;
    UnrelatedConversionProbe(UnrelatedConversionProbe&&) = delete;
};

template <class Return> struct CopyListProbeBox {
    Return value;
};

template <class, class, class> struct CanDirectInitWithProbe;
template <class, class, class> struct CanCopyListInitWithProbe;

template <class Expected> struct ExactRvalueProbe {
    ExactRvalueProbe() = delete;
    ExactRvalueProbe(ExactRvalueProbe const&) = delete;
    ExactRvalueProbe(ExactRvalueProbe&&) = delete;

  private:
    template <class> friend struct CopyListProbeBox;
    template <class, class, class> friend struct CanDirectInitWithProbe;
    template <class, class, class> friend struct CanCopyListInitWithProbe;

    template <class T,
              typename std::enable_if<std::is_same<T, Expected>::value, int>::type = 0>
    operator T&&() const noexcept;
};

template <class Return, class Probe, class = void>
struct CanDirectInitWithProbe : std::false_type {};

template <class Return, class Probe>
struct CanDirectInitWithProbe<
    Return, Probe, decltype(static_cast<void>(Return(std::declval<Probe>())))>
    : std::true_type {};

template <class Return, class Probe, class = void>
struct CanCopyListInitWithProbe : std::false_type {};

template <class Return, class Probe>
struct CanCopyListInitWithProbe<
    Return, Probe,
    decltype(static_cast<void>(CopyListProbeBox<Return>{{std::declval<Probe>()}}))>
    : std::true_type {};

template <class Return,
          bool NeedCopyListProbe =
              (std::is_class<Return>::value || std::is_union<Return>::value) &&
              not IsAggregateReturn<Return>::value &&
              (std::is_convertible<Return const&&, Return>::value ||
               std::is_convertible<Return&, Return>::value)>
struct CanCopyListReturn : std::true_type {};

template <class Return> struct CanCopyListReturn<Return, true> {
    using NonConstProbe = ExactRvalueProbe<Return>;
    using ConstProbe = ExactRvalueProbe<Return const>;
    static constexpr bool hasNonConstRvalueCandidate =
        CanDirectInitWithProbe<Return, NonConstProbe>::value;
    static constexpr bool listOk =
        hasNonConstRvalueCandidate
            ? CanCopyListInitWithProbe<Return, NonConstProbe>::value
            : CanCopyListInitWithProbe<Return, ConstProbe>::value;
    static constexpr bool value =
        listOk && not std::is_constructible<Return, UnrelatedConversionProbe>::value &&
        not std::is_constructible<Return, std::initializer_list<Return>>::value &&
        not std::is_constructible<Return, std::initializer_list<Return const>>::value;
};

template <class Return, class Stored,
          bool Pre = std::is_same<Stored, Return>::value &&
                     not std::is_const<Return>::value &&
                     not std::is_volatile<Return>::value &&
                     CanDirectConstructFrom<Return, Stored&&>::value &&
                     std::is_convertible<Stored&&, Return>::value &&
                     (IsNothrowConstructible<Return, Stored&&>::value ==
                      IsNothrowCopyInitializable<Return, Stored&&>::value)>
struct CanNrvoReturn : std::false_type {};

template <class Return, class Stored>
struct CanNrvoReturn<Return, Stored, true> : CanCopyListReturn<Return> {};

template <class Return, class Stored>
using SelectRampSource = typename std::conditional<
    CanDirectConstructFrom<Return, Stored&&>::value, Stored&&,
    typename std::conditional<std::is_constructible<Return, Stored&>::value, Stored&,
                              Stored const&>::type>::type;

template <class Return, bool CanReturnFromLocal>
struct IsNothrowRampDeliver : std::false_type {};

#if CO2_CPLUSPLUS >= 201703L
template <class Return> struct IsNothrowRampDeliver<Return, true> {
    using PlainReturn = typename std::remove_cv<Return>::type;
    using Source = SelectRampSource<Return, PlainReturn>;
    static constexpr bool value = IsNothrowConstructible<Return, Source>::value;
};
#else
template <class Return> struct IsNothrowRampDeliver<Return, true> {
    using PlainReturn = typename std::remove_cv<Return>::type;
    using Source = SelectRampSource<Return, PlainReturn>;
    using Taken = TakenValue<Return>;
    static constexpr bool value =
        IsCopyOnly<PlainReturn>::value
            ? (IsNothrowConstructible<PlainReturn, Source>::value &&
               IsNothrowCopyInitializable<Taken, PlainReturn const&>::value &&
               IsNothrowCopyInitializable<Taken, Taken>::value &&
               IsNothrowCopyInitializable<Return, Taken>::value)
            : (IsNothrowConstructible<Return, Source>::value &&
               IsNothrowCopyInitializable<Return, Return>::value);
};
#endif

template <class Return, class GetterResult, class Object, class DecayedObject,
          bool CanReturnFromLocal,
          bool Eligible =
              not std::is_same<typename std::remove_cv<Return>::type,
                               typename std::remove_cv<Object>::type>::value &&
              (std::is_array<Object>::value || std::is_function<Object>::value ||
               IsCompleteObject<DecayedObject>::value)>
struct CanSnapshotReferenceGroImpl : std::false_type {};

template <class Return, class GetterResult, class Object, class DecayedObject,
          bool CanReturnFromLocal>
struct CanSnapshotReferenceGroImpl<Return, GetterResult, Object, DecayedObject,
                                   CanReturnFromLocal, true> {
    using PlainDecayed = typename std::remove_cv<DecayedObject>::type;
    static constexpr bool canStore =
        CanDirectConstructFrom<DecayedObject, GetterResult>::value ||
        (not std::is_lvalue_reference<GetterResult>::value &&
         std::is_constructible<DecayedObject, PlainDecayed const&>::value);
    static constexpr bool canConvert =
        CanDirectConstructFrom<Return, DecayedObject&&>::value ||
        std::is_constructible<Return, DecayedObject&>::value ||
        std::is_constructible<Return, DecayedObject const&>::value;
    static constexpr bool value = canStore && canConvert;
};

template <class Return, class GetterResult, class Object, class DecayedObject,
          bool CanReturnFromLocal, bool SkipCheck>
struct CanSnapshotReferenceGro : std::true_type {};

template <class Return, class GetterResult, class Object, class DecayedObject,
          bool CanReturnFromLocal>
struct CanSnapshotReferenceGro<Return, GetterResult, Object, DecayedObject,
                               CanReturnFromLocal, false>
    : CanSnapshotReferenceGroImpl<Return, GetterResult, Object, DecayedObject,
                                  CanReturnFromLocal> {};

template <class Return, class Promise, bool IsVoid = std::is_void<Return>::value,
          bool IsRef = std::is_reference<Return>::value>
struct SelectRampKind {
    using Stored = void;
    static constexpr bool keepParkedGuard = false;
    static constexpr bool needsExtendedRampGuard = false;
    static constexpr RampKind value = RampKind::voidReturn;
};

template <class Return, class Promise>
struct SelectRampKind<Return, Promise, false, true> {
    using Stored = void;
    static constexpr bool keepParkedGuard = false;
    static constexpr bool needsExtendedRampGuard = false;
    static constexpr RampKind value = RampKind::reference;
};

template <class Return, class Promise>
struct SelectRampKind<Return, Promise, false, false> {
    using GetterResult = decltype(std::declval<Promise&>().get_return_object());
    using Object = typename std::remove_reference<GetterResult>::type;
    using PlainObject = typename std::remove_cv<Object>::type;
    using PlainReturn = typename std::remove_cv<Return>::type;
    using PlainPromise = typename std::remove_cv<Promise>::type;

    static constexpr bool isRefGetter = std::is_reference<GetterResult>::value;
    static constexpr bool isPromiseOrBase =
        IsCompleteBaseOf<PlainObject, PlainPromise>::value;
    static constexpr bool isSameObjectAsReturn =
        std::is_same<PlainReturn, PlainObject>::value;

    static constexpr bool canReturnFromLocal =
        CanDirectConstructFrom<Return, PlainReturn&&>::value ||
        std::is_constructible<Return, PlainReturn&>::value ||
        std::is_constructible<Return, PlainReturn const&>::value;

    using EagerInitArg = typename std::conditional<
        isSameObjectAsReturn && not CanDirectConstructFrom<PlainReturn, GetterResult>::value &&
            not std::is_lvalue_reference<GetterResult>::value &&
            std::is_constructible<PlainReturn, PlainReturn const&>::value,
        PlainReturn const&, GetterResult>::type;

    static constexpr bool safeBeforeSuspend =
        std::is_trivially_destructible<PlainReturn>::value ||
        (IsNothrowConstructible<PlainReturn, EagerInitArg>::value &&
         CheckPromiseRefInitialSuspend<Promise, isRefGetter>::value);

    static constexpr bool canEagerConstructReturn =
        isRefGetter && canReturnFromLocal && safeBeforeSuspend &&
        IsNothrowRampDeliver<Return, canReturnFromLocal>::value &&
        (not isPromiseOrBase ||
         (IsNothrowConstructible<PlainReturn, EagerInitArg>::value &&
          CheckPromiseRefInitialSuspend<Promise, true>::value));

    static_assert(isRefGetter || not isPromiseOrBase || isSameObjectAsReturn,
                  "get_return_object() returning promise_type or its base class by value "
                  "would slice or pass a temporary copy instead of the frame promise; "
                  "return a reference instead");

    static_assert(not(isRefGetter && isPromiseOrBase) || canReturnFromLocal,
                  "an immovable return type cannot be constructed from a promise_type "
                  "reference; return a prvalue handle or proxy from get_return_object()");

    static_assert(CheckPromiseRefInitialSuspend<Promise, isRefGetter && isPromiseOrBase>::value,
                  "when get_return_object() returns a reference to promise_type or its "
                  "base class, initial_suspend() and its awaiter operations before "
                  "suspension must be noexcept and inline-storable");

    static_assert(not(isRefGetter && isPromiseOrBase) ||
                      (IsNothrowConstructible<PlainReturn, EagerInitArg>::value &&
                       IsNothrowRampDeliver<Return, canReturnFromLocal>::value),
                  "when get_return_object() returns a reference to promise_type or its "
                  "base class, constructing and returning the coroutine return object "
                  "must be noexcept");

    using DecayedObject = typename std::conditional<
        std::is_array<Object>::value, typename std::remove_extent<Object>::type*,
        typename std::conditional<std::is_function<Object>::value, Object*,
                                  Object>::type>::type;

    static_assert(
        (not std::is_array<Object>::value || not canReturnFromLocal ||
         canEagerConstructReturn || not isRefGetter) &&
            CanSnapshotReferenceGro<
                Return, GetterResult, Object, DecayedObject, canReturnFromLocal,
                not isRefGetter || isPromiseOrBase || canEagerConstructReturn>::value,
        "when get_return_object() returns a reference that cannot be safely snapshotted "
        "for deferred conversion, constructing and returning the coroutine return object "
        "and initial_suspend() before suspension must be noexcept and inline-storable");

    using Stored = typename std::conditional<
        isRefGetter,
        typename std::conditional<canEagerConstructReturn, PlainReturn,
                                  DecayedObject>::type,
        Object>::type;
    using PlainStored = typename std::remove_cv<Stored>::type;
    using Source = SelectRampSource<Return, Stored>;

    static constexpr bool useNrvo = CanNrvoReturn<Return, Stored>::value;

#if CO2_CPLUSPLUS >= 201703L
    static constexpr bool copySnapshot =
        std::is_same<PlainStored, PlainObject>::value &&
        std::is_rvalue_reference<GetterResult>::value &&
        not CanDirectConstructFrom<Stored, GetterResult>::value &&
        std::is_constructible<Stored, PlainStored const&>::value;
    static constexpr bool isNothrowPostSuspendReturn =
        useNrvo ? IsNothrowCopyInitializable<Return, Stored&&>::value
                : IsNothrowConstructible<Return, Source>::value;
    static constexpr RampKind value =
        copySnapshot
            ? (useNrvo ? RampKind::copySnapshotNrvo : RampKind::copySnapshotDirect)
            : (useNrvo ? (isRefGetter ? RampKind::nrvoRef : RampKind::nrvoValue)
                       : (isRefGetter ? RampKind::directRef : RampKind::directValue));
#else
    static constexpr bool copySnapshot =
        std::is_same<PlainStored, PlainObject>::value &&
        not std::is_lvalue_reference<GetterResult>::value &&
        not CanDirectConstructFrom<Stored, GetterResult>::value &&
        std::is_constructible<Stored, PlainStored const&>::value;
    static constexpr bool copyReturn = IsCopyOnly<PlainReturn>::value;
    using Taken = TakenValue<Return>;
    static constexpr bool isNothrowPostSuspendReturn =
        copyReturn
            ? (IsNothrowConstructible<PlainReturn, Source>::value &&
               IsNothrowCopyInitializable<Taken, PlainReturn const&>::value &&
               IsNothrowCopyInitializable<Taken, Taken>::value &&
               IsNothrowCopyInitializable<Return, Taken>::value)
            : ((useNrvo ? IsNothrowCopyInitializable<Return, Stored&&>::value
                        : IsNothrowConstructible<Return, Source>::value) &&
               IsNothrowCopyInitializable<Return, Return>::value);
    static constexpr RampKind value =
        copySnapshot
            ? (copyReturn ? RampKind::c14CopySnapshotAndReturn
                          : (useNrvo ? RampKind::copySnapshotNrvo
                                     : RampKind::copySnapshotDirect))
            : (copyReturn
                   ? (isRefGetter ? RampKind::c14CopyReturnRef
                                  : RampKind::c14CopyReturnValue)
                   : (useNrvo ? (isRefGetter ? RampKind::nrvoRef : RampKind::nrvoValue)
                              : (isRefGetter ? RampKind::directRef
                                             : RampKind::directValue)));
#endif

    static constexpr bool keepParkedGuard =
        CO2_HAS_EXCEPTIONS != 0 && IsPureSuspendAlwaysInitial<Promise>::value &&
        not isNothrowPostSuspendReturn;
    static constexpr bool needsExtendedRampGuard =
        CO2_HAS_EXCEPTIONS != 0 &&
        (keepParkedGuard ||
         (not std::is_trivially_destructible<Stored>::value &&
          not IsNothrowInitialSuspend<Promise>::value));
};

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
void runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                   Promise& promise, RampGuard& guard,
                   std::integral_constant<RampKind, RampKind::voidReturn>) {
    promise.get_return_object();
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::reference>) {
    Return bound = promise.get_return_object();
    auto* const returned = std::addressof(bound);
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return static_cast<Return>(*returned);
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::nrvoValue>) {
    using Stored = typename SelectRampKind<Return, Promise>::Stored;
    Stored returned(promise.get_return_object());
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return returned;
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::nrvoRef>) {
    using Kind = SelectRampKind<Return, Promise>;
    using GetterResult = typename Kind::GetterResult;
    using Stored = typename Kind::Stored;
    GetterResult boundGetter = promise.get_return_object();
    Stored returned(static_cast<GetterResult>(boundGetter));
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return returned;
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::directValue>) {
    using Kind = SelectRampKind<Return, Promise>;
    using Stored = typename Kind::Stored;
    using Source = typename Kind::Source;
    Stored returned(promise.get_return_object());
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return Return(static_cast<Source>(returned));
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::directRef>) {
    using Kind = SelectRampKind<Return, Promise>;
    using GetterResult = typename Kind::GetterResult;
    using Stored = typename Kind::Stored;
    using Source = typename Kind::Source;
    GetterResult boundGetter = promise.get_return_object();
    Stored returned(static_cast<GetterResult>(boundGetter));
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return Return(static_cast<Source>(returned));
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::copySnapshotNrvo>) {
    using Stored = typename SelectRampKind<Return, Promise>::Stored;
    using PlainStored = typename std::remove_cv<Stored>::type;
    PlainStored const& boundGetter = promise.get_return_object();
    Stored returned(boundGetter);
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return returned;
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
Return runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                     Promise& promise, RampGuard& guard,
                     std::integral_constant<RampKind, RampKind::copySnapshotDirect>) {
    using Kind = SelectRampKind<Return, Promise>;
    using Stored = typename Kind::Stored;
    using PlainStored = typename std::remove_cv<Stored>::type;
    using Source = typename Kind::Source;
    PlainStored const& boundGetter = promise.get_return_object();
    Stored returned(boundGetter);
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    return Return(static_cast<Source>(returned));
}

#if CO2_CPLUSPLUS < 201703L
template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
TakenValue<Return>
runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame, Promise& promise,
              RampGuard& guard,
              std::integral_constant<RampKind, RampKind::c14CopyReturnValue>) {
    using Kind = SelectRampKind<Return, Promise>;
    using Stored = typename Kind::Stored;
    using PlainReturn = typename std::remove_cv<Return>::type;
    using Source = typename Kind::Source;
    Stored returned(promise.get_return_object());
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    PlainReturn const result(static_cast<Source>(returned));
    return result;
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
TakenValue<Return>
runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame, Promise& promise,
              RampGuard& guard,
              std::integral_constant<RampKind, RampKind::c14CopyReturnRef>) {
    using Kind = SelectRampKind<Return, Promise>;
    using GetterResult = typename Kind::GetterResult;
    using Stored = typename Kind::Stored;
    using PlainReturn = typename std::remove_cv<Return>::type;
    using Source = typename Kind::Source;
    GetterResult boundGetter = promise.get_return_object();
    Stored returned(static_cast<GetterResult>(boundGetter));
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    PlainReturn const result(static_cast<Source>(returned));
    return result;
}

template <class Return, class Promise, class Params, class Body, class Allocator,
          class RampGuard>
TakenValue<Return>
runRampByKind(CoroutineFrame<Promise, Params, Body, Allocator>& frame, Promise& promise,
              RampGuard& guard,
              std::integral_constant<RampKind, RampKind::c14CopySnapshotAndReturn>) {
    using Kind = SelectRampKind<Return, Promise>;
    using Stored = typename Kind::Stored;
    using PlainStored = typename std::remove_cv<Stored>::type;
    using PlainReturn = typename std::remove_cv<Return>::type;
    using Source = typename Kind::Source;
    PlainStored const& boundGetter = promise.get_return_object();
    Stored returned(boundGetter);
    ::co2::detail::driveInitialSuspend(frame, promise, guard);
    PlainReturn const result(static_cast<Source>(returned));
    return result;
}
#endif

// 帧已分配：get_return_object → co_await initial_suspend。
template <class Return, class Promise, class Params, class Body, class Allocator>
TakenValue<Return> runRamp(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                           Promise& promise, std::false_type) {
    FastRampGuard guard{&frame.core.prefix.header};

    return ::co2::detail::runRampByKind<Return>(
        frame, promise, guard,
        std::integral_constant<RampKind, SelectRampKind<Return, Promise>::value>{});
}

#if CO2_HAS_EXCEPTIONS
template <class Return, class Promise, class Params, class Body, class Allocator>
TakenValue<Return> runRamp(CoroutineFrame<Promise, Params, Body, Allocator>& frame,
                           Promise& promise, std::true_type) {
    using Frame = CoroutineFrame<Promise, Params, Body, Allocator>;
    using Kind = SelectRampKind<Return, Promise>;
    ExtendedRampGuard<Frame, Kind::keepParkedGuard> guard{&frame.core.prefix.header};
    try {
        return ::co2::detail::runRampByKind<Return>(
            frame, promise, guard, std::integral_constant<RampKind, Kind::value>{});
    } catch (...) {
        guard.failed = true;
        throw;
    }
}
#endif

#if CO2_CPLUSPLUS < 201703L
template <class Return, class Promise,
          bool CopyOnlyTarget =
              not std::is_void<Return>::value && not std::is_reference<Return>::value &&
              IsCopyOnly<typename std::remove_cv<Return>::type>::value>
struct IsDirectFailureReturn : std::true_type {};

template <class Return, class Promise>
struct IsDirectFailureReturn<Return, Promise, true> {
    using FailurePlain = typename std::remove_cv<Return>::type;
    using FailureResult = decltype(Promise::get_return_object_on_allocation_failure());
    using FailureRaw = typename std::remove_reference<FailureResult>::type;
    using FailurePlainRaw = typename std::remove_cv<FailureRaw>::type;
    static constexpr bool value =
        std::is_lvalue_reference<FailureResult>::value &&
        IsCompleteBaseOf<FailurePlain, FailurePlainRaw>::value;
};

template <class Return, class Promise>
TakenValue<Return> makeFailureReturnObject(std::true_type) {
    return Promise::get_return_object_on_allocation_failure();
}

template <class Return, class Promise>
TakenValue<Return> makeFailureReturnObject(std::false_type) {
    using Plain = typename std::remove_cv<Return>::type;
    Plain const& bound = Promise::get_return_object_on_allocation_failure();
    return bound;
}
#endif

// Frame::create 返回空：分配来源以返回空报告了失败——promise 的 operator new，或者
// 不抛异常、返回空的 allocator（禁用异常的工程里常见，开着异常时也照样接受）。
//
// promise 提供 get_return_object_on_allocation_failure 时交出失败对象。
template <class Return, class Promise, class Params, class Body, class Allocator>
TakenValue<Return>
startCoroutineWith(CoroutineFrame<Promise, Params, Body, Allocator>* const frame,
                   Promise* const promise, std::true_type) {
#if CO2_CPLUSPLUS >= 201703L
    if (frame == nullptr) return Promise::get_return_object_on_allocation_failure();
#else
    if (frame == nullptr)
        return ::co2::detail::makeFailureReturnObject<Return, Promise>(
            std::integral_constant<bool,
                                   IsDirectFailureReturn<Return, Promise>::value>{});
#endif
    return ::co2::detail::runRamp<Return>(
        *frame, *promise,
        std::integral_constant<bool,
                               SelectRampKind<Return, Promise>::needsExtendedRampGuard>{});
}

// 没有失败对象：标准假定分配函数以抛出报告失败，返回空是未定义行为。这里报告契约
// 违规，而不是在空指针上构造帧。开着异常、allocator 抛 bad_alloc 时走不到这里
// （异常直接传给调用方）；以返回空报告失败的 allocator 两种构建下都会走到。
template <class Return, class Promise, class Params, class Body, class Allocator>
TakenValue<Return>
startCoroutineWith(CoroutineFrame<Promise, Params, Body, Allocator>* const frame,
                   Promise* const promise, std::false_type) {
    if (frame == nullptr)
        CO2_CONTRACT_FAIL("co2 coroutine frame allocation returned null, and the promise "
                          "has no get_return_object_on_allocation_failure()");
    return ::co2::detail::runRamp<Return>(
        *frame, *promise,
        std::integral_constant<bool,
                               SelectRampKind<Return, Promise>::needsExtendedRampGuard>{});
}

// `makeParams()` 在 slot.at 上构造 Params（宏生成：把函数参数转发进去），在同一个完整
// 表达式里置位 slot.built（见 ParamsSlot 与 CoroutineFrame::create）。
template <class Return, class Promise, class Body, class Params, class MakeParams,
          class Allocator>
TakenValue<Return> startCoroutine(MakeParams&& makeParams, ParamsSlot& slot,
                                  Allocator const& allocator) {
    ::co2::detail::checkPromiseRequirements<Promise>();
    using Frame = CoroutineFrame<Promise, Params, Body, Allocator>;
    Promise* promise = nullptr;
    auto* const frame =
        Frame::create(std::forward<MakeParams>(makeParams), slot, allocator, promise);
    return ::co2::detail::startCoroutineWith<Return>(frame, promise,
                                                     typename Frame::HasFailureObject{});
}

} // namespace detail
} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
