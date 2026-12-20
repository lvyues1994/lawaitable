// co2 v2 核心的规范用例套件：[dcl.fct.def.coroutine]、[expr.await]、[coroutine.handle]
// 的每条规则对应一个用例。

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "co2/async_generator.hpp"
#include "co2/coroutine.hpp"
#include "co2/generator.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "trace.hpp"

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

void expectEvents(trace::EventLog const& log, std::vector<std::string> const& expected,
                  int const line) {
    if (log.events == expected) return;
    std::cerr << "event mismatch at line " << line << "\n  actual:\n";
    for (auto const& event : log.events)
        std::cerr << "    " << event << '\n';
    std::cerr << "  expected:\n";
    for (auto const& event : expected)
        std::cerr << "    " << event << '\n';
    std::exit(EXIT_FAILURE);
}

#define EXPECT_EVENTS(log, ...) expectEvents(log, {__VA_ARGS__}, __LINE__)

struct Co2Lib {
    template <class P = void> using Handle = co2::coroutine_handle<P>;
    using SuspendAlways = co2::suspend_always;
    using SuspendNever = co2::suspend_never;
};

using T = trace::Types<Co2Lib>;
using trace::EventLog;
using trace::Tracked;
using trace::TrackedLocal;

// ---------------------------------------------------------------------------
// [dcl.fct.def.coroutine]：promise 构造、get_return_object、initial_suspend 的顺序

auto lazyBody(EventLog& log, bool lazy, Tracked param)
    CO2_BEG(T::IntTask, (log, lazy, param), TrackedLocal local;) {
    local.bind(log);
    log.add("body start");
    CO2_AWAIT(co2::suspend_always{});
    log.add("body resumed");
    CO2_RETURN(42);
}
CO2_END

void lazyCoroutineFollowsTheStandardOrder() {
    EventLog log;
    {
        auto task = lazyBody(log, true, Tracked{log, "param"});
        // 参数副本 → promise(参数) → get_return_object → initial_suspend 挂起，body
        // 未执行。
        EXPECT_EVENTS(log, "param constructed", "promise(params)", "get_return_object",
                      "initial_suspend", "initial_suspend await_ready",
                      "initial_suspend await_suspend");
        CHECK(not task.done());

        task.resume();
        EXPECT_EVENTS(log, "param constructed", "promise(params)", "get_return_object",
                      "initial_suspend", "initial_suspend await_ready",
                      "initial_suspend await_suspend", "initial_suspend await_resume",
                      "local bound", "body start");
        CHECK(not task.done());

        task.resume();
        CHECK(task.done());
        CHECK(task.promise().result == 42);
        // co_return 离开协程体作用域：局部先于 final_suspend 销毁。
        EXPECT_EVENTS(log, "param constructed", "promise(params)", "get_return_object",
                      "initial_suspend", "initial_suspend await_ready",
                      "initial_suspend await_suspend", "initial_suspend await_resume",
                      "local bound", "body start", "body resumed", "return_value(42)",
                      "local destroyed", "final_suspend", "final_suspend await_ready",
                      "final_suspend await_suspend");
        log.events.clear();
    }
    // destroy()：promise → 参数副本。
    EXPECT_EVENTS(log, "promise destroyed", "param destroyed");
}

void eagerCoroutineRunsInsideTheRamp() {
    EventLog log;
    auto task = lazyBody(log, false, Tracked{log, "param"});
    EXPECT_EVENTS(log, "param constructed", "promise(params)", "get_return_object",
                  "initial_suspend", "initial_suspend await_ready",
                  "initial_suspend await_resume", "local bound", "body start");
    task.resume();
    CHECK(task.done());
    CHECK(task.promise().result == 42);
}

// ---------------------------------------------------------------------------
// return_void / 掉出末尾

auto voidBody(EventLog& log, bool lazy) CO2_BEG(T::VoidTask, (log, lazy)) {
    log.add("body");
    CO2_RETURN();
}
CO2_END

auto fallOffTheEnd(EventLog& log, bool lazy) CO2_BEG(T::VoidTask, (log, lazy)) {
    log.add("body");
}
CO2_END

void returnVoidAndFallingOffTheEndBothCallReturnVoid() {
    {
        EventLog log;
        auto task = voidBody(log, false);
        CHECK(task.done());
        EXPECT_EVENTS(log, "promise(params)", "get_return_object", "initial_suspend",
                      "initial_suspend await_ready", "initial_suspend await_resume",
                      "body", "return_void", "final_suspend",
                      "final_suspend await_ready", "final_suspend await_suspend");
    }
    {
        EventLog log;
        auto task = fallOffTheEnd(log, false);
        CHECK(task.done());
        CHECK(log.events.size() >= 7U && log.events[6] == "return_void");
    }
}

#if CO2_HAS_EXCEPTIONS
// ---------------------------------------------------------------------------
// unhandled_exception

auto throwingBody(EventLog& log, bool lazy, bool rethrow)
    CO2_BEG(T::IntTask, (log, lazy, rethrow), T::IntPromise* self{};) {
    CO2_AWAIT((T::GetPromise<T::IntPromise>{&self}));
    self->rethrowUnhandled = rethrow;
    log.add("body");
    throw std::runtime_error{"boom"};
}
CO2_END

void bodyExceptionsReachUnhandledException() {
    EventLog log;
    auto task = throwingBody(log, false, false);
    CHECK(task.done());
    CHECK(task.promise().error != nullptr);
    EXPECT_EVENTS(log, "promise(params)", "get_return_object", "initial_suspend",
                  "initial_suspend await_ready", "initial_suspend await_resume", "body",
                  "unhandled_exception", "final_suspend", "final_suspend await_ready",
                  "final_suspend await_suspend");
}

auto throwingWithLocal(EventLog& log, bool lazy)
    CO2_BEG(T::VoidTask, (log, lazy), TrackedLocal local;) {
    local.bind(log);
    throw std::runtime_error{"boom"};
}
CO2_END

// 异常离开协程体作用域时局部先销毁，然后才是 unhandled_exception。
void localsAreDestroyedBeforeUnhandledException() {
    EventLog log;
    auto task = throwingWithLocal(log, false);
    CHECK(task.done());
    EXPECT_EVENTS(log, "promise(params)", "get_return_object", "initial_suspend",
                  "initial_suspend await_ready", "initial_suspend await_resume",
                  "local bound", "local destroyed", "unhandled_exception",
                  "final_suspend", "final_suspend await_ready",
                  "final_suspend await_suspend");
}

void rethrowingUnhandledExceptionLeavesTheCoroutineAtFinalSuspend() {
    EventLog log;
    auto task = throwingBody(log, true, true);
    auto propagated = false;
    try {
        task.resume();
    } catch (std::runtime_error const&) {
        propagated = true;
    }
    CHECK(propagated);
    CHECK(task.done()); // 停在 final suspend point，只能 destroy
    CHECK(log.events.back() == "unhandled_exception");
}

// ---------------------------------------------------------------------------
// 初始挂起点之前的异常抛给调用方，协程状态销毁

struct ThrowingInitialTask {
    struct promise_type {
        EventLog* log{};
        int throwAt{};
        promise_type(EventLog& log_, int const throwAt_, Tracked&)
            : log{&log_}, throwAt{throwAt_} {}
        promise_type() = default;
        ~promise_type() {
            if (log != nullptr) log->add("promise destroyed");
        }
        ThrowingInitialTask get_return_object() {
            if (throwAt == 0) throw std::runtime_error{"get_return_object"};
            return ThrowingInitialTask{
                co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        T::Throwing initial_suspend() { return T::Throwing{log, throwAt}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() { log->add("unhandled_exception"); }
    };

    // 不拥有：本用例里协程状态总是被库销毁。
    co2::coroutine_handle<promise_type> handle;
};

auto throwsBeforeInitialResume(EventLog& log, int throwAt, Tracked param)
    CO2_BEG(ThrowingInitialTask, (log, throwAt, param)) {
    log.add("body");
}
CO2_END

void checkDestroyedWithoutRunning(EventLog const& log) {
    // 协程体从未执行，unhandled_exception 未被调用，协程状态已销毁。
    for (auto const& event : log.events) {
        CHECK(event != "body" && event != "unhandled_exception");
    }
    CHECK(log.events.back() == "param destroyed");
    CHECK(log.events[log.events.size() - 2U] == "promise destroyed");
}

void exceptionsBeforeTheInitialAwaitResumePropagateToTheCaller() {
    // ramp 阶段：get_return_object、await_ready、await_suspend 抛出。
    for (auto const throwAt : {0, 1, 2}) {
        EventLog log;
        auto propagated = false;
        try {
            throwsBeforeInitialResume(log, throwAt, Tracked{log, "param"});
        } catch (std::runtime_error const&) {
            propagated = true;
        }
        CHECK(propagated);
        checkDestroyedWithoutRunning(log);
    }
}

// ---------------------------------------------------------------------------
// 帧的三步构造（参数副本 → promise → 局部）里任何一步抛出：已经构造好的部分按相反的
// 顺序析构，帧被释放，异常抛给调用方，协程体从未执行。

int liveFrames = 0;

// 移进帧时可以抛出的参数。
struct ThrowsOnMove {
    explicit ThrowsOnMove(bool const armed_) noexcept : armed{armed_} {}
    ThrowsOnMove(ThrowsOnMove&& other) : armed{other.armed} {
        if (armed) throw std::runtime_error{"parameter copy"};
    }

    bool armed;
};

// 帧创建时默认构造、可以抛出的局部。
bool localsThrow = false;

struct ThrowsOnConstruction {
    ThrowsOnConstruction() {
        if (localsThrow) throw std::runtime_error{"local"};
    }
};

// promise 用自己的 operator new / delete 统计存活的帧。
struct CountedFrameTask {
    struct promise_type {
        promise_type(EventLog& log_, bool const throws, Tracked&, ThrowsOnMove&)
            : log{&log_} {
            if (throws) throw std::runtime_error{"promise"};
            log->add("promise constructed");
        }
        ~promise_type() { log->add("promise destroyed"); }

        static void* operator new(std::size_t const size) {
            ++liveFrames;
            return ::operator new(size);
        }
        static void operator delete(void* const pointer) noexcept {
            --liveFrames;
            ::operator delete(pointer);
        }

        CountedFrameTask get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() { log->add("unhandled_exception"); }

        EventLog* log;
    };
};

auto buildsAFrame(EventLog& log, bool promiseThrows, Tracked first, ThrowsOnMove second)
    CO2_BEG(CountedFrameTask, (log, promiseThrows, first, second),
            ThrowsOnConstruction local;) {
    log.add("body");
}
CO2_END

bool throwsWhileBuildingAFrame(EventLog& log, bool const promiseThrows,
                               bool const parameterThrows) {
    try {
        buildsAFrame(log, promiseThrows, Tracked{log, "first"},
                     ThrowsOnMove{parameterThrows});
    } catch (std::runtime_error const&) {
        return true;
    }
    return false;
}

void aFrameThatFailsHalfwayThroughConstructionIsRolledBack() {
    {
        // 第二个参数移进帧时抛出：第一个参数副本已经构造好，要析构。
        EventLog log;
        CHECK(throwsWhileBuildingAFrame(log, false, true));
        EXPECT_EVENTS(log, "first constructed", "first destroyed");
        CHECK(liveFrames == 0);
    }
    {
        // promise 的构造函数抛出：参数副本要析构；promise 没有构造成，不析构。
        EventLog log;
        CHECK(throwsWhileBuildingAFrame(log, true, false));
        EXPECT_EVENTS(log, "first constructed", "first destroyed");
        CHECK(liveFrames == 0);
    }
    {
        // 局部的构造函数抛出：promise 已经构造好，先析构它，再析构参数副本。
        EventLog log;
        localsThrow = true;
        CHECK(throwsWhileBuildingAFrame(log, false, false));
        localsThrow = false;
        EXPECT_EVENTS(log, "first constructed", "promise constructed",
                      "promise destroyed", "first destroyed");
        CHECK(liveFrames == 0);
    }
    {
        // 对照：什么都不抛，协程照常运行到结束。
        EventLog log;
        CHECK(not throwsWhileBuildingAFrame(log, false, false));
        EXPECT_EVENTS(log, "first constructed", "promise constructed", "body",
                      "promise destroyed", "first destroyed");
        CHECK(liveFrames == 0);
    }
}

// initial awaiter 的 await_resume 抛出不属于"初始挂起点之前"：标准在求值 await-resume
// 之前就把 initial-await-resume-called 置真（[dcl.fct.def.coroutine]/5），所以异常进入
// unhandled_exception，协程走到 final suspend，帧仍由拥有者销毁。

auto startThrows(EventLog& log, bool lazy) CO2_BEG(T::StartThrowsTask, (log, lazy)) {
    log.add("body");
    CO2_RETURN();
}
CO2_END

void initialAwaitResumeExceptionsReachUnhandledException() {
    // 惰性：第一次 resume() 时抛出。resume() 正常返回，协程停在 final suspend point。
    {
        EventLog log;
        {
            auto task = startThrows(log, true);
            task.resume();
            CHECK(task.done());
            CHECK(task.promise().error != nullptr);
            EXPECT_EVENTS(log, "promise(params)", "get_return_object", "initial_suspend",
                          "initial_suspend await_resume throws", "unhandled_exception",
                          "final_suspend", "final_suspend await_ready",
                          "final_suspend await_suspend");
        }
        CHECK(log.events.back() == "promise destroyed"); // 拥有者销毁，恰好一次
    }
    // 不挂起：await_resume 在 ramp 里抛出，同样不抛给调用方。
    {
        EventLog log;
        auto task = startThrows(log, false);
        CHECK(task.done());
        CHECK(task.promise().error != nullptr);
        EXPECT_EVENTS(log, "promise(params)", "get_return_object", "initial_suspend",
                      "initial_suspend await_resume throws", "unhandled_exception",
                      "final_suspend", "final_suspend await_ready",
                      "final_suspend await_suspend");
    }
}
#else
// ---------------------------------------------------------------------------
// 禁用异常的构建：协程体变换里没有 catch，promise 不需要 unhandled_exception()——与原生
// 编译器在 -fno-exceptions 下的要求一致。

struct NoHandlerTask {
    struct promise_type {
        promise_type() = default; // 不拿协程的参数去初始化

        NoHandlerTask get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
    };
};

auto runsWithoutAHandler(int& ran) CO2_BEG(NoHandlerTask, (ran)) {
    ++ran;
    CO2_AWAIT(co2::suspend_never{});
    ++ran;
}
CO2_END

void aPromiseNeedsNoUnhandledExceptionWithoutExceptions() {
    auto ran = 0;
    runsWithoutAHandler(ran);
    CHECK(ran == 2);
}
#endif

// ---------------------------------------------------------------------------
// [expr.await]：await_suspend 的三种返回类型

auto awaitVoid(EventLog& log, bool lazy, bool ready, co2::coroutine_handle<>& parked)
    CO2_BEG(T::IntTask, (log, lazy, ready, parked), int value{};) {
    CO2_AWAIT_SET(value, (T::SuspendVoid{&log, "v", ready, &parked}));
    log.add("after await " + trace::intToString(value));
    CO2_RETURN(value);
}
CO2_END

void awaitSuspendReturningVoidSuspends() {
    EventLog log;
    auto parked = co2::coroutine_handle<>{};
    auto task = awaitVoid(log, false, false, parked);
    CHECK(not task.done());
    CHECK(static_cast<bool>(parked));
    CHECK(log.events.back() == "v await_suspend(void)");

    parked.resume();
    CHECK(task.done());
    CHECK(task.promise().result == 7);
}

void readyAwaiterNeverSuspends() {
    EventLog log;
    auto parked = co2::coroutine_handle<>{};
    auto task = awaitVoid(log, false, true, parked);
    CHECK(task.done());
    CHECK(not parked);
    for (auto const& event : log.events)
        CHECK(event != "v await_suspend(void)");
}

auto awaitBool(EventLog& log, bool lazy, bool result, co2::coroutine_handle<>& parked)
    CO2_BEG(T::VoidTask, (log, lazy, result, parked)) {
    CO2_AWAIT((T::SuspendBool{&log, result, &parked}));
    log.add("after await");
    CO2_RETURN();
}
CO2_END

void awaitSuspendReturningFalseResumesImmediately() {
    EventLog log;
    auto parked = co2::coroutine_handle<>{};
    auto task = awaitBool(log, false, false, parked);
    CHECK(task.done());
    auto const& e = log.events;
    auto found = false;
    for (std::size_t i = 0; i + 2 < e.size(); ++i) {
        if (e[i] == "bool await_suspend -> false" && e[i + 1] == "bool await_resume" &&
            e[i + 2] == "after await") {
            found = true;
        }
    }
    CHECK(found);
}

void awaitSuspendReturningTrueSuspends() {
    EventLog log;
    auto parked = co2::coroutine_handle<>{};
    auto task = awaitBool(log, false, true, parked);
    CHECK(not task.done());
    CHECK(log.events.back() == "bool await_suspend -> true");
    parked.resume();
    CHECK(task.done());
}

auto transferTarget(EventLog& log, bool lazy) CO2_BEG(T::VoidTask, (log, lazy)) {
    log.add("target body");
    CO2_RETURN();
}
CO2_END

auto awaitTransfer(EventLog& log, bool lazy, co2::coroutine_handle<> target,
                   co2::coroutine_handle<>& parked)
    CO2_BEG(T::VoidTask, (log, lazy, target, parked)) {
    CO2_AWAIT((T::SuspendTransfer{&log, target, &parked}));
    log.add("source resumed");
    CO2_RETURN();
}
CO2_END

void awaitSuspendReturningAHandleTransfersControl() {
    EventLog log;
    auto target = transferTarget(log, true);
    auto parked = co2::coroutine_handle<>{};
    auto source = awaitTransfer(log, false, target.handle, parked);
    // source 挂起后 target 在同一个 resume() 循环里运行，然后控制回到调用方。
    CHECK(not source.done());
    CHECK(target.done());
    auto const& e = log.events;
    auto transferIndex = std::size_t{};
    auto targetIndex = std::size_t{};
    for (std::size_t i = 0; i < e.size(); ++i) {
        if (e[i] == "transfer await_suspend") transferIndex = i;
        if (e[i] == "target body") targetIndex = i;
    }
    CHECK(transferIndex < targetIndex);
    parked.resume();
    CHECK(source.done());
}

auto awaitNoop(EventLog& log, bool lazy, co2::coroutine_handle<>& parked)
    CO2_BEG(T::VoidTask, (log, lazy, parked)) {
    CO2_AWAIT((T::SuspendTransfer{&log, co2::noop_coroutine(), &parked}));
    CO2_RETURN();
}
CO2_END

void noopCoroutineReturnsControlToTheResumer() {
    EventLog log;
    auto parked = co2::coroutine_handle<>{};
    auto task = awaitNoop(log, false, parked);
    CHECK(not task.done());
    CHECK(not co2::noop_coroutine().done());
    co2::noop_coroutine().resume();
    co2::noop_coroutine().destroy();
    parked.resume();
    CHECK(task.done());
}

#if CO2_HAS_EXCEPTIONS
// ---------------------------------------------------------------------------
// awaiter 抛出：异常在 co_await 处抛出，落入协程体 → unhandled_exception

auto awaitThrowing(EventLog& log, bool lazy, int throwAt)
    CO2_BEG(T::VoidTask, (log, lazy, throwAt)) {
    CO2_AWAIT((T::Throwing{&log, throwAt}));
    log.add("not reached");
    CO2_RETURN();
}
CO2_END

void awaiterExceptionsAreDeliveredIntoTheBody() {
    for (auto const throwAt : {1, 2}) {
        EventLog log;
        auto task = awaitThrowing(log, false, throwAt);
        CHECK(task.done());
        CHECK(task.promise().error != nullptr);
        for (auto const& event : log.events)
            CHECK(event != "not reached");
    }
    {
        EventLog log;
        auto task = awaitThrowing(log, false, 3); // 挂起后恢复时 await_resume 抛出
        CHECK(not task.done());
        task.resume();
        CHECK(task.done());
        CHECK(task.promise().error != nullptr);
    }
}
#endif

// ---------------------------------------------------------------------------
// await_transform 只作用于 co_await，不作用于 co_yield

auto transformed(EventLog& log, bool lazy)
    CO2_BEG(T::IntTask, (log, lazy), int value{};) {
    CO2_AWAIT_SET(value, 21); // await_transform(int) → Doubled
    CO2_YIELD(value);         // yield_value 的结果不经过 await_transform
    CO2_RETURN(value);
}
CO2_END

void awaitTransformAppliesToCoAwaitOnly() {
    EventLog log;
    auto task = transformed(log, false);
    CHECK(not task.done()); // 停在 yield
    auto transforms = 0;
    for (auto const& event : log.events) {
        if (event == "await_transform(int)") ++transforms;
    }
    CHECK(transforms == 1);
    CHECK(log.events.back() == "yield await_suspend");
    task.resume();
    CHECK(task.done());
    CHECK(task.promise().result == 42);
}

// ---------------------------------------------------------------------------
// operator co_await：成员优先于 ADL

auto awaitWrapped(EventLog& log, bool lazy, int& sum)
    CO2_BEG(T::VoidTask, (log, lazy, sum), int value{};) {
    CO2_AWAIT_SET(value, (trace::MemberAwaitable<Co2Lib>{&log}));
    sum += value;
    CO2_AWAIT_SET(value, (trace::AdlAwaitable<Co2Lib>{&log}));
    sum += value;
    CO2_RETURN();
}
CO2_END

void operatorCoAwaitIsLookedUpAsMemberThenAdl() {
    EventLog log;
    auto sum = 0;
    auto task = awaitWrapped(log, false, sum);
    CHECK(task.done());
    CHECK(sum == 14);
    auto member = false;
    auto adl = false;
    for (auto const& event : log.events) {
        if (event == "member operator co_await") member = true;
        if (event == "adl operator co_await") adl = true;
    }
    CHECK(member && adl);
}

// ---------------------------------------------------------------------------
// co_await 左值：awaiter 就是那个对象本身（[expr.await]/3），不是它的副本。协议调用作用
// 在原对象上，外面看得到它的状态变化；不可复制、不可移动的 awaiter 因此也能等待，只要
// 它是个活得够久的左值——比如帧局部。

struct CountingAwaiter {
    bool await_ready() noexcept {
        ++readyCalls;
        return false;
    }
    void await_suspend(co2::coroutine_handle<> const handle) noexcept {
        ++suspendCalls;
        parked = handle;
    }
    int await_resume() noexcept { return ++resumeCalls; }

    int readyCalls{};
    int suspendCalls{};
    int resumeCalls{};
    co2::coroutine_handle<> parked;
};

auto awaitsLvalueTwice(EventLog& log, bool lazy, CountingAwaiter& awaiter)
    CO2_BEG(T::IntTask, (log, lazy, awaiter), int first{}; int second{};) {
    CO2_AWAIT_SET(first, awaiter);
    CO2_AWAIT_SET(second, awaiter);
    CO2_RETURN(first * 10 + second);
}
CO2_END

// 不可复制也不可移动：只能就地使用。
struct PinnedAwaiter {
    PinnedAwaiter() = default;
    PinnedAwaiter(PinnedAwaiter const&) = delete;
    PinnedAwaiter& operator=(PinnedAwaiter const&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() noexcept { return ++resumeCalls; }

    int resumeCalls{};
};

auto awaitsPinnedLocal(EventLog& log, bool lazy)
    CO2_BEG(T::IntTask, (log, lazy), PinnedAwaiter pinned; int value{};) {
    CO2_AWAIT_SET(value, pinned);
    CO2_AWAIT_SET(value, pinned);
    CO2_RETURN(value * 10 + pinned.resumeCalls);
}
CO2_END

// const 左值：调用的是 const 成员函数，对象不被复制。
struct ConstAwaiter {
    ConstAwaiter() = default;
    ConstAwaiter(ConstAwaiter const&) = delete;
    ConstAwaiter& operator=(ConstAwaiter const&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    ConstAwaiter const* await_resume() const noexcept { return this; }
};

auto awaitsConstLvalue(EventLog& log, bool lazy, ConstAwaiter const& awaiter,
                       ConstAwaiter const*& seen)
    CO2_BEG(T::VoidTask, (log, lazy, awaiter, seen)) {
    CO2_AWAIT_SET(seen, awaiter);
    CO2_RETURN();
}
CO2_END

void lvalueAwaitersAreUsedInPlace() {
    {
        EventLog log;
        CountingAwaiter awaiter;
        auto task = awaitsLvalueTwice(log, false, awaiter);
        CHECK(awaiter.readyCalls == 1);
        CHECK(awaiter.suspendCalls == 1);
        CHECK(awaiter.parked == task.handle);
        awaiter.parked.resume();
        CHECK(awaiter.resumeCalls == 1);
        CHECK(awaiter.readyCalls == 2);
        awaiter.parked.resume();
        CHECK(task.done());
        CHECK(task.promise().result == 12);
        CHECK(awaiter.resumeCalls == 2);
    }
    {
        EventLog log;
        auto task = awaitsPinnedLocal(log, false);
        CHECK(task.done());
        CHECK(task.promise().result == 22);
    }
    {
        EventLog log;
        ConstAwaiter const awaiter{};
        ConstAwaiter const* seen = nullptr;
        auto task = awaitsConstLvalue(log, false, awaiter, seen);
        CHECK(task.done());
        CHECK(seen == &awaiter);
    }
}

// ---------------------------------------------------------------------------
// final_suspend 不挂起：协程状态自动销毁

auto fireAndForget(EventLog& log, Tracked param)
    CO2_BEG(T::FireAndForget, (log, param), TrackedLocal local;) {
    local.bind(log);
    log.add("body");
    CO2_RETURN();
}
CO2_END

void notSuspendingAtFinalSuspendDestroysTheCoroutineState() {
    EventLog log;
    fireAndForget(log, Tracked{log, "param"});
    EXPECT_EVENTS(log, "param constructed", "promise(params)", "get_return_object",
                  "initial_suspend", "local bound", "body", "return_void",
                  "local destroyed", "final_suspend", "promise destroyed",
                  "param destroyed");
}

// co_await promise.final_suspend() 是完整的 await 表达式：不挂起（await_ready 为真，或
// await_suspend 返回 false）时也要求值 await_resume，然后协程状态才销毁。

auto detached(EventLog& log, bool finalReady) CO2_BEG(T::Detached, (log, finalReady)) {
    log.add("body");
    CO2_RETURN();
}
CO2_END

void finalAwaiterIsResumedWhenFinalSuspendDoesNotSuspend() {
    {
        EventLog log;
        detached(log, true);
        EXPECT_EVENTS(log, "body", "return_void", "final_suspend",
                      "final_suspend await_ready", "final_suspend await_resume",
                      "promise destroyed");
    }
    {
        EventLog log;
        detached(log, false);
        EXPECT_EVENTS(log, "body", "return_void", "final_suspend",
                      "final_suspend await_ready",
                      "final_suspend await_suspend -> false",
                      "final_suspend await_resume", "promise destroyed");
    }
}

// ---------------------------------------------------------------------------
// destroy() 挂起中的协程：awaiter → 局部 → promise → 参数副本

struct TrackedAwaiter {
    EventLog* log;
    ~TrackedAwaiter() { log->add("awaiter destroyed"); }
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

auto suspendedForever(EventLog& log, bool lazy, Tracked param)
    CO2_BEG(T::VoidTask, (log, lazy, param), TrackedLocal local;) {
    local.bind(log);
    CO2_AWAIT((TrackedAwaiter{&log}));
    CO2_RETURN();
}
CO2_END

void destroyingASuspendedCoroutineRunsDestructorsInStandardOrder() {
    EventLog log;
    {
        auto task = suspendedForever(log, false, Tracked{log, "param"});
        CHECK(not task.done());
        log.events.clear();
    }
    // 宏把 awaitable 移动进帧，临时对象的析构发生在 clear() 之前；这里看到的是
    // destroy() 销毁帧内那份 awaiter，然后是局部、promise、参数副本。
    EXPECT_EVENTS(log, "awaiter destroyed", "local destroyed", "promise destroyed",
                  "param destroyed");
}

// ---------------------------------------------------------------------------
// coroutine_handle：from_promise / address 往返、done()

void handleRoundTripsThroughPromiseAndAddress() {
    EventLog log;
    auto task = lazyBody(log, true, Tracked{log, "param"});
    auto& promise = task.promise();
    auto const fromPromise =
        co2::coroutine_handle<T::IntPromise>::from_promise(promise);
    CHECK(fromPromise == task.handle);
    CHECK(fromPromise.address() == task.handle.address());
    auto const fromAddress =
        co2::coroutine_handle<T::IntPromise>::from_address(task.handle.address());
    CHECK(&fromAddress.promise() == &promise);
    CHECK(static_cast<bool>(fromAddress));
    CHECK(not co2::coroutine_handle<>{}.operator bool());
}

// ---------------------------------------------------------------------------
// 分配：promise 的 operator new / operator delete /
// get_return_object_on_allocation_failure

struct AllocationStats {
    int allocations{};
    int deallocations{};
    std::size_t allocatedBytes{};
    std::size_t deallocatedBytes{};
    bool failNext{};
};

AllocationStats& allocationStats() {
    static AllocationStats stats;
    return stats;
}

struct CustomAllocTask {
    struct promise_type {
        // 与 get_return_object_on_allocation_failure 配对的 operator new 必须不抛出。
        static void* operator new(std::size_t const size) noexcept {
            if (allocationStats().failNext) {
                allocationStats().failNext = false;
                return nullptr;
            }
            ++allocationStats().allocations;
            allocationStats().allocatedBytes += size;
            return ::operator new(size);
        }
        static void operator delete(void* const pointer, std::size_t const size) {
            ++allocationStats().deallocations;
            allocationStats().deallocatedBytes += size;
            ::operator delete(pointer);
        }
        static CustomAllocTask get_return_object_on_allocation_failure() {
            return CustomAllocTask{nullptr, true};
        }
        CustomAllocTask get_return_object() {
            return CustomAllocTask{
                co2::coroutine_handle<promise_type>::from_promise(*this), false};
        }
        co2::suspend_always initial_suspend() { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };

    co2::coroutine_handle<promise_type> handle;
    bool allocationFailed;

    CustomAllocTask(co2::coroutine_handle<promise_type> handle_,
                    bool const failed) noexcept
        : handle{handle_}, allocationFailed{failed} {}
    CustomAllocTask(CustomAllocTask&& other) noexcept
        : handle{other.handle}, allocationFailed{other.allocationFailed} {
        other.handle = nullptr;
    }
    ~CustomAllocTask() {
        if (handle) handle.destroy();
    }
};

auto customAllocated() CO2_BEG(CustomAllocTask, ()) { CO2_RETURN(); }
CO2_END

void promiseOperatorNewAndAllocationFailureAreHonored() {
    allocationStats() = AllocationStats{};
    {
        auto task = customAllocated();
        CHECK(not task.allocationFailed);
        CHECK(allocationStats().allocations == 1);
        task.handle.resume();
        CHECK(task.handle.done());
    }
    CHECK(allocationStats().deallocations == 1);

    allocationStats().failNext = true;
    auto failed = customAllocated();
    CHECK(failed.allocationFailed);
    CHECK(not failed.handle);
    CHECK(allocationStats().allocations == 1);
}

template <class Value> struct CountingAllocator {
    using value_type = Value;
    AllocationStats* stats;
    explicit CountingAllocator(AllocationStats& stats_) noexcept : stats{&stats_} {}
    template <class U>
    CountingAllocator(CountingAllocator<U> const& other) noexcept
        : stats{other.stats} {}
    Value* allocate(std::size_t const count) {
        ++stats->allocations;
        stats->allocatedBytes += count * sizeof(Value);
        return std::allocator<Value>{}.allocate(count);
    }
    void deallocate(Value* const pointer, std::size_t const count) noexcept {
        ++stats->deallocations;
        stats->deallocatedBytes += count * sizeof(Value);
        std::allocator<Value>{}.deallocate(pointer, count);
    }
    template <class U> struct rebind { using other = CountingAllocator<U>; };
};

template <class Allocator>
auto allocatorAware(Allocator allocator, EventLog& log, bool lazy)
    CO2_BEG_WITH_ALLOCATOR(T::VoidTask, allocator, (log, lazy)) {
    CO2_RETURN();
}
CO2_END

void explicitAllocatorIsUsedForTheFrame() {
    AllocationStats stats;
    EventLog log;
    {
        auto task = allocatorAware(CountingAllocator<unsigned char>{stats}, log, true);
        CHECK(stats.allocations == 1);
        task.resume();
        CHECK(task.done());
    }
    CHECK(stats.deallocations == 1);
}

// 没有 promise operator new、有 get_return_object_on_allocation_failure 的 promise，帧由
// 调用方的 allocator 分配，allocator 以返回空报告失败（禁用异常的工程里常见；开着异常时
// 也照样接受）：拿到失败对象，而不是在空指针上构造帧。
template <class Value> struct NullOnDemandAllocator {
    using value_type = Value;
    bool* failNext;
    explicit NullOnDemandAllocator(bool& failNext_) noexcept : failNext{&failNext_} {}
    template <class U>
    NullOnDemandAllocator(NullOnDemandAllocator<U> const& other) noexcept
        : failNext{other.failNext} {}
    Value* allocate(std::size_t const count) noexcept {
        if (*failNext) return nullptr;
        return static_cast<Value*>(std::malloc(count * sizeof(Value)));
    }
    void deallocate(Value* const pointer, std::size_t) noexcept { std::free(pointer); }
    template <class U> struct rebind { using other = NullOnDemandAllocator<U>; };
};

struct FallibleTask {
    struct promise_type {
        static FallibleTask get_return_object_on_allocation_failure() noexcept {
            return FallibleTask{nullptr};
        }
        FallibleTask get_return_object() noexcept {
            return FallibleTask{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };

    co2::coroutine_handle<promise_type> handle;

    explicit FallibleTask(co2::coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}
    FallibleTask(FallibleTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    FallibleTask(FallibleTask const&) = delete;
    FallibleTask& operator=(FallibleTask const&) = delete;
    FallibleTask& operator=(FallibleTask&&) = delete;
    ~FallibleTask() {
        if (handle) handle.destroy();
    }
};

auto fallibleAllocated(NullOnDemandAllocator<unsigned char> allocator)
    CO2_BEG_WITH_ALLOCATOR(FallibleTask, allocator, ()) {
    CO2_RETURN();
}
CO2_END

void anAllocatorReturningNullYieldsTheFailureObject() {
    auto failNext = false;
    {
        auto task = fallibleAllocated(NullOnDemandAllocator<unsigned char>{failNext});
        CHECK(static_cast<bool>(task.handle));
        task.handle.resume();
        CHECK(task.handle.done());
    }
    failNext = true;
    auto const failed = fallibleAllocated(NullOnDemandAllocator<unsigned char>{failNext});
    CHECK(not failed.handle);
}

// ---------------------------------------------------------------------------
// 成员函数协程（CO2_BEG_MEMBER）。标准把隐式对象参数当作第一个协程参数：promise 的
// 构造函数先收到 *this（左值），然后才是其余参数。协程体是局部类的成员函数，访问不到
// 外层的 this，体内用 self 代替它——与 this 同类型的指针。

struct MemberTask {
    struct promise_type {
        void const* object{}; // 构造函数收到的隐式对象参数的地址
        int firstParameter{-1};
        int result{-1};

        template <class Object, class... Rest>
        promise_type(Object& object_, int& firstParameter_, Rest&...)
            : object{std::addressof(object_)}, firstParameter{firstParameter_} {}
        promise_type() = default;

        MemberTask get_return_object() {
            return MemberTask{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const value) { result = value; }
        void unhandled_exception() { std::terminate(); }
    };

    explicit MemberTask(co2::coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}
    MemberTask(MemberTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    MemberTask(MemberTask const&) = delete;
    MemberTask& operator=(MemberTask const&) = delete;
    MemberTask& operator=(MemberTask&&) = delete;
    ~MemberTask() {
        if (handle) handle.destroy();
    }

    // 运行到完成，返回 co_return 的值。
    int run() {
        while (not handle.done())
            handle.resume();
        return handle.promise().result;
    }

    co2::coroutine_handle<promise_type> handle;
};

struct Accumulator {
    // 非 const 成员函数：经 self 修改成员（含私有成员），成员的修改跨挂起点可见。
    auto add(int amount) CO2_BEG_MEMBER(MemberTask, (amount)) {
        static_assert(std::is_same<decltype(self), Accumulator* const>::value,
                      "self has the type of this");
        self->total += amount;
        CO2_AWAIT(co2::suspend_always{});
        self->total += self->bonus;
        CO2_RETURN(self->total);
    }
    CO2_END

    // const 成员函数：self 指向 const。带局部列表。
    auto peek(int offset) const CO2_BEG_MEMBER(MemberTask, (offset), int seen{};) {
        static_assert(std::is_same<decltype(self), Accumulator const* const>::value,
                      "self is a pointer to const inside a const member function");
        seen = self->total + offset;
        CO2_AWAIT(co2::suspend_always{});
        CO2_RETURN(seen);
    }
    CO2_END

    // 没有参数：promise 只能用 *this 构造，这里的 promise_type 要求至少一个 int 参数，
    // 所以退回默认构造——与标准的"找不到可行的构造函数就默认构造"一致。
    auto current() CO2_BEG_MEMBER(MemberTask, ()) { CO2_RETURN(self->total); }
    CO2_END

    template <class Allocator>
    auto addWithAllocator(Allocator allocator, int amount)
        CO2_BEG_MEMBER_WITH_ALLOCATOR(MemberTask, allocator, (amount), int before{};) {
        before = self->total;
        self->total += amount;
        CO2_RETURN(before);
    }
    CO2_END

    int total{40};

  private:
    int bonus{1};
};

// 接口方法是协程：override / final 说明符跟在尾置返回类型之后，宏插不进去，所以在类内
// 声明、类外用 CO2_BEG_MEMBER 定义。
struct Source {
    virtual ~Source() = default;
    virtual MemberTask next(int step) = 0;
};

struct CountingSource final : Source {
    MemberTask next(int step) override;
    int position{10};
};

auto CountingSource::next(int step) CO2_BEG_MEMBER(MemberTask, (step)) {
    self->position += step;
    CO2_RETURN(self->position);
}
CO2_END

void memberCoroutinesReceiveTheObjectAsTheirFirstParameter() {
    {
        Accumulator accumulator;
        auto task = accumulator.add(1);
        // promise(*this, 参数副本...)：对象是左值、是同一个对象；参数排在它后面。
        CHECK(task.handle.promise().object == &accumulator);
        CHECK(task.handle.promise().firstParameter == 1);
        CHECK(accumulator.total == 40); // 惰性：还没运行
        CHECK(task.run() == 42);
        CHECK(accumulator.total == 42);
    }
    {
        Accumulator const accumulator{};
        auto task = accumulator.peek(2);
        CHECK(task.handle.promise().object == &accumulator);
        CHECK(task.run() == 42);
    }
    {
        Accumulator accumulator;
        auto task = accumulator.current();
        CHECK(task.handle.promise().object == nullptr); // 默认构造的 promise
        CHECK(task.run() == 40);
    }
    {
        CountingSource concrete;
        Source& source = concrete;
        auto task = source.next(5);
        CHECK(task.handle.promise().object == &concrete);
        CHECK(task.run() == 15);
        CHECK(concrete.position == 15);
    }
}

void memberCoroutinesAcceptAnExplicitAllocator() {
    AllocationStats stats;
    {
        Accumulator accumulator;
        auto task =
            accumulator.addWithAllocator(CountingAllocator<unsigned char>{stats}, 2);
        CHECK(stats.allocations == 1);
        // allocator 不在捕获列表里，不是协程参数：promise 收到的是 *this 与 amount。
        CHECK(task.handle.promise().object == &accumulator);
        CHECK(task.handle.promise().firstParameter == 2);
        CHECK(task.run() == 40);
        CHECK(accumulator.total == 42);
    }
    CHECK(stats.deallocations == 1);
}

// ---------------------------------------------------------------------------
// 参数副本：by-value 参数直接移动进帧，恰好一次（[dcl.fct.def.coroutine]/13）。

struct MoveCounter {
    explicit MoveCounter(int& moves_) noexcept : moves{&moves_} {}
    MoveCounter(MoveCounter&& other) noexcept : moves{other.moves} { ++*moves; }
    MoveCounter(MoveCounter const&) = delete;
    MoveCounter& operator=(MoveCounter const&) = delete;
    MoveCounter& operator=(MoveCounter&&) = delete;
    int* moves;
};

auto takesByValue(EventLog& log, bool lazy, MoveCounter counter)
    CO2_BEG(T::VoidTask, (log, lazy, counter)) {
    static_cast<void>(counter);
    CO2_RETURN();
}
CO2_END

void byValueParametersAreMovedIntoTheFrameExactlyOnce() {
    EventLog log;
    auto moves = 0;
    auto task = takesByValue(log, true, MoveCounter{moves});
    CHECK(moves == 1);
    task.resume();
    CHECK(task.done());
    CHECK(moves == 1);
}

// ---------------------------------------------------------------------------
// 超对齐的帧：局部的对齐要求超过 alignof(std::max_align_t) 时，C++14 的 operator new、
// std::allocator 与 promise 的 operator new(size) 都拿不到对齐参数。帧在三条分配路径上
// 都必须手工对齐，释放时归还的字节数与分配时一致。

struct alignas(64) Wide {
    unsigned char bytes[64];
};

bool isAlignedFor(void const* const pointer, std::size_t const alignment) {
    return reinterpret_cast<std::uintptr_t>(pointer) % alignment == 0U;
}

auto wideLocal(EventLog& log, bool lazy, void const*& address)
    CO2_BEG(T::VoidTask, (log, lazy, address), Wide wide;) {
    address = &wide;
    CO2_RETURN();
}
CO2_END

template <class Allocator>
auto wideLocalWithAllocator(Allocator allocator, EventLog& log, bool lazy,
                            void const*& address)
    CO2_BEG_WITH_ALLOCATOR(T::VoidTask, allocator, (log, lazy, address), Wide wide;) {
    address = &wide;
    CO2_RETURN();
}
CO2_END

auto wideLocalWithPromiseNew(void const*& address)
    CO2_BEG(CustomAllocTask, (address), Wide wide;) {
    address = &wide;
    CO2_RETURN();
}
CO2_END

void overAlignedFramesAreAlignedOnEveryAllocationPath() {
    // 同时保留多个帧：单个分配碰巧对齐说明不了问题。
    constexpr std::size_t count = 16U;
    {
        EventLog log;
        std::vector<void const*> addresses(count);
        std::vector<T::VoidTask> tasks;
        for (auto index = std::size_t{}; index != count; ++index)
            tasks.push_back(wideLocal(log, true, addresses[index]));
        for (auto index = std::size_t{}; index != count; ++index) {
            tasks[index].resume();
            CHECK(tasks[index].done());
            CHECK(isAlignedFor(addresses[index], alignof(Wide)));
        }
    }
    {
        AllocationStats stats;
        {
            EventLog log;
            std::vector<void const*> addresses(count);
            std::vector<T::VoidTask> tasks;
            for (auto index = std::size_t{}; index != count; ++index)
                tasks.push_back(wideLocalWithAllocator(
                    CountingAllocator<unsigned char>{stats}, log, true,
                    addresses[index]));
            for (auto index = std::size_t{}; index != count; ++index) {
                tasks[index].resume();
                CHECK(isAlignedFor(addresses[index], alignof(Wide)));
            }
            CHECK(stats.allocations == static_cast<int>(count));
        }
        CHECK(stats.deallocations == static_cast<int>(count));
        CHECK(stats.allocatedBytes == stats.deallocatedBytes);
    }
    {
        allocationStats() = AllocationStats{};
        {
            std::vector<void const*> addresses(count);
            std::vector<CustomAllocTask> tasks;
            for (auto index = std::size_t{}; index != count; ++index)
                tasks.push_back(wideLocalWithPromiseNew(addresses[index]));
            for (auto index = std::size_t{}; index != count; ++index) {
                tasks[index].handle.resume();
                CHECK(isAlignedFor(addresses[index], alignof(Wide)));
            }
            CHECK(allocationStats().allocations == static_cast<int>(count));
        }
        CHECK(allocationStats().deallocations == static_cast<int>(count));
        CHECK(allocationStats().allocatedBytes == allocationStats().deallocatedBytes);
    }
}

// ---------------------------------------------------------------------------
// 局部跨挂起点存活；参数以引用捕获时是同一个对象

auto accumulate(EventLog& log, bool lazy, int& external)
    CO2_BEG(T::IntTask, (log, lazy, external), int total{};) {
    total += 1;
    external += 10;
    CO2_AWAIT(co2::suspend_always{});
    total += 2;
    external += 10;
    CO2_AWAIT(co2::suspend_always{});
    CO2_RETURN(total);
}
CO2_END

void localsAndReferenceParametersSurviveSuspension() {
    EventLog log;
    auto external = 0;
    auto task = accumulate(log, false, external);
    task.resume();
    task.resume();
    CHECK(task.done());
    CHECK(task.promise().result == 3);
    CHECK(external == 20);
}

// ---------------------------------------------------------------------------
// [stmt.return.coroutine]：co_return 先调 return_value / return_void，再 goto
// final-suspend——体内仍存活的局部（栈上的、帧上的）全部在 final_suspend 之前、按声明的
// 逆序析构。尤其是栈上局部的析构函数仍能读帧上局部，final_suspend 不挂起时帧此时
// 还没有释放。

std::vector<std::string> returnOrderEvents;

struct ReturnOrderTask {
    struct promise_type {
        struct FinalAwaiter {
            bool await_ready() const noexcept {
                returnOrderEvents.emplace_back("final_suspend");
                return true;
            }
            void await_suspend(co2::coroutine_handle<>) const noexcept {}
            void await_resume() const noexcept {}
        };

        ReturnOrderTask get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        FinalAwaiter final_suspend() noexcept { return {}; }
        void return_void() noexcept { returnOrderEvents.emplace_back("return_void"); }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept { std::abort(); }
#endif
    };
};

struct NamedLocal {
    explicit NamedLocal(char const* name_, NamedLocal const* peer_ = nullptr) noexcept
        : name{name_}, peer{peer_} {}
    NamedLocal(NamedLocal const&) = delete;
    NamedLocal& operator=(NamedLocal const&) = delete;
    ~NamedLocal() {
        std::string event = std::string{"~"} + name;
        // 读的是帧上的另一个局部：帧若已释放，这里就是释放后使用（ASan 下直接报错）。
        if (peer != nullptr) event += std::string{" sees "} + peer->name;
        returnOrderEvents.push_back(event);
    }

    char const* name;
    NamedLocal const* peer;
};

auto returnsFromANestedScope(bool early)
    CO2_BEG(ReturnOrderTask, (early), NamedLocal frameLocal{"frame-local"};) {
    NamedLocal outer{"outer", &frameLocal};
    {
        NamedLocal inner{"inner", &frameLocal};
        if (early) CO2_RETURN();
    }
    returnOrderEvents.emplace_back("end of body");
}
CO2_END

void coReturnDestroysEveryLocalBeforeFinalSuspend() {
    returnOrderEvents.clear();
    returnsFromANestedScope(true);
    std::vector<std::string> const early{"return_void", "~inner sees frame-local",
                                         "~outer sees frame-local", "~frame-local",
                                         "final_suspend"};
    CHECK(returnOrderEvents == early);

    // 流出函数体的末尾：局部同样全部先于 final_suspend 析构。
    returnOrderEvents.clear();
    returnsFromANestedScope(false);
    std::vector<std::string> const natural{"~inner sees frame-local", "end of body",
                                           "~outer sees frame-local", "return_void",
                                           "~frame-local", "final_suspend"};
    CHECK(returnOrderEvents == natural);
}

// ---------------------------------------------------------------------------
// await 表达式里的临时对象（设计稿 D10）：标准让它们活到 await_resume 之后；co2 只把
// awaiter 放进帧，其余临时对象在 if 条件结束时析构——但至少要活过构造 awaiter 与第一次
// await_ready（codex2#1）。
//
// 只记事件、比较先后，不读临时对象本身（codex3#6）：若析构又提前到 await_ready 之前，
// 在 await_ready 里读它就是读已经析构的对象，测试自身成了未定义行为。

std::vector<std::string> temporaryEvents;

struct TemporaryInTheAwaitExpression {
    TemporaryInTheAwaitExpression() = default;
    TemporaryInTheAwaitExpression(TemporaryInTheAwaitExpression const&) = delete;
    TemporaryInTheAwaitExpression&
    operator=(TemporaryInTheAwaitExpression const&) = delete;
    ~TemporaryInTheAwaitExpression() { temporaryEvents.emplace_back("~temporary"); }
};

struct LoggingAwaiter {
    bool ready;

    bool await_ready() const {
        temporaryEvents.emplace_back("await_ready");
        return ready;
    }
    bool await_suspend(co2::coroutine_handle<>) const noexcept { return false; }
    int await_resume() const {
        temporaryEvents.emplace_back("await_resume");
        return 1;
    }
};

LoggingAwaiter awaiterWithATemporary(TemporaryInTheAwaitExpression const&,
                                     bool const ready) {
    return LoggingAwaiter{ready};
}

auto awaitsWithATemporary(bool ready) CO2_BEG(co2::Task<int>, (ready), int value = 0;) {
    CO2_AWAIT_SET(value, awaiterWithATemporary(TemporaryInTheAwaitExpression{}, ready));
    CO2_RETURN(value);
}
CO2_END

void temporariesInTheAwaitExpressionOutliveAwaitReady() {
    for (auto const ready : {true, false}) {
        temporaryEvents.clear();
        CHECK(*co2::syncWait(awaitsWithATemporary(ready)) == 1);
        std::vector<std::string> const expected{"await_ready", "~temporary",
                                                "await_resume"};
        CHECK(temporaryEvents == expected);
    }
}

// ---------------------------------------------------------------------------
// promise 的两种存放方式（见 coroutine_handle.hpp 的 PromiseStorage）：标准布局的
// promise 是 union 成员，按名字访问；其余的放在字节数组里、经 launder 取回。两条路径
// 上 promise 都由帧构造与销毁，句柄与 promise 互相换算得到的是同一个对象。

static_assert(std::is_standard_layout<co2::Task<int>::promise_type>::value &&
                  std::is_standard_layout<co2::Task<>::promise_type>::value &&
                  std::is_standard_layout<co2::Generator<int>::promise_type>::value &&
                  std::is_standard_layout<co2::AsyncGenerator<int>::promise_type>::value,
              "the library's promises take the launder-free path");

int mixedAccessPromisesAlive = 0;

template <bool StandardLayout> struct LayoutProbe;

template <bool StandardLayout> struct LayoutProbePromise;

// 公有与私有数据成员混用：不是标准布局。
template <> struct LayoutProbePromise<false> {
    LayoutProbePromise() noexcept { ++mixedAccessPromisesAlive; }
    ~LayoutProbePromise() { --mixedAccessPromisesAlive; }
    LayoutProbe<false> get_return_object() noexcept;
    co2::suspend_always initial_suspend() noexcept { return {}; }
    co2::suspend_always final_suspend() noexcept { return {}; }
    void return_value(int v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() noexcept { std::abort(); }
#endif
    int value{};
    int tag() const noexcept { return marker; }

  private:
    int marker{7};
};

template <> struct LayoutProbePromise<true> {
    LayoutProbePromise() noexcept { ++mixedAccessPromisesAlive; }
    ~LayoutProbePromise() { --mixedAccessPromisesAlive; }
    LayoutProbe<true> get_return_object() noexcept;
    co2::suspend_always initial_suspend() noexcept { return {}; }
    co2::suspend_always final_suspend() noexcept { return {}; }
    void return_value(int v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
    void unhandled_exception() noexcept { std::abort(); }
#endif
    int value{};
};

static_assert(not std::is_standard_layout<LayoutProbePromise<false>>::value,
              "this promise takes the byte-array path");
static_assert(std::is_standard_layout<LayoutProbePromise<true>>::value,
              "this promise takes the union path");

template <bool StandardLayout> struct LayoutProbe {
    using promise_type = LayoutProbePromise<StandardLayout>;
    co2::coroutine_handle<promise_type> handle;
};

LayoutProbe<false> LayoutProbePromise<false>::get_return_object() noexcept {
    return {co2::coroutine_handle<LayoutProbePromise>::from_promise(*this)};
}

LayoutProbe<true> LayoutProbePromise<true>::get_return_object() noexcept {
    return {co2::coroutine_handle<LayoutProbePromise>::from_promise(*this)};
}

auto probeNonStandardLayout(int v) CO2_BEG(LayoutProbe<false>, (v)) {
    CO2_AWAIT(co2::suspend_always{});
    CO2_RETURN(v + 1);
}
CO2_END

auto probeStandardLayout(int v) CO2_BEG(LayoutProbe<true>, (v)) {
    CO2_AWAIT(co2::suspend_always{});
    CO2_RETURN(v + 2);
}
CO2_END

void checkProbeTag(LayoutProbePromise<false> const& promise) { CHECK(promise.tag() == 7); }
void checkProbeTag(LayoutProbePromise<true> const&) {}

template <class Probe> void runLayoutProbe(Probe probe, int const expected) {
    using Promise = typename Probe::promise_type;
    auto const handle = probe.handle;
    CHECK(mixedAccessPromisesAlive == 1);
    auto& promise = handle.promise();
    CHECK(co2::coroutine_handle<Promise>::from_promise(promise) == handle);
    CHECK(&co2::coroutine_handle<Promise>::from_address(handle.address()).promise() ==
          &promise);
    handle.resume();
    handle.resume();
    CHECK(handle.done() && handle.promise().value == expected);
    checkProbeTag(handle.promise());
    handle.destroy();
    CHECK(mixedAccessPromisesAlive == 0);
}

void promisesOfEitherLayoutLiveInTheFrame() {
    runLayoutProbe(probeNonStandardLayout(40), 41);
    runLayoutProbe(probeStandardLayout(40), 42);
}

} // namespace

int main() {
    lazyCoroutineFollowsTheStandardOrder();
    eagerCoroutineRunsInsideTheRamp();
    returnVoidAndFallingOffTheEndBothCallReturnVoid();
#if CO2_HAS_EXCEPTIONS
    bodyExceptionsReachUnhandledException();
    localsAreDestroyedBeforeUnhandledException();
    rethrowingUnhandledExceptionLeavesTheCoroutineAtFinalSuspend();
    exceptionsBeforeTheInitialAwaitResumePropagateToTheCaller();
    aFrameThatFailsHalfwayThroughConstructionIsRolledBack();
    initialAwaitResumeExceptionsReachUnhandledException();
#else
    aPromiseNeedsNoUnhandledExceptionWithoutExceptions();
#endif
    awaitSuspendReturningVoidSuspends();
    readyAwaiterNeverSuspends();
    awaitSuspendReturningFalseResumesImmediately();
    awaitSuspendReturningTrueSuspends();
    awaitSuspendReturningAHandleTransfersControl();
    noopCoroutineReturnsControlToTheResumer();
#if CO2_HAS_EXCEPTIONS
    awaiterExceptionsAreDeliveredIntoTheBody();
#endif
    awaitTransformAppliesToCoAwaitOnly();
    operatorCoAwaitIsLookedUpAsMemberThenAdl();
    lvalueAwaitersAreUsedInPlace();
    notSuspendingAtFinalSuspendDestroysTheCoroutineState();
    finalAwaiterIsResumedWhenFinalSuspendDoesNotSuspend();
    destroyingASuspendedCoroutineRunsDestructorsInStandardOrder();
    handleRoundTripsThroughPromiseAndAddress();
    promiseOperatorNewAndAllocationFailureAreHonored();
    explicitAllocatorIsUsedForTheFrame();
    anAllocatorReturningNullYieldsTheFailureObject();
    memberCoroutinesReceiveTheObjectAsTheirFirstParameter();
    memberCoroutinesAcceptAnExplicitAllocator();
    byValueParametersAreMovedIntoTheFrameExactlyOnce();
    overAlignedFramesAreAlignedOnEveryAllocationPath();
    localsAndReferenceParametersSurviveSuspension();
    coReturnDestroysEveryLocalBeforeFinalSuspend();
    promisesOfEitherLayoutLiveInTheFrame();
    temporariesInTheAwaitExpressionOutliveAwaitReady();
}
