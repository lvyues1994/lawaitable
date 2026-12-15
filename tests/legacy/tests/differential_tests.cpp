// 差分测试（C++20）：同一份 promise / awaiter 类型（trace.hpp）分别由 co2
// 宏协程 与真正的 co_await 协程驱动，逐场景比对协议调用序列。协程体是两份（宏 vs
// 语法）， promise 与 awaiter 代码字面共享。

#include <coroutine>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "co2/async_generator.hpp"
#include "co2/coroutine.hpp"
#include "co2/generator.hpp"
#include "co2/task.hpp"
#include "trace.hpp"

namespace {

using trace::EventLog;
using trace::Tracked;
using trace::TrackedLocal;

struct Co2Lib {
    template <class P = void> using Handle = co2::coroutine_handle<P>;
    using SuspendAlways = co2::suspend_always;
    using SuspendNever = co2::suspend_never;
};

struct StdLib {
    template <class P = void> using Handle = std::coroutine_handle<P>;
    using SuspendAlways = std::suspend_always;
    using SuspendNever = std::suspend_never;
};

using C = trace::Types<Co2Lib>;
using S = trace::Types<StdLib>;

// 真正拼作 operator co_await 的 awaitable：C++20 构建下 co2 也必须找到它们。
template <class Lib> struct RealMemberAwaitable {
    EventLog* log;
    typename trace::Types<Lib>::SuspendVoid operator co_await() const {
        log->add("member operator co_await");
        return typename trace::Types<Lib>::SuspendVoid{log, "wrapped", true, nullptr};
    }
};

template <class Lib> struct RealAdlAwaitable { EventLog* log; };

template <class Lib>
typename trace::Types<Lib>::SuspendVoid
operator co_await(RealAdlAwaitable<Lib> const& awaitable) {
    awaitable.log->add("adl operator co_await");
    return typename trace::Types<Lib>::SuspendVoid{awaitable.log, "wrapped", true,
                                                   nullptr};
}

void compare(char const* const name, EventLog const& co2Log, EventLog const& stdLog) {
    if (co2Log.events == stdLog.events) return;
    std::cerr << "differential mismatch in scenario " << name << "\n  co2:\n";
    for (auto const& event : co2Log.events)
        std::cerr << "    " << event << '\n';
    std::cerr << "  std:\n";
    for (auto const& event : stdLog.events)
        std::cerr << "    " << event << '\n';
    std::exit(EXIT_FAILURE);
}

// ---------------------------------------------------------------------------
// 场景 1：惰性协程的完整生命周期（参数副本、promise 构造、局部、co_return、destroy）

auto co2Lazy(EventLog& log, bool lazy, Tracked param)
    CO2_BEG(C::IntTask, (log, lazy, param), TrackedLocal local;) {
    local.bind(log);
    log.add("body start");
    CO2_AWAIT(co2::suspend_always{});
    log.add("body resumed");
    CO2_RETURN(42);
}
CO2_END

S::IntTask stdLazy(EventLog& log, [[maybe_unused]] bool lazy,
                   [[maybe_unused]] Tracked param) {
    TrackedLocal local;
    local.bind(log);
    log.add("body start");
    co_await std::suspend_always{};
    log.add("body resumed");
    co_return 42;
}

template <class Task, class Make> EventLog runLifecycle(Make make, bool const lazy) {
    EventLog log;
    {
        Task task = make(log, lazy, Tracked{log, "param"});
        log.add("-- returned to caller");
        if (lazy) {
            task.resume();
            log.add("-- first resume returned");
        }
        task.resume();
        log.add(task.done() ? "-- done" : "-- not done");
        log.add("result " + trace::intToString(task.promise().result));
    }
    log.add("-- owner destroyed");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 2：await_suspend 的三种返回类型 + 停放的句柄

auto co2Suspends(EventLog& log, bool lazy, co2::coroutine_handle<>& parked,
                 bool boolResult)
    CO2_BEG(C::VoidTask, (log, lazy, parked, boolResult), int value{};) {
    CO2_AWAIT_SET(value, (C::SuspendVoid{&log, "v", false, &parked}));
    log.add("value " + trace::intToString(value));
    CO2_AWAIT((C::SuspendBool{&log, boolResult, &parked}));
    log.add("after bool");
    CO2_RETURN();
}
CO2_END

S::VoidTask stdSuspends(EventLog& log, [[maybe_unused]] bool lazy,
                        std::coroutine_handle<>& parked, bool boolResult) {
    int value = co_await S::SuspendVoid{&log, "v", false, &parked};
    log.add("value " + trace::intToString(value));
    co_await S::SuspendBool{&log, boolResult, &parked};
    log.add("after bool");
    co_return;
}

template <class Task, class Handle, class Make>
EventLog runSuspends(Make make, bool const boolResult) {
    EventLog log;
    auto parked = Handle{};
    Task task = make(log, false, parked, boolResult);
    log.add(task.done() ? "-- done" : "-- suspended");
    while (not task.done()) {
        log.add("-- resuming parked");
        auto const next = parked;
        parked = nullptr;
        next.resume();
    }
    return log;
}

// ---------------------------------------------------------------------------
// 场景 3：对称转移

auto co2Target(EventLog& log, bool lazy) CO2_BEG(C::VoidTask, (log, lazy)) {
    log.add("target body");
    CO2_RETURN();
}
CO2_END

S::VoidTask stdTarget(EventLog& log, [[maybe_unused]] bool lazy) {
    log.add("target body");
    co_return;
}

auto co2Transfer(EventLog& log, bool lazy, co2::coroutine_handle<> target,
                 co2::coroutine_handle<>& parked)
    CO2_BEG(C::VoidTask, (log, lazy, target, parked)) {
    CO2_AWAIT((C::SuspendTransfer{&log, target, &parked}));
    log.add("source resumed");
    CO2_RETURN();
}
CO2_END

S::VoidTask stdTransfer(EventLog& log, [[maybe_unused]] bool lazy,
                        std::coroutine_handle<> target,
                        std::coroutine_handle<>& parked) {
    co_await S::SuspendTransfer{&log, target, &parked};
    log.add("source resumed");
    co_return;
}

template <class Task, class Handle, class MakeTarget, class MakeSource>
EventLog runTransfer(MakeTarget makeTarget, MakeSource makeSource) {
    EventLog log;
    Task target = makeTarget(log, true);
    auto parked = Handle{};
    Task source = makeSource(log, false, target.handle, parked);
    log.add(target.done() ? "-- target done" : "-- target pending");
    log.add(source.done() ? "-- source done" : "-- source pending");
    parked.resume();
    log.add(source.done() ? "-- source done" : "-- source pending");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 4：await_transform、co_yield、operator co_await

auto co2Transforms(EventLog& log, bool lazy, int& sum)
    CO2_BEG(C::IntTask, (log, lazy, sum), int value{};) {
    CO2_AWAIT_SET(value, 21);
    sum += value;
    CO2_YIELD(value);
    CO2_AWAIT_SET(value, (RealMemberAwaitable<Co2Lib>{&log}));
    sum += value;
    CO2_AWAIT_SET(value, (RealAdlAwaitable<Co2Lib>{&log}));
    sum += value;
    CO2_RETURN(sum);
}
CO2_END

S::IntTask stdTransforms(EventLog& log, [[maybe_unused]] bool lazy, int& sum) {
    int value = co_await 21;
    sum += value;
    co_yield value;
    value = co_await RealMemberAwaitable<StdLib>{&log};
    sum += value;
    value = co_await RealAdlAwaitable<StdLib>{&log};
    sum += value;
    co_return sum;
}

template <class Task, class Make> EventLog runTransforms(Make make) {
    EventLog log;
    auto sum = 0;
    Task task = make(log, false, sum);
    log.add(task.done() ? "-- done" : "-- suspended at yield");
    task.resume();
    log.add("result " + trace::intToString(task.promise().result));
    return log;
}

// ---------------------------------------------------------------------------
// 场景 5：异常离开协程体（局部先销毁，再 unhandled_exception）

auto co2Throws(EventLog& log, bool lazy)
    CO2_BEG(C::VoidTask, (log, lazy), TrackedLocal local;) {
    local.bind(log);
    throw std::runtime_error{"boom"};
}
CO2_END

S::VoidTask stdThrows(EventLog& log, [[maybe_unused]] bool lazy) {
    TrackedLocal local;
    local.bind(log);
    throw std::runtime_error{"boom"};
    co_return; // 让它成为协程（不可达）
}

template <class Task, class Make> EventLog runThrows(Make make) {
    EventLog log;
    Task task = make(log, false);
    log.add(task.done() ? "-- done" : "-- suspended");
    log.add(task.promise().error ? "-- exception captured" : "-- no exception");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 6：destroy() 挂起中的协程

auto co2Parked(EventLog& log, bool lazy, Tracked param)
    CO2_BEG(C::VoidTask, (log, lazy, param), TrackedLocal local;) {
    local.bind(log);
    CO2_AWAIT(co2::suspend_always{});
    CO2_RETURN();
}
CO2_END

S::VoidTask stdParked(EventLog& log, [[maybe_unused]] bool lazy,
                      [[maybe_unused]] Tracked param) {
    TrackedLocal local;
    local.bind(log);
    co_await std::suspend_always{};
    co_return;
}

template <class Task, class Make> EventLog runDestroyWhileSuspended(Make make) {
    EventLog log;
    {
        Task task = make(log, false, Tracked{log, "param"});
        log.add("-- destroying");
    }
    return log;
}

// ---------------------------------------------------------------------------
// 场景 7：final_suspend 不挂起，协程状态自动销毁

auto co2Fire(EventLog& log, Tracked param)
    CO2_BEG(C::FireAndForget, (log, param), TrackedLocal local;) {
    local.bind(log);
    log.add("body");
    CO2_RETURN();
}
CO2_END

S::FireAndForget stdFire(EventLog& log, [[maybe_unused]] Tracked param) {
    TrackedLocal local;
    local.bind(log);
    log.add("body");
    co_return;
}

template <class Make> EventLog runFire(Make make) {
    EventLog log;
    make(log, Tracked{log, "param"});
    log.add("-- returned");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 8：initial awaiter 的 await_resume 抛出（进入 unhandled_exception，帧保留）

auto co2StartThrows(EventLog& log, bool lazy)
    CO2_BEG(C::StartThrowsTask, (log, lazy)) {
    log.add("body");
    CO2_RETURN();
}
CO2_END

S::StartThrowsTask stdStartThrows(EventLog& log, [[maybe_unused]] bool lazy) {
    log.add("body");
    co_return;
}

// ---------------------------------------------------------------------------
// 场景 9：final_suspend 不挂起（await_ready 为真 / await_suspend 返回 false）时仍然
// 求值 final awaiter 的 await_resume

auto co2Detached(EventLog& log, bool finalReady)
    CO2_BEG(C::Detached, (log, finalReady)) {
    log.add("body");
    CO2_RETURN();
}
CO2_END

S::Detached stdDetached(EventLog& log, [[maybe_unused]] bool finalReady) {
    log.add("body");
    co_return;
}

template <class Make> EventLog runDetached(Make make, bool const finalReady) {
    EventLog log;
    make(log, finalReady);
    log.add("-- returned");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 10：聚合类型的 promise。C++20 起聚合可以用圆括号初始化（P0960），而
// [dcl.fct.def.coroutine]/5.7 按构造函数重载决议选参数：
//   - GCC 与 Clang 按直接初始化判断，拿第一个参数去初始化聚合 promise 的第一个成员（7）；
//   - MSVC 严格做构造函数重载决议，聚合没有匹配的构造函数，退回默认初始化（-1）。
// co2 按 is_constructible 判断，与 GCC / Clang 一致（固定核对 7），这也是库自己的 promise
// 类型不能是聚合的原因（见本文件末尾的静态断言）；原生一侧接受 7 或 -1。

template <class Lib> struct AggregateTask {
    struct promise_type {
        int firstMember = -1;

        AggregateTask get_return_object() { return AggregateTask{firstMember}; }
        typename Lib::SuspendNever initial_suspend() noexcept { return {}; }
        typename Lib::SuspendNever final_suspend() noexcept { return {}; }
        void return_void() {}
        void unhandled_exception() {}
    };

    int promiseFirstMember;
};

auto co2Aggregate(int value) CO2_BEG(AggregateTask<Co2Lib>, (value)) {
    static_cast<void>(value);
    CO2_RETURN();
}
CO2_END

AggregateTask<StdLib> stdAggregate([[maybe_unused]] int value) { co_return; }

template <class Make> EventLog runAggregate(Make make) {
    EventLog log;
    log.add("promise first member " + trace::intToString(make(7).promiseFirstMember));
    return log;
}

EventLog aggregateLog(int const member) {
    EventLog log;
    log.add("promise first member " + trace::intToString(member));
    return log;
}

void compareAggregate(EventLog const& co2Log, EventLog const& stdLog) {
    compare("aggregate promise is initialized from the parameters (co2)", co2Log,
            aggregateLog(7));
    if (stdLog.events == aggregateLog(-1).events) return;
    compare("aggregate promise is initialized from the parameters", co2Log, stdLog);
}

// ---------------------------------------------------------------------------
// 场景 11：成员函数协程。隐式对象参数是第一个协程参数：promise 的构造函数先收到 *this
// （左值），再是其余参数；体内访问的是同一个对象。

template <class Lib> struct MemberProbe {
    struct promise_type {
        EventLog* log;

        template <class Object, class... Rest>
        promise_type(Object& object, EventLog& log_, int& amount, Rest&...)
            : log{&log_} {
            log->add("promise(object value=" + trace::intToString(object.value) +
                     ", amount=" + trace::intToString(amount) + ")");
        }

        MemberProbe get_return_object() { return {}; }
        typename Lib::SuspendNever initial_suspend() noexcept { return {}; }
        typename Lib::SuspendNever final_suspend() noexcept { return {}; }
        void return_void() { log->add("return_void"); }
        void unhandled_exception() {}
    };
};

struct Co2Widget {
    auto bump(EventLog& log, int amount)
        CO2_BEG_MEMBER(MemberProbe<Co2Lib>, (log, amount)) {
        self->value += amount;
        log.add("body value=" + trace::intToString(self->value));
        CO2_RETURN();
    }
    CO2_END

    auto read(EventLog& log, int amount) const
        CO2_BEG_MEMBER(MemberProbe<Co2Lib>, (log, amount)) {
        log.add("const body value=" + trace::intToString(self->value + amount));
        CO2_RETURN();
    }
    CO2_END

    int value{7};
};

struct StdWidget {
    MemberProbe<StdLib> bump(EventLog& log, int amount) {
        value += amount;
        log.add("body value=" + trace::intToString(value));
        co_return;
    }

    MemberProbe<StdLib> read(EventLog& log, int amount) const {
        log.add("const body value=" + trace::intToString(value + amount));
        co_return;
    }

    int value{7};
};

template <class Widget> EventLog runMember() {
    EventLog log;
    Widget widget;
    widget.bump(log, 3);
    log.add("-- after bump value=" + trace::intToString(widget.value));
    auto const& constWidget = widget;
    constWidget.read(log, 1);
    return log;
}

// ---------------------------------------------------------------------------
// 场景 12：co_await 左值。awaiter 就是那个对象本身，协议调用不落在副本上。

template <class Lib> struct IdentityAwaiter {
    explicit IdentityAwaiter(EventLog& log_) : log{&log_} {}
    IdentityAwaiter(IdentityAwaiter const&) = delete;
    IdentityAwaiter& operator=(IdentityAwaiter const&) = delete;

    bool await_ready() {
        log->add(std::string{"await_ready on "} + where());
        return false;
    }
    bool await_suspend(typename Lib::template Handle<>) {
        log->add(std::string{"await_suspend on "} + where());
        return false;
    }
    void await_resume() { log->add(std::string{"await_resume on "} + where()); }

    char const* where() const { return this == original ? "the original" : "a copy"; }

    EventLog* log;
    IdentityAwaiter const* original{this};
};

auto co2AwaitsLvalue(EventLog& log, bool lazy, IdentityAwaiter<Co2Lib>& awaiter)
    CO2_BEG(C::VoidTask, (log, lazy, awaiter)) {
    CO2_AWAIT(awaiter);
    CO2_AWAIT(awaiter);
    CO2_RETURN();
}
CO2_END

S::VoidTask stdAwaitsLvalue([[maybe_unused]] EventLog& log, [[maybe_unused]] bool lazy,
                            IdentityAwaiter<StdLib>& awaiter) {
    co_await awaiter;
    co_await awaiter;
    co_return;
}

template <class Lib, class Task, class Make> EventLog runAwaitsLvalue(Make make) {
    EventLog log;
    IdentityAwaiter<Lib> awaiter{log};
    Task task = make(log, false, awaiter);
    log.add(task.done() ? "-- done" : "-- not done");
    return log;
}

template <class Task, class Make> EventLog runStartThrows(Make make, bool const lazy) {
    EventLog log;
    {
        Task task = make(log, lazy);
        log.add("-- returned to caller");
        if (lazy) {
            try {
                task.resume();
                log.add("-- resume returned");
            } catch (std::runtime_error const&) {
                log.add("-- resume threw");
            }
        }
        log.add(task.done() ? "-- done" : "-- not done");
        log.add(task.promise().error ? "-- exception captured" : "-- no exception");
    }
    log.add("-- owner destroyed");
    return log;
}

// ---------------------------------------------------------------------------
// 场景 13：协程按值返回，但 get_return_object() 返回 promise 内部成员的左值引用。
// co2 在 initial_suspend 之前完成复制，协程体后续修改该成员不会改变返回值；
// final_suspend 自销毁帧时也不会在帧释放后解引用成员。
//
// 原生协程在这里不一致。get_return_object() 的类型是引用、与协程的返回类型不同时，
// 返回对象何时从它初始化，[dcl.fct.def.coroutine]/7 的措辞没有说清（CWG 2563，尚未
// 决议）：
//   - GCC 13 / 14、Clang 18：调用 get_return_object() 时当场转换；
//   - GCC 15 / 16、MSVC：按 CWG 2563 的提议决议，协程第一次回到调用方时才 return gro，
//     这时协程体已经跑过，读到的是它改过之后的成员；若 final_suspend 自销毁了协程帧，
//     return gro 解引用的就是已释放内存（MSVC Debug 堆填成 0xDDDDDDDD = -572662307）。
// co2 当场转换（含自销毁帧），这一点固定核对；原生一侧先在保留帧上量出是哪一种，延迟转换
// 下不再执行自销毁帧的悬空解引用，场景 14 里引用形式的原生代理也统一保留帧到返回后销毁。

enum class ReferenceGro { eager, late };

template <class Lib, bool RetainFrame> struct PromiseMemberTicket {
    int number;
    struct promise_type;
};

template <class Lib, bool RetainFrame>
struct PromiseMemberTicket<Lib, RetainFrame>::promise_type {
    PromiseMemberTicket ticket{1};
    PromiseMemberTicket& get_return_object() noexcept { return ticket; }
    typename Lib::SuspendNever initial_suspend() noexcept { return {}; }
    typename std::conditional<RetainFrame, typename Lib::SuspendAlways,
                              typename Lib::SuspendNever>::type
    final_suspend() noexcept {
        return {};
    }
    void return_value(int const next) noexcept { ticket.number = next; }
    void unhandled_exception() noexcept {}
};

std::coroutine_handle<> lastStdRetainedTicketFrame{};

struct TrackedStdTicket {
    int number;
    struct promise_type;
};

struct TrackedStdTicket::promise_type {
    TrackedStdTicket ticket{1};
    TrackedStdTicket& get_return_object() noexcept {
        lastStdRetainedTicketFrame = std::coroutine_handle<promise_type>::from_promise(*this);
        return ticket;
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_value(int const next) noexcept { ticket.number = next; }
    void unhandled_exception() noexcept {}
};

auto co2RetainedTicket(co2::coroutine_handle<>& cleanup)
    CO2_BEG((PromiseMemberTicket<Co2Lib, true>), (cleanup)) {
    cleanup = _co2_context.handle();
    CO2_RETURN(9);
}
CO2_END

auto co2SelfDestroyingTicket() CO2_BEG((PromiseMemberTicket<Co2Lib, false>), ()) {
    CO2_RETURN(9);
}
CO2_END

TrackedStdTicket stdRetainedTicket() { co_return 9; }

PromiseMemberTicket<StdLib, false> stdSelfDestroyingTicket() { co_return 9; }

EventLog runCo2MemberTicket() {
    EventLog log;
    co2::coroutine_handle<> cleanup;
    auto const retained = co2RetainedTicket(cleanup);
    log.add("retained " + trace::intToString(retained.number));
    cleanup.destroy();
    auto const destroyed = co2SelfDestroyingTicket();
    log.add("self-destroying " + trace::intToString(destroyed.number));
    return log;
}

EventLog memberTicketLog(int const number) {
    EventLog log;
    log.add("retained " + trace::intToString(number));
    log.add("self-destroying " + trace::intToString(number));
    return log;
}

// 协程体把成员从 1 改成 9：当场复制得到 1，延迟到返回时才复制得到 9。返回原生一侧的做法。
ReferenceGro compareMemberTicket(EventLog const& co2Log) {
    compare("value return initialized from promise member reference before body runs "
            "(co2 against the eager copy)",
            co2Log, memberTicketLog(1));

    auto const retained = stdRetainedTicket();
    lastStdRetainedTicketFrame.destroy();
    if (retained.number == 9) return ReferenceGro::late;

    EventLog stdLog;
    stdLog.add("retained " + trace::intToString(retained.number));
    auto const destroyed = stdSelfDestroyingTicket();
    stdLog.add("self-destroying " + trace::intToString(destroyed.number));
    compare("value return initialized from promise member reference before body runs",
            co2Log, stdLog);
    return ReferenceGro::eager;
}

// ---------------------------------------------------------------------------
// 场景 14：协程声明返回引用 Box&，get_return_object() 返回代理（promise 成员左值引用、
// 纯右值代理、右值引用代理）。co2 里代理到 Box& 的转换发生在 initial_suspend 之前。
// 引用形式的两种代理在原生协程里转换时机不一致（见场景 13），由 checkReferenceProxies
// 单独核对，不进差分序列。

struct RefBox {
    int id;
};

struct RefProxy {
    RefBox* target;
    operator RefBox&() const noexcept { return *target; }
};

RefBox boxOne{1};
RefBox boxTwo{2};
co2::coroutine_handle<> lastCo2ProxyRefFrame{};
std::coroutine_handle<> lastStdProxyRefFrame{};
std::coroutine_handle<> lastStdRvalueProxyRefFrame{};
std::coroutine_handle<> lastStdDualProxyFrame{};

struct Co2ProxyRefPromise {
    RefProxy proxy{&boxOne};
    RefProxy& get_return_object() noexcept {
        lastCo2ProxyRefFrame = co2::coroutine_handle<Co2ProxyRefPromise>::from_promise(*this);
        return proxy;
    }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept { proxy.target = &boxTwo; }
    void unhandled_exception() noexcept {}
};

struct StdProxyRefPromise {
    RefProxy proxy{&boxOne};
    RefProxy& get_return_object() noexcept {
        lastStdProxyRefFrame = std::coroutine_handle<StdProxyRefPromise>::from_promise(*this);
        return proxy;
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept { proxy.target = &boxTwo; }
    void unhandled_exception() noexcept {}
};

struct Co2PrvalueProxyRefTag {};
struct Co2RvalueProxyRefTag {};

struct Co2PrvalueProxyRefPromise {
    RefProxy get_return_object() noexcept { return RefProxy{&boxOne}; }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

struct StdPrvalueProxyRefPromise {
    RefProxy get_return_object() noexcept { return RefProxy{&boxOne}; }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

struct Co2RvalueProxyRefPromise {
    RefProxy stored{&boxOne};
    RefProxy&& get_return_object() noexcept { return std::move(stored); }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept { stored.target = &boxTwo; }
    void unhandled_exception() noexcept {}
};

struct StdRvalueProxyRefPromise {
    RefProxy stored{&boxOne};
    RefProxy&& get_return_object() noexcept {
        lastStdRvalueProxyRefFrame =
            std::coroutine_handle<StdRvalueProxyRefPromise>::from_promise(*this);
        return std::move(stored);
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept { stored.target = &boxTwo; }
    void unhandled_exception() noexcept {}
};

// ---------------------------------------------------------------------------
// 场景 15：异型返回代理 Source → 不可移动的最终返回对象 ImmovableFromSource（转换发生在
// initial_suspend 之后、零次移动；initial_suspend 抛出时不构造最终对象）。

int heterogenousObservedState = 1;
int heterogenousConstructed = 0;

template <class Lib, bool ThrowOnInitial> struct HeterogeneousImmovable {
    int observed;

    struct Source {};

    HeterogeneousImmovable(Source) noexcept : observed{heterogenousObservedState} {
        ++heterogenousConstructed;
    }
    HeterogeneousImmovable(HeterogeneousImmovable const&) = delete;
    HeterogeneousImmovable(HeterogeneousImmovable&&) = delete;

    struct ThrowingInitial {
        bool await_ready() const {
            if (ThrowOnInitial) throw std::runtime_error{"initial"};
            return true;
        }
        void await_suspend(typename Lib::template Handle<>) const noexcept {}
        void await_resume() const noexcept {}
    };

    struct promise_type {
        Source get_return_object() noexcept { return {}; }
        ThrowingInitial initial_suspend() noexcept { return {}; }
        typename Lib::SuspendNever final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

struct DualProxy {
    RefBox* explicitBox;
    RefBox* implicitBox;
    explicit operator RefBox const&() & noexcept { return *explicitBox; }
    operator RefBox const&() const& noexcept { return *implicitBox; }
};

struct Co2DualProxyPromise {
    DualProxy proxy{&boxOne, &boxTwo};
    DualProxy& get_return_object() noexcept { return proxy; }
    co2::suspend_never initial_suspend() noexcept { return {}; }
    co2::suspend_never final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

struct StdDualProxyPromise {
    DualProxy proxy{&boxOne, &boxTwo};
    DualProxy& get_return_object() noexcept {
        lastStdDualProxyFrame =
            std::coroutine_handle<StdDualProxyPromise>::from_promise(*this);
        return proxy;
    }
    std::suspend_never initial_suspend() noexcept { return {}; }
    std::suspend_always final_suspend() noexcept { return {}; }
    void return_void() noexcept {}
    void unhandled_exception() noexcept {}
};

} // namespace

namespace co2 {
template <> struct coroutine_traits<RefBox&> {
    using promise_type = Co2ProxyRefPromise;
};
template <> struct coroutine_traits<RefBox const&> {
    using promise_type = Co2DualProxyPromise;
};
} // namespace co2

template <> struct std::coroutine_traits<RefBox&> {
    using promise_type = StdProxyRefPromise;
};
template <> struct std::coroutine_traits<RefBox const&> {
    using promise_type = StdDualProxyPromise;
};
template <> struct std::coroutine_traits<RefBox&, Co2PrvalueProxyRefTag> {
    using promise_type = StdPrvalueProxyRefPromise;
};
template <> struct std::coroutine_traits<RefBox&, Co2RvalueProxyRefTag> {
    using promise_type = StdRvalueProxyRefPromise;
};

namespace {

auto co2ProxyRefCoro() CO2_BEG(RefBox&, ()) { CO2_RETURN(); }
CO2_END

auto co2DualProxyRefCoro() CO2_BEG(RefBox const&, ()) { CO2_RETURN(); }
CO2_END

RefBox& stdProxyRefCoro() { co_return; }

RefBox const& stdDualProxyRefCoro() { co_return; }

RefBox& stdPrvalueProxyRefCoro(Co2PrvalueProxyRefTag) { co_return; }
RefBox& stdRvalueProxyRefCoro(Co2RvalueProxyRefTag) { co_return; }

auto co2HeterogeneousOk()
    CO2_BEG((HeterogeneousImmovable<Co2Lib, false>), ()) {
    heterogenousObservedState = 9;
    CO2_RETURN();
}
CO2_END

HeterogeneousImmovable<StdLib, false> stdHeterogeneousOk() {
    heterogenousObservedState = 9;
    co_return;
}

auto co2HeterogeneousThrows()
    CO2_BEG((HeterogeneousImmovable<Co2Lib, true>), ()) {
    CO2_RETURN();
}
CO2_END

HeterogeneousImmovable<StdLib, true> stdHeterogeneousThrows() { co_return; }

// 协程体（return_void）把代理从 boxOne 改指 boxTwo：当场转换得到 boxOne，延迟到返回时
// 才转换得到 boxTwo。co2 必须是 boxOne；原生一侧与场景 13 量出的做法一致。
void checkReferenceProxies(ReferenceGro const native) {
    RefBox& fromCo2 = co2ProxyRefCoro();
    lastCo2ProxyRefFrame.destroy();
    RefBox& fromStdLvalue = stdProxyRefCoro();
    lastStdProxyRefFrame.destroy();
    RefBox& fromStdRvalue = stdRvalueProxyRefCoro(Co2RvalueProxyRefTag{});
    lastStdRvalueProxyRefFrame.destroy();

    RefBox const& expectedStd = native == ReferenceGro::late ? boxTwo : boxOne;
    if (&fromCo2 == &boxOne && &fromStdLvalue == &expectedStd &&
        &fromStdRvalue == &expectedStd)
        return;
    std::cerr << "differential mismatch in scenario reference proxy return\n"
              << "  co2 lvalue proxy: box " << fromCo2.id << " (expected 1)\n"
              << "  std lvalue proxy: box " << fromStdLvalue.id << " (expected "
              << expectedStd.id << ")\n"
              << "  std rvalue proxy: box " << fromStdRvalue.id << " (expected "
              << expectedStd.id << ")\n";
    std::exit(EXIT_FAILURE);
}

EventLog runCo2ProxyAndHeterogeneous() {
    EventLog log;
    RefBox const& dual = co2DualProxyRefCoro();
    log.add("dual-proxy " + trace::intToString(dual.id));

    heterogenousObservedState = 1;
    heterogenousConstructed = 0;
    auto const ok = co2HeterogeneousOk();
    log.add("hetero-observed " + trace::intToString(ok.observed) + " constructed " +
            trace::intToString(heterogenousConstructed));

    heterogenousConstructed = 0;
    try {
        co2HeterogeneousThrows();
    } catch (std::runtime_error const&) {
        log.add("hetero-threw constructed " +
                trace::intToString(heterogenousConstructed));
    }
    return log;
}

EventLog runStdProxyAndHeterogeneous() {
    EventLog log;
    RefBox const& dual = stdDualProxyRefCoro();
    lastStdDualProxyFrame.destroy();
    log.add("dual-proxy " + trace::intToString(dual.id));

    // 纯右值代理不引用 promise，何时转换都得到 boxOne。
    RefBox& fromPrvalue = stdPrvalueProxyRefCoro(Co2PrvalueProxyRefTag{});
    if (&fromPrvalue != &boxOne) {
        std::cerr << "std prvalue proxy return: box " << fromPrvalue.id
                  << " (expected 1)\n";
        std::exit(EXIT_FAILURE);
    }

    heterogenousObservedState = 1;
    heterogenousConstructed = 0;
    auto const ok = stdHeterogeneousOk();
    log.add("hetero-observed " + trace::intToString(ok.observed) + " constructed " +
            trace::intToString(heterogenousConstructed));

    heterogenousConstructed = 0;
    try {
        stdHeterogeneousThrows();
    } catch (std::runtime_error const&) {
        log.add("hetero-threw constructed " +
                trace::intToString(heterogenousConstructed));
    }
    return log;
}

// ---------------------------------------------------------------------------
// 场景 16：转发引用参数在协程体内的 decltype(x) / decltype((x)) 与返回 const 句柄的
// await_suspend（[expr.await]/5.1）。
//
// 这里单独用默认构造的 promise，而不走 trace::PromiseBase(EventLog&, bool, Rest&...)：
// [dcl.fct.def.coroutine]/5.7 规定传给 promise 构造函数的实参一律是左值（co2 与 Clang 遵此
// 匹配 Rest&...），但 GCC 13/14 在参数声明为 T&& 时会把该参数按右值参与重载决议，落回默认
// 构造。

template <class Lib> struct ForwardingTask {
    struct promise_type {
        using Handle = typename Lib::template Handle<promise_type>;
        int result{-1};
        ForwardingTask get_return_object() noexcept {
            return ForwardingTask{Handle::from_promise(*this)};
        }
        typename Lib::SuspendNever initial_suspend() noexcept { return {}; }
        typename Lib::SuspendAlways final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { result = v; }
        void unhandled_exception() noexcept {}
    };

    typename Lib::template Handle<promise_type> handle;
    explicit ForwardingTask(typename Lib::template Handle<promise_type> h) noexcept
        : handle{h} {}
    ForwardingTask(ForwardingTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    ForwardingTask(ForwardingTask const&) = delete;
    ForwardingTask& operator=(ForwardingTask const&) = delete;
    ForwardingTask& operator=(ForwardingTask&&) = delete;
    ~ForwardingTask() {
        if (handle) handle.destroy();
    }
};

template <class Lib> struct ConstHandleResumeSelf {
    EventLog* log;
    bool await_ready() const noexcept { return false; }
    typename Lib::template Handle<> const
    await_suspend(typename Lib::template Handle<> const h) const noexcept {
        log->add("const handle await_suspend");
        return h;
    }
    void await_resume() const noexcept { log->add("const handle await_resume"); }
};

void recordValueCategory(EventLog& log, Tracked&) { log.add("observed as lvalue"); }
void recordValueCategory(EventLog& log, Tracked&&) { log.add("observed as rvalue"); }

template <class T>
auto co2ForwardingAndConstHandle(EventLog& log, T&& item)
    CO2_BEG(ForwardingTask<Co2Lib>, (log, item)) {
    static_assert(std::is_same<decltype(item), T&&>::value,
                  "decltype(item) must match the parameter reference type");
    static_assert(
        std::is_same<decltype((item)), typename std::remove_reference<T>::type&>::value,
        "parenthesized id-expression must remain an lvalue");
    recordValueCategory(log, item);
    CO2_AWAIT((ConstHandleResumeSelf<Co2Lib>{&log}));
    recordValueCategory(log, std::forward<decltype(item)>(item));
    CO2_RETURN(16);
}
CO2_END

template <class T>
ForwardingTask<StdLib> stdForwardingAndConstHandle(EventLog& log, T&& item) {
    static_assert(std::is_same<decltype(item), T&&>::value,
                  "decltype(item) must match the parameter reference type");
    static_assert(
        std::is_same<decltype((item)), typename std::remove_reference<T>::type&>::value,
        "parenthesized id-expression must remain an lvalue");
    recordValueCategory(log, item);
    co_await ConstHandleResumeSelf<StdLib>{&log};
    recordValueCategory(log, std::forward<decltype(item)>(item));
    co_return 16;
}

template <class Make> EventLog runForwardingAndConstHandle(Make make) {
    EventLog log;
    {
        auto rvalTask = make(log, Tracked{log, "rval"});
        log.add("rval result " + trace::intToString(rvalTask.handle.promise().result));
    }
    {
        Tracked lval{log, "lval"};
        auto lvalTask = make(log, lval);
        log.add("lval result " + trace::intToString(lvalTask.handle.promise().result));
    }
    return log;
}

} // namespace

int main() {
    compare("lifecycle (lazy)", runLifecycle<C::IntTask>(co2Lazy, true),
            runLifecycle<S::IntTask>(stdLazy, true));
    compare("lifecycle (eager)", runLifecycle<C::IntTask>(co2Lazy, false),
            runLifecycle<S::IntTask>(stdLazy, false));
    compare("await_suspend (bool false)",
            runSuspends<C::VoidTask, co2::coroutine_handle<>>(co2Suspends, false),
            runSuspends<S::VoidTask, std::coroutine_handle<>>(stdSuspends, false));
    compare("await_suspend (bool true)",
            runSuspends<C::VoidTask, co2::coroutine_handle<>>(co2Suspends, true),
            runSuspends<S::VoidTask, std::coroutine_handle<>>(stdSuspends, true));
    compare("symmetric transfer",
            runTransfer<C::VoidTask, co2::coroutine_handle<>>(co2Target, co2Transfer),
            runTransfer<S::VoidTask, std::coroutine_handle<>>(stdTarget, stdTransfer));
    compare("await_transform / co_yield / operator co_await",
            runTransforms<C::IntTask>(co2Transforms),
            runTransforms<S::IntTask>(stdTransforms));
    compare("unhandled_exception", runThrows<C::VoidTask>(co2Throws),
            runThrows<S::VoidTask>(stdThrows));
    compare("destroy while suspended", runDestroyWhileSuspended<C::VoidTask>(co2Parked),
            runDestroyWhileSuspended<S::VoidTask>(stdParked));
    compare("fire and forget", runFire(co2Fire), runFire(stdFire));
    compare("initial await_resume throws (lazy)",
            runStartThrows<C::StartThrowsTask>(co2StartThrows, true),
            runStartThrows<S::StartThrowsTask>(stdStartThrows, true));
    compare("initial await_resume throws (eager)",
            runStartThrows<C::StartThrowsTask>(co2StartThrows, false),
            runStartThrows<S::StartThrowsTask>(stdStartThrows, false));
    compare("final_suspend does not suspend (await_ready)",
            runDetached(co2Detached, true), runDetached(stdDetached, true));
    compare("final_suspend does not suspend (await_suspend -> false)",
            runDetached(co2Detached, false), runDetached(stdDetached, false));
    compareAggregate(runAggregate(co2Aggregate), runAggregate(stdAggregate));
    compare("member function coroutine", runMember<Co2Widget>(),
            runMember<StdWidget>());
    compare("co_await lvalue uses the object in place",
            runAwaitsLvalue<Co2Lib, C::VoidTask>(co2AwaitsLvalue),
            runAwaitsLvalue<StdLib, S::VoidTask>(stdAwaitsLvalue));
    auto const nativeReferenceGro = compareMemberTicket(runCo2MemberTicket());
    checkReferenceProxies(nativeReferenceGro);
    compare("proxy reference return and heterogeneous immovable return",
            runCo2ProxyAndHeterogeneous(), runStdProxyAndHeterogeneous());
    compare("forwarding parameter decltype and const coroutine_handle await_suspend",
            runForwardingAndConstHandle([](EventLog& log, auto&& x) {
                return co2ForwardingAndConstHandle(log, std::forward<decltype(x)>(x));
            }),
            runForwardingAndConstHandle([](EventLog& log, auto&& x) {
                return stdForwardingAndConstHandle(log, std::forward<decltype(x)>(x));
            }));
}

// 库自己的 promise 类型不能被协程的参数构造。它们若是聚合类型，C++20 起第一个参数只要能
// 转换成 promise 的第一个成员（续体句柄、当前元素指针）就会被拿去初始化它：GCC 报
// -Wmissing-field-initializers，AsyncGenerator 的消费者句柄还会因此一开始就非空。
static_assert(not std::is_constructible<co2::Task<int>::promise_type,
                                        co2::coroutine_handle<>&>::value,
              "TaskPromise must not be constructible from coroutine parameters");
static_assert(
    not std::is_constructible<co2::Generator<int>::promise_type, int*&>::value,
    "GeneratorPromise must not be constructible from coroutine parameters");
static_assert(not std::is_constructible<co2::AsyncGenerator<int>::promise_type,
                                        co2::coroutine_handle<>&>::value,
              "AsyncGeneratorPromise must not be constructible from coroutine parameters");
