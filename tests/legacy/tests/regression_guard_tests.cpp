// 回归护栏：历轮复审（codex 与人工）找到过的问题，各留一个最小场景钉住。各条的完整测试
// 仍在各自的测试文件里；这里只放最小的复现，好让下面两种特别的编译方式也跑到它们。
//
// 这份源文件编成三个可执行文件（见 CMakeLists.txt）：照常编译一份；GCC / Clang 下另以
// -fno-elide-constructors 编一份，C++14 允许不省略复制，临时对象的生存期问题只在这时
// 暴露；再以 -O0 编一份，引用绑定到只声明不定义的静态常量这类 ODR 使用，开了优化会被
// 内联掉，只有 -O0 才在链接时报出来。

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "co2/as_result.hpp"
#include "co2/async_generator.hpp"
#include "co2/callback.hpp"
#include "co2/completion.hpp"
#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/move_only_function.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/dsl.hpp"
#include "co2/error.hpp"
#include "co2/generator.hpp"
#include "co2/manual_executor.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/spawn.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/unstoppable.hpp"
#include "co2/when_all.hpp"

#if CO2_CPLUSPLUS >= 201703L
#include <any>
#endif

// 非作用域的错误码枚举（std::errc 之前的老式写法），给 Result 的枚举构造用。
namespace legacy_codes {
enum Code { timed_out = 110 };
inline std::error_code make_error_code(Code const code) noexcept {
    return std::error_code{static_cast<int>(code), std::generic_category()};
}
} // namespace legacy_codes

namespace std {
template <> struct is_error_code_enum<legacy_codes::Code> : true_type {};
} // namespace std

// 劫持用的同名函数放在具名命名空间里（外部链接）：放进匿名命名空间，没被选中的那些会
// 报"未使用"。说明见下文 libraryCallsIgnoreSameNameFunctionsOfUserTypes。
namespace hijack {

int calls = 0;

struct Value {
    int number;
};

// 与 co2::detail::launderPointer 一样是模板：库若不限定地调用，帧、槽、结果存储里存着
// 本命名空间的类型时两者一样匹配，调用有歧义，编不过。
template <class T> T* launderPointer(T* const pointer) noexcept {
    ++calls;
    return pointer;
}

// codex3#2：取 awaiter 的库内函数。与库里的模板一样匹配，不限定地调用就有歧义。
template <class Awaitable> int getAwaiter(Awaitable&&) noexcept {
    ++calls;
    return 0;
}

template <class Awaitable, class Rank> int toAwaiter(Awaitable&&, Rank) noexcept {
    ++calls;
    return 0;
}

co2::optional<Value> syncWait(co2::Task<Value>, co2::stop_token = {}) {
    ++calls;
    return co2::nullopt;
}

std::tuple<Value> takeAsTuple(co2::Task<Value>&) {
    ++calls;
    return std::tuple<Value>{Value{-1}};
}

using ValueHandle = co2::coroutine_handle<co2::detail::TaskPromise<Value>>;

co2::stop_token stopTokenOf(ValueHandle) noexcept {
    ++calls;
    return co2::stop_token{};
}

struct Ready {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    Value await_resume() const noexcept { return Value{5}; }
};

auto leaf(int const number) CO2_BEG(co2::Task<Value>, (number)) {
    CO2_RETURN(Value{number});
}
CO2_END

auto both() CO2_BEG(co2::Task<Value>, (), std::tuple<Value, Value> got;) {
    CO2_AWAIT_SET(got, co2::whenAll(leaf(1), leaf(2)));
    CO2_RETURN(Value{std::get<0>(got).number * 10 + std::get<1>(got).number});
}
CO2_END

} // namespace hijack

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

// ---- codex4#3：asResult 启动内层时的临时对象 ----
//
// 不省略复制时，launchInner 里 getAwaiter 交出的纯右值先物化成临时对象，内层从它移动
// 构造。临时对象的析构抛出时内层已经构造好，必须照样析构。

namespace launch_temporary {

int constructed = 0;
int destroyed = 0;
int throwingId = 0;
#if CO2_HAS_EXCEPTIONS
bool launchFailed = false;
int movesAfterFailure = 0;
#endif

// 析构抛出 42 的是 launchInner 里的临时对象；之后再搬它（包装移入帧时）就抛 7
// （codex5#1）：调用方必须收到 42，而不是被 7 覆盖。
struct Awaiter {
    Awaiter() noexcept : id{++constructed} {}
    Awaiter(Awaiter&&) noexcept(false) : id{copyId()} {}
    Awaiter(Awaiter const&) noexcept(false) : id{copyId()} {}
    Awaiter& operator=(Awaiter const&) = delete;
    ~Awaiter() noexcept(false) {
        ++destroyed;
#if CO2_HAS_EXCEPTIONS
        if (id == throwingId) {
            launchFailed = true;
            throw 42;
        }
#endif
    }
    static int copyId() {
#if CO2_HAS_EXCEPTIONS
        if (launchFailed) {
            ++movesAfterFailure;
            throw 7;
        }
#endif
        return ++constructed;
    }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
    int id;
};

struct Producer {
    Awaiter operator_co_await() && { return Awaiter{}; }
};

#if CO2_HAS_EXCEPTIONS
int thrownValue(co2::Error const& error) {
    try {
        std::rethrow_exception(error.exception());
    } catch (int const value) {
        return value;
    } catch (...) {
        return -1;
    }
}
#endif

} // namespace launch_temporary

void aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter() {
    using namespace launch_temporary;
    // 先量出 getAwaiter 交出的结果是第几个构造的 Awaiter：省略复制时就是第一个、直接
    // 成为内层，没有临时对象；否则它是 launchInner 里那个临时对象，让它的析构抛出。
    constructed = 0;
    destroyed = 0;
    {
        auto&& awaiter = co2::detail::getAwaiter(Producer{});
        static_cast<void>(awaiter);
        CHECK(constructed >= 1);
    }
    int const resultId = constructed;
    CHECK(destroyed == constructed);

    constructed = 0;
    destroyed = 0;
    throwingId = resultId > 1 ? resultId : 0;
    auto const result = co2::syncWait(co2::asResult(Producer{}));
    throwingId = 0;
    CHECK(result.has_value());
#if CO2_HAS_EXCEPTIONS
    launchFailed = false;
    if (resultId > 1) {
        CHECK(result->hasError());
        CHECK(thrownValue(result->error()) == 42);
        CHECK(movesAfterFailure == 0);
    } else {
        CHECK(result->hasValue() and result->value() == 7);
    }
#else
    CHECK(result->hasValue() and result->value() == 7);
#endif
    CHECK(destroyed == constructed);
}

// ---- codex4#5：初始 / 最终挂起点的临时对象活到第一次 await_ready ----
//
// 与显式的 co_await 一样，initial_suspend() / final_suspend() 返回的临时对象要活到问完
// 就绪。这里的 awaiter 借用那个临时对象：它还活着就"已就绪"。原生 C++20 两处都不挂起。

namespace implicit_suspend {

int alive = 0;
int suspends = 0;

struct Guard {
    Guard() noexcept { ++alive; }
    Guard(Guard const&) noexcept { ++alive; }
    Guard& operator=(Guard const&) = delete;
    ~Guard() { --alive; }
};

struct ReadyWhileGuarded {
    bool await_ready() const noexcept { return alive > 0; }
    // 万一问就绪时临时对象已经没了：记一次，不挂起，免得帧留在挂起点上。
    bool await_suspend(co2::coroutine_handle<>) const noexcept {
        ++suspends;
        return false;
    }
    void await_resume() const noexcept {}
};

struct Guarded {
    ReadyWhileGuarded operator_co_await() const noexcept { return {}; }
    Guard guard;
};

struct NeverSuspend {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

template <class Initial, class Final> struct Fire {
    struct promise_type {
        Fire get_return_object() noexcept { return {}; }
        Initial initial_suspend() noexcept { return {}; }
        Final final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

template <class Initial, class Final>
auto fire(int& ran) CO2_BEG((Fire<Initial, Final>), (ran)) {
    ++ran;
    CO2_RETURN();
}
CO2_END

template <class Initial, class Final> void runsWithoutSuspending() {
    suspends = 0;
    auto ran = 0;
    fire<Initial, Final>(ran);
    CHECK(ran == 1);
    CHECK(suspends == 0);
    CHECK(alive == 0);
}

} // namespace implicit_suspend

void implicitSuspendTemporariesLiveUntilTheFirstAwaitReady() {
    using namespace implicit_suspend;
    runsWithoutSuspending<Guarded, NeverSuspend>();
    runsWithoutSuspending<NeverSuspend, Guarded>();
}

// ---- codex4#6：asResult 问完成方式时不经参数依赖查找 ----
//
// awaiter 所在命名空间里有与库内辅助函数同名、参数更匹配的函数时，库不能选中它。

namespace same_name {

struct Awaiter {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
};

// 比 co2::detail::completionOf(Awaiter&, std::false_type) 更匹配（非模板）。
co2::Completion completionOf(Awaiter&, std::false_type) noexcept {
    return co2::Completion::stopped();
}

} // namespace same_name

void asResultIgnoresSameNameFunctionsOfTheAwaiter() {
    same_name::Awaiter awaiter;
    CHECK(same_name::completionOf(awaiter, std::false_type{}).isStopped());
    auto const plain = co2::syncWait(same_name::Awaiter{});
    CHECK(plain.has_value() and *plain == 7);
    auto const wrapped = co2::syncWait(co2::asResult(same_name::Awaiter{}));
    CHECK(wrapped.has_value() and wrapped->hasValue() and wrapped->value() == 7);
}

// ---- codex4 全库扫描：库内调用一律不经参数依赖查找 ----
//
// 实参的类型带着使用者的类型（Task<Value>、Value*、TaskPromise<Value> 的句柄）时，参数
// 依赖查找会把 Value 所在命名空间也算进来。这里放几个与库内辅助函数同名、参数完全匹配
// 的非模板函数，它们比库里的函数模板更匹配；库若不限定地调用，就会选中它们。


void libraryCallsIgnoreSameNameFunctionsOfUserTypes() {
    hijack::calls = 0;
    auto const ready = co2::syncWait(hijack::Ready{});
    CHECK(ready.has_value() and ready->number == 5);
    auto const combined = co2::syncWait(hijack::both());
    CHECK(combined.has_value() and combined->number == 12);
    CHECK(hijack::calls == 0);
}

// ---- codex4 全库扫描：构造与状态标志在同一个完整表达式里 ----
//
// T 的构造函数要经隐式转换取实参时（Target(Ticket const&) 收到 Source），转换出的
// Ticket 临时对象在完整表达式末尾才析构。它的析构抛出时 Target 已经构造好，容器必须
// 记得它，之后照常析构。没有异常时无从抛出，整组不参加。

#if CO2_HAS_EXCEPTIONS

namespace conversion_temporary {

int liveTargets = 0;
bool ticketThrows = false;

struct Source {};

struct Ticket {
    Ticket(Source) noexcept {} // 有意隐式：经转换得到实参
    Ticket(Ticket const&) noexcept = default;
    Ticket& operator=(Ticket const&) = delete;
    ~Ticket() noexcept(false) {
        if (ticketThrows) {
            ticketThrows = false;
            throw 42;
        }
    }
};

struct Target {
    Target(Ticket const&) noexcept { ++liveTargets; } // 有意隐式
    Target(Target const&) noexcept { ++liveTargets; }
    Target& operator=(Target const&) = delete;
    ~Target() { --liveTargets; }
};

auto returnsAConvertedTarget() CO2_BEG(co2::Task<Target>, ()) {
    ticketThrows = true;
    CO2_RETURN(Source{});
}
CO2_END

} // namespace conversion_temporary

#endif

void aThrowingConversionTemporaryLeavesTheValueOwned() {
#if CO2_HAS_EXCEPTIONS
    using namespace conversion_temporary;
    liveTargets = 0;
    {
        co2::optional<Target> target;
        ticketThrows = true;
        try {
            target.emplace(Source{});
        } catch (int) {
        }
        CHECK(target.has_value());
        CHECK(liveTargets == 1);
    }
    CHECK(liveTargets == 0);

    {
        co2::detail::ResultStorage<Target> stored;
        ticketThrows = true;
        try {
            stored.emplace(Source{});
        } catch (int) {
        }
        CHECK(stored.hasValue());
    }
    CHECK(liveTargets == 0);

    // CO2_RETURN 里抛出：值已经写入，换成错误之前要先销毁它。
    auto failed = false;
    try {
        static_cast<void>(co2::syncWait(returnsAConvertedTarget()));
    } catch (int) {
        failed = true;
    }
    CHECK(failed);
    CHECK(liveTargets == 0);
#endif
}

// ---- codex5：元素构造好之后，同一完整表达式里的临时对象析构抛出 ----
//
// 除了隐式转换出的实参（上面的 Ticket），T 的复制 / 移动构造函数的默认实参也是这样的
// 临时对象：Tracked 的复制 / 移动构造带一个析构可能抛出的 Extra。容器必须照常销毁已经
// 构造好的元素：live 回到 0。没有异常时无从抛出，整组不参加。
//
// Extra 以 const& 接收（codex6#4）：按值的形参在 MS ABI 下由被调用方析构，Extra 的析构
// 就在这些 noexcept 构造函数里抛出，直接 terminate；Itanium ABI 下由调用方在完整表达式
// 末尾析构，测试才碰巧成立。绑定到引用形参的临时对象在两种 ABI 下都属于调用方的完整
// 表达式，与库里那些临时对象的处境一致。

#if CO2_HAS_EXCEPTIONS

namespace default_argument {

int live = 0;
int extraThrows = 0; // 第几个析构的 Extra 抛出（0 = 不抛）

struct Extra {
    Extra() noexcept {}
    Extra(Extra const&) noexcept = default;
    Extra& operator=(Extra const&) = delete;
    ~Extra() noexcept(false) {
        if (extraThrows != 0 and --extraThrows == 0) throw 43;
    }
};

struct NothrowDefaultArgProbe {
    NothrowDefaultArgProbe(int, Extra const& = {}) noexcept {}
};

// MSVC 的 __is_nothrow_constructible（甚至部分版本的 noexcept 表达式）可能忽略默认实参临时
// 对象的 noexcept(false) 析构，把外层包装误标为 noexcept(true) 而在抛出时 std::terminate。
// 编译器能正确判出该构造可抛时保留 noexcept；否则显式回退为 noexcept(false)，让委托构造与
// 守卫回滚路径在 MSVC 上照常受测而不触发异常规范终止。
constexpr bool compilerTracksDefaultArgDtorNoexcept =
    not co2::detail::IsNothrowConstructible<NothrowDefaultArgProbe, int>::value;

struct Tracked {
    Tracked() noexcept { ++live; }
    Tracked(Tracked const&, Extra const& = {})
        noexcept(compilerTracksDefaultArgDtorNoexcept) {
        ++live;
    }
    Tracked(Tracked&&, Extra const& = {})
        noexcept(compilerTracksDefaultArgDtorNoexcept) {
        ++live;
    }
    Tracked& operator=(Tracked const&) = delete;
    ~Tracked() { --live; }
};

static_assert(not co2::detail::IsNothrowConstructible<Tracked, Tracked const&>::value &&
                  not co2::detail::IsNothrowConstructible<Tracked, Tracked&&>::value,
              "Tracked construction must not be treated as noexcept when ~Extra throws");

// 运行 action，它抛出的 int 在这里接住；返回接住的值（没有抛出时为 0）。
template <class Action> int thrownBy(Action action) {
    try {
        action();
    } catch (int const value) {
        return value;
    }
    return 0;
}

// awaiter 移进帧的 awaiter 槽：内联（小）、堆上（大）、堆上且超对齐三条路。槽从
// operator_co_await 交出的右值移动构造它，这时 Extra 才抛出。
template <std::size_t Size, std::size_t Align> struct alignas(Align) TrackedAwaiter {
    TrackedAwaiter() noexcept { ++live; }
    TrackedAwaiter(TrackedAwaiter&&, Extra const& = {}) noexcept { ++live; }
    TrackedAwaiter& operator=(TrackedAwaiter const&) = delete;
    ~TrackedAwaiter() { --live; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 1; }
    unsigned char bytes[Size];
};

template <class Awaiter> struct ArmsWhenAwaited {
    Awaiter&& operator_co_await() && noexcept {
        extraThrows = 1;
        return std::move(awaiter);
    }
    Awaiter awaiter;
};

template <class Awaiter> auto awaitsTracked() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(ArmsWhenAwaited<Awaiter>{});
    CO2_RETURN(1);
}
CO2_END

template <class Awaiter> bool awaitingCleansUp() {
    live = 0;
    auto const result = co2::syncWait(co2::asResult(awaitsTracked<Awaiter>()));
    return result.has_value() and result->hasError() and live == 0;
}

// 帧里的参数副本：按值形参的移动构造带 Extra，参数副本构造好之后它才抛出。
auto takesTracked(Tracked tracked) CO2_BEG(co2::Task<int>, (tracked)) {
    CO2_RETURN(1);
}
CO2_END

// 帧里的 promise：构造函数只接受 Ticket const&，参数副本是 Source，隐式转换出的 Ticket
// 在 promise 构造好之后才析构并抛出。
int livePromises = 0;

struct FromTicket {
    struct promise_type {
        promise_type(conversion_temporary::Ticket const&) noexcept { ++livePromises; }
        promise_type(promise_type const&) = delete;
        promise_type& operator=(promise_type const&) = delete;
        ~promise_type() { --livePromises; }
        FromTicket get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto takesSource(conversion_temporary::Source source) CO2_BEG(FromTicket, (source)) {
    CO2_RETURN();
}
CO2_END

// codex6#3：promise 只能默认构造（实参与它的构造函数对不上），默认构造函数的默认实参
// 是 Ticket，它在 promise 构造好之后才析构并抛出。
struct DefaultTicket {
    struct promise_type {
        promise_type(conversion_temporary::Ticket const& = conversion_temporary::Source{})
            noexcept {
            ++livePromises;
        }
        promise_type(promise_type const&) = delete;
        promise_type& operator=(promise_type const&) = delete;
        ~promise_type() { --livePromises; }
        DefaultTicket get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto takesNothing() CO2_BEG(DefaultTicket, ()) {
    CO2_RETURN();
}
CO2_END

auto takesAnInt(int number) CO2_BEG(DefaultTicket, (number)) {
    static_cast<void>(number);
    CO2_RETURN();
}
CO2_END

// 没有 _co2_construct_promise 的参数副本（手写的，不经宏）：constructPromiseFor 的另一个
// 重载默认构造 promise。
struct HandWrittenParams {};

// MoveOnlyFunction（CallbackAwaitable 用它存 initiate）内联存放的闭包：不超过三个指针、
// 移动不抛，复制构造带 Extra。（续体就地构造结果的那一处在 callback_tests：GCC 在
// -fno-elide-constructors -O2 下对 CallbackAwaitable 的临时对象报 maybe-uninitialized
// 误报，见 codex5 核验报告，所以不放进这个也以 -fno-elide-constructors 编译的文件。）
struct CopiedCallable {
    CopiedCallable() noexcept { ++live; }
    CopiedCallable(CopiedCallable const&, Extra const& = {}) noexcept { ++live; }
    CopiedCallable(CopiedCallable&&) noexcept { ++live; }
    CopiedCallable& operator=(CopiedCallable const&) = delete;
    ~CopiedCallable() { --live; }
    int operator()() const noexcept { return 1; }
};

} // namespace default_argument

#endif

void aThrowingTemporaryAfterConstructionLeavesNothingBehind() {
#if CO2_HAS_EXCEPTIONS
    using namespace default_argument;

    // codex5#2：optional 的转换、复制、移动构造。
    conversion_temporary::liveTargets = 0;
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              co2::optional<conversion_temporary::Target> const target{
                  conversion_temporary::Source{}};
          }) == 42);
    CHECK(conversion_temporary::liveTargets == 0);
    live = 0;
    {
        co2::optional<Tracked> source{Tracked{}};
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::optional<Tracked> const copy{source};
              }) == 43);
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::optional<Tracked> const moved{std::move(source)};
              }) == 43);
    }
    CHECK(live == 0);

    // codex5#5：Result 的值构造、复制、移动构造与赋值。
    live = 0;
    {
        Tracked value;
        // 形参的复制带的 Extra 在调用方的完整表达式末尾才析构，先析构的是函数体里移入
        // 存储的那个：抛出的是它。
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const result{value};
              }) == 43);
        co2::Result<Tracked> source{value};
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const copy{source};
              }) == 43);
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::Result<Tracked> const moved{std::move(source)};
              }) == 43);
        auto target = co2::Result<Tracked>::stopped();
        CHECK(thrownBy([&] {
                  co2::Result<Tracked> other{value};
                  // 第 1 个 Extra 在形参 other 的移动构造函数里，第 2 个在赋值的函数体里。
                  extraThrows = 2;
                  target = std::move(other);
              }) == 43);
        CHECK(target.hasValue());
    }
    CHECK(live == 0);

    // codex5#6：ramp 里的参数副本与 promise。实参移入形参带的 Extra 在调用方的完整
    // 表达式末尾才析构，先析构的是帧里那个。
    live = 0;
    {
        Tracked argument;
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  static_cast<void>(takesTracked(std::move(argument)));
              }) == 43);
    }
    CHECK(live == 0);
    livePromises = 0;
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesSource(conversion_temporary::Source{});
          }) == 42);
    CHECK(livePromises == 0);

    // codex6#3：promise 的默认构造，三个入口。
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesNothing();
          }) == 42);
    CHECK(livePromises == 0);
    CHECK(thrownBy([] {
              conversion_temporary::ticketThrows = true;
              takesAnInt(1);
          }) == 42);
    CHECK(livePromises == 0);
    CHECK(thrownBy([] {
              using Promise = DefaultTicket::promise_type;
              alignas(Promise) unsigned char storage[sizeof(Promise)];
              HandWrittenParams params;
              conversion_temporary::ticketThrows = true;
              static_cast<void>(co2::detail::constructPromiseFor<Promise>(
                  params, static_cast<void*>(storage), 0));
          }) == 42);
    CHECK(livePromises == 0);

    // codex5 扫描：ResultStorage 的移动构造、MoveOnlyFunction 的构造。
    live = 0;
    {
        co2::detail::ResultStorage<Tracked> source;
        source.emplace();
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::detail::ResultStorage<Tracked> const moved{std::move(source)};
              }) == 43);
    }
    CHECK(live == 0);
    {
        CopiedCallable callable;
        CHECK(thrownBy([&] {
                  extraThrows = 1;
                  co2::detail::MoveOnlyFunction<int()> const function{callable};
              }) == 43);
    }
    CHECK(live == 0);

    // codex5#4：awaiter 槽的三条路。
    CHECK((awaitingCleansUp<TrackedAwaiter<8, alignof(void*)>>()));
    CHECK((awaitingCleansUp<TrackedAwaiter<1024, alignof(void*)>>()));
    CHECK((awaitingCleansUp<TrackedAwaiter<64, 4 * alignof(std::max_align_t)>>()));
#endif
}

// ---- 历轮：Result 的错误码枚举构造（第一轮 P1、codex2#4、codex3#8、codex4#1） ----
//
// 枚举一律构造出"错误"：T 是算术类型时不经整型转换变成值（第一轮 P1）；类内只声明、
// 不在类外定义的静态常量不被 odr-use（-O0 版在链接时把关）；非 const 位域能传
// （codex4#1）；T 只能由另一种值类别的枚举隐式构造时照常是错误（codex3#8）。

struct StatusConstants {
    static constexpr co2::Errc fallback = co2::Errc::unhandled_exception;
    static constexpr legacy_codes::Code legacyFallback = legacy_codes::timed_out;
};

struct PackedStatus {
    legacy_codes::Code code : 8;
};

struct FromRvalueCode {
    FromRvalueCode(co2::Errc&&) noexcept {} // 有意隐式
};

co2::Result<int> loadFallback() { return StatusConstants::fallback; }
co2::Result<long> loadLegacyFallback() { return StatusConstants::legacyFallback; }

void errorEnumsAlwaysMakeErrors() {
    co2::Result<int> const legacy = legacy_codes::timed_out;
    CHECK(legacy.hasError() and legacy.error().code() == legacy_codes::timed_out);
    CHECK(loadFallback().hasError());
    CHECK(loadLegacyFallback().hasError());

    PackedStatus packed{legacy_codes::timed_out};
    co2::Result<int> const fromBitField{packed.code};
    CHECK(fromBitField.hasError());

    auto lvalue = co2::Errc::unhandled_exception;
    co2::Result<FromRvalueCode> const fromLvalue{lvalue};
    CHECK(fromLvalue.hasError());
}

// ---- 历轮：optional 的赋值（codex2#3、codex2#6、codex3#1、codex3#9、codex4#2、codex4#4） ----

int optionalCopies = 0;

// 可由 int 直接构造，只能复制（删除了移动构造）。
struct CopyOnlyNumber {
    CopyOnlyNumber(int const number_) noexcept : number{number_} {} // 有意隐式
    CopyOnlyNumber(CopyOnlyNumber const& other) noexcept : number{other.number} {
        ++optionalCopies;
    }
    CopyOnlyNumber(CopyOnlyNumber&&) = delete;
    CopyOnlyNumber& operator=(CopyOnlyNumber const&) = delete;
    int number;
};

// root = **root->next：来源归目标的值所有，先销毁旧值就读到已经销毁的对象。
struct Link {
    int value;
    std::shared_ptr<co2::optional<Link>> next;
};

void optionalAssignmentsKeepTheirGuarantees() {
    // codex4#2：从别的类型赋值直接构造，不经替换对象，不复制。
    co2::optional<CopyOnlyNumber> number{1};
    optionalCopies = 0;
    number = 42;
    CHECK(number.has_value() and number->number == 42);
    CHECK(optionalCopies == 0);

    // codex3#1 / codex3#9：来源就是自己（只能复制的 T 也一样）。
    number = *number;
    CHECK(number.has_value() and number->number == 42);
    co2::optional<std::string> text{std::string(40, 'x')};
    text = *text;
    CHECK(text.has_value() and *text == std::string(40, 'x'));

    // codex2#6：来源归目标所有。
    co2::optional<Link> root{
        Link{1, std::make_shared<co2::optional<Link>>(Link{2, nullptr})}};
    root = **root->next;
    CHECK(root.has_value() and root->value == 2 and root->next == nullptr);

    // codex2#3：opt = {} 清空（标量也一样）。
    co2::optional<int> scalar{3};
    scalar = {};
    CHECK(not scalar.has_value());
    number = {};
    CHECK(not number.has_value());
}

#if CO2_HAS_EXCEPTIONS
// codex4#4：自移动时移动构造先改动来源再抛出，optional 仍有值（值已改动，见注释）。
struct ChangesThenThrows {
    explicit ChangesThenThrows(int const value_) noexcept : value{value_} {}
    ChangesThenThrows(ChangesThenThrows const&) = delete;
    ChangesThenThrows(ChangesThenThrows&& other) : value{other.value} {
        other.value = -1;
        throw 42;
    }
    ChangesThenThrows& operator=(ChangesThenThrows const&) = delete;
    int value;
};

void aThrowingSelfMoveKeepsTheOptionalEngaged() {
    co2::optional<ChangesThenThrows> changing;
    changing.emplace(3);
    try {
        changing = std::move(*changing);
    } catch (int) {
    }
    CHECK(changing.has_value());
}

// codex5#3：与目标无关、构造 T 时抛出的别的类型。std::string 能不抛地移动，所以先构造
// 替换对象：抛出时旧值原样保留。
struct ConvertsOrThrows {
    operator char const*() const { throw 44; } // 有意隐式
};

void aThrowingConversionKeepsTheOldValue() {
    co2::optional<std::string> text{std::string{"original"}};
    auto thrown = 0;
    try {
        text = ConvertsOrThrows{};
    } catch (int const value) {
        thrown = value;
    }
    CHECK(thrown == 44);
    CHECK(text.has_value() and *text == "original");
}
#endif

// ---- 历轮：等待（codex2#1、codex2#5、codex3#3、codex#8 / codex2#7） ----

// codex2#1：CO2_AWAIT 里的临时对象活到 await_ready 之后。awaiter 借用的就是
// implicit_suspend 里那个守卫。
auto awaitsABorrowingTemporary() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(implicit_suspend::Guarded{});
    CO2_RETURN(1);
}
CO2_END

int liveValues = 0;

struct CountedValue {
    explicit CountedValue(int const number_) noexcept : number{number_} { ++liveValues; }
    CountedValue(CountedValue const& other) noexcept : number{other.number} {
        ++liveValues;
    }
    CountedValue& operator=(CountedValue const&) = delete;
    ~CountedValue() { --liveValues; }
    int number;
};

auto returnsACountedValue(int const number) CO2_BEG(co2::Task<CountedValue>, (number)) {
    CO2_RETURN(CountedValue{number});
}
CO2_END

#if CO2_HAS_EXCEPTIONS
// codex2#5：CO2_RETURN 写入返回值之后，栈局部的析构抛出：返回值要先销毁再换成错误。
struct ThrowsOnDestruction {
    ThrowsOnDestruction() noexcept = default;
    ThrowsOnDestruction(ThrowsOnDestruction const&) = delete;
    ThrowsOnDestruction& operator=(ThrowsOnDestruction const&) = delete;
    ~ThrowsOnDestruction() noexcept(false) { throw 42; }
};

auto returnsThenALocalThrows() CO2_BEG(co2::Task<CountedValue>, ()) {
    {
        ThrowsOnDestruction const local{};
        static_cast<void>(local);
        CO2_RETURN(CountedValue{1});
    }
}
CO2_END

// codex#8 / codex2#7：发起阶段抛出的异常被 asResult 接成错误。
struct ThrowsWhenAsked {
    bool await_ready() const { throw 42; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 0; }
};
#endif

#if CO2_CPLUSPLUS >= 201703L
// codex3#3：删除了移动构造、只能复制的 awaiter 也能交给 asResult（C++17 起纯右值直接
// 初始化内层，搬进帧时用复制）。
struct CopyOnlyAwaiter {
    CopyOnlyAwaiter() noexcept = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter const&) noexcept = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter&&) = delete;
    CopyOnlyAwaiter& operator=(CopyOnlyAwaiter const&) = delete;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 9; }
};

struct MakesACopyOnlyAwaiter {
    CopyOnlyAwaiter operator_co_await() const noexcept { return {}; }
};
#endif

void awaitsKeepTheirGuarantees() {
    implicit_suspend::suspends = 0;
    CHECK(*co2::syncWait(awaitsABorrowingTemporary()) == 1);
    CHECK(implicit_suspend::suspends == 0);
    CHECK(implicit_suspend::alive == 0);

    // 值经过返回、存储、取出，不论省不省略复制，构造与析构都成对。
    liveValues = 0;
    {
        auto const value = co2::syncWait(returnsACountedValue(5));
        CHECK(value.has_value() and value->number == 5);
    }
    CHECK(liveValues == 0);
    {
        auto const wrapped = co2::syncWait(co2::asResult(returnsACountedValue(6)));
        CHECK(wrapped.has_value() and wrapped->hasValue());
        CHECK(wrapped->value().number == 6);
    }
    CHECK(liveValues == 0);

#if CO2_HAS_EXCEPTIONS
    auto failed = false;
    try {
        static_cast<void>(co2::syncWait(returnsThenALocalThrows()));
    } catch (int) {
        failed = true;
    }
    CHECK(failed);
    CHECK(liveValues == 0);

    auto const launch = co2::syncWait(co2::asResult(ThrowsWhenAsked{}));
    CHECK(launch.has_value() and launch->hasError());
#endif

#if CO2_CPLUSPLUS >= 201703L
    auto const copyOnly = co2::syncWait(co2::asResult(MakesACopyOnlyAwaiter{}));
    CHECK(copyOnly.has_value() and copyOnly->hasValue() and copyOnly->value() == 9);
#endif
}

// ---- codex6#1：宏引入的名字不改变用户名字的含义 ----
//
// 参数、帧局部与 awaitable 表达式里的类型取宏内部用的名字时，取到的必须是用户自己的
// 那个：在帧里构造参数副本的 lambda 曾以 _co2_at / _co2_built 为形参，同名的函数参数
// 被它遮蔽（读到构造标志 false、帧里的地址）；挂起点曾以 _co2_awaiter_type 为 awaiter
// 类型的别名、以 _co2_next / _co2_resumed 为 resume 目标看得见的局部。其余宏名字与用户名字
// 冲突时是编译错误（见 dsl.hpp 开头）。

struct ReadyValue {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};

struct _co2_awaiter_type {
    int value = 6;
};

int macroNameMarker = 7;

auto readsBuilt(int _co2_built) CO2_BEG(co2::Task<int>, (_co2_built)) {
    CO2_RETURN(_co2_built);
}
CO2_END

// 与宏内部的形参 / 局部同名时，MSVC /W4 报 C4458（声明遮蔽类成员，相当于这套测试在 GCC
// 与 Clang 上没有打开的 -Wshadow）。这里测的是同名时读写的仍是用户的变量，不是没有告警。
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4458)
#endif
auto readsAt(void* _co2_at) CO2_BEG(co2::Task<int>, (_co2_at)) {
    CO2_RETURN(*static_cast<int*>(_co2_at));
}
CO2_END
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

auto readsOtherNames(int _co2_params, int _co2_outcome, int _co2_slot)
    CO2_BEG(co2::Task<int>, (_co2_params, _co2_outcome, _co2_slot)) {
    CO2_RETURN(_co2_params * 100 + _co2_outcome * 10 + _co2_slot);
}
CO2_END

auto resumesIntoNext() CO2_BEG(co2::Task<int>, (), int _co2_next{};) {
    CO2_AWAIT_SET(_co2_next, ReadyValue{5});
    CO2_RETURN(_co2_next);
}
CO2_END

template <class T> auto echoValue(T value) CO2_BEG(co2::Task<T>, (value)) {
    CO2_RETURN(value);
}
CO2_END

// awaitable 表达式里提到 _co2_next / _co2_resumed 时，decltype((expression)) 同样
// 取到用户的变量（68ac34a 曾把 _co2_next 声明在 finishUnlessValue 的 awaiter 之前，
// 模板推导出 FrameHeader* 导致断言失败）。
ReadyValue makeReady(int value) noexcept { return ReadyValue{value}; }

auto awaitsNextInExpression(int _co2_next)
    CO2_BEG(co2::Task<int>, (_co2_next), int r{}; int s{};) {
    CO2_AWAIT_SET(r, echoValue(_co2_next));
    CO2_AWAIT_SET(s, makeReady(_co2_next));
    CO2_RETURN(r + s);
}
CO2_END

auto awaitsResumedInExpression(int _co2_resumed)
    CO2_BEG(co2::Task<int>, (_co2_resumed), int r{};) {
    CO2_AWAIT_SET(r, echoValue(_co2_resumed));
    CO2_RETURN(r);
}
CO2_END

auto awaitsWithAwaiterTypeName() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, ReadyValue{_co2_awaiter_type{}.value});
    CO2_RETURN(got);
}
CO2_END

// 恢复点不给 awaiter 起名字：resume 目标取 _co2_resumed（帧局部或栈局部）时，赋值的
// 就是用户的变量。awaiter 能由它自己的 await_resume() 结果赋值时，遮蔽曾是静默的：结果
// 赋给了 awaiter 本身，用户的变量没变。
struct AssignableFromItsResult {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    AssignableFromItsResult await_resume() const noexcept { return {value + 1}; }
};

auto resumesIntoResumed() CO2_BEG(co2::Task<int>, (), int _co2_resumed{};) {
    CO2_AWAIT_SET(_co2_resumed, ReadyValue{8});
    CO2_RETURN(_co2_resumed);
}
CO2_END

// C4458：见 readsAt。
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4458)
#endif
auto resumesIntoAwaiter() CO2_BEG(co2::Task<int>, (), int _co2_awaiter{};) {
    CO2_AWAIT_SET(_co2_awaiter, ReadyValue{9});
    CO2_RETURN(_co2_awaiter);
}
CO2_END
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

auto resumesIntoAStackResumed() CO2_BEG(co2::Task<int>, ()) {
    {
        AssignableFromItsResult _co2_resumed;
        _co2_resumed.value = 0;
        CO2_AWAIT_SET(_co2_resumed, AssignableFromItsResult{10});
        CO2_RETURN(_co2_resumed.value);
    }
}
CO2_END

struct MacroNameMember {
    int offset = 30;
    auto readsBuilt(int _co2_built) const CO2_BEG_MEMBER(co2::Task<int>, (_co2_built)) {
        CO2_RETURN(self->offset + _co2_built);
    }
    CO2_END
};

// 函数式宏可以和参数同名。捕获引用、绑定 self 时应保持它们是标识符。
#define testMin(a, b) ((a) < (b) ? (a) : (b))
#define self(a, b) testMin(a, b)
struct MacroCapture {
    int offset = 2;
    auto add(int testMin) const CO2_BEG_MEMBER(co2::Task<int>, (testMin)) {
        CO2_RETURN(self->offset + testMin);
    }
    CO2_END
};
#undef self
#undef testMin

struct FriendReader {
    struct Ready {
        friend struct FriendReader;
      private:
        bool await_ready() const noexcept { return true; }
      public:
        void await_suspend(co2::coroutine_handle<>) const noexcept {}
        int await_resume() const noexcept { return 42; }
    };

    auto read() const CO2_BEG_MEMBER(co2::Task<int>, (), int value{};) {
        CO2_AWAIT_SET(value, Ready{});
        CO2_RETURN(value);
    }
    CO2_END
};

#if CO2_CPLUSPLUS >= 202002L
// 每次替换默认模板实参都可能产生新的闭包类型。在帧取回 awaiter 之前检查类型，
// 这样即使宏再次重复推导，测试也只报告类型不一致。
template <class Tag> struct TaggedReady : co2::suspend_never {
    TaggedReady() = default;
    template <class Other> TaggedReady(TaggedReady<Other> const&) noexcept {}
};
template <class Tag = decltype([] {})> TaggedReady<Tag> makeTaggedReady() { return {}; }

using TestFrameCore = co2::detail::FrameCore<co2::Task<void>::promise_type, int, int>;
struct TypeCheckingFrame : TestFrameCore {
    template <class T> static constexpr int typeId = 0;
    int const* storedType = nullptr;

    template <class T, class V> T& emplaceAwaiter(V&& value) {
        storedType = &typeId<T>;
        return TestFrameCore::emplaceAwaiter<T>(std::forward<V>(value));
    }
    template <class T> T& awaiter() {
        CHECK(storedType == &typeId<T>);
        return TestFrameCore::awaiter<T>();
    }
    CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702 4063)
    co2::detail::FrameHeader* run() {
        auto& _co2_context = *this;
        switch (suspendPoint) {
        case co2::detail::SuspendPoint{}:
            CO2_DETAIL_AWAIT_UNTRANSFORMED(static_cast<void>, makeTaggedReady(), __LINE__);
        }
        return nullptr;
    }
    CO2_DETAIL_MSVC_WARNING_POP
};
#endif

void macroNamesDoNotChangeTheMeaningOfUserNames() {
    CHECK(*co2::syncWait(readsBuilt(42)) == 42);
    CHECK(*co2::syncWait(readsAt(&macroNameMarker)) == 7);
    CHECK(*co2::syncWait(readsOtherNames(1, 2, 3)) == 123);
    CHECK(*co2::syncWait(resumesIntoNext()) == 5);
    CHECK(*co2::syncWait(awaitsNextInExpression(42)) == 84);
    CHECK(*co2::syncWait(awaitsResumedInExpression(43)) == 43);
    CHECK(*co2::syncWait(awaitsWithAwaiterTypeName()) == 6);
    CHECK(*co2::syncWait(resumesIntoResumed()) == 8);
    CHECK(*co2::syncWait(resumesIntoAwaiter()) == 9);
    CHECK(*co2::syncWait(resumesIntoAStackResumed()) == 11);
    MacroNameMember const member{};
    CHECK(*co2::syncWait(member.readsBuilt(12)) == 42);
    MacroCapture const capture{};
    CHECK(*co2::syncWait(capture.add(40)) == 42);
    FriendReader const reader{};
    CHECK(*co2::syncWait(reader.read()) == 42);
#if CO2_CPLUSPLUS >= 202002L
    TypeCheckingFrame frame{};
    CHECK(frame.run() == nullptr);
#endif
}

// 列表元素可从任意类型构造时，公开和内部的错误、停止、复制构造仍须保留状态。

struct AcceptsAnything {
    template <class U> AcceptsAnything(U const&) noexcept {}
};

struct ValueOrError {
    operator int() const;
    operator co2::Error() const;
};
static_assert(not std::is_constructible<co2::Result<int>, ValueOrError>::value,
              "conversions to a value and to an error must remain ambiguous");

template <class List> void checkResultOfAList() {
    using R = co2::Result<List>;
    CHECK(R::stopped().isStopped());
    CHECK(R(legacy_codes::timed_out).hasError());
    auto const code = std::make_error_code(std::errc::io_error);
    R const failed{co2::Error{code}};
    CHECK(failed.hasError() and failed.error().code() == code);
    CHECK(R{legacy_codes::timed_out}.hasError());
    R const copied{failed};
    CHECK(copied.hasError());
    R moved{R::stopped()};
    R const movedTo{std::move(moved)};
    CHECK(movedTo.isStopped());
    List const values{1, 2};
    R const success{values};
    CHECK(success.hasValue() and success.value().begin() == values.begin());
    CHECK(R{}.value().size() == 0U);
}

#if CO2_HAS_EXCEPTIONS
struct ThrowsAList {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    std::initializer_list<AcceptsAnything> await_resume() const { throw 44; }
};

auto asResultOfAList(bool& isError) CO2_BEG(co2::Task<void>, (isError),
    co2::Result<std::initializer_list<AcceptsAnything>> got{
        co2::Result<std::initializer_list<AcceptsAnything>>::stopped()};) {
    CO2_AWAIT_SET(got, co2::asResult(ThrowsAList{}));
    isError = got.hasError();
}
CO2_END

// asResult(Task) 的根取结果时同样构造 Result<T>（task.hpp）。
auto failsWithAList() CO2_BEG(co2::Task<std::initializer_list<AcceptsAnything>>, ()) {
    throw 45;
    CO2_RETURN(std::initializer_list<AcceptsAnything>{});
}
CO2_END
#endif

struct ConstOnlyError {
    int id;
    operator co2::Error() const& noexcept {
        return co2::Error{std::make_error_code(std::errc::io_error)};
    }
    operator co2::Error() && = delete;
};

void resultsOfAListStayWhatTheyAre() {
    checkResultOfAList<std::initializer_list<AcceptsAnything>>();
    using Numbers = co2::Result<std::initializer_list<int>>;
    static_assert(not std::is_default_constructible<Numbers>::value,
                  "an empty list is a value, not a default constructor");
    CHECK((Numbers{1, 2}.value().size() == 2));
    CHECK(Numbers{{}}.value().size() == 1);
    CHECK(Numbers{}.value().size() == 0U);
    std::initializer_list<int> const pair{1, 2};
    Numbers const fromNamed{pair};
    CHECK(fromNamed.value().size() == 2U and *fromNamed.value().begin() == 1);
    using Codes = co2::Result<std::initializer_list<std::error_code>>;
    CHECK(Codes{std::make_error_code(std::errc::io_error)}.hasError());

    using ConstErrors = co2::Result<std::initializer_list<ConstOnlyError>>;
    ConstOnlyError const b1{11}, b2{22};
    CHECK(ConstErrors{b1}.hasError());
    static_assert(not std::is_constructible<ConstErrors, ConstOnlyError const&,
                                            ConstOnlyError const&>::value,
                  "bare multi-element list of const&-to-Error type is disabled");
    std::initializer_list<ConstOnlyError> const namedBad{b1, b2};
    ConstErrors const badValues{namedBad};
    CHECK(badValues.hasValue() and badValues.value().size() == 2U and
          badValues.value().begin()->id == 11 and
          (badValues.value().begin() + 1)->id == 22);
    CHECK(ConstErrors{}.value().size() == 0U);
#if CO2_CPLUSPLUS >= 201703L
    checkResultOfAList<std::initializer_list<std::any>>();
    std::initializer_list<int> const values{3, 4};
    co2::Result deduced(values);
    static_assert(std::is_same<decltype(deduced), Numbers>::value, "deduce list payload");
    CHECK(deduced.value().begin() == values.begin());
#endif
#if CO2_HAS_EXCEPTIONS
    auto isError = false;
    co2::syncWait(asResultOfAList(isError));
    CHECK(isError);
    auto const taskResult = co2::syncWait(co2::asResult(failsWithAList()));
    CHECK(taskResult.has_value() and taskResult->hasError());
#endif
}

// ---- codex6 扫描：库内部对用户类型的花括号初始化 ----
//
// 与 codex6#2 同一类：用户类型带"什么都能装"的 initializer_list 构造函数时，花括号初始化
// 选中它，而不是应当调用的那个构造函数。stop_callback 的回调（std::stop_callback 规定
// direct-non-list-initialization）与帧里 allocator 的转换（allocator 要求的 A(a)）。

bool callbackFromList = false;

struct ListCallback {
    bool fromList = false;
    ListCallback(std::initializer_list<AcceptsAnything>) noexcept : fromList{true} {}
    explicit ListCallback(int*) noexcept {}
    void operator()() const noexcept { callbackFromList = fromList; }
};

int allocatedWith = 0;
int deallocatedWith = 0;

template <class Value> struct ListAllocator {
    using value_type = Value;
    int resource;
    explicit ListAllocator(int id) noexcept : resource{id} {}
    ListAllocator(std::initializer_list<AcceptsAnything>) noexcept : resource{0} {}
    template <class U> ListAllocator(ListAllocator<U> const& other) noexcept
        : resource{other.resource} {}
    Value* allocate(std::size_t const count) {
        allocatedWith = resource;
        return static_cast<Value*>(::operator new(count * sizeof(Value)));
    }
    void deallocate(Value* const pointer, std::size_t) noexcept {
        deallocatedWith = resource;
        ::operator delete(pointer);
    }
    friend bool operator==(ListAllocator a, ListAllocator b) noexcept {
        return a.resource == b.resource;
    }
    friend bool operator!=(ListAllocator a, ListAllocator b) noexcept { return !(a == b); }
};

template <std::size_t Alignment> auto allocatesWithAList(ListAllocator<char> allocator)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, (), alignas(Alignment) char n{3};) {
    CO2_RETURN(n);
}
CO2_END

template <std::size_t Alignment> void checkFrameAllocator() {
    allocatedWith = deallocatedWith = -1;
    CHECK(*co2::syncWait(allocatesWithAList<Alignment>(ListAllocator<char>(42))) == 3);
    CHECK(allocatedWith == 42 and deallocatedWith == 42);
}

void libraryInitialisationOfUserTypesIsNotAList() {
    int marker = 0;
    co2::stop_source source;
    {
        co2::stop_callback<ListCallback> const callback{source.get_token(), &marker};
        source.request_stop();
    }
    CHECK(not callbackFromList);
    checkFrameAllocator<1>();
    checkFrameAllocator<2 * alignof(std::max_align_t)>();
}

// ---- codex6#5：被委托的默认构造函数是用户提供的 ----
//
// MoveOnlyFunction 的转换构造与 ResultStorage 的移动构造委托给默认构造函数（codex5
// 扫描）。委托是值初始化：默认构造函数不是用户提供的（= default）时，值初始化先把整个
// 对象清零，内联存储 / 值存储也被写一遍——GCC 多出 pxor 与写栈，ResultStorage 写满
// sizeof(T) 字节。指令数看不出来的地方用这个性质钉住：两者的存储字节数组没有默认成员
// 初始化式，所以"能默认初始化一个 const 对象"（new const T 合法）恰好等价于默认构造
// 函数是用户提供的。

template <class T, class = void> struct HasUserProvidedDefault : std::false_type {};
template <class T>
struct HasUserProvidedDefault<T, decltype(static_cast<void>(new const T))>
    : std::true_type {};

struct SixtyFourBytes {
    unsigned char bytes[64];
};

static_assert(HasUserProvidedDefault<co2::detail::MoveOnlyFunction<int()>>::value,
              "MoveOnlyFunction() must be user-provided: delegating to it must not zero "
              "the inline storage");
static_assert(HasUserProvidedDefault<co2::detail::ResultStorage<SixtyFourBytes>>::value,
              "ResultStorage() must be user-provided: delegating to it must not zero "
              "the value storage");

// ---- 帧分配器的重绑定与重建 ----

template <class T> struct TestAllocatorBase {
    using value_type = T;
    explicit TestAllocatorBase() noexcept = default;
    T* allocate(std::size_t n) { return std::allocator<T>{}.allocate(n); }
    void deallocate(T* p, std::size_t n) noexcept { std::allocator<T>{}.deallocate(p, n); }
};

template <class T, class U>
bool operator==(TestAllocatorBase<T> const&, TestAllocatorBase<U> const&) noexcept {
    return true;
}
template <class T, class U>
bool operator!=(TestAllocatorBase<T> const&, TestAllocatorBase<U> const&) noexcept {
    return false;
}

int allocatorDefaultConstructions = 0;
int allocatorRvalueRebinds = 0;

// 只有调用方传入的 char 分配器可默认构造，重绑定类型需要完整的帧。
template <class T, class AlwaysEqual = std::true_type,
          class NothrowDefault = std::true_type>
struct RebindOnlyAllocator : TestAllocatorBase<T> {
    static_assert(sizeof(T) > 0, "allocator needs its complete value type");
    using is_always_equal = AlwaysEqual;
    template <class U = T,
              class = typename std::enable_if<std::is_same<U, char>::value>::type>
    RebindOnlyAllocator() noexcept(NothrowDefault::value) {
        ++allocatorDefaultConstructions;
    }
    template <class U>
    RebindOnlyAllocator(RebindOnlyAllocator<U, AlwaysEqual, NothrowDefault> const&) noexcept {}
    template <class U>
    RebindOnlyAllocator(RebindOnlyAllocator<U, AlwaysEqual, NothrowDefault>&&) noexcept {
        ++allocatorRvalueRebinds;
    }
};

// C++17 起为聚合类型，空花括号会尝试用复制列表初始化调用基类的 explicit 构造。
template <class T> struct AggregateAllocator : TestAllocatorBase<T> {
    template <class U> operator AggregateAllocator<U>() const noexcept {
        return AggregateAllocator<U>();
    }
};

template <class A> auto frameWithAllocator(A allocator)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, ()) { CO2_RETURN(42); }
CO2_END

void releasingAFrameRebindsTheOriginalAllocator() {
    CHECK(co2::syncWait(frameWithAllocator(RebindOnlyAllocator<char>())) == 42);
    CHECK(co2::syncWait(frameWithAllocator(AggregateAllocator<char>())) == 42);

    // 任一条件不满足就保留分配器。只在调用处默认构造一次，释放时使用那一份的副本。
    allocatorDefaultConstructions = 0;
    using NotAlwaysEqual = RebindOnlyAllocator<char, std::false_type>;
    CHECK(co2::syncWait(frameWithAllocator(NotAlwaysEqual())) == 42);
    CHECK(allocatorDefaultConstructions == 1);
    allocatorDefaultConstructions = 0;
    using MayThrow = RebindOnlyAllocator<char, std::true_type, std::false_type>;
    CHECK(co2::syncWait(frameWithAllocator(MayThrow())) == 42);
    CHECK(allocatorDefaultConstructions == 1);
    CHECK(allocatorRvalueRebinds == 0);
}

// ---- F1：CoroutineFrame::create 中 Body 构造后的默认实参临时对象析构抛出 ----

#if CO2_HAS_EXCEPTIONS
namespace body_default_arg_throw {

int liveBodies = 0;

struct ThrowingDefault {
    ~ThrowingDefault() noexcept(false) { throw 91; }
};

struct EmptyParams {};

struct CountingPromise {
    co2::suspend_always initial_suspend() const noexcept { return {}; }
    co2::suspend_always final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
    void unhandled_exception() const noexcept {}
};

struct ThrowingDefaultBody {
    explicit ThrowingDefaultBody(EmptyParams&, ThrowingDefault const& = {}) noexcept {
        ++liveBodies;
    }
    ~ThrowingDefaultBody() { --liveBodies; }
    co2::detail::FrameHeader*
    operator()(co2::detail::FrameCore<CountingPromise, EmptyParams,
                                      ThrowingDefaultBody>&) noexcept {
        return nullptr;
    }
};

void aThrowingBodyDefaultArgumentStillDestroysBody() {
    using Frame = co2::detail::CoroutineFrame<CountingPromise, EmptyParams,
                                              ThrowingDefaultBody,
                                              co2::detail::DefaultFrameAllocator>;
    liveBodies = 0;
    co2::detail::ParamsSlot slot{};
    CountingPromise* promise = nullptr;
    auto caught = 0;
    auto makeParams = [&slot] {
        slot.built = (static_cast<void>(::new (slot.at) EmptyParams()), true);
    };
    try {
        (void)Frame::create(makeParams, slot, co2::detail::DefaultFrameAllocator{},
                            promise);
    } catch (int const value) {
        caught = value;
    }
    CHECK(caught == 91);
    CHECK(liveBodies == 0);
}

} // namespace body_default_arg_throw
#endif

// ---- F2：unstoppable 构造内层 awaiter 不选 initializer_list，也不受 ADL getAwaiter 劫持 ----

struct ListAwaiter {
    bool fromList = false;
    ListAwaiter() noexcept = default;
    ListAwaiter(ListAwaiter const&) noexcept = default;
    ListAwaiter(ListAwaiter&&) noexcept = default;
    ListAwaiter(std::initializer_list<AcceptsAnything>) noexcept : fromList{true} {}
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    bool await_resume() const noexcept { return fromList; }
};

auto awaitsUnstoppableListAwaiter() CO2_BEG(co2::Task<bool>, (), bool fromList = true;) {
    CO2_AWAIT_SET(fromList, co2::unstoppable(ListAwaiter{}));
    CO2_RETURN(fromList);
}
CO2_END

auto awaitsUnstoppableHijackReady() CO2_BEG(co2::Task<int>, (), hijack::Value got{0};) {
    CO2_AWAIT_SET(got, co2::unstoppable(hijack::Ready{}));
    CO2_RETURN(got.number);
}
CO2_END

void unstoppableAvoidsListInitialisationAndAdlGetAwaiter() {
    CHECK(not *co2::syncWait(awaitsUnstoppableListAwaiter()));
    auto const callsBefore = hijack::calls;
    CHECK(*co2::syncWait(awaitsUnstoppableHijackReady()) == 5);
    CHECK(hijack::calls == callsBefore);
}

// ---- F3：重载 / 删除 operator& 的自定义 promise ----

struct AddressProofTask {
    struct promise_type {
        promise_type() noexcept = default;
        void operator&() const = delete;
        AddressProofTask get_return_object() noexcept {
            return AddressProofTask{
                co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() const noexcept { return {}; }
        co2::suspend_always final_suspend() const noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
        int value = 0;
    };

    explicit AddressProofTask(co2::coroutine_handle<promise_type> const h) noexcept
        : handle{h} {}
    AddressProofTask(AddressProofTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    ~AddressProofTask() {
        if (handle) handle.destroy();
    }

    co2::coroutine_handle<promise_type> handle;
};

auto returnsWithDeletedAddressOf() CO2_BEG(AddressProofTask, ()) { CO2_RETURN(77); }
CO2_END

void fromPromiseIgnoresOverloadedOrDeletedAddressOf() {
    auto task = returnsWithDeletedAddressOf();
    task.handle.resume();
    CHECK(task.handle.done());
    CHECK(task.handle.promise().value == 77);
    auto const roundTrip =
        co2::coroutine_handle<AddressProofTask::promise_type>::from_promise(
            task.handle.promise());
    CHECK(roundTrip == task.handle);
}

// ---- F4：ResultStorage 与 syncWait 对 CopyOnly 及"复制不抛、移动会抛"类型的支持 ----

struct CopyOnlyValue {
    int number;
    explicit CopyOnlyValue(int const n) noexcept : number{n} {}
    CopyOnlyValue(CopyOnlyValue const&) noexcept = default;
    CopyOnlyValue(CopyOnlyValue&&) = delete;
    CopyOnlyValue& operator=(CopyOnlyValue const&) = delete;
};

struct CopyOnlyRefAwaiter {
    CopyOnlyValue value{63};
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    CopyOnlyValue const& await_resume() const noexcept { return value; }
};

int resultStorageThrowingMoves = 0;

struct CopyNoexceptMoveThrows {
    int number;
    explicit CopyNoexceptMoveThrows(int const n) noexcept : number{n} {}
    CopyNoexceptMoveThrows(CopyNoexceptMoveThrows const& other) noexcept
        : number{other.number} {}
    CopyNoexceptMoveThrows(CopyNoexceptMoveThrows&& other) noexcept(false)
        : number{other.number} {
        ++resultStorageThrowingMoves;
#if CO2_HAS_EXCEPTIONS
        throw 55;
#endif
    }
    CopyNoexceptMoveThrows& operator=(CopyNoexceptMoveThrows const&) = delete;
};

void resultStorageAndSyncWaitSupportCopyOnlyAndNothrowCopyCommit() {
    auto const synced = co2::syncWait(CopyOnlyRefAwaiter{});
    CHECK(synced.has_value() and synced->number == 63);

    resultStorageThrowingMoves = 0;
    co2::detail::ResultStorage<CopyNoexceptMoveThrows> storage;
    storage.emplace(1);
    CopyNoexceptMoveThrows const next{29};
    storage = next;
    CHECK(storage.hasValue() and storage.get().number == 29);
    CHECK(resultStorageThrowingMoves == 0);

    CopyNoexceptMoveThrows const initialTarget{10};
    CopyNoexceptMoveThrows const initialSource{31};
    co2::Result<CopyNoexceptMoveThrows> resultTarget{initialTarget};
    co2::Result<CopyNoexceptMoveThrows> const resultSource{initialSource};
    resultTarget = resultSource;
    CHECK(resultTarget.hasValue() and resultTarget.value().number == 31);
    CHECK(resultStorageThrowingMoves == 0);
}

struct CopyOnlyValueAwaiter : co2::suspend_never {
    CopyOnlyValue await_resume() const noexcept {
        CopyOnlyValue const value{64};
        return value;
    }
};

struct ScalarInClassConfig {
    // C++14 下无类外定义：Result<int> 必须按值接收标量，避免在 -O0 下绑定引用触发链接错误。
    static constexpr int limit = 42;
};

struct LvalueSensitiveCopyOnly {
    int kind;
    explicit LvalueSensitiveCopyOnly(int const k) noexcept : kind{k} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly&) noexcept : kind{1} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly const& other) noexcept
        : kind{other.kind == 0 ? 2 : other.kind} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly volatile&) noexcept : kind{3} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly const&&) noexcept : kind{4} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly volatile&&) noexcept : kind{5} {}
    LvalueSensitiveCopyOnly(LvalueSensitiveCopyOnly&&) = delete;
};

struct MovableLvalueSensitive {
    int kind;
    explicit MovableLvalueSensitive(int const k) noexcept : kind{k} {}
    MovableLvalueSensitive(MovableLvalueSensitive&) noexcept : kind{1} {}
    MovableLvalueSensitive(MovableLvalueSensitive const&) noexcept : kind{2} {}
    MovableLvalueSensitive(MovableLvalueSensitive volatile&) noexcept : kind{3} {}
    MovableLvalueSensitive(MovableLvalueSensitive&& other) noexcept : kind{other.kind} {}
};

// awaiter 自身显式删除移动构造（而非仅在成员上删除）：C++14 -fno-elide-constructors 下
// unstoppable 必须原地直接构造内层、搬进帧时退回 const& 复制。
struct ExplicitDeletedMoveAwaiter {
    int value{63};
    ExplicitDeletedMoveAwaiter() = default;
    ExplicitDeletedMoveAwaiter(ExplicitDeletedMoveAwaiter const&) noexcept = default;
    ExplicitDeletedMoveAwaiter(ExplicitDeletedMoveAwaiter&&) = delete;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};

ExplicitDeletedMoveAwaiter const makeDeletedMoveAwaiter() noexcept { return {}; }

auto returnsMutableCopyOnly()
    CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, (), LvalueSensitiveCopyOnly item{0};) {
    CO2_RETURN(item);
}
CO2_END

auto returnsVolatileCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly volatile item{0};
    CO2_RETURN(item);
}
CO2_END

auto returnsConstRvalueCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly const item{0};
    CO2_RETURN(std::move(item));
}
CO2_END

auto returnsVolatileRvalueCopyOnly() CO2_BEG(co2::Task<LvalueSensitiveCopyOnly>, ()) {
    LvalueSensitiveCopyOnly volatile item{0};
    CO2_RETURN(std::move(item));
}
CO2_END

auto copyOnlyTask() CO2_BEG(co2::Task<CopyOnlyValue>, ()) {
    CO2_RETURN(CopyOnlyValue{65});
}
CO2_END

auto unstoppableCopyOnlyConst() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, co2::unstoppable(makeDeletedMoveAwaiter()));
    CO2_RETURN(got);
}
CO2_END

auto copyOnlyGenerator() CO2_BEG(co2::Generator<CopyOnlyValue const&>, ()) {
    CO2_YIELD(CopyOnlyValue{67});
}
CO2_END

auto copyOnlyValueGenerator() CO2_BEG(co2::Generator<CopyOnlyValue>, ()) {
    CO2_YIELD(CopyOnlyValue{68});
}
CO2_END

auto copyOnlyAsyncGenerator() CO2_BEG(co2::AsyncGenerator<CopyOnlyValue>, ()) {
    CO2_YIELD(CopyOnlyValue{69});
}
CO2_END

auto consumesCopyOnlyAsyncGen()
    CO2_BEG(co2::Task<int>, (), co2::AsyncGenerator<CopyOnlyValue> gen; bool has{};) {
    gen = copyOnlyAsyncGenerator();
    CO2_AWAIT_SET(has, gen.next());
    CHECK(has);
    CO2_RETURN(gen.value().number);
}
CO2_END

auto awaitsCopyOnlyTask()
    CO2_BEG(co2::Task<int>, (), co2::detail::ResultStorage<CopyOnlyValue> result;
            co2::optional<co2::Result<CopyOnlyValue>> wrapped;) {
    CO2_AWAIT_SET(result, copyOnlyTask());
    CO2_AWAIT_SET(wrapped, co2::asResult(copyOnlyTask()));
    CHECK(wrapped.has_value() and wrapped->hasValue());
    CO2_RETURN(result.take().number + wrapped->value().number);
}
CO2_END

void copyOnlyResultsReachTheirConsumers() {
    CHECK(co2::syncWait(copyOnlyTask())->number == 65);
    auto const asRes = co2::syncWait(co2::asResult(copyOnlyTask()));
    CHECK(asRes.has_value() and asRes->hasValue() and asRes->value().number == 65);
    CHECK(co2::syncWait(CopyOnlyValueAwaiter{})->number == 64);
    CHECK(co2::syncWait(unstoppableCopyOnlyConst()) == 63);
    CHECK(co2::Result<int>(ScalarInClassConfig::limit).value() == 42);
    int volatile volatileScalar = 19;
    CHECK(co2::Result<int>(volatileScalar).value() == 19);
    CHECK(co2::syncWait(returnsMutableCopyOnly())->kind == 1);
    CHECK(co2::syncWait(returnsVolatileCopyOnly())->kind == 3);
    CHECK(co2::syncWait(returnsConstRvalueCopyOnly())->kind == 4);
    CHECK(co2::syncWait(returnsVolatileRvalueCopyOnly())->kind == 5);

    MovableLvalueSensitive mutableMovable{0};
    MovableLvalueSensitive volatile volatileMovable{0};
    CHECK(co2::Result<MovableLvalueSensitive>{mutableMovable}.value().kind == 1);
    CHECK(co2::Result<MovableLvalueSensitive>{volatileMovable}.value().kind == 3);
    LvalueSensitiveCopyOnly mutableCopyOnly{0};
    LvalueSensitiveCopyOnly volatile volatileCopyOnly{0};
    CHECK(co2::Result<LvalueSensitiveCopyOnly>{mutableCopyOnly}.value().kind == 1);
    CHECK(co2::Result<LvalueSensitiveCopyOnly>{volatileCopyOnly}.value().kind == 3);

    auto refGen = copyOnlyGenerator();
    auto refIt = refGen.begin();
    CHECK(refIt != refGen.end() and (*refIt).number == 67);
    auto valGen = copyOnlyValueGenerator();
    auto valIt = valGen.begin();
    CHECK(valIt != valGen.end() and (*valIt).number == 68);
    CHECK(co2::syncWait(consumesCopyOnlyAsyncGen()) == 69);

    co2::detail::ResultStorage<CopyOnlyValue> result;
    result.emplace(1);
    result = CopyOnlyValue{23};
    result = std::move(result.get());
    CHECK(result.take().number == 23);
    CHECK(not result.hasValue());

    CopyOnlyValueAwaiter borrowed;
    CHECK(co2::syncWait(borrowed)->number == 64);
    CHECK(co2::syncWait(co2::unstoppable(CopyOnlyValueAwaiter{}))->number == 64);
    CHECK(co2::syncWait(co2::unstoppable(borrowed))->number == 64);
    CHECK(co2::syncWait(awaitsCopyOnlyTask()) == 130);
    auto const callback = co2::syncWait(co2::fromCallback<CopyOnlyValue>(
        [](co2::Continuation<CopyOnlyValue> done) { done(66); }));
    CHECK(callback->number == 66);
}

// ---- F5：Result<std::initializer_list<int>> 不对外暴露 std::reference_wrapper 构造 ----

static_assert(
    not std::is_convertible<
        std::reference_wrapper<std::initializer_list<int> const>,
        co2::Result<std::initializer_list<int>>>::value,
    "Result<initializer_list<E>> must not expose std::reference_wrapper as a public "
    "constructor");

// ---- F6：explicit 移动构造参数与包装器的直接初始化（不退化为复制） ----

struct ExplicitMoveOnly {
    int number;
    explicit ExplicitMoveOnly(int const n) noexcept : number{n} {}
    explicit ExplicitMoveOnly(ExplicitMoveOnly&& other) noexcept : number{other.number} {
        other.number = -1;
    }
    ExplicitMoveOnly(ExplicitMoveOnly const&) = delete;
};

int explicitMoveCopies = 0;

struct ExplicitMoveImplicitCopy {
    int number;
    explicit ExplicitMoveImplicitCopy(int const n) noexcept : number{n} {}
    explicit ExplicitMoveImplicitCopy(ExplicitMoveImplicitCopy&& other) noexcept
        : number{other.number} {
        other.number = -1;
    }
    ExplicitMoveImplicitCopy(ExplicitMoveImplicitCopy const& other) noexcept
        : number{other.number} {
        ++explicitMoveCopies;
    }
};

int liveCountedReadies = 0;

struct CountedReady {
    CountedReady() noexcept { ++liveCountedReadies; }
    CountedReady(CountedReady const&) noexcept { ++liveCountedReadies; }
    ~CountedReady() { --liveCountedReadies; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 11; }
};

struct ExplicitMoveInitiate {
    int number;
    explicit ExplicitMoveInitiate(int const n) noexcept : number{n} {}
    explicit ExplicitMoveInitiate(ExplicitMoveInitiate&& other) noexcept
        : number{other.number} {}
    ExplicitMoveInitiate(ExplicitMoveInitiate const&) = delete;
    void operator()(co2::Continuation<int> done) const { done(number); }
};

auto capturesExplicitMove(ExplicitMoveImplicitCopy tracked)
    CO2_BEG(co2::Task<int>, (tracked), int c{};) {
    CO2_AWAIT_SET(c, co2::fromCallback<int>(ExplicitMoveInitiate{30}));
    CO2_RETURN(tracked.number + c);
}
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto capturesExplicitMoveOnly(ExplicitMoveOnly only)
    CO2_BEG(co2::Task<int>, (only)) {
    CO2_RETURN(only.number);
}
CO2_END
#endif

auto takesConstByValue(std::string const text, int const extra)
    CO2_BEG(co2::Task<int>, (text, extra)) {
    CO2_RETURN(static_cast<int>(text.size()) + extra);
}
CO2_END

auto returnsChar32Literal() CO2_BEG(co2::Task<char32_t>, ()) {
    CO2_RETURN(U'雪');
}
CO2_END

co2::AsResult<co2::suspend_never> defaultBraceAsResult() { return {}; }
co2::AsResult<co2::suspend_never> singleBraceAsResult() {
    return {co2::suspend_never{}};
}
co2::Unstoppable<co2::suspend_never> defaultBraceUnstoppable() { return {}; }
co2::Unstoppable<co2::suspend_never> singleBraceUnstoppable() {
    return {co2::suspend_never{}};
}

void explicitMoveParametersAndWrappersDirectInitialise() {
    ExplicitMoveImplicitCopy const source{5};
    explicitMoveCopies = 0;
    // 调用处按值传参复制 1 次；CO2_BEG 搬进帧必须走 explicit 移动构造（0 次额外复制）。
    auto const total = co2::syncWait(capturesExplicitMove(source));
    CHECK(total == 35);
    CHECK(explicitMoveCopies == 1);
    CHECK(co2::syncWait(takesConstByValue(std::string{"hello"}, 7)) == 12);
    auto const snow = co2::syncWait(returnsChar32Literal());
    CHECK(snow == 0x96EAU);
    CHECK(co2::syncWait(defaultBraceAsResult())->hasValue());
    CHECK(co2::syncWait(singleBraceAsResult())->hasValue());
    CHECK(co2::syncWait(defaultBraceUnstoppable()).has_value());
    CHECK(co2::syncWait(singleBraceUnstoppable()).has_value());
    liveCountedReadies = 0;
    {
        co2::AsResult<CountedReady const&> asResultRef{CountedReady{}};
        co2::Unstoppable<CountedReady const&> unstoppableRef{CountedReady{}};
        CHECK(liveCountedReadies == 2);
        CHECK(co2::syncWait(std::move(asResultRef))->value() == 11);
        CHECK(co2::syncWait(std::move(unstoppableRef)) == 11);
        CHECK(liveCountedReadies == 2);
    }
    CHECK(liveCountedReadies == 0);
#if CO2_CPLUSPLUS >= 202002L
    co2::AsResult<co2::suspend_never> const designatedAsResult{
        .awaitable = co2::suspend_never{}};
    co2::Unstoppable<co2::suspend_never> const designatedUnstoppable{
        .awaitable = co2::suspend_never{}};
    static_cast<void>(designatedAsResult);
    static_cast<void>(designatedUnstoppable);
#endif
#if CO2_CPLUSPLUS >= 201703L
    CHECK(co2::syncWait(capturesExplicitMoveOnly(ExplicitMoveOnly{4})) == 4);
#endif
}

// ---- F7：elements_of 的成员优先于 ADL、非默认构造、异型哨兵与 C++17 CopyOnly 迭代器 ----

namespace adl_only_range {

struct Range {
    int data[3];
};

int const* begin(Range const& r) noexcept { return r.data; }
int const* end(Range const& r) noexcept { return r.data + 3; }

} // namespace adl_only_range

struct MemberOnlySentinel {
    int const* finish;
};

struct MemberOnlyIter {
    int const* ptr;
    MemberOnlyIter() = delete;
    explicit MemberOnlyIter(int const* const p) noexcept : ptr{p} {}
    MemberOnlyIter(MemberOnlyIter const&) noexcept = default;
    MemberOnlyIter& operator=(MemberOnlyIter const&) = delete;
    int const& operator*() const noexcept { return *ptr; }
    MemberOnlyIter& operator++() noexcept {
        ++ptr;
        return *this;
    }
    friend bool operator!=(MemberOnlyIter const& it, MemberOnlySentinel const s) noexcept {
        return it.ptr != s.finish;
    }
};

struct MemberNonDefaultSentinelRange {
    int data[3];
    MemberOnlyIter begin() const noexcept { return MemberOnlyIter{data}; }
    MemberOnlySentinel end() const noexcept { return MemberOnlySentinel{data + 3}; }
};

} // namespace

namespace dual_member_and_adl {

struct Range {
    int memberData[3]{10, 20, 30};
    int adlData[2]{25, 25};
    int const* begin() const noexcept { return memberData; }
    int const* end() const noexcept { return memberData + 3; }
};

inline int const* begin(Range const& r) noexcept { return r.adlData; }
inline int const* end(Range const& r) noexcept { return r.adlData + 2; }

} // namespace dual_member_and_adl

namespace member_begin_only_with_adl {

// 成员起点与自由起点指向同一数组的不同下标：若混搭成员起点（shared + 0）与自由终点（shared + 3）
// 会得出 60；成对选用自由 begin/end（shared + 1 .. shared + 3）才得出 50。
struct Range {
    int shared[3]{10, 25, 25};
    int const* begin() const noexcept { return shared; }
};

inline int const* begin(Range const& r) noexcept { return r.shared + 1; }
inline int const* end(Range const& r) noexcept { return r.shared + 3; }

} // namespace member_begin_only_with_adl

namespace invalid_member_begin_with_adl {

struct Range {
    int shared[2]{25, 25};
    int begin() const noexcept { return 0; }
    int end() const noexcept { return 0; }
};

inline int const* begin(Range const& r) noexcept { return r.shared; }
inline int const* end(Range const& r) noexcept { return r.shared + 2; }

} // namespace invalid_member_begin_with_adl

namespace poisoned_auto_adl {

struct Item {
    int value;
};

struct MemberRange {
    int values[3]{7, 8, 9};
    int const* begin() const noexcept { return values; }
    int const* end() const noexcept { return values + 3; }
};

// 带返回类型推导的泛型自由函数：函数体对 Item[3] 与 MemberRange 均不成立。数组与成对成员
// 路径不得实例化它。
template <class X> auto begin(X& x) { return x.onlyForAnotherRangeBegin(); }
template <class X> auto end(X& x) { return x.onlyForAnotherRangeEnd(); }

} // namespace poisoned_auto_adl

namespace {

#if CO2_CPLUSPLUS >= 201703L
struct CopyOnlyIter {
    int const* ptr{};
    CopyOnlyIter() noexcept = default;
    explicit CopyOnlyIter(int const* const p) noexcept : ptr{p} {}
    CopyOnlyIter(CopyOnlyIter const&) noexcept = default;
    CopyOnlyIter(CopyOnlyIter&&) = delete;
    CopyOnlyIter& operator=(CopyOnlyIter const&) noexcept = default;
    int const& operator*() const noexcept { return *ptr; }
    CopyOnlyIter& operator++() noexcept {
        ++ptr;
        return *this;
    }
    friend bool operator!=(CopyOnlyIter const& a, CopyOnlyIter const& b) noexcept {
        return a.ptr != b.ptr;
    }
};

struct CopyOnlyIterRange {
    int data[3];
    CopyOnlyIter begin() const noexcept { return CopyOnlyIter{data}; }
    CopyOnlyIter end() const noexcept { return CopyOnlyIter{data + 3}; }
};
#endif

template <class R>
auto yieldsAnyRange(R const& range) CO2_BEG(co2::Generator<int const&>, (range)) {
    CO2_YIELD(co2::elements_of(range));
}
CO2_END

void elementsOfFindsAdlBeginAndSupportsNonDefaultSentinelIterators() {
    adl_only_range::Range const adlOnly{{10, 20, 30}};
    int sum = 0;
    for (int const x : yieldsAnyRange(adlOnly)) sum += x;
    CHECK(sum == 60);

    MemberNonDefaultSentinelRange const memberSentinel{{1, 2, 3}};
    sum = 0;
    for (int const x : yieldsAnyRange(memberSentinel)) sum += x;
    CHECK(sum == 6);

    dual_member_and_adl::Range const dual{};
    sum = 0;
    for (int const x : yieldsAnyRange(dual)) sum += x;
    CHECK(sum == 60);

    member_begin_only_with_adl::Range const beginOnly{};
    sum = 0;
    for (int const x : yieldsAnyRange(beginOnly)) sum += x;
    CHECK(sum == 50);

    invalid_member_begin_with_adl::Range const invalidMember{};
    sum = 0;
    for (int const x : yieldsAnyRange(invalidMember)) sum += x;
    CHECK(sum == 50);

    poisoned_auto_adl::MemberRange const poisonedMember{};
    sum = 0;
    for (int const x : yieldsAnyRange(poisonedMember)) sum += x;
    CHECK(sum == 24);

    poisoned_auto_adl::Item const poisonedArray[3]{{2}, {3}, {4}};
    auto yieldsItemArray = [](poisoned_auto_adl::Item const (&arr)[3])
        CO2_BEG(co2::Generator<poisoned_auto_adl::Item const&>, (arr)) {
        CO2_YIELD(co2::elements_of(arr));
    }
    CO2_END;
    sum = 0;
    for (auto const& item : yieldsItemArray(poisonedArray)) sum += item.value;
    CHECK(sum == 9);

#if CO2_CPLUSPLUS >= 201703L
    CopyOnlyIterRange const copyOnlyIter{{4, 5, 6}};
    sum = 0;
    for (int const x : yieldsAnyRange(copyOnlyIter)) sum += x;
    CHECK(sum == 15);
#endif
}

// ---- F8：optional 条件 explicit、SFINAE 比较、派生类别名与 ResultStorage 自有移动 ----

struct ExplicitNumber {
    int value;
    explicit ExplicitNumber(int const v) noexcept : value{v} {}
};

struct ImplicitNumber {
    int value;
    ImplicitNumber(int const v) noexcept : value{v} {}
};

int pickOptionalOverload(co2::optional<ExplicitNumber>) noexcept { return 1; }
int pickOptionalOverload(co2::optional<ImplicitNumber>) noexcept { return 2; }

static_assert(not std::is_convertible<int, co2::optional<ExplicitNumber>>::value,
              "optional(U&&) must be explicit when T(U) is explicit");
static_assert(std::is_constructible<co2::optional<ExplicitNumber>, int>::value,
              "optional(U&&) must remain direct-constructible when T(U) is explicit");

template <class A, class B, class = void> struct CanCompareEqual : std::false_type {};
template <class A, class B>
struct CanCompareEqual<
    A, B, decltype(static_cast<void>(std::declval<A const&>() == std::declval<B const&>()))>
    : std::true_type {};

static_assert(not CanCompareEqual<co2::optional<co2::Task<int>>,
                                  co2::optional<co2::Task<int>>>::value,
              "optional operator== must SFINAE away when T is not equality-comparable");
static_assert(not CanCompareEqual<co2::optional<co2::Task<int>>, int>::value,
              "optional value operator== must SFINAE away when T == U is ill-formed");

struct BasePayload {
    int tag;
    explicit BasePayload(int const t) noexcept : tag{t} {}
    BasePayload(BasePayload const&) noexcept = default;
    virtual ~BasePayload() = default;
};

struct DerivedPayload;
struct BaseOwner {
    int tag;
    std::shared_ptr<DerivedPayload> child;
    explicit BaseOwner(int const t, std::shared_ptr<DerivedPayload> c = {}) noexcept
        : tag{t}, child{std::move(c)} {}
    BaseOwner(BaseOwner const&) noexcept = default;
};

struct DerivedPayload : BaseOwner {
    explicit DerivedPayload(int const t) noexcept : BaseOwner{t} {}
};

struct StorageTree {
    int id;
    std::unique_ptr<co2::detail::ResultStorage<StorageTree>> next;
    explicit StorageTree(int const i) noexcept : id{i} {}
    StorageTree(StorageTree&&) noexcept = default;
};

struct IncompleteSource;

struct AcceptsIncomplete {
    int value;
    explicit AcceptsIncomplete(int const v) noexcept : value{v} {}
    AcceptsIncomplete(IncompleteSource const& src) noexcept;
};

void assignFromIncompleteSource(co2::optional<AcceptsIncomplete>& target,
                                IncompleteSource const& src) {
    target = src;
}

struct IncompleteSource {
    int number;
};

AcceptsIncomplete::AcceptsIncomplete(IncompleteSource const& src) noexcept
    : value{src.number} {}

struct IncompleteDerived;

struct BaseOwningIncompleteDerived {
    int value;
    std::shared_ptr<void> ownedChild;
    explicit BaseOwningIncompleteDerived(int const v,
                                         std::shared_ptr<void> c = {}) noexcept
        : value{v}, ownedChild{std::move(c)} {}
    BaseOwningIncompleteDerived(BaseOwningIncompleteDerived const&) noexcept = default;
    BaseOwningIncompleteDerived(IncompleteDerived const& child) noexcept;
};

// 赋值点只看得见 IncompleteDerived 的前置声明：optional 仍须先构造替换值再销毁旧载荷，
// 否则 ownedChild 先释放会让下面构造函数读到已析构的子对象。
void assignIncompleteOwnedChild(co2::optional<BaseOwningIncompleteDerived>& owner,
                                IncompleteDerived const& child) {
    owner = child;
}

struct IncompleteDerived : BaseOwningIncompleteDerived {
    bool alive{true};
    explicit IncompleteDerived(int const v) noexcept : BaseOwningIncompleteDerived{v} {}
    ~IncompleteDerived() { alive = false; }
};

BaseOwningIncompleteDerived::BaseOwningIncompleteDerived(
    IncompleteDerived const& child) noexcept
    : value{child.alive ? child.value : -1} {}

struct UnrelatedIncomplete;

struct ThrowingMoveFromUnrelated {
    int value;
    explicit ThrowingMoveFromUnrelated(int const v) noexcept : value{v} {}
    ThrowingMoveFromUnrelated(UnrelatedIncomplete const& src) noexcept;
    ThrowingMoveFromUnrelated(ThrowingMoveFromUnrelated const&) = delete;
    ThrowingMoveFromUnrelated(ThrowingMoveFromUnrelated&& other) noexcept(false)
        : value{other.value} {
#if CO2_HAS_EXCEPTIONS
        throw 79;
#endif
    }
};

// 只见前置声明、T(Source const&) noexcept 而 T(T&&) 会抛：直接原地构造，不经替换对象抛出。
void assignThrowingMoveFromIncomplete(co2::optional<ThrowingMoveFromUnrelated>& target,
                                      UnrelatedIncomplete const& src) {
    target = src;
}

struct UnrelatedIncomplete {
    int number;
};

ThrowingMoveFromUnrelated::ThrowingMoveFromUnrelated(
    UnrelatedIncomplete const& src) noexcept
    : value{src.number} {}

void optionalAndResultStorageHandleExplicitSfinacAndDerivedAliasing() {
    CHECK(pickOptionalOverload(7) == 2);
    CHECK(pickOptionalOverload(ExplicitNumber{7}) == 1);
    co2::optional<ExplicitNumber> const explicitOpt{9};
    CHECK(explicitOpt.has_value() and explicitOpt->value == 9);

    co2::optional<AcceptsIncomplete> fromIncomplete{AcceptsIncomplete{1}};
    IncompleteSource const incomplete{73};
    assignFromIncompleteSource(fromIncomplete, incomplete);
    CHECK(fromIncomplete.has_value() and fromIncomplete->value == 73);

    co2::optional<ThrowingMoveFromUnrelated> throwingMoveOpt;
    throwingMoveOpt.emplace(5);
    UnrelatedIncomplete const unrelated{81};
    assignThrowingMoveFromIncomplete(throwingMoveOpt, unrelated);
    CHECK(throwingMoveOpt.has_value() and throwingMoveOpt->value == 81);

    auto childPtr = std::make_shared<IncompleteDerived>(94);
    auto* const rawChild = childPtr.get();
    co2::optional<BaseOwningIncompleteDerived> incompleteOwner{
        BaseOwningIncompleteDerived{1, std::move(childPtr)}};
    assignIncompleteOwnedChild(incompleteOwner, *rawChild);
    CHECK(incompleteOwner.has_value() and incompleteOwner->value == 94);

    co2::optional<BaseOwner> owner{
        BaseOwner{1, std::make_shared<DerivedPayload>(42)}};
    owner = *owner->child;
    CHECK(owner.has_value() and owner->tag == 42);

    co2::detail::ResultStorage<StorageTree> root;
    root.emplace(1);
    root.get().next.reset(new co2::detail::ResultStorage<StorageTree>{});
    root.get().next->emplace(88);
    root = std::move(*root.get().next);
    CHECK(root.hasValue() and root.get().id == 88);
}

// ---- F9：引用返回类型的协程、协议细节加固（operator,、acceptsStopToken、Error 派生赋值） ----

struct RefReturnBox {
    struct promise_type {
        int* slot{};
        promise_type(int& target) noexcept : slot{&target} {}
        int& get_return_object() noexcept { return *slot; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_value(int const v) noexcept { *slot = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct VoidReturnTag {};
struct VoidReturnBox {
    struct promise_type {
        int* marker{};
        promise_type(int& m, VoidReturnTag) noexcept : marker{&m} {}
        void get_return_object() noexcept { *marker += 10; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() noexcept { *marker += 1; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct PrvalueProxyRefTag {};
struct RvalueProxyRefTag {};
struct ProxyRefTarget {
    int id;
};
struct ProxyToTarget {
    ProxyRefTarget* target;
    operator ProxyRefTarget&() const noexcept { return *target; }
};

struct PrvalueProxyPromise {
    ProxyRefTarget* chosen{};
    PrvalueProxyPromise(ProxyRefTarget& t, PrvalueProxyRefTag) noexcept : chosen{&t} {}
    ProxyToTarget get_return_object() noexcept { return ProxyToTarget{chosen}; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

struct RvalueProxyPromise {
    ProxyToTarget proxy;
    ProxyRefTarget* decoy{};
    RvalueProxyPromise(ProxyRefTarget& t, ProxyRefTarget& other, RvalueProxyRefTag) noexcept
        : proxy{&t}, decoy{&other} {}
    ProxyToTarget&& get_return_object() noexcept { return std::move(proxy); }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() noexcept { proxy.target = decoy; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

struct DualConversionTag {};
struct DualConversionProxy {
    ProxyRefTarget* explicitTarget;
    ProxyRefTarget* implicitTarget;
    explicit operator ProxyRefTarget volatile&() & noexcept { return *explicitTarget; }
    operator ProxyRefTarget volatile&() const& noexcept { return *implicitTarget; }
};

struct DualConversionPromise {
    DualConversionProxy proxy;
    DualConversionPromise(ProxyRefTarget& expTarget, ProxyRefTarget& impTarget,
                          DualConversionTag) noexcept
        : proxy{&expTarget, &impTarget} {}
    DualConversionProxy& get_return_object() noexcept { return proxy; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

int const globalArrayForRamp[3]{11, 22, 33};
int sampleRampFunction(int const x) { return x + 5; }
#if CO2_CPLUSPLUS >= 201703L
int sampleNoexceptRampFunction(int const x) noexcept { return x + 6; }
#endif

struct ArrayDecayReturn {
    int const* ptr;
    ArrayDecayReturn(int const* const p) noexcept : ptr{p} {}
    struct promise_type {
        int const (&get_return_object() noexcept)[3] { return globalArrayForRamp; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FunctionDecayReturn {
    int (*fn)(int);
    FunctionDecayReturn(int (*const f)(int)) noexcept : fn{f} {}
    struct promise_type {
        int (&get_return_object() noexcept)(int) { return sampleRampFunction; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

#if CO2_CPLUSPLUS >= 201703L
struct NoexceptFunctionDecayReturn {
    int (*fn)(int) noexcept;
    NoexceptFunctionDecayReturn(int (*const f)(int) noexcept) noexcept : fn{f} {}
    struct promise_type {
        int (&get_return_object() noexcept)(int) noexcept {
            return sampleNoexceptRampFunction;
        }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};
#endif

struct MutableOnlySource {
    int value{71};
    MutableOnlySource() = default;
    MutableOnlySource(MutableOnlySource const&) noexcept = default;
};

struct FromMutableOnlySource {
    int value;
    FromMutableOnlySource(MutableOnlySource& src) noexcept : value{src.value} {}
    FromMutableOnlySource(MutableOnlySource const&) = delete;
    FromMutableOnlySource(MutableOnlySource&&) = delete;
    struct promise_type {
        MutableOnlySource source{};
        MutableOnlySource& get_return_object() noexcept { return source; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FromConstRampSource {
    struct Source {};
    enum class Constructor { mutableLvalue, constLvalue, mutableRvalue };
    Constructor chosen;

    FromConstRampSource(Source&) noexcept : chosen{Constructor::mutableLvalue} {}
    FromConstRampSource(Source const&) noexcept : chosen{Constructor::constLvalue} {}
    FromConstRampSource(Source&&) noexcept : chosen{Constructor::mutableRvalue} {}

    struct promise_type {
        Source source;
        Source const& get_return_object() const noexcept { return source; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

struct FromConstRampSourceWithoutMove : FromConstRampSource {
    using FromConstRampSource::FromConstRampSource;
    FromConstRampSourceWithoutMove(Source&&) = delete;
};

template <class Return>
auto returnsFromConstSource() CO2_BEG(Return, ()) { CO2_RETURN(); }
CO2_END

} // namespace

namespace co2 {
template <> struct coroutine_traits<int&> {
    using promise_type = RefReturnBox::promise_type;
};
template <> struct coroutine_traits<void> {
    using promise_type = VoidReturnBox::promise_type;
};
template <> struct coroutine_traits<ProxyRefTarget&> {
    using promise_type = PrvalueProxyPromise;
};
template <> struct coroutine_traits<ProxyRefTarget const&> {
    using promise_type = RvalueProxyPromise;
};
template <> struct coroutine_traits<ProxyRefTarget volatile&> {
    using promise_type = DualConversionPromise;
};
} // namespace co2

namespace {

auto writesIntoRefReturn(int& cell) CO2_BEG(int&, (cell)) { CO2_RETURN(51); }
CO2_END

auto returnsViaPrvalueProxy(ProxyRefTarget& t, PrvalueProxyRefTag tag)
    CO2_BEG(ProxyRefTarget&, (t, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsViaRvalueProxy(ProxyRefTarget& t, ProxyRefTarget& other, RvalueProxyRefTag tag)
    CO2_BEG(ProxyRefTarget const&, (t, other, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsViaDualConversionProxy(ProxyRefTarget& expTarget, ProxyRefTarget& impTarget,
                                   DualConversionTag tag)
    CO2_BEG(ProxyRefTarget volatile&, (expTarget, impTarget, tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto returnsDecayedArray() CO2_BEG(ArrayDecayReturn, ()) { CO2_RETURN(); }
CO2_END

auto returnsDecayedFunction() CO2_BEG(FunctionDecayReturn, ()) { CO2_RETURN(); }
CO2_END

#if CO2_CPLUSPLUS >= 201703L
auto returnsDecayedNoexceptFunction() CO2_BEG(NoexceptFunctionDecayReturn, ()) {
    CO2_RETURN();
}
CO2_END
auto returnsFromMutableSource() CO2_BEG(FromMutableOnlySource, ()) { CO2_RETURN(); }
CO2_END
#endif

auto runsVoidCoroutine(int& marker, VoidReturnTag tag) CO2_BEG(void, (marker, tag)) {
    static_cast<void>(tag);
    marker += 100;
    CO2_RETURN();
}
CO2_END

struct ValueTicketFromPromiseRef {
    int number;
    struct promise_type;
};

struct ValueTicketFromPromiseRef::promise_type {
    ValueTicketFromPromiseRef ticket{1};
    ValueTicketFromPromiseRef& get_return_object() noexcept { return ticket; }
    co2::suspend_never initial_suspend() const noexcept { return {}; }
    co2::suspend_never final_suspend() const noexcept { return {}; }
    void return_value(int const next) noexcept { ticket.number = next; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() const noexcept {}
#endif
};

auto mutatesPromiseTicketInBody() CO2_BEG(ValueTicketFromPromiseRef, ()) {
    CO2_RETURN(9);
}
CO2_END

#if CO2_CPLUSPLUS >= 201703L
struct ExplicitReturnBox {
    int number;
    explicit ExplicitReturnBox(int const n) noexcept : number{n} {}
    explicit ExplicitReturnBox(ExplicitReturnBox&& other) noexcept : number{other.number} {}
    ExplicitReturnBox(ExplicitReturnBox const&) = delete;

    struct promise_type {
        ExplicitReturnBox get_return_object() noexcept { return ExplicitReturnBox{37}; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto returnsExplicitMoveBox() CO2_BEG(ExplicitReturnBox, ()) { CO2_RETURN(); }
CO2_END

struct CopyOnlyReturnBox {
    int number;
    explicit CopyOnlyReturnBox(int const n) noexcept : number{n} {}
    CopyOnlyReturnBox(CopyOnlyReturnBox const&) noexcept = default;
    CopyOnlyReturnBox(CopyOnlyReturnBox&&) = delete;

    struct promise_type {
        CopyOnlyReturnBox get_return_object() noexcept { return CopyOnlyReturnBox{38}; }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto returnsCopyOnlyBox() CO2_BEG(CopyOnlyReturnBox, ()) { CO2_RETURN(); }
CO2_END
#endif

struct PoisonComma {};
template <class T> void operator,(PoisonComma, T) = delete;

struct CommaCompletionAwaiter : co2::suspend_never {
    PoisonComma await_completion() const noexcept { return {}; }
};

struct CommaPromise {
    PoisonComma return_stopped() noexcept { return {}; }
    PoisonComma return_error(co2::Error) noexcept { return {}; }
    static PoisonComma get_return_object_on_allocation_failure() noexcept { return {}; }
};

static_assert(co2::detail::HasAwaitCompletion<CommaCompletionAwaiter>::type::value,
              "HasAwaitCompletion must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasReturnStopped<CommaPromise>::type::value,
              "HasReturnStopped must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasReturnError<CommaPromise>::type::value,
              "HasReturnError must ignore overloaded/deleted operator,");
static_assert(co2::detail::HasAllocationFailureObject<CommaPromise>::value,
              "HasAllocationFailureObject must ignore overloaded/deleted operator,");

struct DerivedError : co2::Error {
    int context;
    DerivedError(std::error_code const code, int const ctx) noexcept
        : co2::Error{code}, context{ctx} {}
};

struct DerivedCompletion : co2::Completion {
    int context;
    DerivedCompletion(co2::Completion base, int const ctx) noexcept
        : co2::Completion{std::move(base)}, context{ctx} {}
};

#if defined(__cpp_impl_coroutine)
namespace mixed_co_await_spelling {

struct DualAwaitable {
    struct MemberReady : co2::suspend_never {
        int await_resume() const noexcept { return 1; }
    };
    MemberReady operator co_await() const noexcept { return {}; }
};

struct AdlReady : co2::suspend_never {
    int await_resume() const noexcept { return 2; }
};
template <class T> AdlReady operator_co_await(T&&) noexcept { return {}; }

auto awaitsDual() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_SET(got, DualAwaitable{});
    CO2_RETURN(got);
}
CO2_END

} // namespace mixed_co_await_spelling
#endif

struct ImmovableFn {
    ImmovableFn() = default;
    ImmovableFn(ImmovableFn const&) = delete;
    void operator()() const noexcept {}
};
static_assert(not std::is_constructible<co2::detail::MoveOnlyFunction<void()>,
                                        ImmovableFn&>::value,
              "MoveOnlyFunction must report non-constructible for immovable lvalues");

void protocolHardeningHolds() {
    int target = 0;
    int& ref = writesIntoRefReturn(target);
    CHECK(&ref == &target and target == 51);
    ProxyRefTarget firstTarget{1}, secondTarget{2};
    CHECK(&returnsViaPrvalueProxy(firstTarget, PrvalueProxyRefTag{}) == &firstTarget);
    CHECK(&returnsViaRvalueProxy(firstTarget, secondTarget, RvalueProxyRefTag{}) ==
          &firstTarget);
    CHECK(&returnsViaDualConversionProxy(firstTarget, secondTarget, DualConversionTag{}) ==
          &secondTarget);
    CHECK(returnsDecayedArray().ptr == globalArrayForRamp);
    CHECK(returnsDecayedFunction().fn(37) == 42);
#if CO2_CPLUSPLUS >= 201703L
    CHECK(returnsDecayedNoexceptFunction().fn(36) == 42);
#endif
    using Constructor = FromConstRampSource::Constructor;
    CHECK(returnsFromConstSource<FromConstRampSource>().chosen == Constructor::constLvalue);
    CHECK(returnsFromConstSource<FromConstRampSourceWithoutMove>().chosen ==
          Constructor::constLvalue);
#if CO2_CPLUSPLUS >= 201703L
    CHECK(returnsFromMutableSource().value == 71);
#endif
    int voidMarker = 0;
    runsVoidCoroutine(voidMarker, VoidReturnTag{});
    CHECK(voidMarker == 111);
    CHECK(mutatesPromiseTicketInBody().number == 1);
#if CO2_CPLUSPLUS >= 201703L
    CHECK(returnsExplicitMoveBox().number == 37);
    CHECK(returnsCopyOnlyBox().number == 38);
#endif

    auto const mutableTwoArg = [step = 10](co2::Continuation<int> done,
                                           co2::stop_token token) mutable {
        step += token.stop_possible() ? 1 : 2;
        done(step);
    };
    CHECK(co2::syncWait(co2::fromCallback<int>(mutableTwoArg)) == 12);

    DerivedError e1{std::make_error_code(std::errc::io_error), 1};
    DerivedError const e2{std::make_error_code(std::errc::timed_out), 2};
    e1 = e2;
    CHECK(e1.code() == std::make_error_code(std::errc::timed_out) and e1.context == 2);

    DerivedCompletion c1{co2::Completion::error(e1), 10};
    DerivedCompletion const c2{co2::Completion::stopped(), 20};
    c1 = c2;
    CHECK(c1.isStopped() and c1.context == 20);

#if defined(__cpp_impl_coroutine)
    CHECK(co2::syncWait(mixed_co_await_spelling::awaitsDual()) == 1);
#endif
}

// ---- 左值 asResult(Task) 直读、optional::value_or、空可调用判别、右值引用形参
//      decltype、const 句柄 await_suspend 与数组/不完整类型引用生成器 ----

struct CopyOnlyFromInt {
    int number;
    CopyOnlyFromInt(int const n) noexcept : number{n} {}
    CopyOnlyFromInt(CopyOnlyFromInt const&) noexcept = default;
    CopyOnlyFromInt(CopyOnlyFromInt&&) = delete;
    CopyOnlyFromInt& operator=(CopyOnlyFromInt const&) = delete;
};

void freeCallbackInitiate(co2::Continuation<int> done) { done(19); }
int freeFunctionTarget(int const x) noexcept { return x + 3; }

struct FalseBoolFunctor {
    int number;
    explicit operator bool() const noexcept { return false; }
    int operator()(int const x) const noexcept { return number + x; }
    void operator()(co2::Continuation<int> done) const { done(number); }
};

struct ConstHandleSelfAwaiter {
    int value;
    bool await_ready() const noexcept { return false; }
    co2::coroutine_handle<> const
    await_suspend(co2::coroutine_handle<> const h) const noexcept {
        return h;
    }
    int await_resume() const noexcept { return value; }
};

struct TypedConstHandleSelfAwaiter {
    int value;
    bool await_ready() const noexcept { return false; }
    template <class Promise>
    co2::coroutine_handle<Promise> const
    await_suspend(co2::coroutine_handle<Promise> const h) const noexcept {
        return h;
    }
    int await_resume() const noexcept { return value; }
};

static_assert(
    co2::detail::IsValidSuspendResult<co2::coroutine_handle<> const>::value,
    "const coroutine_handle<> must be accepted as an await_suspend return type");
static_assert(not co2::detail::IsValidSuspendResult<void const>::value,
              "const void must remain rejected as an await_suspend return type");
static_assert(not co2::detail::IsValidSuspendResult<bool&>::value,
              "bool& must remain rejected as an await_suspend return type");
static_assert(
    not co2::detail::IsValidSuspendResult<co2::coroutine_handle<>&>::value,
    "coroutine_handle<>& must remain rejected as an await_suspend return type");
static_assert(
    not co2::detail::IsValidSuspendResult<co2::coroutine_handle<> volatile>::value,
    "volatile coroutine_handle<> must remain rejected as an await_suspend return type");

auto awaitsConstHandleAwaiters()
    CO2_BEG(co2::Task<int>, (), int a{}; int b{};
            co2::optional<co2::Result<int>> wrapped;) {
    CO2_AWAIT_SET(a, ConstHandleSelfAwaiter{10});
    CO2_AWAIT_SET(b, TypedConstHandleSelfAwaiter{20});
    CO2_AWAIT_SET(wrapped, co2::asResult(ConstHandleSelfAwaiter{12}));
    CO2_RETURN(a + b + wrapped->value());
}
CO2_END

int inspectRvalueParamCategory(std::unique_ptr<int>&) noexcept { return 1; }
int inspectRvalueParamCategory(std::unique_ptr<int>&&) noexcept { return 2; }

#define rrefMacroParam(a, b) ((a) + (b))
auto forwardsRvalueRefParam(std::unique_ptr<int>&& rrefMacroParam, int& seenBeforeMove)
    CO2_BEG(co2::Task<int>, (rrefMacroParam, seenBeforeMove)) {
    static_assert(
        std::is_same<decltype(rrefMacroParam), std::unique_ptr<int>&&>::value,
        "decltype(rrefParam) inside coroutine body must stay T&&");
    static_assert(
        std::is_same<decltype((rrefMacroParam)), std::unique_ptr<int>&>::value,
        "parenthesized rvalue-ref parameter expression must remain T&");
    seenBeforeMove = inspectRvalueParamCategory(rrefMacroParam) * 10 +
                     inspectRvalueParamCategory(
                         std::forward<decltype(rrefMacroParam)>(rrefMacroParam));
    CO2_AWAIT(co2::suspend_never{});
    {
        std::unique_ptr<int> movedSink{
            std::forward<decltype(rrefMacroParam)>(rrefMacroParam)};
        CO2_RETURN(*movedSink);
    }
}
CO2_END
#undef rrefMacroParam

auto yieldsArrayRef(int (&arr)[3]) CO2_BEG((co2::Generator<int (&)[3], int*>), (arr)) {
    CO2_YIELD(arr);
}
CO2_END

auto yieldsConstArrayRef(int const (&arr)[3])
    CO2_BEG((co2::Generator<int const (&)[3], int const*>), (arr)) {
    CO2_YIELD(arr);
}
CO2_END

struct ForwardDeclaredGenNode;
auto yieldsIncompleteRef(ForwardDeclaredGenNode& node)
    CO2_BEG((co2::Generator<ForwardDeclaredGenNode&, ForwardDeclaredGenNode*>), (node)) {
    CO2_YIELD(node);
}
CO2_END

struct ForwardDeclaredGenNode {
    int id;
};

void reviewRoundFiveGuardsHold() {
    // 左值与右值引用 Task<CopyOnlyValue> 走 syncWait(asResult(...)) 快速路径；右值引用包装与
    // operator_co_await() && 一致地搬空原 Task 并在返回前释放其帧。
    auto lvalueCopyOnly = copyOnlyTask();
    auto const lvalueAsResult = co2::syncWait(co2::asResult(lvalueCopyOnly));
    CHECK(static_cast<bool>(lvalueCopyOnly));
    CHECK(lvalueAsResult.has_value() and lvalueAsResult->hasValue() and
          lvalueAsResult->value().number == 65);

    auto lvalueCopyOnly2 = copyOnlyTask();
    auto namedWrapper = co2::asResult(lvalueCopyOnly2);
    CHECK(co2::syncWait(std::move(namedWrapper))->value().number == 65);

    auto rvalueRefTask = copyOnlyTask();
    co2::AsResult<co2::Task<CopyOnlyValue>&&> rrefWrapper{std::move(rvalueRefTask)};
    CHECK(co2::syncWait(std::move(rrefWrapper))->value().number == 65);
    CHECK(not static_cast<bool>(rvalueRefTask));

    // optional::value_or 支持 CopyOnly（含 C++14 -fno-elide-constructors 与异型转换）、
    // 敏感左值与 {} 默认模板实参。
    CopyOnlyValue const fallbackCopy{99};
    CHECK(co2::syncWait(copyOnlyTask()).value_or(fallbackCopy).number == 65);
    co2::optional<CopyOnlyValue> emptyCopyOpt;
    CHECK(emptyCopyOpt.value_or(fallbackCopy).number == 99);
    CHECK(std::move(emptyCopyOpt).value_or(fallbackCopy).number == 99);

    co2::optional<CopyOnlyFromInt> emptyCopyFromInt;
    CHECK(emptyCopyFromInt.value_or(42).number == 42);
    CHECK(std::move(emptyCopyFromInt).value_or(42).number == 42);

    co2::optional<LvalueSensitiveCopyOnly> emptySensitive;
    LvalueSensitiveCopyOnly mutableFallback{0};
    LvalueSensitiveCopyOnly const constFallback{0};
    CHECK(emptySensitive.value_or(mutableFallback).kind == 1);
    CHECK(emptySensitive.value_or(std::move(constFallback)).kind == 4);

    co2::optional<std::pair<int, int>> pairOpt;
    auto const fallbackPair = pairOpt.value_or({7, 8});
    CHECK(fallbackPair.first == 7 and fallbackPair.second == 8);
    CHECK(pairOpt.value_or({}).first == 0);

    // MoveOnlyFunction 识别空函数指针、空成员指针、空 std::function / std::move_only_function
    // 与空 MoveOnlyFunction，但不误判原始函数引用或带 operator bool() -> false 的普通仿函数。
    int (*nullFnPtr)(int) = nullptr;
    co2::detail::MoveOnlyFunction<int(int)> fromNullPtr{nullFnPtr};
    CHECK(not static_cast<bool>(fromNullPtr));

    int (FalseBoolFunctor::*nullMemPtr)(int) const = nullptr;
    static_assert(co2::detail::IsNullableCallable<decltype(nullMemPtr)>::value,
                  "member pointers must be recognized as nullable callables");
    CHECK(co2::detail::isEmptyCallable(nullMemPtr));

    std::function<int(int)> emptyStdFn;
    co2::detail::MoveOnlyFunction<int(int)> fromEmptyStdFn{emptyStdFn};
    CHECK(not static_cast<bool>(fromEmptyStdFn));

#if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
    std::move_only_function<int(int)> emptyStdMof;
    co2::detail::MoveOnlyFunction<int(int)> fromEmptyStdMof{std::move(emptyStdMof)};
    CHECK(not static_cast<bool>(fromEmptyStdMof));
#endif

    co2::detail::MoveOnlyFunction<int(int)> emptyMof;
    co2::detail::MoveOnlyFunction<long(int)> fromEmptyMof{std::move(emptyMof)};
    CHECK(not static_cast<bool>(fromEmptyMof));

    co2::detail::MoveOnlyFunction<int(int)> fromRawFn{freeFunctionTarget};
    CHECK(static_cast<bool>(fromRawFn) and fromRawFn(4) == 7);

    co2::detail::MoveOnlyFunction<int(int)> fromFalseBool{FalseBoolFunctor{30}};
    CHECK(static_cast<bool>(fromFalseBool) and fromFalseBool(12) == 42);
    CHECK(co2::syncWait(co2::fromCallback<int>(freeCallbackInitiate)) == 19);
    CHECK(co2::syncWait(co2::fromCallback<int>(FalseBoolFunctor{27})) == 27);

    // CallbackAwaitable 的错误与已停止完成同样只可消费一次。
    {
        auto stoppedCb = co2::fromCallback<int>(
            [](co2::Continuation<int> done) { done.setStopped(); });
        CHECK(not stoppedCb.await_suspend(co2::coroutine_handle<>{}));
        CHECK(stoppedCb.await_completion().isStopped());
        CHECK(stoppedCb.await_completion().isValue());
    }
    {
        auto codeCb = co2::fromCallback<int>([](co2::Continuation<int> done) {
            done.setError(std::make_error_code(std::errc::invalid_argument));
        });
        CHECK(not codeCb.await_suspend(co2::coroutine_handle<>{}));
        CHECK(codeCb.await_completion().hasError());
        CHECK(codeCb.await_completion().isValue());
    }
#if CO2_HAS_EXCEPTIONS
    {
        auto excCb = co2::fromCallback<int>([](co2::Continuation<int> done) {
            done.setException(std::make_exception_ptr(42));
        });
        CHECK(not excCb.await_suspend(co2::coroutine_handle<>{}));
        CHECK(excCb.await_completion().hasError());
        CHECK(excCb.await_completion().isValue());
    }
#endif

    // 右值引用形参 decltype(x) 完美转发 + 返回 const 句柄的 await_suspend。
    CHECK(co2::syncWait(awaitsConstHandleAwaiters()) == 42);
    int seenCategory = 0;
    auto sourcePtr = std::unique_ptr<int>{new int{73}};
    auto const movedOut =
        co2::syncWait(forwardsRvalueRefParam(std::move(sourcePtr), seenCategory));
    CHECK(seenCategory == 12 and sourcePtr == nullptr and movedOut == 73);

    // 数组引用生成器与前置声明不完整类型左值引用生成器。
    int mutableArr[3]{4, 5, 6};
    for (auto& arrRef : yieldsArrayRef(mutableArr)) arrRef[1] = 50;
    CHECK(mutableArr[1] == 50);

    int const constArr[3]{1, 2, 3};
    int constSum = 0;
    for (auto const& arrRef : yieldsConstArrayRef(constArr))
        constSum += arrRef[0] + arrRef[2];
    CHECK(constSum == 4);

    ForwardDeclaredGenNode node{88};
    for (auto& ref : yieldsIncompleteRef(node)) ref.id = 91;
    CHECK(node.id == 91);
}

// ---- 第三轮对抗性复审护栏（A1–A6） ----

struct CopyOnlyReturnBoxC14 {
    int number;
    explicit CopyOnlyReturnBoxC14(int const n) noexcept : number{n} {}
    CopyOnlyReturnBoxC14(CopyOnlyReturnBoxC14 const&) noexcept = default;
    CopyOnlyReturnBoxC14(CopyOnlyReturnBoxC14&&) = delete;

    struct promise_type {
        CopyOnlyReturnBoxC14 get_return_object() noexcept {
            CopyOnlyReturnBoxC14 const box{39};
            return box;
        }
        co2::suspend_never initial_suspend() const noexcept { return {}; }
        co2::suspend_never final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto returnsCopyOnlyBoxInC14() CO2_BEG(CopyOnlyReturnBoxC14, ()) { CO2_RETURN(); }
CO2_END

auto awaitsSpawnedCopyOnly(co2::ManualExecutor& exec)
    CO2_BEG(co2::Task<int>, (exec), co2::detail::ResultStorage<CopyOnlyValue> rval;
            co2::detail::ResultStorage<CopyOnlyValue> lval;
            co2::JoinHandle<CopyOnlyValue> handle;) {
    CO2_AWAIT_SET(rval, co2::spawn(exec, copyOnlyTask()));
    handle = co2::spawn(exec, copyOnlyTask());
    CO2_AWAIT_SET(lval, handle);
    CO2_RETURN(rval.take().number + lval.take().number);
}
CO2_END

// A2：whenAll 取值求值顺序严格从左到右，且支持 CopyOnly 与最小化移动。
std::vector<int>& whenAllExtractTrace() {
    static std::vector<int> log;
    return log;
}

struct WhenAllLoggedValue {
    int id;
    int movesBeforeThrow;
    explicit WhenAllLoggedValue(int const id_,
                                int const movesBeforeThrow_ = -1) noexcept
        : id{id_}, movesBeforeThrow{movesBeforeThrow_} {}
    WhenAllLoggedValue(WhenAllLoggedValue&& other)
        : id{other.id}, movesBeforeThrow{other.movesBeforeThrow} {
        whenAllExtractTrace().push_back(id);
#if CO2_HAS_EXCEPTIONS
        if (movesBeforeThrow == 0) throw id;
        if (movesBeforeThrow > 0) --movesBeforeThrow;
#endif
    }
    WhenAllLoggedValue(WhenAllLoggedValue const&) = delete;
};

auto makeLoggedTask(int id, int movesBeforeThrow = -1)
    CO2_BEG(co2::Task<WhenAllLoggedValue>, (id, movesBeforeThrow)) {
    CO2_RETURN(WhenAllLoggedValue{id, movesBeforeThrow});
}
CO2_END

auto makeTracedVoidTask(int tag) CO2_BEG(co2::Task<void>, (tag)) {
    static_cast<void>(tag);
    CO2_RETURN();
}
CO2_END

auto makeIntValueTask(int v) CO2_BEG(co2::Task<int>, (v)) { CO2_RETURN(v); }
CO2_END

// A3：TaskPromise::return_value 与 std::execution::task 相同（[task.promise]）：按能否直接
// 初始化结果做 SFINAE 约束，不要求隐式转换，explicit 构造函数与 explicit 转换函数都参与；
// 无法构造 T 的实参与 Task<void> 均在重载决议阶段被 SFINAE 排除。
template <class Promise, class Arg, class = void>
struct CanCallTaskReturnValue : std::false_type {};

template <class Promise, class Arg>
struct CanCallTaskReturnValue<
    Promise, Arg,
    decltype(static_cast<void>(std::declval<Promise&>().return_value(std::declval<Arg>())))>
    : std::true_type {};

struct ImmovableTaskReturnElem {
    ImmovableTaskReturnElem() = default;
    ImmovableTaskReturnElem(ImmovableTaskReturnElem const&) = delete;
    ImmovableTaskReturnElem(ImmovableTaskReturnElem&&) = delete;
};

static_assert(CanCallTaskReturnValue<co2::detail::TaskPromise<int>, short>::value,
              "TaskPromise<int> must accept a short");
static_assert(CanCallTaskReturnValue<co2::detail::TaskPromise<std::unique_ptr<int>>,
                                     int*>::value,
              "TaskPromise<unique_ptr<int>> must accept int* via explicit constructor");
static_assert(CanCallTaskReturnValue<co2::detail::TaskPromise<bool>,
                                     std::unique_ptr<int> const&>::value,
              "TaskPromise<bool> must accept unique_ptr const& via explicit operator bool");
static_assert(CanCallTaskReturnValue<co2::detail::TaskPromise<std::tuple<CopyOnlyValue, int>>,
                                     std::tuple<CopyOnlyValue, int>>::value,
              "TaskPromise<tuple<CopyOnly, int>> must accept a same-type rvalue");
static_assert(not CanCallTaskReturnValue<co2::detail::TaskPromise<void>, int>::value,
              "TaskPromise<void> must not accept return_value");
static_assert(not CanCallTaskReturnValue<co2::detail::TaskPromise<int>, void*>::value,
              "TaskPromise<int> must SFINAE-reject unrelated pointer types");
static_assert(not CanCallTaskReturnValue<co2::detail::TaskPromise<std::unique_ptr<int>>,
                                         int>::value,
              "TaskPromise<unique_ptr<int>> must SFINAE-reject non-pointer int");
static_assert(not CanCallTaskReturnValue<
                  co2::detail::TaskPromise<std::tuple<ImmovableTaskReturnElem, int>>,
                  std::tuple<ImmovableTaskReturnElem, int>>::value,
              "TaskPromise<tuple<Immovable, int>> must SFINAE-reject immovable tuple");

auto returnsVectorFromCount() CO2_BEG(co2::Task<std::vector<int>>, ()) {
    CO2_RETURN(std::size_t{3}); // explicit vector(size_type)
}
CO2_END

auto returnsUniquePtrFromRawPointer() CO2_BEG(co2::Task<std::unique_ptr<int>>, ()) {
    CO2_RETURN(new int{41}); // explicit unique_ptr(pointer)
}
CO2_END

auto returnsDurationFromCount() CO2_BEG(co2::Task<std::chrono::milliseconds>, ()) {
    CO2_RETURN(5); // explicit duration(Rep const&)
}
CO2_END

struct ExplicitFromInt {
    int number;
    explicit ExplicitFromInt(int const n) noexcept : number{n} {}
};

auto returnsExplicitFromInt() CO2_BEG(co2::Task<ExplicitFromInt>, ()) {
    CO2_RETURN(43);
}
CO2_END

auto returnsBoolFromUniquePtr(std::unique_ptr<int> const& pointer)
    CO2_BEG(co2::Task<bool>, (pointer)) {
    CO2_RETURN(pointer); // explicit operator bool
}
CO2_END

void returnValueDirectInitialisesTheResult() {
    CHECK(co2::syncWait(returnsVectorFromCount())->size() == 3U);
    CHECK(**co2::syncWait(returnsUniquePtrFromRawPointer()) == 41);
    CHECK(co2::syncWait(returnsDurationFromCount())->count() == 5);
    CHECK(co2::syncWait(returnsExplicitFromInt())->number == 43);
    auto const owned = std::unique_ptr<int>{new int{1}};
    CHECK(*co2::syncWait(returnsBoolFromUniquePtr(owned)));
    CHECK(not *co2::syncWait(returnsBoolFromUniquePtr(std::unique_ptr<int>{})));
}

// A4：coroutine_handle constexpr、关系运算符、Promise const 与 std::hash。
static_assert(co2::coroutine_handle<>{} == nullptr, "constexpr == nullptr");
static_assert(nullptr == co2::coroutine_handle<>{}, "constexpr nullptr ==");
static_assert(not(co2::coroutine_handle<>{} != nullptr), "constexpr != nullptr");
static_assert(not static_cast<bool>(co2::coroutine_handle<>{}), "constexpr operator bool");
static_assert(co2::coroutine_handle<>::from_address(nullptr).address() == nullptr,
              "constexpr from_address(nullptr)");
static_assert(co2::coroutine_handle<int>::from_address(nullptr) == nullptr,
              "constexpr typed from_address(nullptr)");
static_assert(not(co2::coroutine_handle<>{} < co2::coroutine_handle<>{}), "constexpr <");
static_assert(co2::coroutine_handle<>{} <= co2::coroutine_handle<>{}, "constexpr <=");
static_assert(not(co2::coroutine_handle<>{} > co2::coroutine_handle<>{}), "constexpr >");
static_assert(co2::coroutine_handle<>{} >= co2::coroutine_handle<>{}, "constexpr >=");
static_assert(not co2::suspend_always{}.await_ready(), "constexpr suspend_always");
static_assert(co2::suspend_never{}.await_ready(), "constexpr suspend_never");

struct ConstPromiseInspectable {
    struct promise_type {
        int marker{123};
        co2::stop_source stopSrc;
        ConstPromiseInspectable get_return_object() noexcept {
            return ConstPromiseInspectable{
                co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() const noexcept { return {}; }
        co2::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
        co2::stop_token get_stop_token() const noexcept { return stopSrc.get_token(); }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
    co2::coroutine_handle<promise_type> handle;
    explicit ConstPromiseInspectable(co2::coroutine_handle<promise_type> const h) noexcept
        : handle{h} {}
    ConstPromiseInspectable(ConstPromiseInspectable&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    ConstPromiseInspectable(ConstPromiseInspectable const&) = delete;
    ~ConstPromiseInspectable() {
        if (handle) handle.destroy();
    }
};

auto makesConstPromiseInspectable() CO2_BEG(ConstPromiseInspectable, ()) { CO2_RETURN(); }
CO2_END

// A5：elements_of 右值内置数组、CopyOnly 右值范围与同型 && 生成器接管。
struct CopyOnlySmallRange {
    int items[3];
    explicit CopyOnlySmallRange(int const a, int const b, int const c) noexcept
        : items{a, b, c} {}
    CopyOnlySmallRange(CopyOnlySmallRange const&) noexcept = default;
    CopyOnlySmallRange(CopyOnlySmallRange&&) = delete;
    int const* begin() const noexcept { return items; }
    int const* end() const noexcept { return items + 3; }
};

CopyOnlySmallRange const makeCopyOnlySmallRange() noexcept {
    CopyOnlySmallRange const range{10, 20, 30};
    return range;
}

auto yieldsFromRvalueArraysAndCopyOnlyRange()
    CO2_BEG(co2::Generator<int>, (), int localArr[3]{1, 2, 3};) {
    CO2_YIELD(co2::elements_of(std::move(localArr)));
    CO2_YIELD(co2::elements_of(makeCopyOnlySmallRange()));
}
CO2_END

auto yieldsMovedUniquePtrArray()
    CO2_BEG(co2::Generator<std::unique_ptr<int>&>, (),
            std::unique_ptr<int> ptrs[2];) {
    ptrs[0].reset(new int{7});
    ptrs[1].reset(new int{8});
    CO2_YIELD(co2::elements_of(std::move(ptrs)));
    CHECK(ptrs[0] == nullptr and ptrs[1] == nullptr);
}
CO2_END

// A6：CO2_AWAIT_SET 三元左值优先级与删除移动构造的上下文布尔 await_ready()。
struct CopyOnlyReadyFlag {
    bool ready;
    explicit CopyOnlyReadyFlag(bool const r) noexcept : ready{r} {}
    CopyOnlyReadyFlag(CopyOnlyReadyFlag const&) noexcept = default;
    CopyOnlyReadyFlag(CopyOnlyReadyFlag&&) = delete;
    explicit operator bool() const noexcept { return ready; }
};

struct ContextualBoolAwaiter {
    int val;
    CopyOnlyReadyFlag await_ready() const noexcept {
        CopyOnlyReadyFlag const flag{true};
        return flag;
    }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return val; }
};

#if CO2_CPLUSPLUS >= 201703L
struct ImmovableReadyFlag {
    bool ready;
    explicit ImmovableReadyFlag(bool const r) noexcept : ready{r} {}
    ImmovableReadyFlag(ImmovableReadyFlag&&) = delete;
    ImmovableReadyFlag(ImmovableReadyFlag const&) = delete;
    explicit operator bool() const noexcept { return ready; }
};

struct ImmovableFlagAwaiter {
    int val;
    ImmovableReadyFlag await_ready() const noexcept { return ImmovableReadyFlag{true}; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return val; }
};
#endif

auto awaitsTernaryTargetsAndContextualBool(bool pickFirst)
    CO2_BEG(co2::Task<int>, (pickFirst), int first{1}; int second{2};
            ContextualBoolAwaiter lval{15};
            co2::optional<co2::Result<int>> wrapped;) {
    CO2_AWAIT_SET(pickFirst ? first : second, ContextualBoolAwaiter{10});
    CO2_AWAIT_AS_SET(not pickFirst ? first : second, ContextualBoolAwaiter&, lval);
    CO2_AWAIT_SET(wrapped, co2::asResult(co2::unstoppable(lval)));
    CHECK(wrapped.has_value() and wrapped->hasValue());
    CO2_RETURN(first * 100 + second + wrapped->value());
}
CO2_END

void adversarialRoundThreeGuardsHold() {
    // A1：C++14 CopyOnly 自定义返回类型与 spawn / JoinHandle 等待。
    CHECK(returnsCopyOnlyBoxInC14().number == 39);
    {
        co2::ManualExecutor exec;
        auto joined = co2::spawn(exec, awaitsSpawnedCopyOnly(exec));
        exec.run();
        CHECK(joined.join() == 130);
    }

    // A3：CO2_RETURN 直接初始化结果。
    returnValueDirectInitialisesTheResult();

    // A2：whenAll 取值严格从左到右 + CopyOnly tuple。
    {
        auto all = co2::whenAll(makeTracedVoidTask(0), makeLoggedTask(10),
                                makeTracedVoidTask(2), makeLoggedTask(20),
                                makeTracedVoidTask(4));
        auto driver =
            [](decltype(all)& op) CO2_BEG(
                co2::Task<int>, (op),
                co2::detail::ResultStorage<
                    std::tuple<WhenAllLoggedValue, WhenAllLoggedValue>>
                    out;) {
                whenAllExtractTrace().clear();
                CO2_AWAIT_SET(out, op);
                CO2_RETURN(std::get<0>(out.get()).id + std::get<1>(out.get()).id);
            }
        CO2_END;
        auto const sum = co2::syncWait(driver(all));
        CHECK(sum == 30);
        // 两次移动构造进目标 tuple（再加赋值到 out），顺序严格先 10 后 20。
        CHECK(whenAllExtractTrace().size() >= 2U);
        CHECK(whenAllExtractTrace()[0] == 10 and whenAllExtractTrace()[1] == 20);
    }
#if CO2_HAS_EXCEPTIONS
    {
        // 两个非 void 子任务均正常产值（第 1 次移动进入 TaskPromise 不抛），在 whenAll::collect
        // 取值移动（第 2 次移动）时抛异常：GCC 与 Clang 都必须确定性地先取并抛出第 1 个（11）。
        int caughtId = 0;
        try {
            static_cast<void>(co2::syncWait(
                co2::whenAll(makeTracedVoidTask(0), makeLoggedTask(11, 1),
                             makeLoggedTask(22, 1))));
        } catch (int const id) {
            caughtId = id;
        }
        CHECK(caughtId == 11);
    }
#endif
    {
        // vector<Task<CopyOnly>> 不在这里：std::vector<CopyOnly> 不能 reserve / push_back，
        // 见 when_all_range_copy_only_compile_fail_test.cpp。
        auto const tupRes = co2::syncWait(
            co2::whenAll(copyOnlyTask(), makeIntValueTask(5), makeTracedVoidTask(0)));
        CHECK(tupRes.has_value());
        CHECK(std::get<0>(*tupRes).number == 65 and std::get<1>(*tupRes) == 5);

        auto const asResTup =
            co2::syncWait(co2::asResult(co2::whenAll(copyOnlyTask(), makeIntValueTask(7))));
        CHECK(asResTup.has_value() and asResTup->hasValue());
        CHECK(std::get<0>(asResTup->value()).number == 65 and
              std::get<1>(asResTup->value()) == 7);
    }

    // A4：Promise const 句柄、有序集合与哈希集合。
    {
        auto box1 = makesConstPromiseInspectable();
        auto box2 = makesConstPromiseInspectable();
        auto const& constPromise =
            static_cast<ConstPromiseInspectable::promise_type const&>(box1.handle.promise());
        auto const constHandle =
            co2::coroutine_handle<ConstPromiseInspectable::promise_type const>::from_promise(
                constPromise);
        CHECK(constHandle == box1.handle);
        CHECK(constHandle.address() == box1.handle.address());
        CHECK(&constHandle.promise() == &constPromise and constHandle.promise().marker == 123);
        box1.handle.promise().stopSrc.request_stop();
        CHECK(co2::detail::stopTokenOf(constHandle).stop_requested());
        CHECK(co2::detail::stopRequestedOf(constHandle));

        std::set<co2::coroutine_handle<>> ordered{box1.handle, box2.handle, nullptr};
        CHECK(ordered.size() == 3U and ordered.count(constHandle) == 1U);
        std::unordered_set<co2::coroutine_handle<>> hashed{box1.handle, box2.handle, nullptr};
        CHECK(hashed.size() == 3U and hashed.count(constHandle) == 1U);
    }

    // A5：elements_of 右值内置数组与 CopyOnly 右值范围。
    {
        std::vector<int> values;
        for (int const v : yieldsFromRvalueArraysAndCopyOnlyRange()) values.push_back(v);
        CHECK((values == std::vector<int>{1, 2, 3, 10, 20, 30}));

        int ptrSum = 0;
        for (auto& ptr : yieldsMovedUniquePtrArray()) ptrSum += *ptr;
        CHECK(ptrSum == 15);
    }

    // A6：CO2_AWAIT_SET 三元条件左值与不可移动上下文布尔 await_ready()。
    CHECK(co2::syncWait(awaitsTernaryTargetsAndContextualBool(true)) == 1030);
    CHECK(co2::syncWait(awaitsTernaryTargetsAndContextualBool(false)) == 1525);
#if CO2_CPLUSPLUS >= 201703L
    ImmovableFlagAwaiter immovableFlag{99};
    CHECK(co2::syncWait(immovableFlag) == 99);
    CHECK(co2::syncWait(co2::asResult(co2::unstoppable(immovableFlag)))->value() == 99);
#endif
}

// ===========================================================================
// 第四轮独立复审（#1–#11 与 A4 三路比较概念）全量回归护栏
// ===========================================================================
namespace audit_round4 {

// ---- #1：保存 elements_of 返回值跨分号后范围仍然存活 ----
int liveTrackedRanges = 0;

struct TrackedOwnedRange {
    int items[3]{10, 20, 30};
    TrackedOwnedRange() noexcept { ++liveTrackedRanges; }
    TrackedOwnedRange(TrackedOwnedRange&&) noexcept { ++liveTrackedRanges; }
    TrackedOwnedRange(TrackedOwnedRange const&) = delete;
    ~TrackedOwnedRange() { --liveTrackedRanges; }

    int const* begin() const noexcept { return items; }
    int const* end() const noexcept { return items + 3; }
};

int liveCopyOnlyRanges = 0;

struct TrackedCopyOnlyRange {
    int items[2]{40, 50};
    TrackedCopyOnlyRange() noexcept { ++liveCopyOnlyRanges; }
    TrackedCopyOnlyRange(TrackedCopyOnlyRange&&) = delete;
    TrackedCopyOnlyRange(TrackedCopyOnlyRange const&) noexcept { ++liveCopyOnlyRanges; }
    ~TrackedCopyOnlyRange() { --liveCopyOnlyRanges; }

    int const* begin() const noexcept { return items; }
    int const* end() const noexcept { return items + 2; }
};

template <class Wrapped>
auto consumeSavedElements(Wrapped items) CO2_BEG(co2::Generator<int>, (items)) {
    CO2_YIELD(std::move(items));
}
CO2_END

// ---- #2：左值 Task 等待期间转移宿主所有权 ----
auto movesOwnerDuringRun(co2::Task<int>& source, co2::Task<int>& dest)
    CO2_BEG(co2::Task<int>, (source, dest)) {
    dest = std::move(source);
    CO2_RETURN(42);
}
CO2_END

// ---- #3：runRamp 引用来源当场直接转换 vs 纯右值来源物化后构造（CopyOnly 来源类别与 unique_ptr -> CopyOnly） ----
struct CopyOnlyRampSource {
    int value{17};
    CopyOnlyRampSource() = default;
    CopyOnlyRampSource(CopyOnlyRampSource&&) = delete;
    CopyOnlyRampSource(CopyOnlyRampSource const&) = default;
};

struct RampCategoryTarget {
    int tag{};
    RampCategoryTarget(CopyOnlyRampSource&&) noexcept : tag{1} {}
    RampCategoryTarget(CopyOnlyRampSource const&) noexcept : tag{2} {}

    struct promise_type {
        CopyOnlyRampSource source{};
        CopyOnlyRampSource& get_return_object() noexcept { return source; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesRampCategoryTarget() CO2_BEG(RampCategoryTarget, ()) {
    CO2_RETURN();
}
CO2_END

struct RampRrefCategoryTarget {
    int tag{};
    RampRrefCategoryTarget(CopyOnlyRampSource&&) noexcept : tag{1} {}
    RampRrefCategoryTarget(CopyOnlyRampSource const&) noexcept : tag{2} {}

    struct promise_type {
        CopyOnlyRampSource source{};
        CopyOnlyRampSource&& get_return_object() noexcept { return std::move(source); }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesRampRrefCategoryTarget() CO2_BEG(RampRrefCategoryTarget, ()) {
    CO2_RETURN();
}
CO2_END

struct RampPrvalueCategoryTarget {
    int tag{};
    RampPrvalueCategoryTarget(CopyOnlyRampSource&&) noexcept : tag{1} {}
    RampPrvalueCategoryTarget(CopyOnlyRampSource const&) noexcept : tag{2} {}

    struct promise_type {
        CopyOnlyRampSource get_return_object() noexcept {
            CopyOnlyRampSource const src{};
            return src;
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesRampPrvalueCategoryTarget() CO2_BEG(RampPrvalueCategoryTarget, ()) {
    CO2_RETURN();
}
CO2_END

struct CopyOnlyFromUniquePtr {
    int value{};
    CopyOnlyFromUniquePtr(std::unique_ptr<int>&& ptr) noexcept : value{*ptr} {}
    CopyOnlyFromUniquePtr(CopyOnlyFromUniquePtr&&) = delete;
    CopyOnlyFromUniquePtr(CopyOnlyFromUniquePtr const&) = default;

    struct promise_type {
        std::unique_ptr<int> get_return_object() {
            return std::unique_ptr<int>(new int(7));
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesCopyOnlyFromUniquePtr() CO2_BEG(CopyOnlyFromUniquePtr, ()) {
    CO2_RETURN();
}
CO2_END

// ---- #4：分配失败返回对象的隐式转换语义 ----
struct FailureSource {};

struct CopyOnlyFailureReturn {
    int tag{};
    explicit CopyOnlyFailureReturn(FailureSource&&) noexcept : tag{1} {}
    CopyOnlyFailureReturn(FailureSource const&) noexcept : tag{2} {}
    CopyOnlyFailureReturn(CopyOnlyFailureReturn&&) = delete;
    CopyOnlyFailureReturn(CopyOnlyFailureReturn const&) = default;

    struct promise_type {
        static void* operator new(std::size_t) noexcept { return nullptr; }
        static void operator delete(void*) noexcept {}
        static FailureSource get_return_object_on_allocation_failure() noexcept {
            return FailureSource{};
        }
        FailureSource get_return_object() noexcept {
            return FailureSource{};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto failsAllocationWithCopyOnlyReturn() CO2_BEG(CopyOnlyFailureReturn, ()) {
    CO2_RETURN();
}
CO2_END

// ---- #5 & #6：TaskPromise::return_value 直接初始化的重载选择 + 同型 explicit 移动 ----
template <class Promise, class Arg, class = void>
struct CanCallTaskReturnValue : std::false_type {};

template <class Promise, class Arg>
struct CanCallTaskReturnValue<
    Promise, Arg,
    decltype(std::declval<Promise&>().return_value(std::declval<Arg>()))>
    : std::true_type {};


struct DualTaskSource {};

struct DualTaskTarget {
    int tag{};
    explicit DualTaskTarget(DualTaskSource&&) noexcept : tag{1} {}
    DualTaskTarget(DualTaskSource const&) noexcept : tag{2} {}
};

struct CopyOnlyDualTaskTarget {
    int tag{};
    explicit CopyOnlyDualTaskTarget(DualTaskSource&&) noexcept : tag{1} {}
    CopyOnlyDualTaskTarget(DualTaskSource const&) noexcept : tag{2} {}
    CopyOnlyDualTaskTarget(CopyOnlyDualTaskTarget&&) = delete;
    CopyOnlyDualTaskTarget(CopyOnlyDualTaskTarget const&) = default;
};

auto returnsDualTaskTarget() CO2_BEG(co2::Task<DualTaskTarget>, ()) {
    CO2_RETURN(DualTaskSource{});
}
CO2_END

auto returnsCopyOnlyDualTaskTarget() CO2_BEG(co2::Task<CopyOnlyDualTaskTarget>, ()) {
    CO2_RETURN(DualTaskSource{});
}
CO2_END

struct ExplicitMoveOnlyTaskResult {
    int number;
    explicit ExplicitMoveOnlyTaskResult(int v) noexcept : number{v} {}
    explicit ExplicitMoveOnlyTaskResult(ExplicitMoveOnlyTaskResult&& other) noexcept
        : number{other.number} {
        other.number = -1;
    }
    ExplicitMoveOnlyTaskResult(ExplicitMoveOnlyTaskResult const&) = delete;
};

static_assert(
    CanCallTaskReturnValue<co2::detail::TaskPromise<ExplicitMoveOnlyTaskResult>,
                           ExplicitMoveOnlyTaskResult>::value,
    "same-type explicit move-only must be accepted by TaskPromise::return_value");

#if CO2_CPLUSPLUS >= 201703L
auto returnsExplicitMoveOnlyTaskResult()
    CO2_BEG(co2::Task<ExplicitMoveOnlyTaskResult>, ()) {
    CO2_RETURN(ExplicitMoveOnlyTaskResult{55});
}
CO2_END

// ---- #7：whenAll(Task<CopyOnly>, Task<std::unique_ptr<int>>) ----
auto makesUniquePtr35() CO2_BEG(co2::Task<std::unique_ptr<int>>, ()) {
    CO2_RETURN(std::unique_ptr<int>(new int(35)));
}
CO2_END

auto setsTrailingVoidFlag(int& flag) CO2_BEG(co2::Task<void>, (flag)) {
    flag = 1;
    CO2_RETURN();
}
CO2_END

auto discardsMixedCopyAndMoveTuple(int& voidRan)
    CO2_BEG(co2::Task<void>, (voidRan)) {
    CO2_AWAIT(co2::whenAll(copyOnlyTask(), makesUniquePtr35()));
    CO2_AWAIT(co2::whenAll(copyOnlyTask(), makesUniquePtr35(),
                           setsTrailingVoidFlag(voidRan)));
    CO2_RETURN();
}
CO2_END

void checksMixedCopyAndMoveTupleWithTrailingVoid() {
    int voidRan = 0;
    auto awaiter = co2::whenAll(copyOnlyTask(), makesUniquePtr35(),
                                setsTrailingVoidFlag(voidRan));
    co2::detail::SyncWaitState state;
    co2::detail::SyncWaitCompletion completion{state};
    if (not awaiter.await_ready()) {
        if (awaiter.await_suspend(completion.handle())) state.wait();
    }
    auto const tup = awaiter.await_resume();
    CHECK(std::get<0>(tup).number == 65);
    CHECK(*std::get<1>(tup) == 35);
    CHECK(voidRan == 1);
}
#endif

// ---- #8：C++17+ 空 const optional::value_or 纯右值直返不触发抛异常拷贝 ----
#if CO2_CPLUSPLUS >= 201703L && CO2_HAS_EXCEPTIONS
struct ThrowingCopyOnlyFallback {
    int value;
    explicit ThrowingCopyOnlyFallback(int v) noexcept : value{v} {}
    ThrowingCopyOnlyFallback(ThrowingCopyOnlyFallback&&) = delete;
    ThrowingCopyOnlyFallback(ThrowingCopyOnlyFallback const&) { throw 88; }
};
#endif

// ---- #9：const Range 右值在 elements_of(std::move(r)) 中保留 const 迭代 ----
struct DualConstQualRange {
    int mutElem[1]{1};
    int constElem[1]{2};
    DualConstQualRange() = default;
    DualConstQualRange(DualConstQualRange&&) = default;
    DualConstQualRange(DualConstQualRange const&) = default;

    int* begin() noexcept { return mutElem; }
    int* end() noexcept { return mutElem + 1; }
    int const* begin() const noexcept { return constElem; }
    int const* end() const noexcept { return constElem + 1; }
};

struct DualConstQualCopyOnlyRange {
    int mutElem[1]{1};
    int constElem[1]{2};
    DualConstQualCopyOnlyRange() = default;
    DualConstQualCopyOnlyRange(DualConstQualCopyOnlyRange&&) = delete;
    DualConstQualCopyOnlyRange(DualConstQualCopyOnlyRange const&) = default;

    int* begin() noexcept { return mutElem; }
    int* end() noexcept { return mutElem + 1; }
    int const* begin() const noexcept { return constElem; }
    int const* end() const noexcept { return constElem + 1; }
};

auto yieldsMovedConstRange()
    CO2_BEG(co2::Generator<int>, (), DualConstQualRange const constRange{};
            DualConstQualRange mutRange{};
            DualConstQualCopyOnlyRange const constCopyOnly{};
            DualConstQualCopyOnlyRange mutCopyOnly{};) {
    CO2_YIELD(co2::elements_of(std::move(constRange)));
    CO2_YIELD(co2::elements_of(std::move(mutRange)));
    CO2_YIELD(co2::elements_of(std::move(constCopyOnly)));
    CO2_YIELD(co2::elements_of(std::move(mutCopyOnly)));
}
CO2_END

// ---- #10：前置声明不完整类型左值借用配合 ADL begin/end ----
struct IncompleteAdlRange;
int const* begin(IncompleteAdlRange&) noexcept;
int const* end(IncompleteAdlRange&) noexcept;

auto yieldsFromIncompleteLvalueRange(IncompleteAdlRange& range)
    CO2_BEG(co2::Generator<int>, (range)) {
    CO2_YIELD(co2::elements_of(range));
}
CO2_END

struct IncompleteAdlRange {
    int items[2]{9, 10};
};

int const* begin(IncompleteAdlRange& range) noexcept { return range.items; }
int const* end(IncompleteAdlRange& range) noexcept { return range.items + 2; }

// ---- #11 & A4：{0} 初始化无二义性与 C++20 std::three_way_comparable ----
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wzero-as-null-pointer-constant"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
#endif
constexpr co2::coroutine_handle<> zeroVoidHandle{0};
constexpr co2::coroutine_handle<ConstPromiseInspectable::promise_type> zeroTypedHandle{0};
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
static_assert(not zeroVoidHandle, "coroutine_handle<>{0} must resolve to nullptr_t");
static_assert(not zeroTypedHandle,
              "coroutine_handle<Promise>{0} must resolve to nullptr_t");

#if CO2_CPLUSPLUS >= 202002L && defined(__cpp_lib_three_way_comparison) && \
    __cpp_lib_three_way_comparison >= 201907L
static_assert(std::three_way_comparable<co2::coroutine_handle<>>,
              "coroutine_handle<> must satisfy std::three_way_comparable in C++20");
static_assert(
    std::three_way_comparable<
        co2::coroutine_handle<ConstPromiseInspectable::promise_type>>,
    "coroutine_handle<Promise> must satisfy std::three_way_comparable in C++20");
#endif

void independentAuditRoundFourGuardsHold() {
    // #1：跨分号持有右值范围
    CHECK(liveTrackedRanges == 0);
    {
        auto items = co2::elements_of(TrackedOwnedRange{});
        CHECK(liveTrackedRanges == 1);
        std::vector<int> out;
        for (int const v : consumeSavedElements(std::move(items))) out.push_back(v);
        CHECK((out == std::vector<int>{10, 20, 30}));
    }
    CHECK(liveTrackedRanges == 0);

    CHECK(liveCopyOnlyRanges == 0);
    {
        auto items = co2::elements_of(TrackedCopyOnlyRange{});
        CHECK(liveCopyOnlyRanges >= 1);
        std::vector<int> out;
        for (int const v : consumeSavedElements(items)) out.push_back(v);
        CHECK((out == std::vector<int>{40, 50}));
    }
    CHECK(liveCopyOnlyRanges == 0);

    {
        using PairArray = int[2];
        auto arrItems = co2::elements_of(PairArray{7, 8});
        std::vector<int> out;
        for (int const v : consumeSavedElements(std::move(arrItems))) out.push_back(v);
        CHECK((out == std::vector<int>{7, 8}));
    }

    // #2：左值 Task 等待期间移动宿主所有权
    {
        co2::Task<int> source;
        co2::Task<int> dest;
        source = movesOwnerDuringRun(source, dest);
        auto const outcome = co2::syncWait(co2::asResult(source));
        CHECK(outcome.has_value() and outcome->hasValue() and outcome->value() == 42);
        CHECK(not static_cast<bool>(source));
        CHECK(static_cast<bool>(dest));
    }

    // #3：runRamp 引用来源当场直接转换 vs 纯右值来源物化后构造
    CHECK(makesRampCategoryTarget().tag == 2);
    CHECK(makesRampRrefCategoryTarget().tag == 1);
    CHECK(makesRampPrvalueCategoryTarget().tag == 1);
    CHECK(makesCopyOnlyFromUniquePtr().value == 7);

    // #4：分配失败返回对象保持隐式转换语义
    CHECK(CopyOnlyFailureReturn{FailureSource{}}.tag == 1);
    CHECK(failsAllocationWithCopyOnlyReturn().tag == 2);

    // #5：直接初始化时 explicit 构造函数参与重载决议，右值来源选中 explicit 的那个
    // （std::execution::task 的 result.emplace 也是这样选）。
    CHECK(co2::syncWait(returnsDualTaskTarget())->tag == 1);
    CHECK(co2::syncWait(returnsCopyOnlyDualTaskTarget())->tag == 1);

#if CO2_CPLUSPLUS >= 201703L
    // #6：同型 explicit 移动类型端到端返回
    {
        auto const explicitRes = co2::syncWait(returnsExplicitMoveOnlyTaskResult());
        CHECK(explicitRes.has_value() and explicitRes->number == 55);
    }

    // #7：混合 CopyOnly 与 MoveOnly 元素的 tuple
    {
        int trailingRan = 0;
        CHECK(co2::syncWait(discardsMixedCopyAndMoveTuple(trailingRan)).has_value());
        CHECK(trailingRan == 1);
        checksMixedCopyAndMoveTupleWithTrailingVoid();
    }
#endif

#if CO2_CPLUSPLUS >= 201703L && CO2_HAS_EXCEPTIONS
    // #8：空 const optional::value_or 纯右值直返不调用会抛异常的拷贝构造
    {
        co2::optional<ThrowingCopyOnlyFallback> const emptyOpt{};
        auto const got = emptyOpt.value_or(42);
        CHECK(got.value == 42);
    }
#endif

    // #9：const Range 右值保留 const 迭代
    {
        std::vector<int> out;
        for (int const v : yieldsMovedConstRange()) out.push_back(v);
        CHECK((out == std::vector<int>{2, 1, 2, 1}));
    }

    // #10：前置声明不完整左值范围
    {
        IncompleteAdlRange incomplete{};
        std::vector<int> out;
        for (int const v : yieldsFromIncompleteLvalueRange(incomplete)) out.push_back(v);
        CHECK((out == std::vector<int>{9, 10}));
    }
}

} // namespace audit_round4

// ===========================================================================
// 第五轮（针对第四轮独立复核 8 项 P2 与补充边界）定向回归护栏
// ===========================================================================
namespace audit_round5 {

// ---- 1：花括号列表返回聚合、标量 bool 按直接初始化 ----
struct PositionAggregate {
    int x;
    int y;
};

auto returnsExplicitBracedPosition() CO2_BEG(co2::Task<PositionAggregate>, ()) {
    CO2_RETURN({11, 22});
}
CO2_END

struct ExplicitBoolImplicitZero {
    explicit operator bool() const noexcept { return true; }
    operator int() const noexcept { return 0; }
};

auto returnsDirectlyConvertedBool() CO2_BEG(co2::Task<bool>, ()) {
    CO2_RETURN(ExplicitBoolImplicitZero{});
}
CO2_END

// ---- 2：同型 std::tuple<CopyOnly, int> 返回 ----
using CopyOnlyIntTuple = std::tuple<CopyOnlyValue, int>;

auto returnsSameTypeCopyOnlyTuple() CO2_BEG(co2::Task<CopyOnlyIntTuple>, ()) {
    CO2_RETURN(CopyOnlyIntTuple{CopyOnlyValue{31}, 10});
}
CO2_END

// ---- 3 & 行 35：getter 返回 std::tuple<CopyOnly>&& / 值快照，及 C++14 移动跳数不增加 ----
struct FromCopyOnlyTupleRvalue {
    int value{};
    FromCopyOnlyTupleRvalue(std::tuple<CopyOnlyValue> const& tup) noexcept
        : value{std::get<0>(tup).number} {}

    struct promise_type {
        std::tuple<CopyOnlyValue> stored{CopyOnlyValue{12}};
        std::tuple<CopyOnlyValue>&& get_return_object() noexcept {
            return std::move(stored);
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesFromCopyOnlyTupleRvalue() CO2_BEG(FromCopyOnlyTupleRvalue, ()) {
    CO2_RETURN();
}
CO2_END

struct FromCopyOnlyTupleValue {
    int value{};
    FromCopyOnlyTupleValue(std::tuple<CopyOnlyValue> const& tup) noexcept
        : value{std::get<0>(tup).number} {}

    struct promise_type {
        std::tuple<CopyOnlyValue> stored{CopyOnlyValue{12}};
        std::tuple<CopyOnlyValue> const get_return_object() noexcept {
            return stored;
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesFromCopyOnlyTupleValue() CO2_BEG(FromCopyOnlyTupleValue, ()) {
    CO2_RETURN();
}
CO2_END

int rampMoveCount = 0;

struct RampMoveCounter {
    int value{9};
    RampMoveCounter() noexcept = default;
    RampMoveCounter(RampMoveCounter&& other) noexcept : value{other.value} {
        ++rampMoveCount;
    }
    RampMoveCounter(RampMoveCounter const&) = delete;

    struct promise_type {
        RampMoveCounter get_return_object() noexcept { return RampMoveCounter{}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto countsRampMoves() CO2_BEG(RampMoveCounter, ()) {
    CO2_RETURN();
}
CO2_END

// ---- 4：C++14 异型左值失败对象 S& -> CopyOnly R ----
struct FailureHeteroLvalueSource {
    int tag{2};
};

FailureHeteroLvalueSource globalFailureLvalueSource{};

struct CopyOnlyFromLvalueFailure {
    int value{};
    CopyOnlyFromLvalueFailure(FailureHeteroLvalueSource const& src) noexcept
        : value{src.tag} {}
    CopyOnlyFromLvalueFailure(CopyOnlyFromLvalueFailure&&) = delete;
    CopyOnlyFromLvalueFailure(CopyOnlyFromLvalueFailure const&) = default;

    struct promise_type {
        static void* operator new(std::size_t) noexcept { return nullptr; }
        static void operator delete(void*) noexcept {}
        static FailureHeteroLvalueSource&
        get_return_object_on_allocation_failure() noexcept {
            return globalFailureLvalueSource;
        }
        FailureHeteroLvalueSource& get_return_object() noexcept {
            return globalFailureLvalueSource;
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto failsWithHeteroLvalueSource() CO2_BEG(CopyOnlyFromLvalueFailure, ()) {
    CO2_RETURN();
}
CO2_END

// ---- 5：公开根 syncWait(whenAll(...)) 支持混合 tuple 及删除 C(C const&&) 的 CopyOnly ----
struct StrictCopyOnly {
    int number;
    explicit StrictCopyOnly(int v) noexcept : number{v} {}
    StrictCopyOnly(StrictCopyOnly const& other) noexcept : number{other.number} {}
    StrictCopyOnly(StrictCopyOnly&&) = delete;
    StrictCopyOnly(StrictCopyOnly const&&) = delete;
};

#if CO2_CPLUSPLUS >= 201703L
auto makesStrictCopyOnlyTask() CO2_BEG(co2::Task<StrictCopyOnly>, ()) {
    CO2_RETURN(StrictCopyOnly{65});
}
CO2_END
#endif

// ---- 7：elements_of(std::move(constRange)) 复制不移动 ----
int constRangeMoves = 0;

struct CopySafeMoveTrackedRange {
    int item[1]{42};
    CopySafeMoveTrackedRange() noexcept = default;
    CopySafeMoveTrackedRange(CopySafeMoveTrackedRange const&) noexcept = default;
    CopySafeMoveTrackedRange(CopySafeMoveTrackedRange&&) {
        ++constRangeMoves;
#if CO2_HAS_EXCEPTIONS
        throw 99;
#endif
    }

    int const* begin() const noexcept { return item; }
    int const* end() const noexcept { return item + 1; }
};

auto yieldsFromConstThrowOnMoveRange()
    CO2_BEG(co2::Generator<int>, (), CopySafeMoveTrackedRange const constRange{};) {
    CO2_YIELD(co2::elements_of(std::move(constRange)));
}
CO2_END

void independentAuditRoundFiveGuardsHold() {
    // 1：花括号列表可用；标量 bool 按直接初始化选中 explicit operator bool，结果 true
    // （复制初始化只看得到 operator int，结果会是 false）。
    {
        auto const pos = co2::syncWait(returnsExplicitBracedPosition());
        CHECK(pos.has_value() and pos->x == 11 and pos->y == 22);
        bool const copyInitialised = ExplicitBoolImplicitZero{};
        bool const directInitialised(ExplicitBoolImplicitZero{});
        CHECK(not copyInitialised and directInitialised);
        auto const taskBool = co2::syncWait(returnsDirectlyConvertedBool());
        CHECK(taskBool.has_value() and *taskBool == true);
    }

    // 2 & 行 37：同型 CopyOnly tuple 返回与 optional::value_or 右值回退
    {
        auto const tup = co2::syncWait(returnsSameTypeCopyOnlyTuple());
        CHECK(tup.has_value());
        CHECK(std::get<0>(*tup).number + std::get<1>(*tup) == 41);

        co2::optional<CopyOnlyIntTuple> emptyOpt;
        CopyOnlyIntTuple fallback{CopyOnlyValue{19}, 23};
        auto const& resolvedRef = emptyOpt.value_or(std::move(fallback));
        CHECK(std::get<0>(resolvedRef).number + std::get<1>(resolvedRef) == 42);
#if CO2_CPLUSPLUS >= 201703L
        CopyOnlyIntTuple fallback17{CopyOnlyValue{19}, 23};
        auto const resolvedVal = emptyOpt.value_or(std::move(fallback17));
        CHECK(std::get<0>(resolvedVal).number + std::get<1>(resolvedVal) == 42);
#endif
    }

    // 3 & 行 35：tuple<CopyOnly> getter 快照与 C++14 -fno-elide-constructors 移动跳数
    CHECK(makesFromCopyOnlyTupleRvalue().value == 12);
    CHECK(makesFromCopyOnlyTupleValue().value == 12);
    rampMoveCount = 0;
    CHECK(countsRampMoves().value == 9);
    CHECK(rampMoveCount <= 8); // runRamp 内部仅 5 次（优于基线 6 次、R3 的 7 次与 R4 的 9 次）

    // 4：异型左值失败对象 S& -> CopyOnly R
    CHECK(failsWithHeteroLvalueSource().value == 2);

#if CO2_CPLUSPLUS >= 201703L
    // 5：公开同步根 syncWait(whenAll(...)) 支持混合 CopyOnly / StrictCopyOnly + unique_ptr
    {
        auto const mixed = co2::syncWait(
            co2::whenAll(copyOnlyTask(), audit_round4::makesUniquePtr35()));
        CHECK(mixed.has_value());
        CHECK(std::get<0>(*mixed).number == 65 and *std::get<1>(*mixed) == 35);

        int voidRan = 0;
        auto const strictMixed = co2::syncWait(
            co2::whenAll(makesStrictCopyOnlyTask(), audit_round4::makesUniquePtr35(),
                         audit_round4::setsTrailingVoidFlag(voidRan)));
        CHECK(strictMixed.has_value() and voidRan == 1);
        CHECK(std::get<0>(*strictMixed).number == 65 and
              *std::get<1>(*strictMixed) == 35);
    }
#endif

    // 7：elements_of(std::move(constRange)) 零次移动
    {
        constRangeMoves = 0;
        std::vector<int> out;
        for (int const v : yieldsFromConstThrowOnMoveRange()) out.push_back(v);
        CHECK((out == std::vector<int>{42}));
        CHECK(constRangeMoves == 0);
    }
}

} // namespace audit_round5

// ============================================================================
// 第五轮修复独立复核（第六轮修复）回归护栏
// ============================================================================
namespace audit_round6 {

#if CO2_CPLUSPLUS >= 201703L
thread_local int workerResumeTlsTag = 0;
int liveImmovables = 0;
int immovableConstructedCount = 0;

struct ImmovableSyncResult {
    int value;
    bool frameActiveAtResume;
    bool stopPossibleAtResume;
    int tlsAtResume;

    explicit ImmovableSyncResult(int v, bool active, bool stopPossible, int tls) noexcept
        : value{v},
          frameActiveAtResume{active},
          stopPossibleAtResume{stopPossible},
          tlsAtResume{tls} {
        ++liveImmovables;
        ++immovableConstructedCount;
    }
    ImmovableSyncResult(ImmovableSyncResult const&) = delete;
    ImmovableSyncResult(ImmovableSyncResult&&) = delete;
    ImmovableSyncResult& operator=(ImmovableSyncResult const&) = delete;
    ImmovableSyncResult& operator=(ImmovableSyncResult&&) = delete;
    ~ImmovableSyncResult() { --liveImmovables; }
};

struct ImmovableFalseSuspendAwaiter {
    co2::coroutine_handle<co2::detail::TaskPromise<void>> saved{};

    bool await_ready() const noexcept { return false; }

    bool await_suspend(
        co2::coroutine_handle<co2::detail::TaskPromise<void>> const h) noexcept {
        saved = h;
        return false;
    }

    ImmovableSyncResult await_resume() const noexcept {
        return ImmovableSyncResult{
            51, static_cast<bool>(saved) && not saved.done(),
            saved.promise().get_stop_token().stop_possible(), workerResumeTlsTag};
    }
};

struct ImmovableWorkerResumeAwaiter {
    co2::coroutine_handle<co2::detail::TaskPromise<void>> saved{};
    std::thread* workerSlot{};

    bool await_ready() const noexcept { return false; }

    void await_suspend(
        co2::coroutine_handle<co2::detail::TaskPromise<void>> const h) {
        saved = h;
        auto* const slot = workerSlot;
        *slot = std::thread{[h] {
            workerResumeTlsTag = 17;
            h.resume();
        }};
    }

    ImmovableSyncResult await_resume() const noexcept {
        return ImmovableSyncResult{
            52, static_cast<bool>(saved) && not saved.done(),
            saved.promise().get_stop_token().stop_possible(), workerResumeTlsTag};
    }
};

struct ImmovableOutcomeAwaiter {
    co2::Completion outcome;
    int* resumeCalls{};

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}

    co2::Completion await_completion() noexcept { return std::move(outcome); }

    ImmovableSyncResult await_resume() const noexcept {
        ++*resumeCalls;
        return ImmovableSyncResult{-1, false, false, 0};
    }
};

#if CO2_HAS_EXCEPTIONS
struct ImmovableResumeThrowAwaiter {
    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) const noexcept { return false; }
    ImmovableSyncResult await_resume() const { throw 91; }
};
#endif

struct BareImmovableLvalueAwaiter {
    int payload;
    int resumes{};

    explicit BareImmovableLvalueAwaiter(int p) noexcept : payload{p} {}
    BareImmovableLvalueAwaiter(BareImmovableLvalueAwaiter const&) = delete;
    BareImmovableLvalueAwaiter(BareImmovableLvalueAwaiter&&) = delete;

    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) const noexcept { return false; }

    ImmovableSyncResult await_resume() noexcept {
        ++resumes;
        return ImmovableSyncResult{payload, true, false, workerResumeTlsTag};
    }
};
#endif

// ---- P2 #2 & 行 37：同型 runRamp 保留 explicit R(R&&) 优先于隐式 R(R const&) + 异型跳数 ----
int explicitRampMoves = 0;
int implicitRampCopies = 0;

struct ExplicitMoveImplicitCopyRamp {
    int tag{};
    ExplicitMoveImplicitCopyRamp() noexcept : tag{0} {}
    explicit ExplicitMoveImplicitCopyRamp(ExplicitMoveImplicitCopyRamp&&) noexcept
        : tag{1} {
        ++explicitRampMoves;
    }
    ExplicitMoveImplicitCopyRamp(ExplicitMoveImplicitCopyRamp const&) noexcept
        : tag{2} {
        ++implicitRampCopies;
    }

    struct promise_type;
};

struct ExplicitMoveImplicitCopyRamp::promise_type {
    ExplicitMoveImplicitCopyRamp stored{};
    ExplicitMoveImplicitCopyRamp&& get_return_object() noexcept {
        return std::move(stored);
    }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

auto makesExplicitMoveImplicitCopyRamp() CO2_BEG(ExplicitMoveImplicitCopyRamp, ()) {
    CO2_RETURN();
}
CO2_END

int heteroIntRampMoves = 0;

struct HeteroIntRampMoveCounter {
    int value{};
    explicit HeteroIntRampMoveCounter(int v) noexcept : value{v} {}
    HeteroIntRampMoveCounter(HeteroIntRampMoveCounter&& other) noexcept
        : value{other.value} {
        ++heteroIntRampMoves;
    }
    HeteroIntRampMoveCounter(HeteroIntRampMoveCounter const&) = delete;

    struct promise_type {
        int get_return_object() noexcept { return 14; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto countsHeteroIntRampMoves() CO2_BEG(HeteroIntRampMoveCounter, ()) {
    CO2_RETURN();
}
CO2_END

// ---- P2 #3：C++14 失败对象 Derived& -> CopyOnly Base 保留可变复制 ----
struct DerivedFailureBase;
struct DerivedFailureChild;

struct DerivedFailureBase {
    int firstTag{};
    int lastTag{};
    explicit DerivedFailureBase(int init) noexcept : firstTag{init}, lastTag{init} {}
    DerivedFailureBase(DerivedFailureBase& other) noexcept
        : firstTag{other.firstTag == 0 ? 1 : other.firstTag}, lastTag{1} {}
    DerivedFailureBase(DerivedFailureBase const& other) noexcept
        : firstTag{other.firstTag == 0 ? 2 : other.firstTag}, lastTag{2} {}
    DerivedFailureBase(DerivedFailureBase&&) = delete;

    struct promise_type;
};

struct DerivedFailureChild : DerivedFailureBase {
    DerivedFailureChild() noexcept : DerivedFailureBase{0} {}
};

DerivedFailureChild globalDerivedFailureChild{};

struct DerivedFailureBase::promise_type {
    static void* operator new(std::size_t) noexcept { return nullptr; }
    static void operator delete(void*) noexcept {}
    static DerivedFailureChild& get_return_object_on_allocation_failure() noexcept {
        return globalDerivedFailureChild;
    }
    DerivedFailureChild& get_return_object() noexcept {
        return globalDerivedFailureChild;
    }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

auto failsWithDerivedMutableLvalue() CO2_BEG(DerivedFailureBase, ()) {
    CO2_RETURN();
}
CO2_END

// ---- P2 #4：可隐式构造的联合体结果经公开 Task<U> + syncWait 返回 ----
#if CO2_CPLUSPLUS >= 201703L
struct UnionSource {
    int value{42};
};

union ImplicitUnionResult {
    int number;
    ImplicitUnionResult(UnionSource const& src) noexcept : number{src.value} {}
    explicit ImplicitUnionResult(ImplicitUnionResult&& other) noexcept
        : number{other.number} {}
    ImplicitUnionResult(ImplicitUnionResult const&) = delete;
};

auto returnsImplicitUnionResult() CO2_BEG(co2::Task<ImplicitUnionResult>, ()) {
    CO2_RETURN(UnionSource{});
}
CO2_END
#endif

// ---- P2 #6：StrictCopyOnly 在 whenAll 取值复制时的副作用 / 异常顺序严格从左到右 ----
#if CO2_HAS_EXCEPTIONS
struct ArmedStrictCopyOnly {
    int code;
    int copiesLeft;
    explicit ArmedStrictCopyOnly(int c, int left) noexcept
        : code{c}, copiesLeft{left} {}
    ArmedStrictCopyOnly(ArmedStrictCopyOnly const& other)
        : code{other.code}, copiesLeft{other.copiesLeft - 1} {
        if (other.copiesLeft <= 0) throw other.code;
    }
    ArmedStrictCopyOnly(ArmedStrictCopyOnly&&) = delete;
    ArmedStrictCopyOnly(ArmedStrictCopyOnly const&&) = delete;
};

auto makesArmedStrictCopyOnly(int code)
    CO2_BEG(co2::Task<ArmedStrictCopyOnly>, (code),
            ArmedStrictCopyOnly local{0, 1};) {
    local.code = code;
    local.copiesLeft = 1; // 允许 CO2_RETURN 存入 TaskPromise 那一次复制，在 whenAll 取值复制时抛出
    CO2_RETURN(local);
}
CO2_END

auto awaitsTwoArmedStrictCopyOnly() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::whenAll(makesArmedStrictCopyOnly(1), makesArmedStrictCopyOnly(2)));
    CO2_RETURN(0);
}
CO2_END
#endif

// ---- P2 #8：C++14 optional<CopyOnly>::value_or 保持公开返回类型 T 与非 const 右值重载 ----
struct CopyOnlyChoose {
    int base{};
    CopyOnlyChoose(int v) noexcept : base{v} {}
    CopyOnlyChoose(CopyOnlyChoose const&) noexcept = default;
    CopyOnlyChoose(CopyOnlyChoose&&) = delete;

    int choose() && noexcept { return base + 1; }
    int choose() const&& noexcept { return base + 2; }
};

struct CopyOnlyMutRvalueOnly {
    int base{};
    CopyOnlyMutRvalueOnly(int v) noexcept : base{v} {}
    CopyOnlyMutRvalueOnly(CopyOnlyMutRvalueOnly const&) noexcept = default;
    CopyOnlyMutRvalueOnly(CopyOnlyMutRvalueOnly&&) = delete;

    int pick() && noexcept { return base + 5; }
};

static_assert(
    std::is_same<decltype(std::declval<co2::optional<CopyOnlyChoose> const&>().value_or(
                     40)),
                 CopyOnlyChoose>::value,
    "const& value_or must return T (not const T)");
static_assert(
    std::is_same<decltype(std::declval<co2::optional<CopyOnlyChoose>&&>().value_or(40)),
                 CopyOnlyChoose>::value,
    "&& value_or must return T (not const T)");

// ---- 行 36：内置 const 右值数组零移动 + 仅提供 R(R const&&) 的 const 右值范围 ----
int constArrayElemMoves = 0;

struct CopySafeMoveThrowsElem {
    int number{21};
    CopySafeMoveThrowsElem() noexcept = default;
    CopySafeMoveThrowsElem(CopySafeMoveThrowsElem const&) noexcept = default;
    CopySafeMoveThrowsElem(CopySafeMoveThrowsElem&&) {
        ++constArrayElemMoves;
#if CO2_HAS_EXCEPTIONS
        throw 77;
#endif
    }
};

auto yieldsFromConstBuiltInArray()
    CO2_BEG(co2::Generator<CopySafeMoveThrowsElem const&>, (),
            CopySafeMoveThrowsElem const arr1[2]{};
            CopySafeMoveThrowsElem const arr2[1]{};
            decltype(co2::elements_of(std::move(arr2))) saved{
                co2::elements_of(std::move(arr2))};) {
    CO2_YIELD(co2::elements_of(std::move(arr1)));
    CO2_YIELD(std::move(saved));
}
CO2_END

struct ConstRvalueMoveOnlyRange {
    int item[1]{13};
    ConstRvalueMoveOnlyRange() noexcept = default;
    ConstRvalueMoveOnlyRange(ConstRvalueMoveOnlyRange const&& other) noexcept
        : item{other.item[0]} {}
    ConstRvalueMoveOnlyRange(ConstRvalueMoveOnlyRange&&) = delete;
    ConstRvalueMoveOnlyRange(ConstRvalueMoveOnlyRange const&) = delete;

    int const* begin() const noexcept { return item; }
    int const* end() const noexcept { return item + 1; }
};

auto yieldsFromConstRvalueMoveOnlyRange()
    CO2_BEG(co2::Generator<int>, (), ConstRvalueMoveOnlyRange const range{};) {
    CO2_YIELD(co2::elements_of(std::move(range)));
}
CO2_END

void independentAuditRoundSixGuardsHold() {
#if CO2_CPLUSPLUS >= 201703L
    // P1：不可移动结果在驱动协程恢复点原地构造（帧存活、工作线程 TLS、停止与错误不取值）
    {
        workerResumeTlsTag = 0;
        co2::stop_source stopSrc;
        auto const inlineRes =
            co2::syncWait(ImmovableFalseSuspendAwaiter{}, stopSrc.get_token());
        CHECK(inlineRes.has_value());
        CHECK(inlineRes->value == 51);
        CHECK(inlineRes->frameActiveAtResume);
        CHECK(inlineRes->stopPossibleAtResume);
        CHECK(inlineRes->tlsAtResume == 0);

        std::thread worker;
        co2::stop_source workerStopSrc;
        auto const threadRes = co2::syncWait(
            ImmovableWorkerResumeAwaiter{{}, &worker}, workerStopSrc.get_token());
        if (worker.joinable()) worker.join();
        CHECK(threadRes.has_value());
        CHECK(threadRes->value == 52);
        CHECK(threadRes->frameActiveAtResume);
        CHECK(threadRes->stopPossibleAtResume);
        CHECK(threadRes->tlsAtResume == 17);

        int stoppedResumes = 0;
        auto const stoppedRes = co2::syncWait(
            ImmovableOutcomeAwaiter{co2::Completion::stopped(), &stoppedResumes});
        CHECK(not stoppedRes.has_value());
        CHECK(stoppedResumes == 0);

#if CO2_HAS_EXCEPTIONS
        int errorResumes = 0;
        int caughtCode = 0;
        try {
            static_cast<void>(co2::syncWait(ImmovableOutcomeAwaiter{
                co2::Completion::error(co2::Error{std::make_exception_ptr(61)}),
                &errorResumes}));
        } catch (int const code) {
            caughtCode = code;
        }
        CHECK(caughtCode == 61 and errorResumes == 0);

        liveImmovables = 0;
        immovableConstructedCount = 0;
        int resumeThrowCode = 0;
        try {
            static_cast<void>(co2::syncWait(ImmovableResumeThrowAwaiter{}));
        } catch (int const code) {
            resumeThrowCode = code;
        }
        CHECK(resumeThrowCode == 91);
        CHECK(immovableConstructedCount == 0);
        CHECK(liveImmovables == 0);
#endif
    }

    // P2 #1：具名左值混合 whenAll + 返回不可移动值的裸左值 awaiter
    {
        auto namedAll = co2::whenAll(copyOnlyTask(), audit_round4::makesUniquePtr35());
        auto const namedRes = co2::syncWait(namedAll);
        CHECK(namedRes.has_value());
        CHECK(std::get<0>(*namedRes).number == 65 and *std::get<1>(*namedRes) == 35);

        workerResumeTlsTag = 5;
        BareImmovableLvalueAwaiter bareLvalue{73};
        auto const bareRes = co2::syncWait(bareLvalue);
        CHECK(bareRes.has_value() and bareRes->value == 73);
        CHECK(bareRes->tlsAtResume == 5 and bareLvalue.resumes == 1);
        workerResumeTlsTag = 0;
    }

    // P2 #4：可隐式构造联合体经 Task<U> + syncWait 返回 42
    {
        auto const u = co2::syncWait(returnsImplicitUnionResult());
        CHECK(u.has_value() and u->number == 42);
    }
#endif

    // P2 #2 & 行 37：同型显式移动优先于隐式复制 + 异型 int->R 跳数 <= 5
    {
        explicitRampMoves = 0;
        implicitRampCopies = 0;
        auto const res = makesExplicitMoveImplicitCopyRamp();
        CHECK(explicitRampMoves >= 1);
#if CO2_CPLUSPLUS >= 201703L
        CHECK(implicitRampCopies == 0 and res.tag == 1);
#else
        CHECK(res.tag == 1 or res.tag == 2);
#endif

        heteroIntRampMoves = 0;
        CHECK(countsHeteroIntRampMoves().value == 14);
        CHECK(heteroIntRampMoves <= 5);
    }

    // P2 #3：C++14 失败对象 Derived& -> CopyOnly Base 首步选中可变复制 Base(Base&)
    {
        auto const& failed = failsWithDerivedMutableLvalue();
        CHECK(failed.firstTag == 1);
    }

#if CO2_HAS_EXCEPTIONS
    // P2 #6：StrictCopyOnly 子结果取值复制抛出时严格按参数顺序先抛 1（而非 2）
    {
        int caught14 = 0;
        try {
            static_cast<void>(co2::syncWait(awaitsTwoArmedStrictCopyOnly()));
        } catch (int const code) {
            caught14 = code;
        }
        CHECK(caught14 == 1);

#if CO2_CPLUSPLUS >= 201703L
        int caught17 = 0;
        try {
            static_cast<void>(co2::syncWait(co2::whenAll(
                makesArmedStrictCopyOnly(1), makesArmedStrictCopyOnly(2))));
        } catch (int const code) {
            caught17 = code;
        }
        CHECK(caught17 == 1);
#endif
    }
#endif

    // P2 #8：optional<CopyOnly>::value_or 保持返回类型 T，右值调用命中 && 重载
    {
        co2::optional<CopyOnlyChoose> emptyChoose;
        CHECK(emptyChoose.value_or(40).choose() == 41);
        CHECK(std::move(emptyChoose).value_or(40).choose() == 41);
        co2::optional<CopyOnlyChoose> engagedChoose{10};
        CHECK(engagedChoose.value_or(40).choose() == 11);
        CHECK(std::move(engagedChoose).value_or(40).choose() == 11);

        co2::optional<CopyOnlyMutRvalueOnly> emptyMutOnly;
        CHECK(emptyMutOnly.value_or(40).pick() == 45);
        CHECK(std::move(emptyMutOnly).value_or(40).pick() == 45);
    }

    // 行 36：内置 const 右值数组零移动 + 仅提供 R(R const&&) 的 const 右值范围产出 13
    {
        constArrayElemMoves = 0;
        std::vector<int> arrOut;
        for (auto const& elem : yieldsFromConstBuiltInArray())
            arrOut.push_back(elem.number);
        CHECK((arrOut == std::vector<int>{21, 21, 21}));
        CHECK(constArrayElemMoves == 0);

        std::vector<int> constMoveOut;
        for (int const v : yieldsFromConstRvalueMoveOnlyRange())
            constMoveOut.push_back(v);
        CHECK((constMoveOut == std::vector<int>{13}));
    }
}

} // namespace audit_round6

// ============================================================================
// 第六轮修复独立复核（第七轮修复）回归护栏
// ============================================================================
namespace audit_round7 {

#if CO2_CPLUSPLUS >= 201703L
// ---- P2 #1：syncWait(whenAll(Task<CopyOnly>, Task<vector<unique_ptr<int>>>)) ----
auto makesCopyOnly12() CO2_BEG(co2::Task<CopyOnlyValue>, ()) {
    CO2_RETURN(CopyOnlyValue{12});
}
CO2_END

auto makesUniquePtrVector18() CO2_BEG(co2::Task<std::vector<std::unique_ptr<int>>>, ()) {
    std::vector<std::unique_ptr<int>> items;
    items.emplace_back(new int(7));
    items.emplace_back(new int(11));
    CO2_RETURN(std::move(items));
}
CO2_END

struct ConstRefTupleSink {
    int sum{};
    ConstRefTupleSink& operator=(
        std::tuple<CopyOnlyValue, std::vector<std::unique_ptr<int>>> const& combined) noexcept {
        sum = std::get<0>(combined).number;
        for (auto const& ptr : std::get<1>(combined)) sum += *ptr;
        return *this;
    }
};

auto awaitsCopyOnlyAndUniquePtrVectorInParent()
    CO2_BEG(co2::Task<int>, (), ConstRefTupleSink sink{};) {
    CO2_AWAIT_SET(sink, co2::whenAll(makesCopyOnly12(), makesUniquePtrVector18()));
    CO2_RETURN(sink.sum);
}
CO2_END

// ---- P3 #2：syncWait 对可移动右值包装器统一转移所有权 ----
template <class Awaited> struct RvalueWrapperAwaiter {
    int payload;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    Awaited await_resume() const noexcept;
};

template <> inline int RvalueWrapperAwaiter<int>::await_resume() const noexcept {
    return payload;
}

template <>
inline audit_round6::ImmovableSyncResult
RvalueWrapperAwaiter<audit_round6::ImmovableSyncResult>::await_resume() const noexcept {
    return audit_round6::ImmovableSyncResult{payload, true, false, 0};
}

template <class Awaited> struct MovableRvalueAwaitableWrapper {
    int payload;
    bool movedFrom{false};

    explicit MovableRvalueAwaitableWrapper(int const p) noexcept : payload{p} {}
    MovableRvalueAwaitableWrapper(MovableRvalueAwaitableWrapper&& other) noexcept
        : payload{other.payload}, movedFrom{false} {
        other.movedFrom = true;
    }
    MovableRvalueAwaitableWrapper(MovableRvalueAwaitableWrapper const&) = delete;

    RvalueWrapperAwaiter<Awaited> operator_co_await() && noexcept {
        return RvalueWrapperAwaiter<Awaited>{payload};
    }
};
#endif

// ---- P2 #2：分配失败钩子返回仅前置声明 S&（单 TU 前置声明 + 双 TU 见 explicit_instantiation）----
struct ForwardDeclaredFailureHook;

struct MovableFromForwardDeclaredFailure {
    int value{};
    explicit MovableFromForwardDeclaredFailure(int const v) noexcept : value{v} {}
    MovableFromForwardDeclaredFailure(ForwardDeclaredFailureHook& src) noexcept;
    MovableFromForwardDeclaredFailure(MovableFromForwardDeclaredFailure&&) noexcept =
        default;

    struct promise_type {
        static void* operator new(std::size_t) noexcept { return nullptr; }
        static void operator delete(void*) noexcept {}
        static ForwardDeclaredFailureHook&
        get_return_object_on_allocation_failure() noexcept;
        MovableFromForwardDeclaredFailure get_return_object() noexcept {
            return MovableFromForwardDeclaredFailure{0};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto failsBeforeHookTypeComplete() CO2_BEG(MovableFromForwardDeclaredFailure, ()) {
    CO2_RETURN();
}
CO2_END

struct ForwardDeclaredFailureHook {
    int number{8};
};

ForwardDeclaredFailureHook globalForwardDeclaredHook{};

MovableFromForwardDeclaredFailure::MovableFromForwardDeclaredFailure(
    ForwardDeclaredFailureHook& src) noexcept
    : value{src.number} {}

ForwardDeclaredFailureHook& MovableFromForwardDeclaredFailure::promise_type::
    get_return_object_on_allocation_failure() noexcept {
    return globalForwardDeclaredHook;
}

// ---- P2 #3：来源只提供 operator T const&() 时，CopyOnly 的结果从它复制 ----
struct CopyOnlyHolder {
    int number;
    explicit CopyOnlyHolder(int const v) noexcept : number{v} {}
    CopyOnlyHolder(CopyOnlyHolder const&) noexcept = default;
    CopyOnlyHolder(CopyOnlyHolder&&) = delete;
};

struct ValidConstRefOnlySource {
    CopyOnlyHolder cref{22};
    operator CopyOnlyHolder const&() const noexcept { return cref; }
};

auto returnsValidConstRefCopyOnly() CO2_BEG(co2::Task<CopyOnlyHolder>, ()) {
    CO2_RETURN(ValidConstRefOnlySource{});
}
CO2_END

// ---- P3 #1：elements_of 支持 explicit R(R const&&) 范围与数组元素 ----
struct ExplicitConstRvalueRange {
    int item[1]{13};
    ExplicitConstRvalueRange() noexcept = default;
    explicit ExplicitConstRvalueRange(ExplicitConstRvalueRange const&& other) noexcept
        : item{other.item[0]} {}
    ExplicitConstRvalueRange(ExplicitConstRvalueRange&&) = delete;
    ExplicitConstRvalueRange(ExplicitConstRvalueRange const&) = delete;

    int const* begin() const noexcept { return item; }
    int const* end() const noexcept { return item + 1; }
};

auto yieldsFromExplicitConstRvalueRange()
    CO2_BEG(co2::Generator<int>, (), ExplicitConstRvalueRange const range{};) {
    CO2_YIELD(co2::elements_of(std::move(range)));
}
CO2_END

struct ExplicitConstRvalueElem {
    int value{19};
    ExplicitConstRvalueElem() noexcept = default;
    explicit ExplicitConstRvalueElem(ExplicitConstRvalueElem const&& other) noexcept
        : value{other.value} {}
    ExplicitConstRvalueElem(ExplicitConstRvalueElem&&) = delete;
    ExplicitConstRvalueElem(ExplicitConstRvalueElem const&) = delete;
};

auto yieldsFromExplicitConstRvalueArray()
    CO2_BEG(co2::Generator<ExplicitConstRvalueElem const&>, (),
            ExplicitConstRvalueElem const arr[2]{};) {
    CO2_YIELD(co2::elements_of(std::move(arr)));
}
CO2_END

// ---- P3 #3：whenAll 可移动元素 + 尾随 void 在 C++14 -fno-elide-constructors 下的移动次数 ----
int whenAllMovableMoves = 0;

struct TrackedWhenAllMoveOnly {
    int value;
    explicit TrackedWhenAllMoveOnly(int const v) noexcept : value{v} {}
    TrackedWhenAllMoveOnly(TrackedWhenAllMoveOnly&& other) noexcept
        : value{other.value} {
        ++whenAllMovableMoves;
    }
    TrackedWhenAllMoveOnly(TrackedWhenAllMoveOnly const&) = delete;
};

auto makesTrackedWhenAllMoveOnly() CO2_BEG(co2::Task<TrackedWhenAllMoveOnly>, ()) {
    CO2_RETURN(TrackedWhenAllMoveOnly{29});
}
CO2_END

auto noopWhenAllVoidChild() CO2_BEG(co2::Task<void>, ()) {
    CO2_RETURN();
}
CO2_END

// rangeGenerator 的工厂 lambda 按 decltype(auto) 保留返回类型（C++14 下返回 const CopyOnly
// 迭代器纯右值时不剥离顶层 const）。
struct ConstCopyOnlyIter {
    int const* ptr;
    explicit ConstCopyOnlyIter(int const* const p) noexcept : ptr{p} {}
    ConstCopyOnlyIter(ConstCopyOnlyIter const&) noexcept = default;
    ConstCopyOnlyIter(ConstCopyOnlyIter&&) = delete;
    int const& operator*() const noexcept { return *ptr; }
    ConstCopyOnlyIter& operator++() noexcept {
        ++ptr;
        return *this;
    }
    bool operator!=(ConstCopyOnlyIter const& other) const noexcept {
        return ptr != other.ptr;
    }
};

struct ConstPrvalueIterRange {
    int items[2]{4, 6};
    ConstCopyOnlyIter const begin() const noexcept {
        ConstCopyOnlyIter const it{items};
        return it;
    }
    ConstCopyOnlyIter const end() const noexcept {
        ConstCopyOnlyIter const it{items + 2};
        return it;
    }
};

auto yieldsFromConstPrvalueIterRange()
    CO2_BEG(co2::Generator<int>, (), ConstPrvalueIterRange const range{};) {
    CO2_YIELD(co2::elements_of(range));
}
CO2_END

void independentAuditRoundSevenGuardsHold() {
#if CO2_CPLUSPLUS >= 201703L
    // P2 #1：公开同步根 syncWait(whenAll(Task<CopyOnly>, Task<vector<unique_ptr<int>>>))
    {
        auto const rvalueSync =
            co2::syncWait(co2::whenAll(makesCopyOnly12(), makesUniquePtrVector18()));
        CHECK(rvalueSync.has_value());
        int sum1 = std::get<0>(*rvalueSync).number;
        for (auto const& p : std::get<1>(*rvalueSync)) sum1 += *p;
        CHECK(sum1 == 30);

        auto namedAll = co2::whenAll(makesCopyOnly12(), makesUniquePtrVector18());
        auto const lvalueSync = co2::syncWait(namedAll);
        CHECK(lvalueSync.has_value());
        int sum2 = std::get<0>(*lvalueSync).number;
        for (auto const& p : std::get<1>(*lvalueSync)) sum2 += *p;
        CHECK(sum2 == 30);

        auto const parentSum = co2::syncWait(awaitsCopyOnlyAndUniquePtrVectorInParent());
        CHECK(parentSum.has_value() and *parentSum == 30);
    }

    // P3 #2：可移动右值 awaitable 包装器在返回 int 与不可移动结果时均转移所有权
    {
        MovableRvalueAwaitableWrapper<int> intWrap{31};
        auto const gotInt = co2::syncWait(std::move(intWrap));
        CHECK(gotInt.has_value() and *gotInt == 31 and intWrap.movedFrom);

        MovableRvalueAwaitableWrapper<audit_round6::ImmovableSyncResult> immWrap{32};
        auto const gotImm = co2::syncWait(std::move(immWrap));
        CHECK(gotImm.has_value() and gotImm->value == 32 and immWrap.movedFrom);
    }
#endif

    // P2 #2：前置声明不完整失败来源类型 S&
    CHECK(failsBeforeHookTypeComplete().value == 8);

    // P2 #3：唯一合法 const& 转换正例通过公开根返回 22
    {
        auto const ok = co2::syncWait(returnsValidConstRefCopyOnly());
        CHECK(ok.has_value() and ok->number == 22);
    }

    // P3 #1：explicit R(R const&&) 范围与内置 const 数组元素
    {
        std::vector<int> rangeOut;
        for (int const v : yieldsFromExplicitConstRvalueRange()) rangeOut.push_back(v);
        CHECK((rangeOut == std::vector<int>{13}));

        std::vector<int> arrOut;
        for (auto const& e : yieldsFromExplicitConstRvalueArray())
            arrOut.push_back(e.value);
        CHECK((arrOut == std::vector<int>{19, 19}));

        std::vector<int> iterOut;
        for (int const v : yieldsFromConstPrvalueIterRange()) iterOut.push_back(v);
        CHECK((iterOut == std::vector<int>{4, 6}));
    }

    // P3 #3：whenAll 可移动结果 + 尾随 void 移动次数不劣化（直接驱动 <= 9，C++17+ <= 3）
    {
        whenAllMovableMoves = 0;
        auto awaiter =
            co2::whenAll(makesTrackedWhenAllMoveOnly(), noopWhenAllVoidChild());
        co2::detail::SyncWaitState state;
        co2::detail::SyncWaitCompletion completion{state};
        if (not awaiter.await_ready()) {
            if (awaiter.await_suspend(completion.handle())) state.wait();
        }
        auto const res = awaiter.await_resume();
        CHECK(std::get<0>(res).value == 29);
#if CO2_CPLUSPLUS >= 201703L
        CHECK(whenAllMovableMoves <= 4); // 默认 C++17 为 3，-fno-elide-constructors 禁 NRVO 为 4
#else
        // C++14 默认为 3。-fno-elide-constructors 为 9：除 return_value 与取值各一次外，从
        // takeValueImpl 到这里的每一层按值返回都多一次，GCC 13 与 Clang 18 实测相同。
        CHECK(whenAllMovableMoves <= 9);
#endif
    }
}

} // namespace audit_round7

// ===========================================================================
// 第八轮（A-1 elements_of 右值数组异常展开零二次析构 & A-2 promise_type 引用当场转换）
// ===========================================================================
namespace audit_round8 {

#if CO2_HAS_EXCEPTIONS
int liveOwnedArrayElems = 0;
int nextOwnedArrayInitId = 0;
int ownedArrayStepCounter = 0;
int ownedArrayThrowAtStep = -1;
std::vector<int>* ownedArrayDestroyLog = nullptr;

struct ThrowingOwnedArrayElem {
    static constexpr unsigned int kLiveMagic = 0xC02A11EEU;
    static constexpr unsigned int kDeadMagic = 0xDEADDEADU;

    unsigned int magic{kLiveMagic};
    int id{};
    std::unique_ptr<int> heapPayload;

    ThrowingOwnedArrayElem()
        : id{nextOwnedArrayInitId++}, heapPayload{new int{id + 100}} {
        ++liveOwnedArrayElems;
    }

    ThrowingOwnedArrayElem(ThrowingOwnedArrayElem&& other)
        : id{other.id}, heapPayload{} {
        CHECK(other.magic == kLiveMagic);
        if (++ownedArrayStepCounter == ownedArrayThrowAtStep) {
            throw 701;
        }
        heapPayload.reset(new int{other.heapPayload ? *other.heapPayload : id});
        ++liveOwnedArrayElems;
    }

    ThrowingOwnedArrayElem(ThrowingOwnedArrayElem const&) = delete;
    ThrowingOwnedArrayElem& operator=(ThrowingOwnedArrayElem const&) = delete;
    ThrowingOwnedArrayElem& operator=(ThrowingOwnedArrayElem&&) = delete;

    ~ThrowingOwnedArrayElem() {
        CHECK(magic == kLiveMagic);
        magic = kDeadMagic;
        --liveOwnedArrayElems;
        if (ownedArrayDestroyLog != nullptr) ownedArrayDestroyLog->push_back(id);
    }
};

struct ThrowingCopyOnlyOwnedArrayElem {
    static constexpr unsigned int kLiveMagic = 0xC02B22EEU;
    static constexpr unsigned int kDeadMagic = 0xDEAD2222U;

    unsigned int magic{kLiveMagic};
    int id{};
    std::unique_ptr<int> heapPayload;

    ThrowingCopyOnlyOwnedArrayElem()
        : id{nextOwnedArrayInitId++}, heapPayload{new int{id + 200}} {
        ++liveOwnedArrayElems;
    }

    ThrowingCopyOnlyOwnedArrayElem(ThrowingCopyOnlyOwnedArrayElem const& other)
        : id{other.id}, heapPayload{} {
        CHECK(other.magic == kLiveMagic);
        if (++ownedArrayStepCounter == ownedArrayThrowAtStep) {
            throw 702;
        }
        heapPayload.reset(new int{*other.heapPayload});
        ++liveOwnedArrayElems;
    }

    ThrowingCopyOnlyOwnedArrayElem(ThrowingCopyOnlyOwnedArrayElem&&) = delete;
    ThrowingCopyOnlyOwnedArrayElem& operator=(ThrowingCopyOnlyOwnedArrayElem const&) = delete;
    ThrowingCopyOnlyOwnedArrayElem& operator=(ThrowingCopyOnlyOwnedArrayElem&&) = delete;

    ~ThrowingCopyOnlyOwnedArrayElem() {
        CHECK(magic == kLiveMagic);
        magic = kDeadMagic;
        --liveOwnedArrayElems;
        if (ownedArrayDestroyLog != nullptr) ownedArrayDestroyLog->push_back(id);
    }
};

auto yieldsThrowingRvalueArray()
    CO2_BEG(co2::Generator<ThrowingOwnedArrayElem const&>, (),
            ThrowingOwnedArrayElem arr[3]{};) {
    CO2_YIELD(co2::elements_of(std::move(arr)));
}
CO2_END
#endif

// ---- A-2：get_return_object() 返回可拷贝/不可拷贝 promise 自身的 & / const& / && ----
int copyablePromiseCopies = 0;
int copyablePromiseMoves = 0;
int copyablePromiseReturnMoves = 0;
void const* lastConstructedPromiseAddress = nullptr;

enum class PromiseRefKind { lref, constRef, rref };

template <PromiseRefKind Kind> struct CopyablePromiseRefTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit CopyablePromiseRefTask(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    explicit CopyablePromiseRefTask(promise_type const& p) noexcept
        : handle{Handle::from_promise(const_cast<promise_type&>(p))} {}

    CopyablePromiseRefTask(CopyablePromiseRefTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
        ++copyablePromiseReturnMoves;
    }
    CopyablePromiseRefTask(CopyablePromiseRefTask const&) = delete;
    CopyablePromiseRefTask& operator=(CopyablePromiseRefTask const&) = delete;
    CopyablePromiseRefTask& operator=(CopyablePromiseRefTask&&) = delete;

    ~CopyablePromiseRefTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int storedValue{7};

        promise_type() noexcept { lastConstructedPromiseAddress = this; }
        promise_type(promise_type const& other) noexcept
            : storedValue{other.storedValue} {
            ++copyablePromiseCopies;
        }
        promise_type(promise_type&& other) noexcept : storedValue{other.storedValue} {
            ++copyablePromiseMoves;
        }

        typename std::conditional<
            Kind == PromiseRefKind::lref, promise_type&,
            typename std::conditional<Kind == PromiseRefKind::constRef,
                                      promise_type const&,
                                      promise_type&&>::type>::type
        get_return_object() noexcept {
            return selectSelf(std::integral_constant<PromiseRefKind, Kind>{});
        }

        promise_type& selectSelf(
            std::integral_constant<PromiseRefKind, PromiseRefKind::lref>) noexcept {
            return *this;
        }
        promise_type const& selectSelf(
            std::integral_constant<PromiseRefKind, PromiseRefKind::constRef>)
            const noexcept {
            return *this;
        }
        promise_type&& selectSelf(
            std::integral_constant<PromiseRefKind, PromiseRefKind::rref>) noexcept {
            return std::move(*this);
        }

        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { storedValue = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

// 覆盖 ce4411d copySnapshotOnly 曾扩大的路径：禁移动但可复制的 promise_type 返回 promise_type&&
struct CopyOnlyPromiseRrefTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit CopyOnlyPromiseRrefTask(promise_type const& p) noexcept
        : handle{Handle::from_promise(const_cast<promise_type&>(p))} {}

    CopyOnlyPromiseRrefTask(CopyOnlyPromiseRrefTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    CopyOnlyPromiseRrefTask(CopyOnlyPromiseRrefTask const&) = delete;
    CopyOnlyPromiseRrefTask& operator=(CopyOnlyPromiseRrefTask const&) = delete;
    CopyOnlyPromiseRrefTask& operator=(CopyOnlyPromiseRrefTask&&) = delete;

    ~CopyOnlyPromiseRrefTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int storedValue{9};

        promise_type() noexcept { lastConstructedPromiseAddress = this; }
        promise_type(promise_type const& other) noexcept
            : storedValue{other.storedValue} {
            ++copyablePromiseCopies;
        }
        promise_type(promise_type&&) = delete;

        promise_type&& get_return_object() noexcept { return std::move(*this); }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { storedValue = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

// 覆盖不可拷贝也不可移动的 promise_type 及其基类引用 PromiseBase&
struct ImmovablePromiseBase {
    int baseSlot{11};
    ImmovablePromiseBase() noexcept = default;
    ImmovablePromiseBase(ImmovablePromiseBase const&) = delete;
    ImmovablePromiseBase(ImmovablePromiseBase&&) = delete;
};

struct TaskFromImmovablePromiseBase {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskFromImmovablePromiseBase(ImmovablePromiseBase& base) noexcept
        : handle{Handle::from_promise(static_cast<promise_type&>(base))} {}

    TaskFromImmovablePromiseBase(TaskFromImmovablePromiseBase&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskFromImmovablePromiseBase(TaskFromImmovablePromiseBase const&) = delete;
    TaskFromImmovablePromiseBase& operator=(TaskFromImmovablePromiseBase const&) = delete;
    TaskFromImmovablePromiseBase& operator=(TaskFromImmovablePromiseBase&&) = delete;

    ~TaskFromImmovablePromiseBase() {
        if (handle) handle.destroy();
    }

    struct promise_type : ImmovablePromiseBase {
        promise_type() noexcept { lastConstructedPromiseAddress = this; }
        ImmovablePromiseBase& get_return_object() noexcept { return *this; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { baseSlot = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

// 覆盖异型不可拷贝成员代理引用：在 initial_suspend 之前当场转换，自销毁帧亦不悬空
void const* lastProxyMemberAddress = nullptr;

struct EagerFromImmovableMemberProxy {
    int snapshot{};
    void const* seenProxy{};

    struct Proxy {
        int value{15};
        Proxy() noexcept = default;
        Proxy(Proxy const&) = delete;
        Proxy(Proxy&&) = delete;
    };

    explicit EagerFromImmovableMemberProxy(Proxy& proxy) noexcept
        : snapshot{proxy.value}, seenProxy{&proxy} {}

    struct promise_type {
        Proxy proxy{};
        promise_type() noexcept { lastProxyMemberAddress = &proxy; }
        Proxy& get_return_object() noexcept { return proxy; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_value(int const next) noexcept { proxy.value = next; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

template <PromiseRefKind Kind>
auto makesCopyablePromiseRefTask(int value)
    CO2_BEG(CopyablePromiseRefTask<Kind>, (value)) {
    CO2_RETURN(value + 10);
}
CO2_END

auto makesCopyOnlyPromiseRrefTask(int value)
    CO2_BEG(CopyOnlyPromiseRrefTask, (value)) {
    CO2_RETURN(value + 20);
}
CO2_END

auto makesImmovableBasePromiseTask(int value)
    CO2_BEG(TaskFromImmovablePromiseBase, (value)) {
    CO2_RETURN(value + 30);
}
CO2_END

auto makesEagerFromImmovableProxy()
    CO2_BEG(EagerFromImmovableMemberProxy, ()) {
    CO2_RETURN(99);
}
CO2_END

// ---- B-1（C++17+）：不可移动 Return 搭配非 promise 引用 GRO 回退快照（保持 main 兼容） ----
#if CO2_CPLUSPLUS >= 201703L
struct ImmovableGroSource {
    int number{27};
};

template <PromiseRefKind Kind> struct ImmovableFromRefGro {
    int number{};
    int chosen{};

    ImmovableFromRefGro(ImmovableGroSource&& src) noexcept
        : number{src.number}, chosen{1} {}
    ImmovableFromRefGro(ImmovableGroSource const& src) noexcept
        : number{src.number}, chosen{2} {}
    ImmovableFromRefGro(ImmovableGroSource& src) noexcept
        : number{src.number}, chosen{3} {}

    ImmovableFromRefGro(ImmovableFromRefGro const&) = delete;
    ImmovableFromRefGro(ImmovableFromRefGro&&) = delete;

    struct promise_type {
        ImmovableGroSource src{27};

        typename std::conditional<
            Kind == PromiseRefKind::lref, ImmovableGroSource&,
            typename std::conditional<Kind == PromiseRefKind::constRef,
                                      ImmovableGroSource const&,
                                      ImmovableGroSource&&>::type>::type
        get_return_object() noexcept {
            return select(std::integral_constant<PromiseRefKind, Kind>{});
        }

        ImmovableGroSource& select(
            std::integral_constant<PromiseRefKind, PromiseRefKind::lref>) noexcept {
            return src;
        }
        ImmovableGroSource const& select(
            std::integral_constant<PromiseRefKind, PromiseRefKind::constRef>)
            const noexcept {
            return src;
        }
        ImmovableGroSource&& select(
            std::integral_constant<PromiseRefKind, PromiseRefKind::rref>) noexcept {
            return std::move(src);
        }

        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_value(int const mutated) noexcept { src.number = mutated; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

template <PromiseRefKind Kind>
auto makesImmovableFromRefGro() CO2_BEG(ImmovableFromRefGro<Kind>, ()) {
    CO2_RETURN(99);
}
CO2_END

int const immovableGroArray[3]{3, 6, 9};

struct ImmovableFromArrayRefGro {
    int const* ptr{};
    explicit ImmovableFromArrayRefGro(int const* const p) noexcept : ptr{p} {}
    ImmovableFromArrayRefGro(ImmovableFromArrayRefGro const&) = delete;
    ImmovableFromArrayRefGro(ImmovableFromArrayRefGro&&) = delete;

    struct promise_type {
        int const (&get_return_object() noexcept)[3] { return immovableGroArray; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesImmovableFromArrayRefGro() CO2_BEG(ImmovableFromArrayRefGro, ()) {
    CO2_RETURN();
}
CO2_END
#endif

// ---- B-3 / X9-1 正例与编译期特征探针：左值 awaiter（AwaiterRef noexcept）、operator_co_await noexcept、超容量槽拒绝 ----
struct LvalueInitialSuspendTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit LvalueInitialSuspendTask(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    LvalueInitialSuspendTask(LvalueInitialSuspendTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    LvalueInitialSuspendTask(LvalueInitialSuspendTask const&) = delete;

    ~LvalueInitialSuspendTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        co2::suspend_always parked{};
        int out{};
        promise_type& get_return_object() noexcept { return *this; }
        co2::suspend_always& initial_suspend() noexcept { return parked; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { out = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesLvalueInitialSuspendTask() CO2_BEG(LvalueInitialSuspendTask, ()) {
    CO2_RETURN(53);
}
CO2_END

struct OversizedInitialAwaiter {
    unsigned char padding[CO2_AWAIT_STORAGE_SIZE + 64]{};
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

struct OversizedInitialPromise {
    OversizedInitialPromise& get_return_object() noexcept { return *this; }
    OversizedInitialAwaiter initial_suspend() noexcept { return {}; }
    co2::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() noexcept {}
#endif
};

static_assert(not co2::detail::IsNothrowInitialSuspend<OversizedInitialPromise>::value,
              "oversized initial awaiter falls back to heap allocation and must not "
              "satisfy IsNothrowInitialSuspend");

// ---- B-5 豁免正例：Return 与按值返回的基类同型（PlainReturn == PlainObject）及前置声明不完整代理引用 ----
struct SlicedBaseReturn {
    int number{61};
    struct promise_type;
};

struct SlicedBaseReturn::promise_type : SlicedBaseReturn {
    SlicedBaseReturn get_return_object() noexcept { return *this; }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept { number = 0; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() noexcept {}
#endif
};

auto makesSlicedBaseReturn() CO2_BEG(SlicedBaseReturn, ()) {
    CO2_RETURN();
}
CO2_END

struct ForwardDeclaredGroProxy;

struct ReturnFromForwardDeclaredGro {
    int value{};
    explicit ReturnFromForwardDeclaredGro(ForwardDeclaredGroProxy& proxy) noexcept;

    struct promise_type {
        static ForwardDeclaredGroProxy& sharedProxy() noexcept;
        ForwardDeclaredGroProxy& get_return_object() noexcept { return sharedProxy(); }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesFromForwardDeclaredGro() CO2_BEG(ReturnFromForwardDeclaredGro, ()) {
    CO2_RETURN();
}
CO2_END

struct ForwardDeclaredGroProxy {
    int payload{74};
};

ReturnFromForwardDeclaredGro::ReturnFromForwardDeclaredGro(
    ForwardDeclaredGroProxy& proxy) noexcept
    : value{proxy.payload} {}

ForwardDeclaredGroProxy&
ReturnFromForwardDeclaredGro::promise_type::sharedProxy() noexcept {
    static ForwardDeclaredGroProxy instance{};
    return instance;
}

static_assert(
    co2::detail::SelectRampKind<
        CopyablePromiseRefTask<PromiseRefKind::lref>,
        CopyablePromiseRefTask<PromiseRefKind::lref>::promise_type>::value ==
        co2::detail::RampKind::nrvoRef,
    "CopyablePromiseRefTask<lref> must dispatch through RampKind::nrvoRef");

int clobberStackFrame(int const seed) noexcept {
    volatile int buffer[64];
    for (int i = 0; i < 64; ++i) buffer[i] = seed + i * 13;
    return buffer[63];
}

void independentAuditRoundEightGuardsHold() {
#if CO2_HAS_EXCEPTIONS
    // A9-1：OwnedArray 正常生命期结束时按严格逆序 3, 2, 1, 0 析构（杀死正向析构变异）
    {
        liveOwnedArrayElems = 0;
        nextOwnedArrayInitId = 0;
        ownedArrayStepCounter = 0;
        ownedArrayThrowAtStep = -1;
        {
            ThrowingOwnedArrayElem arr[4]{};
            std::vector<int> normalDestroyed;
            {
                auto wrapped = co2::elements_of(std::move(arr));
                ownedArrayDestroyLog = &normalDestroyed;
                static_cast<void>(wrapped);
            }
            ownedArrayDestroyLog = nullptr;
            CHECK((normalDestroyed == std::vector<int>{3, 2, 1, 0}));
        }
        CHECK(liveOwnedArrayElems == 0);
    }

    // A-1（1）：elements_of(右值可移动数组) 在构造第 3 个元素（下标 2）时抛异常，仅逆序析构下标 1、0
    {
        liveOwnedArrayElems = 0;
        nextOwnedArrayInitId = 0;
        {
            ThrowingOwnedArrayElem arr[4]{};
            CHECK(liveOwnedArrayElems == 4);
            std::vector<int> destroyed;
            ownedArrayDestroyLog = &destroyed;
            ownedArrayStepCounter = 0;
            ownedArrayThrowAtStep = 3; // 下标 0、1 成功，下标 2 抛出
            int caught = 0;
            try {
                auto wrapped = co2::elements_of(std::move(arr));
                static_cast<void>(wrapped);
            } catch (int const code) {
                caught = code;
            }
            ownedArrayDestroyLog = nullptr;
            CHECK(caught == 701);
            CHECK((destroyed == std::vector<int>{1, 0}));
            CHECK(liveOwnedArrayElems == 4);
        }
        CHECK(liveOwnedArrayElems == 0);
    }

    // A-1（2）：elements_of(右值 CopyOnly 数组) 在复制第 2 个元素（下标 1）时抛异常，仅析构下标 0
    {
        liveOwnedArrayElems = 0;
        nextOwnedArrayInitId = 5;
        {
            ThrowingCopyOnlyOwnedArrayElem arr[3]{};
            CHECK(liveOwnedArrayElems == 3);
            std::vector<int> destroyed;
            ownedArrayDestroyLog = &destroyed;
            ownedArrayStepCounter = 0;
            ownedArrayThrowAtStep = 2; // 下标 0 成功，下标 1 抛出
            int caught = 0;
            try {
                auto wrapped = co2::elements_of(std::move(arr));
                static_cast<void>(wrapped);
            } catch (int const code) {
                caught = code;
            }
            ownedArrayDestroyLog = nullptr;
            CHECK(caught == 702);
            CHECK((destroyed == std::vector<int>{5}));
            CHECK(liveOwnedArrayElems == 3);
        }
        CHECK(liveOwnedArrayElems == 0);
    }

    // A-1（3）：Generator 内 CO2_YIELD(elements_of(右值数组)) 在初始构造及二次搬入协程帧抛出时均无二次析构
    {
        liveOwnedArrayElems = 0;
        nextOwnedArrayInitId = 10;
        ownedArrayStepCounter = 0;
        ownedArrayThrowAtStep = 2; // makeOwnedArray 构造下标 1 时抛出
        int caughtFirst = 0;
        try {
            auto gen = yieldsThrowingRvalueArray();
            for (auto const& elem : gen) static_cast<void>(elem.id);
        } catch (int const code) {
            caughtFirst = code;
        }
        CHECK(caughtFirst == 701 and liveOwnedArrayElems == 0);

        nextOwnedArrayInitId = 20;
        ownedArrayStepCounter = 0;
        ownedArrayThrowAtStep = 5; // makeOwnedArray 的 3 次成功，二次移动的第 2 个元素抛出
        int caughtSecond = 0;
        try {
            auto gen = yieldsThrowingRvalueArray();
            for (auto const& elem : gen) static_cast<void>(elem.id);
        } catch (int const code) {
            caughtSecond = code;
        }
        CHECK(caughtSecond == 701 and liveOwnedArrayElems == 0);
    }
#endif

    // A-2 & B-2：promise_type& / const& / && 及 CopyOnly promise_type&& 均零拷贝直指堆帧，且走 NRVO
    {
        copyablePromiseCopies = 0;
        copyablePromiseMoves = 0;
        copyablePromiseReturnMoves = 0;

        auto lrefTask = makesCopyablePromiseRefTask<PromiseRefKind::lref>(32);
        void const* const lrefHeapPromise = lastConstructedPromiseAddress;
        CHECK(clobberStackFrame(1) != 0);
        CHECK(copyablePromiseCopies == 0 and copyablePromiseMoves == 0);
#if defined(CO2_TEST_NO_ELIDE_CONSTRUCTORS)
#if CO2_CPLUSPLUS >= 201703L
        CHECK(copyablePromiseReturnMoves == 1);
#else
        // C++14 -fno-elide-constructors：runRampByKind -> runRamp ->
        // startCoroutineWith -> startCoroutine -> 协程函数 5 层 return + auto lrefTask 初始化 1 次 = 6。
        CHECK(copyablePromiseReturnMoves == 6);
#endif
#else
#if CO2_CPLUSPLUS >= 201703L
        CHECK(copyablePromiseReturnMoves <= 1);
#else
        CHECK(copyablePromiseReturnMoves <= 6);
#endif
#endif
        CHECK(&lrefTask.handle.promise() == lrefHeapPromise);
        lrefTask.handle.resume();
        CHECK(lrefTask.handle.done() and lrefTask.handle.promise().storedValue == 42);

        auto crefTask = makesCopyablePromiseRefTask<PromiseRefKind::constRef>(42);
        void const* const crefHeapPromise = lastConstructedPromiseAddress;
        CHECK(clobberStackFrame(2) != 0);
        CHECK(copyablePromiseCopies == 0 and copyablePromiseMoves == 0);
        CHECK(&crefTask.handle.promise() == crefHeapPromise);
        crefTask.handle.resume();
        CHECK(crefTask.handle.done() and crefTask.handle.promise().storedValue == 52);

        auto rrefTask = makesCopyablePromiseRefTask<PromiseRefKind::rref>(52);
        void const* const rrefHeapPromise = lastConstructedPromiseAddress;
        CHECK(clobberStackFrame(3) != 0);
        CHECK(copyablePromiseCopies == 0 and copyablePromiseMoves == 0);
        CHECK(&rrefTask.handle.promise() == rrefHeapPromise);
        rrefTask.handle.resume();
        CHECK(rrefTask.handle.done() and rrefTask.handle.promise().storedValue == 62);

        auto copyOnlyRrefTask = makesCopyOnlyPromiseRrefTask(62);
        void const* const copyOnlyHeapPromise = lastConstructedPromiseAddress;
        CHECK(clobberStackFrame(4) != 0);
        CHECK(copyablePromiseCopies == 0 and copyablePromiseMoves == 0);
        CHECK(&copyOnlyRrefTask.handle.promise() == copyOnlyHeapPromise);
        copyOnlyRrefTask.handle.resume();
        CHECK(copyOnlyRrefTask.handle.done() and
              copyOnlyRrefTask.handle.promise().storedValue == 82);

        auto baseRefTask = makesImmovableBasePromiseTask(12);
        void const* const baseHeapPromise = lastConstructedPromiseAddress;
        CHECK(clobberStackFrame(5) != 0);
        CHECK(&baseRefTask.handle.promise() == baseHeapPromise);
        baseRefTask.handle.resume();
        CHECK(baseRefTask.handle.done() and baseRefTask.handle.promise().baseSlot == 42);

        auto const eagerProxy = makesEagerFromImmovableProxy();
        CHECK(eagerProxy.snapshot == 15);
        CHECK(eagerProxy.seenProxy == lastProxyMemberAddress);
    }

#if CO2_CPLUSPLUS >= 201703L
    // B-1：不可移动 Return 搭配非 promise 引用 GRO 回退快照（保持 main 兼容，自销毁帧亦不悬空）
    {
        auto const immLref = makesImmovableFromRefGro<PromiseRefKind::lref>();
        CHECK(immLref.number == 27 and immLref.chosen == 1);

        auto const immCref = makesImmovableFromRefGro<PromiseRefKind::constRef>();
        CHECK(immCref.number == 27 and immCref.chosen == 2);

        auto const immRref = makesImmovableFromRefGro<PromiseRefKind::rref>();
        CHECK(immRref.number == 27 and immRref.chosen == 1);

        auto const immArr = makesImmovableFromArrayRefGro();
        CHECK(immArr.ptr == immovableGroArray);
    }
#endif

    // B-3 正例（左值 awaiter AwaiterRef noexcept）、B-5 豁免正例与前置声明代理引用
    {
        auto lvalInitTask = makesLvalueInitialSuspendTask();
        lvalInitTask.handle.resume();
        CHECK(lvalInitTask.handle.done() and lvalInitTask.handle.promise().out == 53);

        CHECK(makesSlicedBaseReturn().number == 61);
        CHECK(makesFromForwardDeclaredGro().value == 74);
    }
}

} // namespace audit_round8

// ===========================================================================
// 第九轮（针对第八轮多智能体复审 P1·1、P1·2、P2·3、P2·4、P2·5 及 syncWait 显式移动边界）
// ===========================================================================
namespace audit_round9 {

#if CO2_HAS_EXCEPTIONS
// ---- P1·1a：成员 Proxy& + 拥有型 Return + 初始挂起（await_ready / await_suspend）抛异常 ----
int proxyOwnerDestroys = 0;
int proxyPromiseDestroys = 0;

template <bool ThrowInSuspend> struct ProxyOwnerThrowingInitialTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    struct Proxy {
        Handle handle{};
    };

    Handle handle{};

    explicit ProxyOwnerThrowingInitialTask(Proxy& p) noexcept : handle{p.handle} {}

    ProxyOwnerThrowingInitialTask(ProxyOwnerThrowingInitialTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    ProxyOwnerThrowingInitialTask(ProxyOwnerThrowingInitialTask const&) = delete;

    ~ProxyOwnerThrowingInitialTask() {
        if (handle) {
            ++proxyOwnerDestroys;
            handle.destroy();
        }
    }

    struct ThrowingInitial {
        static bool readyImpl(std::true_type) noexcept { return false; }
        static bool readyImpl(std::false_type) { throw 801; }
        static void suspendImpl(std::true_type) { throw 802; }
        static void suspendImpl(std::false_type) noexcept {}

        bool await_ready() const {
            return readyImpl(std::integral_constant<bool, ThrowInSuspend>{});
        }
        void await_suspend(Handle) const {
            suspendImpl(std::integral_constant<bool, ThrowInSuspend>{});
        }
        void await_resume() const noexcept {}
    };

    struct promise_type {
        Proxy proxy{};
        promise_type() noexcept { proxy.handle = Handle::from_promise(*this); }
        ~promise_type() { ++proxyPromiseDestroys; }

        Proxy& get_return_object() noexcept { return proxy; }
        ThrowingInitial initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

template <bool ThrowInSuspend>
auto makesProxyOwnerThrowingInitial()
    CO2_BEG(ProxyOwnerThrowingInitialTask<ThrowInSuspend>, ()) {
    CO2_RETURN();
}
CO2_END

// ---- get_return_object() 默认实参临时对象析构抛异常隔离（在返回对象开始构造前完成退栈） ----
bool groDefaultArgShouldThrow = false;
int groIsolatedOwnerDestroys = 0;
int groIsolatedPromiseDestroys = 0;

struct GroDefaultArgTemp {
    ~GroDefaultArgTemp() noexcept(false) {
        if (groDefaultArgShouldThrow) throw 803;
    }
};

struct IsolatedGroDefaultArgTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit IsolatedGroDefaultArgTask(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    IsolatedGroDefaultArgTask(IsolatedGroDefaultArgTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    IsolatedGroDefaultArgTask(IsolatedGroDefaultArgTask const&) = delete;

    ~IsolatedGroDefaultArgTask() {
        if (handle) {
            ++groIsolatedOwnerDestroys;
            handle.destroy();
        }
    }

    struct promise_type {
        ~promise_type() { ++groIsolatedPromiseDestroys; }
        promise_type& get_return_object(GroDefaultArgTemp const& = {}) noexcept {
            return *this;
        }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesIsolatedGroDefaultArgTask() CO2_BEG(IsolatedGroDefaultArgTask, ()) {
    CO2_RETURN();
}
CO2_END

// ---- P2·3：C++14 awaiter 转发复制初始化异常交付（不触发 std::terminate） ----
struct CopyThrowSeed {};

struct ExplicitMoveThrowingCopyAwaiter {
    ExplicitMoveThrowingCopyAwaiter(CopyThrowSeed) noexcept {}
    explicit ExplicitMoveThrowingCopyAwaiter(
        ExplicitMoveThrowingCopyAwaiter&&) noexcept {}
    ExplicitMoveThrowingCopyAwaiter(ExplicitMoveThrowingCopyAwaiter const&) {
        throw 72;
    }

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 72; }
};

struct ExplicitMoveThrowingCopyOp {
    ExplicitMoveThrowingCopyAwaiter operator_co_await() && noexcept {
        return CopyThrowSeed{};
    }
};

auto awaitsExplicitMoveThrowingCopyOp() CO2_BEG(co2::Task<int>, (), int out{};) {
    CO2_AWAIT_SET(out, ExplicitMoveThrowingCopyOp{});
    CO2_RETURN(out);
}
CO2_END

// ---- P2·4a：带排除自身泛型转换构造（无约束与带 is_convertible 约束）的显式移动返回类型 ----
int genericRampTemplateCalls = 0;
int genericExplicitMoveCalls = 0;
int constrainedExplicitMoveCalls = 0;

struct GenericConvertibleExplicitMoveReturn {
    int how{};

    explicit GenericConvertibleExplicitMoveReturn(int const v) noexcept : how{v} {}
    explicit GenericConvertibleExplicitMoveReturn(
        GenericConvertibleExplicitMoveReturn&&) noexcept
        : how{11} {
        ++genericExplicitMoveCalls;
    }
    GenericConvertibleExplicitMoveReturn(GenericConvertibleExplicitMoveReturn const&)
        : how{22} {
#if CO2_CPLUSPLUS >= 201703L
        throw 22;
#endif
    }

    template <class U,
              typename std::enable_if<
                  not std::is_same<typename std::decay<U>::type,
                                   GenericConvertibleExplicitMoveReturn>::value,
                  int>::type = 0>
    GenericConvertibleExplicitMoveReturn(U&&) : how{99} {
        ++genericRampTemplateCalls;
    }

    struct promise_type {
        GenericConvertibleExplicitMoveReturn get_return_object() noexcept {
            return GenericConvertibleExplicitMoveReturn{0};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesGenericConvertibleRampReturn()
    CO2_BEG(GenericConvertibleExplicitMoveReturn, ()) {
    CO2_RETURN();
}
CO2_END

struct ConstrainedGenericExplicitMoveReturn {
    int how{};

    explicit ConstrainedGenericExplicitMoveReturn(int const v) noexcept : how{v} {}
    explicit ConstrainedGenericExplicitMoveReturn(
        ConstrainedGenericExplicitMoveReturn&&) noexcept
        : how{11} {
        ++constrainedExplicitMoveCalls;
    }
    ConstrainedGenericExplicitMoveReturn(
        ConstrainedGenericExplicitMoveReturn const&) noexcept
        : how{22} {}

    template <
        class U,
        typename std::enable_if<
            not std::is_same<typename std::decay<U>::type,
                             ConstrainedGenericExplicitMoveReturn>::value &&
                std::is_convertible<U&&,
                                    ConstrainedGenericExplicitMoveReturn const&>::value,
            int>::type = 0>
    ConstrainedGenericExplicitMoveReturn(U&&) noexcept : how{99} {
        ++genericRampTemplateCalls;
    }

    struct promise_type {
        ConstrainedGenericExplicitMoveReturn get_return_object() noexcept {
            return ConstrainedGenericExplicitMoveReturn{0};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesConstrainedGenericRampReturn()
    CO2_BEG(ConstrainedGenericExplicitMoveReturn, ()) {
    CO2_RETURN();
}
CO2_END

// ---- P2·5（C++17+）：挂起后手动管理句柄包装器移动构造可抛，回退快照原位构造零移动零丢帧 ----
#if CO2_CPLUSPLUS >= 201703L
int liveManualProxyFrames = 0;
int manualWrapperMoveCalls = 0;

template <bool ExplicitMove> struct ManualHandleFromProxy {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    struct Proxy {
        Handle handle{};
    };

    Handle handle{};

    explicit ManualHandleFromProxy(Proxy& p) noexcept : handle{p.handle} {}

    template <bool E = ExplicitMove, typename std::enable_if<not E, int>::type = 0>
    ManualHandleFromProxy(ManualHandleFromProxy&&) {
        ++manualWrapperMoveCalls;
        throw 29;
    }

    template <bool E = ExplicitMove, typename std::enable_if<E, int>::type = 0>
    explicit ManualHandleFromProxy(ManualHandleFromProxy&&) {
        ++manualWrapperMoveCalls;
        throw 29;
    }

    ManualHandleFromProxy(ManualHandleFromProxy const&) = delete;
    ~ManualHandleFromProxy() = default;

    struct promise_type {
        Proxy proxy{};
        int out{};

        promise_type() noexcept {
            ++liveManualProxyFrames;
            proxy.handle = Handle::from_promise(*this);
        }
        ~promise_type() { --liveManualProxyFrames; }

        Proxy& get_return_object() noexcept { return proxy; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { out = v; }
        void unhandled_exception() noexcept {}
    };
};

template <bool ExplicitMove>
auto makesManualHandleFromProxy()
    CO2_BEG(ManualHandleFromProxy<ExplicitMove>, ()) {
    CO2_RETURN(67);
}
CO2_END
#endif
#endif

// ---- P1·2 正例：按值初始 awaiter 提供可抛 Handle&& 与 noexcept Handle const& ----
int overloadedSuspendChosen = 0;

struct OverloadedConstRefSafeTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit OverloadedConstRefSafeTask(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    OverloadedConstRefSafeTask(OverloadedConstRefSafeTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    OverloadedConstRefSafeTask(OverloadedConstRefSafeTask const&) = delete;

    ~OverloadedConstRefSafeTask() {
        if (handle) handle.destroy();
    }

    struct InitialAwaiter {
        bool await_ready() const noexcept { return false; }
        void await_suspend(Handle&&) const { overloadedSuspendChosen = 1; }
        void await_suspend(Handle const&) const noexcept {
            overloadedSuspendChosen = 2;
        }
        void await_resume() const noexcept {}
    };

    struct promise_type {
        int out{};
        promise_type& get_return_object() noexcept { return *this; }
        InitialAwaiter initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { out = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesOverloadedConstRefSafeTask() CO2_BEG(OverloadedConstRefSafeTask, ()) {
    CO2_RETURN(88);
}
CO2_END

// ---- P2·4b：带显式移动构造与隐式复制构造的 union 返回类型 ----
union UnionExplicitMoveReturn {
    int how;

    explicit UnionExplicitMoveReturn(int const v) noexcept : how{v} {}
    explicit UnionExplicitMoveReturn(UnionExplicitMoveReturn&&) noexcept : how{11} {}
    UnionExplicitMoveReturn(UnionExplicitMoveReturn const&) noexcept : how{22} {}

    struct promise_type {
        UnionExplicitMoveReturn get_return_object() noexcept {
            return UnionExplicitMoveReturn{0};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesUnionExplicitMoveReturn() CO2_BEG(UnionExplicitMoveReturn, ()) {
    CO2_RETURN();
}
CO2_END

// ---- 单列项 2：syncWait 支持仅提供 explicit 移动构造及不可移动的右值 awaitable ----
template <class Result> struct ExplicitMoveOnlyAwaitable {
    int payload;
    int moves{};
    bool movedFrom{false};

    explicit ExplicitMoveOnlyAwaitable(int const p) noexcept : payload{p} {}
    explicit ExplicitMoveOnlyAwaitable(ExplicitMoveOnlyAwaitable&& other) noexcept
        : payload{other.payload}, moves{other.moves + 1}, movedFrom{false} {
        other.movedFrom = true;
    }
    ExplicitMoveOnlyAwaitable(ExplicitMoveOnlyAwaitable const&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    Result await_resume() const noexcept;
};

template <> inline int ExplicitMoveOnlyAwaitable<int>::await_resume() const noexcept {
    return payload;
}

template <> inline void ExplicitMoveOnlyAwaitable<void>::await_resume() const noexcept {}

#if CO2_CPLUSPLUS >= 201703L
template <>
inline audit_round6::ImmovableSyncResult
ExplicitMoveOnlyAwaitable<audit_round6::ImmovableSyncResult>::await_resume()
    const noexcept {
    return audit_round6::ImmovableSyncResult{payload, true, false, 0};
}

struct ImmovableIntRvalueAwaitable {
    int payload;
    explicit ImmovableIntRvalueAwaitable(int const p) noexcept : payload{p} {}
    ImmovableIntRvalueAwaitable(ImmovableIntRvalueAwaitable const&) = delete;
    ImmovableIntRvalueAwaitable(ImmovableIntRvalueAwaitable&&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return payload; }
};

struct ImmovableVoidRvalueAwaitable {
    int* touched{};
    explicit ImmovableVoidRvalueAwaitable(int* const ptr) noexcept : touched{ptr} {}
    ImmovableVoidRvalueAwaitable(ImmovableVoidRvalueAwaitable const&) = delete;
    ImmovableVoidRvalueAwaitable(ImmovableVoidRvalueAwaitable&&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept { ++*touched; }
};
#endif

void independentAuditRoundNineGuardsHold() {
#if CO2_HAS_EXCEPTIONS
    // P1·1a：成员 Proxy& 在 await_ready 与 await_suspend 抛出时均只由守卫销毁帧 1 次
    {
        proxyOwnerDestroys = 0;
        proxyPromiseDestroys = 0;
        int caughtReady = 0;
        try {
            static_cast<void>(makesProxyOwnerThrowingInitial<false>());
        } catch (int const code) {
            caughtReady = code;
        }
        CHECK(caughtReady == 801);
        CHECK(proxyOwnerDestroys == 0 and proxyPromiseDestroys == 1);

        proxyOwnerDestroys = 0;
        proxyPromiseDestroys = 0;
        int caughtSuspend = 0;
        try {
            static_cast<void>(makesProxyOwnerThrowingInitial<true>());
        } catch (int const code) {
            caughtSuspend = code;
        }
        CHECK(caughtSuspend == 802);
        CHECK(proxyOwnerDestroys == 0 and proxyPromiseDestroys == 1);
    }

    // 引用 get_return_object 默认实参临时对象析构抛异常隔离
    {
        groIsolatedOwnerDestroys = 0;
        groIsolatedPromiseDestroys = 0;
        groDefaultArgShouldThrow = true;
        int caughtGro = 0;
        try {
            static_cast<void>(makesIsolatedGroDefaultArgTask());
        } catch (int const code) {
            caughtGro = code;
        }
        groDefaultArgShouldThrow = false;
        CHECK(caughtGro == 803);
        CHECK(groIsolatedOwnerDestroys == 0 and groIsolatedPromiseDestroys == 1);
    }

    // P2·3：C++14 -fno-elide-constructors 下复制异常正常经 asResult 与 Task 交付，不终止进程
    {
        auto const directOutcome =
            co2::syncWait(co2::asResult(ExplicitMoveThrowingCopyOp{}));
        CHECK(directOutcome.has_value());
#if CO2_CPLUSPLUS >= 201703L
        CHECK(directOutcome->hasValue() and directOutcome->value() == 72);
#elif defined(CO2_TEST_NO_ELIDE_CONSTRUCTORS)
        CHECK(directOutcome->hasError());
#else
        CHECK((directOutcome->hasValue() and directOutcome->value() == 72) or
              directOutcome->hasError());
#endif

        auto const taskOutcome =
            co2::syncWait(co2::asResult(awaitsExplicitMoveThrowingCopyOp()));
        CHECK(taskOutcome.has_value());
#if CO2_CPLUSPLUS >= 201703L
        CHECK(taskOutcome->hasValue() and taskOutcome->value() == 72);
#elif defined(CO2_TEST_NO_ELIDE_CONSTRUCTORS)
        CHECK(taskOutcome->hasError());
#else
        CHECK((taskOutcome->hasValue() and taskOutcome->value() == 72) or
              taskOutcome->hasError());
#endif
    }

    // P2·4a：带泛型转换构造的显式移动返回类型在开启/关闭 NRVO 下均不退化为可抛复制
    {
        genericRampTemplateCalls = 0;
        genericExplicitMoveCalls = 0;
        auto const genRes = makesGenericConvertibleRampReturn();
        CHECK(genericRampTemplateCalls == 0 and genericExplicitMoveCalls >= 1);
#if CO2_CPLUSPLUS >= 201703L
        CHECK(genRes.how == 11);
#else
        CHECK(genRes.how == 11 or genRes.how == 22);
#endif

        constrainedExplicitMoveCalls = 0;
        auto const constrainedRes = makesConstrainedGenericRampReturn();
        CHECK(genericRampTemplateCalls == 0 and constrainedExplicitMoveCalls >= 1);
#if CO2_CPLUSPLUS >= 201703L
        CHECK(constrainedRes.how == 11);
#else
        CHECK(constrainedRes.how == 11 or constrainedRes.how == 22);
#endif
    }

#if CO2_CPLUSPLUS >= 201703L
    // P2·5：手动管理句柄包装器移动构造可抛（含隐式与 explicit），回退快照原位构造 0 移动 0 丢帧
    {
        liveManualProxyFrames = 0;
        manualWrapperMoveCalls = 0;
        auto manualImplicit = makesManualHandleFromProxy<false>();
        CHECK(manualWrapperMoveCalls == 0 and liveManualProxyFrames == 1);
        manualImplicit.handle.resume();
        CHECK(manualImplicit.handle.done() and
              manualImplicit.handle.promise().out == 67);
        manualImplicit.handle.destroy();
        CHECK(liveManualProxyFrames == 0);

        auto manualExplicit = makesManualHandleFromProxy<true>();
        CHECK(manualWrapperMoveCalls == 0 and liveManualProxyFrames == 1);
        manualExplicit.handle.resume();
        CHECK(manualExplicit.handle.done() and
              manualExplicit.handle.promise().out == 67);
        manualExplicit.handle.destroy();
        CHECK(liveManualProxyFrames == 0);
    }
#endif
#endif

    // P1·2 正例：选中 noexcept 的 Handle const& 重载
    {
        overloadedSuspendChosen = 0;
        auto safeTask = makesOverloadedConstRefSafeTask();
        CHECK(overloadedSuspendChosen == 2);
        safeTask.handle.resume();
        CHECK(safeTask.handle.done() and safeTask.handle.promise().out == 88);
    }

    // P2·4b：union 显式移动构造优先于隐式复制
    {
        auto const unionRes = makesUnionExplicitMoveReturn();
#if CO2_CPLUSPLUS >= 201703L
        CHECK(unionRes.how == 11);
#else
        CHECK(unionRes.how == 11 or unionRes.how == 22);
#endif
    }

    // 单列项 2：syncWait 支持仅显式移动构造与不可移动右值 awaitable
    {
        ExplicitMoveOnlyAwaitable<int> expInt{41};
        auto const gotExpInt = co2::syncWait(std::move(expInt));
        CHECK(gotExpInt.has_value() and *gotExpInt == 41 and expInt.movedFrom);

        ExplicitMoveOnlyAwaitable<void> expVoid{0};
        auto const gotExpVoid = co2::syncWait(std::move(expVoid));
        CHECK(gotExpVoid.has_value() and expVoid.movedFrom);

#if CO2_CPLUSPLUS >= 201703L
        ExplicitMoveOnlyAwaitable<audit_round6::ImmovableSyncResult> expImm{43};
        auto const gotExpImm = co2::syncWait(std::move(expImm));
        CHECK(gotExpImm.has_value() and gotExpImm->value == 43 and expImm.movedFrom and
              gotExpImm->value == 43);

        auto const gotImmInt = co2::syncWait(ImmovableIntRvalueAwaitable{49});
        CHECK(gotImmInt.has_value() and *gotImmInt == 49);

        int voidTouched = 0;
        auto const gotImmVoid =
            co2::syncWait(ImmovableVoidRvalueAwaitable{&voidTouched});
        CHECK(gotImmVoid.has_value() and voidTouched == 1);
#endif
    }
}

} // namespace audit_round9

namespace audit_round10 {

// ---- P1-2 (b)：Proxy& 快照转换支持仅提供右值转换构造 Return(Proxy&&) 的返回类型 ----
struct RvalueOnlyFromProxyTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    struct Proxy {
        Handle handle{};
    };

    Handle handle{};

    RvalueOnlyFromProxyTask(Proxy&) = delete;
    explicit RvalueOnlyFromProxyTask(Proxy&& p) noexcept : handle{p.handle} {}

    RvalueOnlyFromProxyTask(RvalueOnlyFromProxyTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    RvalueOnlyFromProxyTask(RvalueOnlyFromProxyTask const&) = delete;

    ~RvalueOnlyFromProxyTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        Proxy proxy{};
        int out{};

        promise_type() noexcept { proxy.handle = Handle::from_promise(*this); }

        Proxy& get_return_object() noexcept { return proxy; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesRvalueOnlyFromProxyTask() CO2_BEG(RvalueOnlyFromProxyTask, ()) {
    _co2_context.promise().out = 91;
    CO2_RETURN();
}
CO2_END

#if CO2_HAS_EXCEPTIONS
// ---- P1-2 (a)：双重载 Task(Proxy&) 可抛 + Task(Proxy&&) noexcept 恢复选中右值转换 ----
int liveDualConvProxyFrames = 0;

struct DualConvProxyTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    struct Proxy {
        Handle handle{};
    };

    Handle handle{};

    DualConvProxyTask(Proxy&) { throw 901; }
    DualConvProxyTask(Proxy&& p) noexcept : handle{p.handle} {}

    DualConvProxyTask(DualConvProxyTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    DualConvProxyTask(DualConvProxyTask const&) = delete;

    ~DualConvProxyTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        Proxy proxy{};
        int out{};

        promise_type() noexcept {
            ++liveDualConvProxyFrames;
            proxy.handle = Handle::from_promise(*this);
        }
        ~promise_type() { --liveDualConvProxyFrames; }

        Proxy& get_return_object() noexcept { return proxy; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesDualConvProxyTask() CO2_BEG(DualConvProxyTask, ()) {
    _co2_context.promise().out = 92;
    CO2_RETURN();
}
CO2_END

// ---- P1-2 (c) & (d)：纯 co2::suspend_always 挂起后转换抛异常的 5 种状态协调 + 跨线程交接 ----
int liveParkedProxyFrames = 0;
int parkedProxyAction = 0;
co2::coroutine_handle<> externalInteriorHandle{};

struct ParkedInteriorAwaiter {
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<> const h) const noexcept {
        externalInteriorHandle = h;
    }
    void await_resume() const noexcept {}
};

template <bool SelfDestroyAtFinal> struct ParkedProxyThrowTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    struct Proxy {
        Handle handle{};
    };

    Handle handle{};

    explicit ParkedProxyThrowTask(Proxy& p) {
        if (parkedProxyAction == 1) {
            throw 911;
        }
        if (parkedProxyAction == 2) {
            p.handle.resume(); // 自销毁或停在 final_suspend / 体内中途挂起点后再抛
            throw 912;
        }
        if (parkedProxyAction == 3) {
            p.handle.destroy();
            throw 913;
        }
        if (parkedProxyAction == 4) {
            auto h = p.handle;
            std::thread worker([h]() {
                h.resume();
                h.destroy();
            });
            worker.join();
            return;
        }
        handle = p.handle;
    }

    ParkedProxyThrowTask(ParkedProxyThrowTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    ParkedProxyThrowTask(ParkedProxyThrowTask const&) = delete;

    ~ParkedProxyThrowTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        Proxy proxy{};

        promise_type() noexcept {
            ++liveParkedProxyFrames;
            proxy.handle = Handle::from_promise(*this);
        }
        ~promise_type() { --liveParkedProxyFrames; }

        Proxy& get_return_object() noexcept { return proxy; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        typename std::conditional<SelfDestroyAtFinal, co2::suspend_never,
                                  co2::suspend_always>::type
        final_suspend() noexcept {
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

template <bool SelfDestroyAtFinal>
auto makesParkedProxyThrowTask(bool const parkInsideBody)
    CO2_BEG(ParkedProxyThrowTask<SelfDestroyAtFinal>, (parkInsideBody)) {
    if (parkInsideBody) {
        CO2_AWAIT(ParkedInteriorAwaiter{});
    }
    CO2_RETURN();
}
CO2_END

// ---- 既有 P1-3：按值返回拥有帧的同型 RAII Task 在 initial_suspend 各阶段抛异常仅单次销毁 ----
int liveOwningByValueInitFrames = 0;
int owningByValueInitDestroys = 0;

struct OwningByValueThrowingInitTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit OwningByValueThrowingInitTask(Handle const h) noexcept : handle{h} {}
    OwningByValueThrowingInitTask(OwningByValueThrowingInitTask&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    OwningByValueThrowingInitTask(OwningByValueThrowingInitTask const&) = delete;

    ~OwningByValueThrowingInitTask() {
        if (handle) {
            ++owningByValueInitDestroys;
            handle.destroy();
        }
    }

    struct ThrowingInitial {
        int mode{};
        bool await_ready() const {
            if (mode == 2) throw 922;
            return false;
        }
        void await_suspend(Handle) const {
            if (mode == 3) throw 923;
        }
        void await_resume() const noexcept {}
    };

    struct promise_type {
        int mode{};
        int out{};

        explicit promise_type(int const m) noexcept : mode{m} {
            ++liveOwningByValueInitFrames;
        }
        ~promise_type() { --liveOwningByValueInitFrames; }

        OwningByValueThrowingInitTask get_return_object() noexcept {
            return OwningByValueThrowingInitTask{Handle::from_promise(*this)};
        }
        ThrowingInitial initial_suspend() {
            if (mode == 1) throw 921;
            return ThrowingInitial{mode};
        }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto makesOwningByValueThrowingInitTask(int mode)
    CO2_BEG(OwningByValueThrowingInitTask, (mode)) {
    _co2_context.promise().out = 95;
    CO2_RETURN();
}
CO2_END
#endif

void independentAuditRoundTenGuardsHold() {
    {
        auto rvTask = makesRvalueOnlyFromProxyTask();
        rvTask.handle.resume();
        CHECK(rvTask.handle.done() and rvTask.handle.promise().out == 91);
    }

#if CO2_HAS_EXCEPTIONS
    // P1-2 (a)：双重载优先选 Proxy&& noexcept
    {
        liveDualConvProxyFrames = 0;
        {
            auto dualTask = makesDualConvProxyTask();
            CHECK(liveDualConvProxyFrames == 1);
            dualTask.handle.resume();
            CHECK(dualTask.handle.done() and dualTask.handle.promise().out == 92);
        }
        CHECK(liveDualConvProxyFrames == 0);
    }

    // P1-2 (c) & (d)：纯 co2::suspend_always 挂起后转换抛异常的 5 种状态与线程交接
    {
        liveParkedProxyFrames = 0;
        parkedProxyAction = 1; // 直接抛异常：回滚挂起帧
        int caught1 = 0;
        try {
            static_cast<void>(makesParkedProxyThrowTask<false>(false));
        } catch (int const code) {
            caught1 = code;
        }
        CHECK(caught1 == 911 and liveParkedProxyFrames == 0);

        parkedProxyAction = 2; // 预恢复并经 final_suspend = suspend_never 自销毁后再抛
        int caught2 = 0;
        try {
            static_cast<void>(makesParkedProxyThrowTask<true>(false));
        } catch (int const code) {
            caught2 = code;
        }
        CHECK(caught2 == 912 and liveParkedProxyFrames == 0);

        parkedProxyAction = 2; // 预恢复停在 final_suspend = suspend_always (done) 后再抛
        int caughtDone = 0;
        try {
            static_cast<void>(makesParkedProxyThrowTask<false>(false));
        } catch (int const code) {
            caughtDone = code;
        }
        CHECK(caughtDone == 912 and liveParkedProxyFrames == 0);

        parkedProxyAction = 3; // 转换内手动 destroy() 后再抛
        int caught3 = 0;
        try {
            static_cast<void>(makesParkedProxyThrowTask<false>(false));
        } catch (int const code) {
            caught3 = code;
        }
        CHECK(caught3 == 913 and liveParkedProxyFrames == 0);

        parkedProxyAction = 2; // 预恢复挂起在体内中途异步点后再抛：不得误销毁外部持有的帧
        externalInteriorHandle = nullptr;
        int caughtInterior = 0;
        try {
            static_cast<void>(makesParkedProxyThrowTask<false>(true));
        } catch (int const code) {
            caughtInterior = code;
        }
        CHECK(caughtInterior == 912 and liveParkedProxyFrames == 1 and
              static_cast<bool>(externalInteriorHandle));
        externalInteriorHandle.destroy();
        externalInteriorHandle = nullptr;
        CHECK(liveParkedProxyFrames == 0);

        parkedProxyAction = 4; // 转换内正常跨线程交接并销毁，不抛异常：TSan 零竞争
        {
            auto handedOff = makesParkedProxyThrowTask<false>(false);
            CHECK(not static_cast<bool>(handedOff.handle));
        }
        CHECK(liveParkedProxyFrames == 0);
        parkedProxyAction = 0;
    }

    // 既有 P1-3：按值返回拥有帧 RAII Task 在 initial_suspend 各阶段抛异常仅单次销毁
    {
        for (int mode = 1; mode <= 3; ++mode) {
            liveOwningByValueInitFrames = 0;
            owningByValueInitDestroys = 0;
            int caught = 0;
            try {
                static_cast<void>(makesOwningByValueThrowingInitTask(mode));
            } catch (int const code) {
                caught = code;
            }
            CHECK(caught == 920 + mode);
            CHECK(owningByValueInitDestroys == 1 and liveOwningByValueInitFrames == 0);
        }

        liveOwningByValueInitFrames = 0;
        owningByValueInitDestroys = 0;
        {
            auto okTask = makesOwningByValueThrowingInitTask(0);
            CHECK(liveOwningByValueInitFrames == 1);
            okTask.handle.resume();
            CHECK(okTask.handle.done() and okTask.handle.promise().out == 95);
        }
        CHECK(owningByValueInitDestroys == 1 and liveOwningByValueInitFrames == 0);
    }
#endif
}

} // namespace audit_round10

} // namespace

int main() {
    aThrowingLaunchTemporaryStillDestroysTheInnerAwaiter();
    implicitSuspendTemporariesLiveUntilTheFirstAwaitReady();
    asResultIgnoresSameNameFunctionsOfTheAwaiter();
    libraryCallsIgnoreSameNameFunctionsOfUserTypes();
    aThrowingConversionTemporaryLeavesTheValueOwned();
    aThrowingTemporaryAfterConstructionLeavesNothingBehind();
    errorEnumsAlwaysMakeErrors();
    optionalAssignmentsKeepTheirGuarantees();
#if CO2_HAS_EXCEPTIONS
    aThrowingSelfMoveKeepsTheOptionalEngaged();
    aThrowingConversionKeepsTheOldValue();
    body_default_arg_throw::aThrowingBodyDefaultArgumentStillDestroysBody();
#endif
    awaitsKeepTheirGuarantees();
    macroNamesDoNotChangeTheMeaningOfUserNames();
    resultsOfAListStayWhatTheyAre();
    libraryInitialisationOfUserTypesIsNotAList();
    releasingAFrameRebindsTheOriginalAllocator();
    unstoppableAvoidsListInitialisationAndAdlGetAwaiter();
    fromPromiseIgnoresOverloadedOrDeletedAddressOf();
    resultStorageAndSyncWaitSupportCopyOnlyAndNothrowCopyCommit();
    copyOnlyResultsReachTheirConsumers();
    explicitMoveParametersAndWrappersDirectInitialise();
    elementsOfFindsAdlBeginAndSupportsNonDefaultSentinelIterators();
    optionalAndResultStorageHandleExplicitSfinacAndDerivedAliasing();
    protocolHardeningHolds();
    reviewRoundFiveGuardsHold();
    adversarialRoundThreeGuardsHold();
    audit_round4::independentAuditRoundFourGuardsHold();
    audit_round5::independentAuditRoundFiveGuardsHold();
    audit_round6::independentAuditRoundSixGuardsHold();
    audit_round7::independentAuditRoundSevenGuardsHold();
    audit_round8::independentAuditRoundEightGuardsHold();
    audit_round9::independentAuditRoundNineGuardsHold();
    audit_round10::independentAuditRoundTenGuardsHold();
    std::cout << "regression guard tests passed\n";
}
