// 三种完成方式：值、错误、已停止（docs/design/completion-channels.md）。
//
// 一次等待结束时，恢复点先问 awaiter 的可选成员 await_completion()：有值就照常
// await_resume() 并继续；出错或已停止就此结束协程——销毁 awaiter、析构局部、把结果交给
// promise 的 return_error() / return_stopped()，然后 co_await final_suspend()。

#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "co2/as_result.hpp"
#include "co2/completion.hpp"
#include "co2/coroutine.hpp"
#include "co2/error.hpp"
#include "co2/just.hpp"
#include "co2/manual_executor.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/spawn.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "completion_support.hpp"
#include "sample_errc.hpp"

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

// 事件日志：协议调用与析构按发生的顺序记在这里。
std::vector<std::string> events;

void record(char const* const event) { events.emplace_back(event); }

// 与 completion_components_tests.cpp 共用的 awaiter 与协程，见 completion_support.hpp。
using sample::chain;
using sample::Ends;
using sample::ExpectedError;
using sample::failed;
using sample::Leaf;
using sample::outcomeOf;
using sample::stopped;

// ---------------------------------------------------------------------------
// 测试自己的 awaiter

// 立刻就绪，以给定的方式结束，并把协议调用与自己的析构记进事件日志。临时对象被移进帧
// 之后析构，那一次不记：只有被问过 await_completion() 的那个对象才记。
struct Logs {
    explicit Logs(co2::Completion completion_) noexcept
        : completion{std::move(completion_)} {}
    Logs(Logs&&) = default;
    ~Logs() {
        if (asked) record("~awaiter");
    }

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const { record("await_resume"); }
    co2::Completion await_completion() noexcept {
        asked = true;
        record("await_completion");
        return completion;
    }

    co2::Completion completion;
    bool asked{};
};

// 真的挂起：把等待者的句柄交给测试，结果由测试在恢复它之前决定。
struct Parks {
    co2::coroutine_handle<>* parked;
    co2::Completion const* outcome;

    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<> const handle) const noexcept {
        *parked = handle;
    }
    void await_resume() const noexcept {}
    co2::Completion await_completion() const noexcept { return *outcome; }
};

// 帧里的局部：析构时计数并记进事件日志。
struct Local {
    int* destroyed{};
    ~Local() {
        if (destroyed == nullptr) return;
        ++*destroyed;
        record("~local");
    }
};

// ---------------------------------------------------------------------------
// 测试自己的协程返回类型

enum class Outcome { running, returned, stopped, failed, threw };

// promise 提供两个入口，记下自己是怎么结束的。停在 final suspend，由 Recorder 销毁。
struct Recorder {
    struct promise_type {
        promise_type() = default; // 不是聚合类型：不拿协程的参数去初始化成员

        Recorder get_return_object() noexcept {
            return Recorder{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept {
            record("final_suspend");
            return {};
        }
        void return_void() noexcept { outcome = Outcome::returned; }
        void unhandled_exception() noexcept { outcome = Outcome::threw; }

        void return_stopped() noexcept {
            record("return_stopped");
            outcome = Outcome::stopped;
        }

        void return_error(co2::Error error) noexcept {
            record("return_error");
            outcome = Outcome::failed;
            code = error.code();
        }

        // co_yield 的恢复点同样参与：yield 出去的值在这里被变成一次失败的等待。
        Ends yield_value(int) noexcept { return Ends{failed()}; }

        Outcome outcome{Outcome::running};
        std::error_code code;
    };

    explicit Recorder(co2::coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}
    Recorder(Recorder&& other) noexcept : handle{other.handle} { other.handle = nullptr; }
    Recorder(Recorder const&) = delete;
    Recorder& operator=(Recorder const&) = delete;
    Recorder& operator=(Recorder&&) = delete;
    ~Recorder() {
        if (handle) handle.destroy();
    }

    promise_type& promise() const noexcept { return handle.promise(); }
    bool done() const noexcept { return handle.done(); }

    co2::coroutine_handle<promise_type> handle;
};

#if CO2_HAS_EXCEPTIONS
// 为标准写的 promise：没有这两个入口，只有 unhandled_exception()。
struct Plain {
    struct promise_type {
        promise_type() = default;

        Plain get_return_object() noexcept {
            return Plain{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept { returned = true; }
        void unhandled_exception() noexcept { exception = std::current_exception(); }

        std::exception_ptr exception;
        bool returned{};
    };

    explicit Plain(co2::coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}
    Plain(Plain&& other) noexcept : handle{other.handle} { other.handle = nullptr; }
    Plain(Plain const&) = delete;
    Plain& operator=(Plain const&) = delete;
    Plain& operator=(Plain&&) = delete;
    ~Plain() {
        if (handle) handle.destroy();
    }

    promise_type& promise() const noexcept { return handle.promise(); }

    co2::coroutine_handle<promise_type> handle;
};
#endif

// final_suspend 不挂起：协程结束时帧自己销毁。
int detachedStops = 0;

struct Detached {
    struct promise_type {
        promise_type() = default;

        Detached get_return_object() noexcept { return {}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
        void return_stopped() noexcept { ++detachedStops; }
    };
};

// ---------------------------------------------------------------------------
// 已停止与错误就此结束协程

auto endsWith(co2::Completion completion, bool& reached, int& destroyed)
    CO2_BEG(Recorder, (completion, reached, destroyed), Local local;) {
    local.destroyed = &destroyed;
    CO2_AWAIT(Ends{completion});
    reached = true;
}
CO2_END

void aStoppedAwaitEndsTheCoroutine() {
    auto reached = false;
    auto destroyed = 0;
    auto const coroutine = endsWith(stopped(), reached, destroyed);
    CHECK(coroutine.done());
    CHECK(coroutine.promise().outcome == Outcome::stopped);
    CHECK(not reached);     // 等待之后的语句没有执行
    CHECK(destroyed == 1);  // 局部已经析构，不等到帧被销毁
}

void aFailedAwaitDeliversTheErrorToThePromise() {
    auto reached = false;
    auto destroyed = 0;
    auto const coroutine = endsWith(failed(), reached, destroyed);
    CHECK(coroutine.done());
    CHECK(coroutine.promise().outcome == Outcome::failed);
    CHECK(coroutine.promise().code == sample::Errc::gone);
    CHECK(not reached);
    CHECK(destroyed == 1);
}

auto takesTheValue(int& taken) CO2_BEG(Recorder, (taken)) {
    CO2_AWAIT_SET(taken, Ends{co2::Completion::value()});
}
CO2_END

void aValueCompletionContinuesAsUsual() {
    auto taken = 0;
    auto const coroutine = takesTheValue(taken);
    CHECK(taken == 7);
    CHECK(coroutine.promise().outcome == Outcome::returned);
}

// ---------------------------------------------------------------------------
// 调用约定与收尾顺序

auto logsTheAwait(co2::Completion completion, int& destroyed)
    CO2_BEG(Recorder, (completion, destroyed), Local local;) {
    local.destroyed = &destroyed;
    CO2_AWAIT(Logs{completion});
    record("after the await");
}
CO2_END

void awaitCompletionIsAskedOnceBeforeAwaitResume() {
    events.clear();
    auto destroyed = 0;
    {
        auto const coroutine = logsTheAwait(co2::Completion::value(), destroyed);
        CHECK(coroutine.promise().outcome == Outcome::returned);
    }
    auto const expected = std::vector<std::string>{
        "await_completion", "await_resume", "~awaiter",
        "after the await",  "~local",       "final_suspend"};
    CHECK(events == expected);
}

// 与异常逃出协程体时的顺序相同：awaiter → 局部 → promise 的入口 → final_suspend。已停止
// 与出错在库里是两段各自的代码，两条都要对。
void aNonValueCompletionCleansUpInTheSameOrderAsAnException() {
    events.clear();
    auto destroyed = 0;
    {
        auto const coroutine = logsTheAwait(stopped(), destroyed);
        CHECK(coroutine.promise().outcome == Outcome::stopped);
    }
    auto const whenStopped = std::vector<std::string>{
        "await_completion", "~awaiter", "~local", "return_stopped", "final_suspend"};
    CHECK(events == whenStopped);

    events.clear();
    {
        auto const coroutine = logsTheAwait(failed(), destroyed);
        CHECK(coroutine.promise().outcome == Outcome::failed);
    }
    auto const whenFailed = std::vector<std::string>{
        "await_completion", "~awaiter", "~local", "return_error", "final_suspend"};
    CHECK(events == whenFailed);
}

// ---------------------------------------------------------------------------
// 恢复点的各种形态

auto parksThenEnds(co2::coroutine_handle<>& parked, co2::Completion const& outcome,
                   bool& reached)
    CO2_BEG(Recorder, (parked, outcome, reached)) {
    CO2_AWAIT((Parks{&parked, &outcome})); // 花括号里的逗号要用圆括号包住
    reached = true;
}
CO2_END

// awaiter 在别处完成、之后才恢复等待者：结果记在 awaiter 上，恢复时被问到。
void aSuspendedAwaitIsAskedWhenItIsResumed() {
    auto parked = co2::coroutine_handle<>{};
    auto outcome = co2::Completion::value();
    auto reached = false;
    auto const coroutine = parksThenEnds(parked, outcome, reached);
    CHECK(parked);
    CHECK(not coroutine.done());

    outcome = stopped();
    parked.resume();
    CHECK(coroutine.done());
    CHECK(coroutine.promise().outcome == Outcome::stopped);
    CHECK(not reached);
}

auto yieldsOnce(bool& reached) CO2_BEG(Recorder, (reached)) {
    CO2_YIELD(1);
    reached = true;
}
CO2_END

void aYieldIsAResumePointToo() {
    auto reached = false;
    auto const coroutine = yieldsOnce(reached);
    CHECK(coroutine.promise().outcome == Outcome::failed);
    CHECK(coroutine.promise().code == sample::Errc::gone);
    CHECK(not reached);
}

auto awaitsAnLvalue(Ends& awaiter, bool& reached) CO2_BEG(Recorder, (awaiter, reached)) {
    CO2_AWAIT(awaiter);
    reached = true;
}
CO2_END

// 左值 awaiter 在帧里只记地址（detail::AwaiterRef），这个成员同样要转发过去。
void anLvalueAwaiterIsAskedInPlace() {
    auto awaiter = Ends{stopped()};
    auto reached = false;
    auto const coroutine = awaitsAnLvalue(awaiter, reached);
    CHECK(coroutine.promise().outcome == Outcome::stopped);
    CHECK(not reached);
}

auto detachedEndsWith(co2::Completion completion, int& destroyed)
    CO2_BEG(Detached, (completion, destroyed), Local local;) {
    local.destroyed = &destroyed;
    CO2_AWAIT(Ends{completion});
}
CO2_END

void aCoroutineThatDoesNotSuspendAtTheEndDestroysItself() {
    detachedStops = 0;
    auto destroyed = 0;
    detachedEndsWith(stopped(), destroyed);
    CHECK(detachedStops == 1);
    CHECK(destroyed == 1);
}

#if CO2_HAS_EXCEPTIONS
// ---------------------------------------------------------------------------
// promise 没有入口：错误在协程体内重新抛出，走 unhandled_exception()

auto plainEndsWith(co2::Completion completion, bool& reached, int& destroyed)
    CO2_BEG(Plain, (completion, reached, destroyed), Local local;) {
    local.destroyed = &destroyed;
    CO2_AWAIT(Ends{completion});
    reached = true;
}
CO2_END

void anErrorCodeReachesAStandardPromiseAsSystemError() {
    auto reached = false;
    auto destroyed = 0;
    auto const coroutine = plainEndsWith(failed(), reached, destroyed);
    CHECK(not reached);
    CHECK(destroyed == 1);
    CHECK(not coroutine.promise().returned);

    auto sawCode = false;
    try {
        std::rethrow_exception(coroutine.promise().exception);
    } catch (std::system_error const& exception) {
        sawCode = exception.code() == sample::Errc::gone;
    }
    CHECK(sawCode);
}

void aCapturedExceptionReachesAStandardPromiseUnchanged() {
    auto reached = false;
    auto destroyed = 0;
    auto const original = std::make_exception_ptr(std::runtime_error{"boom"});
    auto const coroutine = plainEndsWith(
        co2::Completion::error(co2::Error{original}), reached, destroyed);
    CHECK(not reached);
    CHECK(destroyed == 1);

    auto sawOriginal = false;
    try {
        std::rethrow_exception(coroutine.promise().exception);
    } catch (std::runtime_error const& exception) {
        sawOriginal = std::string{exception.what()} == "boom";
    }
    CHECK(sawOriginal);
}
#endif

// ---------------------------------------------------------------------------
// Task：错误与已停止按值沿等待链向上传，只在根上变回异常或空的 optional

void valuesStillFlowThroughTheChain() {
    auto resumed = 0;
    CHECK(co2::syncWait(chain(3, Leaf::returns, resumed, nullptr)) == 4);
    CHECK(resumed == 3);
}

void anErrorPassesThroughEveryLayer() {
    auto resumed = 0;
    auto order = std::vector<int>{};
    auto const outcome = outcomeOf(chain(3, Leaf::fails, resumed, &order));
    CHECK(outcome.hasError());
    CHECK(outcome.error().code() == sample::Errc::gone);
    CHECK(not sample::carriesAnException(outcome.error())); // 一路上没有抛过
    CHECK(resumed == 0); // 没有一层在等待之后继续执行
    auto const innerFirst = std::vector<int>{0, 1, 2, 3};
    CHECK(order == innerFirst); // 局部由内向外析构
}

#if CO2_HAS_EXCEPTIONS
void theRootThrowsTheErrorAsSystemError() {
    auto resumed = 0;
    auto sawCode = false;
    try {
        co2::syncWait(chain(3, Leaf::fails, resumed, nullptr));
    } catch (std::system_error const& exception) {
        sawCode = exception.code() == sample::Errc::gone;
    }
    CHECK(sawCode);
    CHECK(resumed == 0);
}
#endif

void aStoppedTaskEndsEveryAwaiterAndTheRootReturnsEmpty() {
    auto resumed = 0;
    auto order = std::vector<int>{};
    auto const result = co2::syncWait(chain(3, Leaf::stops, resumed, &order));
    CHECK(not result.has_value());
    CHECK(resumed == 0);
    auto const innerFirst = std::vector<int>{0, 1, 2, 3};
    CHECK(order == innerFirst);
}

#if CO2_HAS_EXCEPTIONS
void anExceptionIsRethrownUnchangedAtTheRoot() {
    auto resumed = 0;
    auto sawOriginal = false;
    try {
        co2::syncWait(chain(3, Leaf::throws, resumed, nullptr));
    } catch (ExpectedError const&) {
        sawOriginal = true;
    }
    CHECK(sawOriginal);
    CHECK(resumed == 0);
}
#endif

void joinSeesTheSameThreeOutcomes() {
    co2::ManualExecutor executor;
    auto resumed = 0;
    auto value = co2::spawn(executor, chain(1, Leaf::returns, resumed, nullptr));
    auto stops = co2::spawn(executor, chain(1, Leaf::stops, resumed, nullptr));
    CHECK(executor.run() == 2U);

    CHECK(value.join() == 2);
    CHECK(not stops.join().has_value());

#if CO2_HAS_EXCEPTIONS
    auto fails = co2::spawn(executor, chain(1, Leaf::fails, resumed, nullptr));
    CHECK(executor.run() == 1U);
    auto sawCode = false;
    try {
        fails.join();
    } catch (std::system_error const& exception) {
        sawCode = exception.code() == sample::Errc::gone;
    }
    CHECK(sawCode);
#endif
}

// 每一层都由恢复循环驱动：十万层的链上传播不长栈，析构也不递归。
void aDeepChainPropagatesWithoutGrowingTheStack() {
    constexpr int depth = 100000;
    auto resumed = 0;
    CHECK(not co2::syncWait(chain(depth, Leaf::stops, resumed, nullptr)).has_value());

    auto const outcome = outcomeOf(chain(depth, Leaf::fails, resumed, nullptr));
    CHECK(outcome.hasError());
    CHECK(outcome.error().code() == sample::Errc::gone);
    CHECK(resumed == 0);
}

auto awaitsAnLvalueTask(Leaf leaf, int& resumed, bool& reached)
    CO2_BEG(co2::Task<int>, (leaf, resumed, reached), co2::Task<int> child;
            int value{};) {
    child = chain(0, leaf, resumed, nullptr);
    CO2_AWAIT_SET(value, child);
    reached = true;
    CO2_RETURN(value);
}
CO2_END

void anLvalueTaskPropagatesTheSameWay() {
    auto resumed = 0;
    auto reached = false;
    CHECK(not co2::syncWait(awaitsAnLvalueTask(Leaf::stops, resumed, reached))
                  .has_value());
    CHECK(not reached);
    CHECK(co2::syncWait(awaitsAnLvalueTask(Leaf::returns, resumed, reached)) == 1);
    CHECK(reached);
}

// 只转发标准三个成员的包装 awaiter：它不认识 await_completion()，所以被包住的 Task 的
// 结果只能经 await_resume() 出来。
struct Forwards {
    co2::Task<int> task;

    bool await_ready() const noexcept { return task.await_ready(); }

    template <class Promise>
    co2::coroutine_handle<>
    await_suspend(co2::coroutine_handle<Promise> const awaiting) noexcept {
        return task.await_suspend(awaiting);
    }

    int await_resume() { return task.await_resume(); }
};

auto awaitsThroughAWrapper(Leaf leaf, int& resumed)
    CO2_BEG(co2::Task<int>, (leaf, resumed), int value{};) {
    CO2_AWAIT_SET(value, Forwards{chain(0, leaf, resumed, nullptr)});
    CO2_RETURN(value + 10);
}
CO2_END

// 值照旧穿过旧式的调用方。错误也能：await_resume() 把它抛出来——没有异常时这一步是
// 契约违规，见 no_exceptions_error_through_legacy_awaiter_contract_violation_test.cpp。
void anAwaiterThatOnlyKnowsThreeMembersStillWorks() {
    auto resumed = 0;
    CHECK(co2::syncWait(awaitsThroughAWrapper(Leaf::returns, resumed)) == 11);

#if CO2_HAS_EXCEPTIONS
    auto sawCode = false;
    try {
        co2::syncWait(awaitsThroughAWrapper(Leaf::fails, resumed));
    } catch (std::system_error const& exception) {
        sawCode = exception.code() == sample::Errc::gone;
    }
    CHECK(sawCode);

    auto sawOriginal = false;
    try {
        co2::syncWait(awaitsThroughAWrapper(Leaf::throws, resumed));
    } catch (ExpectedError const&) {
        sawOriginal = true;
    }
    CHECK(sawOriginal);
#endif
}

// ---------------------------------------------------------------------------
// just_error 与 with_error：在协程体里直接以错误结束

auto failsWithJustError(bool& reached) CO2_BEG(co2::Task<int>, (reached)) {
    CO2_AWAIT(co2::just_error(sample::Errc::retry_later));
    reached = true;
    CO2_RETURN(0);
}
CO2_END

auto failsWithWithError(bool& reached) CO2_BEG(co2::Task<int>, (reached)) {
    CO2_YIELD(co2::with_error(sample::Errc::retry_later));
    reached = true;
    CO2_RETURN(0);
}
CO2_END

bool failsWithRetryLater(co2::Task<int> task) {
    auto const outcome = outcomeOf(std::move(task));
    return outcome.hasError() && outcome.error().code() == sample::Errc::retry_later &&
           not sample::carriesAnException(outcome.error());
}

void justErrorAndWithErrorEndTheTaskWithThatError() {
    auto reached = false;
    CHECK(failsWithRetryLater(failsWithJustError(reached)));
    CHECK(failsWithRetryLater(failsWithWithError(reached)));
    CHECK(not reached);
}

auto recorderFailsWithJustError(bool& reached) CO2_BEG(Recorder, (reached)) {
    CO2_AWAIT(co2::just_error(std::make_error_code(std::errc::timed_out)));
    reached = true;
}
CO2_END

// just_error 是普通的 awaitable：任何提供了 return_error() 的 promise 都能用。
void justErrorWorksInAnyPromiseThatHasTheEntry() {
    auto reached = false;
    auto const coroutine = recorderFailsWithJustError(reached);
    CHECK(coroutine.promise().outcome == Outcome::failed);
    CHECK(coroutine.promise().code == std::errc::timed_out);
    CHECK(not reached);
}

#if CO2_HAS_EXCEPTIONS
// 不认识 await_completion() 的调用方直接调用 await_resume()：错误以异常的形式出现。
void justErrorRaisesForACallerThatSkipsAwaitCompletion() {
    auto const awaiter = co2::just_error(sample::Errc::gone);
    auto sawCode = false;
    try {
        awaiter.await_resume();
    } catch (std::system_error const& exception) {
        sawCode = exception.code() == sample::Errc::gone;
    }
    CHECK(sawCode);
}
#endif

// ---------------------------------------------------------------------------
// asResult：三种结果都变成值，当前协程照常往下执行

// 返回 0：值；1：错误码；2：已停止；3：捕获的异常。
auto classifies(Leaf leaf, int& resumed)
    CO2_BEG(co2::Task<int>, (leaf, resumed), co2::optional<co2::Result<int>> result;) {
    CO2_AWAIT_SET(result, co2::asResult(chain(1, leaf, resumed, nullptr)));
    if (result->isStopped()) CO2_RETURN(2);
    if (result->hasValue()) CO2_RETURN(result->value() == 2 ? 0 : -1);
    if (sample::carriesAnException(result->error())) CO2_RETURN(3);
    CO2_RETURN(result->error().code() == sample::Errc::gone ? 1 : -1);
}
CO2_END

void asResultTurnsEveryCompletionIntoAValue() {
    auto resumed = 0;
    CHECK(co2::syncWait(classifies(Leaf::returns, resumed)) == 0);
    CHECK(co2::syncWait(classifies(Leaf::fails, resumed)) == 1);
    CHECK(co2::syncWait(classifies(Leaf::stops, resumed)) == 2);
#if CO2_HAS_EXCEPTIONS
    CHECK(co2::syncWait(classifies(Leaf::throws, resumed)) == 3);
#endif
}

// 标准写法的 awaiter：没有 await_completion()。
struct Seven {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return 7; }
};

#if CO2_HAS_EXCEPTIONS
struct Throws {
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const { throw ExpectedError{}; }
};
#endif

auto wrapsPlainAwaiters(int& sum, bool& caught, bool& voidHasValue)
    CO2_BEG(co2::Task<>, (sum, caught, voidHasValue),
            co2::optional<co2::Result<int>> number;
            co2::optional<co2::Result<void>> nothing; Seven lvalue;) {
    CO2_AWAIT_SET(number, co2::asResult(Seven{})); // 没有 await_completion()：一定有值
    sum += number->value();
    CO2_AWAIT_SET(number, co2::asResult(lvalue)); // 左值：只记引用
    sum += number->value();
#if CO2_HAS_EXCEPTIONS
    CO2_AWAIT_SET(number, co2::asResult(Throws{})); // await_resume() 的异常被接成错误
    caught = number->hasError() && number->error().exception() != nullptr;
#endif
    CO2_AWAIT_SET(nothing, co2::asResult(co2::suspend_never{})); // 结果是 void
    voidHasValue = nothing->hasValue();
}
CO2_END

void asResultWrapsAnyAwaitable() {
    auto sum = 0;
    auto caught = false;
    auto voidHasValue = false;
    CHECK(co2::syncWait(wrapsPlainAwaiters(sum, caught, voidHasValue)).has_value());
    CHECK(sum == 14);
#if CO2_HAS_EXCEPTIONS
    CHECK(caught);
#endif
    CHECK(voidHasValue);
}

auto voidLeaf(Leaf leaf) CO2_BEG(co2::Task<>, (leaf)) {
    if (leaf == Leaf::stops) CO2_AWAIT(Ends{stopped()});
}
CO2_END

// 根上按值拿到三种结果，一个也不抛：禁用异常的工程在根上就是这样写。
void syncWaitOfAsResultHandsTheOutcomeToOrdinaryCode() {
    auto resumed = 0;
    static_assert(
        std::is_same<decltype(co2::syncWait(
                         co2::asResult(chain(0, Leaf::returns, resumed, nullptr)))),
                     co2::optional<co2::Result<int>>>::value,
        "syncWait(asResult(Task<int>)) must return optional<Result<int>>");
    static_assert(
        std::is_same<decltype(co2::syncWait(co2::asResult(voidLeaf(Leaf::returns)))),
                     co2::optional<co2::Result<void>>>::value,
        "syncWait(asResult(Task<void>)) must return optional<Result<void>>");

    auto const value =
        co2::syncWait(co2::asResult(chain(1, Leaf::returns, resumed, nullptr)));
    CHECK(value.has_value() && value->hasValue() && value->value() == 2);

    auto const failure =
        co2::syncWait(co2::asResult(chain(1, Leaf::fails, resumed, nullptr)));
    CHECK(failure.has_value() && failure->hasError());
    CHECK(failure->error().code() == sample::Errc::gone);

    // asResult 自己不会以已停止完成：optional 总是有值，"已停止"在 Result 里。
    auto const stop =
        co2::syncWait(co2::asResult(chain(1, Leaf::stops, resumed, nullptr)));
    CHECK(stop.has_value() && stop->isStopped());

#if CO2_HAS_EXCEPTIONS
    auto const thrown =
        co2::syncWait(co2::asResult(chain(1, Leaf::throws, resumed, nullptr)));
    CHECK(thrown.has_value() && thrown->hasError());
    CHECK(thrown->error().exception() != nullptr);
    CHECK(thrown->error().code() == co2::Errc::unhandled_exception);
#endif

    CHECK(co2::syncWait(co2::asResult(voidLeaf(Leaf::returns)))->hasValue());
    CHECK(co2::syncWait(co2::asResult(voidLeaf(Leaf::stops)))->isStopped());

    // 不是 Task 的 awaitable 走通用重载，结果同形。
    auto const plain = co2::syncWait(co2::asResult(Seven{}));
    CHECK(plain.has_value() && plain->value() == 7);
}

auto endsStopped() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::just_stopped());
    CO2_RETURN(0);
}
CO2_END

auto endsWithAnError() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::just_error(sample::Errc::gone));
    CO2_RETURN(0);
}
CO2_END

template <class T> bool isTaken(co2::Task<T> const& task) {
    return co2::detail::TaskAccess::stateOf(task) == co2::detail::TaskState::empty;
}

// 值、错误、已停止都只可取走一次：每条取结果的路径取走之后，Task 都不再有结果。
void everyWayOfTakingAnOutcomeTakesItOnce() {
    using co2::detail::TaskAccess;
    {
        auto task = endsStopped();
        TaskAccess::start(task, co2::noop_coroutine());
        CHECK(TaskAccess::isDone(task));
        CHECK(TaskAccess::takeOutcome(task).isStopped());
        CHECK(isTaken(task));
    }
    {
        auto task = endsStopped();
        TaskAccess::start(task, co2::noop_coroutine());
        CHECK(TaskAccess::completionOf(task).isStopped());
        CHECK(isTaken(task));
    }
    {
        auto task = endsStopped();
        TaskAccess::start(task, co2::noop_coroutine());
        CHECK(not TaskAccess::takeRootResult(task).has_value());
        CHECK(isTaken(task));
    }
    {
        auto task = endsWithAnError();
        TaskAccess::start(task, co2::noop_coroutine());
        CHECK(TaskAccess::completionOf(task).hasError());
        CHECK(isTaken(task));
    }
#if CO2_HAS_EXCEPTIONS
    {
        auto task = endsWithAnError();
        TaskAccess::start(task, co2::noop_coroutine());
        auto thrown = false;
        try {
            TaskAccess::rethrowError(task);
        } catch (std::system_error const& error) {
            thrown = error.code() == sample::Errc::gone;
        }
        CHECK(thrown);
        CHECK(isTaken(task));
    }
#endif
}

#if CO2_HAS_EXCEPTIONS
// asResult 接住发起阶段的异常（codex#8）：await_ready / await_suspend 抛出的异常与
// await_resume 抛出的一样变成错误，不越过 asResult。三种 await_suspend 返回类型都测。

struct ThrowsFromAwaitReady {
    bool await_ready() const { throw std::runtime_error{"ready"}; }
    void await_suspend(co2::coroutine_handle<>) noexcept {}
    int await_resume() { return 1; }
};

struct ThrowsFromVoidAwaitSuspend {
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<>) {
        throw std::runtime_error{"void-suspend"};
    }
    int await_resume() { return 1; }
};

struct ThrowsFromBoolAwaitSuspend {
    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) {
        throw std::runtime_error{"bool-suspend"};
    }
    int await_resume() { return 1; }
};

struct ThrowsFromHandleAwaitSuspend {
    bool await_ready() const noexcept { return false; }
    co2::coroutine_handle<> await_suspend(co2::coroutine_handle<>) {
        throw std::runtime_error{"handle-suspend"};
    }
    int await_resume() { return 1; }
};

// 不抛出时返回 false / 等待者自己：归一后的返回类型不能改变"不挂起"的意思。
struct DeclinesToSuspend {
    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) noexcept { return false; }
    int await_resume() { return 5; }
};

struct TransfersBackToTheAwaiter {
    bool await_ready() const noexcept { return false; }
    co2::coroutine_handle<> await_suspend(co2::coroutine_handle<> self) noexcept {
        return self;
    }
    int await_resume() { return 6; }
};

std::string messageOf(co2::Result<int> const& result) {
    if (not result.hasError()) return "<no error>";
    try {
        std::rethrow_exception(result.error().exception());
    } catch (std::runtime_error const& e) {
        return e.what();
    } catch (...) {
        return "<unexpected exception>";
    }
}

auto launchFailuresBecomeErrors(std::vector<std::string>& messages)
    CO2_BEG(co2::Task<>, (messages), co2::optional<co2::Result<int>> result;) {
    CO2_AWAIT_SET(result, co2::asResult(ThrowsFromAwaitReady{}));
    messages.push_back(messageOf(*result));
    CO2_AWAIT_SET(result, co2::asResult(ThrowsFromVoidAwaitSuspend{}));
    messages.push_back(messageOf(*result));
    CO2_AWAIT_SET(result, co2::asResult(ThrowsFromBoolAwaitSuspend{}));
    messages.push_back(messageOf(*result));
    CO2_AWAIT_SET(result, co2::asResult(ThrowsFromHandleAwaitSuspend{}));
    messages.push_back(messageOf(*result));
    CO2_AWAIT_SET(result, co2::asResult(DeclinesToSuspend{}));
    messages.push_back(result->hasValue() ? std::to_string(result->value()) : "<error>");
    CO2_AWAIT_SET(result, co2::asResult(TransfersBackToTheAwaiter{}));
    messages.push_back(result->hasValue() ? std::to_string(result->value()) : "<error>");
}
CO2_END

void asResultCatchesExceptionsThrownWhileStartingTheOperation() {
    std::vector<std::string> messages;
    co2::syncWait(launchFailuresBecomeErrors(messages));
    std::vector<std::string> const expected{
        "ready", "void-suspend", "bool-suspend", "handle-suspend", "5", "6"};
    CHECK(messages == expected);

    // 根上直接 syncWait：异常同样被接成错误，而不是从 syncWait 抛出。
    auto const root = co2::syncWait(co2::asResult(ThrowsFromVoidAwaitSuspend{}));
    CHECK(root.has_value() && messageOf(*root) == "void-suspend");
}

// 取得内层 awaiter 也在捕获范围内（codex2#7）：operator_co_await 抛出、或它交出的
// awaiter 搬进帧时移动构造抛出，都变成错误，而不是越过 asResult 抛进等待者。
struct ThrowsWhileGettingTheAwaiter {
    co2::suspend_never operator_co_await() && { throw std::runtime_error{"get-awaiter"}; }
};

struct MoveThrows {
    MoveThrows() = default;
    MoveThrows(MoveThrows&&) { throw std::runtime_error{"move-awaiter"}; }
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) noexcept {}
    int await_resume() { return 1; }
};

struct HandsOutAnAwaiterWhoseMoveThrows {
    MoveThrows operator_co_await() && { return MoveThrows{}; }
};

std::string messageOf(co2::Result<void> const& result) {
    if (not result.hasError()) return "<no error>";
    try {
        std::rethrow_exception(result.error().exception());
    } catch (std::runtime_error const& e) {
        return e.what();
    } catch (...) {
        return "<unexpected exception>";
    }
}

auto gettingTheAwaiterFails(std::vector<std::string>& messages)
    CO2_BEG(co2::Task<>, (messages), co2::optional<co2::Result<void>> nothing;
            co2::optional<co2::Result<int>> number;) {
    CO2_AWAIT_SET(nothing, co2::asResult(ThrowsWhileGettingTheAwaiter{}));
    messages.push_back(messageOf(*nothing));
    CO2_AWAIT_SET(number, co2::asResult(HandsOutAnAwaiterWhoseMoveThrows{}));
    messages.push_back(messageOf(*number));
}
CO2_END

void asResultCatchesExceptionsThrownWhileGettingTheAwaiter() {
    std::vector<std::string> messages;
    co2::syncWait(gettingTheAwaiterFails(messages));
    CHECK((messages == std::vector<std::string>{"get-awaiter", "move-awaiter"}));

    auto const root = co2::syncWait(co2::asResult(ThrowsWhileGettingTheAwaiter{}));
    CHECK(root.has_value() && messageOf(*root) == "get-awaiter");
}
#endif

// asResult 的内层 awaiter 放在联合里由包装手工管理：每个构造出来的内层恰好析构一次，
// 开不开异常都一样。
int liveInnerAwaiters = 0;

struct CountedAwaiter {
    CountedAwaiter() noexcept { ++liveInnerAwaiters; }
    CountedAwaiter(CountedAwaiter&&) noexcept { ++liveInnerAwaiters; }
    CountedAwaiter& operator=(CountedAwaiter&&) = delete;
    ~CountedAwaiter() { --liveInnerAwaiters; }
    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) noexcept { return false; }
    int await_resume() { return 3; }
};

struct HandsOutACountedAwaiter {
    CountedAwaiter operator_co_await() && { return CountedAwaiter{}; }
};

auto awaitsCountedAwaiters(int& sum)
    CO2_BEG(co2::Task<>, (sum), co2::optional<co2::Result<int>> number;) {
    CO2_AWAIT_SET(number, co2::asResult(CountedAwaiter{}));
    sum += number->value();
    CO2_AWAIT_SET(number, co2::asResult(HandsOutACountedAwaiter{}));
    sum += number->value();
}
CO2_END

void asResultDestroysEveryInnerAwaiterItBuilt() {
    auto sum = 0;
    co2::syncWait(awaitsCountedAwaiters(sum));
    CHECK(sum == 6);
    CHECK(liveInnerAwaiters == 0);
}

// awaitable 所在命名空间里有个无关的同名函数 getAwaiter（codex3#2）：库内部的调用
// 写全限定名，不经 ADL 选中它。非模板的同名函数比库里的函数模板更匹配，若混进候选
// 就会胜出，asResult 等到的值会从 3 变成 9。
namespace adl {

struct Ready {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const { return value; }
};

struct Producer {
    Ready operator_co_await() && { return Ready{3}; }
};

Ready getAwaiter(Producer&&) { return Ready{9}; }

} // namespace adl

auto awaitsAProducer(int& plain, int& wrapped)
    CO2_BEG(co2::Task<>, (plain, wrapped), co2::optional<co2::Result<int>> result;) {
    CO2_AWAIT_SET(plain, adl::Producer{});
    CO2_AWAIT_SET(result, co2::asResult(adl::Producer{}));
    wrapped = result->value();
}
CO2_END

void anUnrelatedGetAwaiterInTheAwaitablesNamespaceIsIgnored() {
    // 不限定的调用经 ADL 确实会找到它，而且胜过库里的模板。
    CHECK(getAwaiter(adl::Producer{}).value == 9);
    auto plain = 0;
    auto wrapped = 0;
    co2::syncWait(awaitsAProducer(plain, wrapped));
    CHECK(plain == 3);
    CHECK(wrapped == 3);
    auto const root = co2::syncWait(co2::asResult(adl::Producer{}));
    CHECK(root.has_value() && root->value() == 3);
}

#if CO2_CPLUSPLUS >= 201703L
// operator_co_await 按值交出一个删除了移动构造、只能复制的 awaiter（codex3#3）。C++17
// 起纯右值直接初始化 asResult 的内层，不需要移动；包装搬进帧时退回复制。C++14 中
// 下面的 return CopyOnlyAwaiter{} 会选中已删除的移动构造函数。
struct CopyOnlyAwaiter {
    CopyOnlyAwaiter() = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter const&) = default;
    CopyOnlyAwaiter(CopyOnlyAwaiter&&) = delete;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const { return 4; }
};

struct HandsOutACopyOnlyAwaiter {
    CopyOnlyAwaiter operator_co_await() && { return CopyOnlyAwaiter{}; }
};

auto awaitsACopyOnlyAwaiter(int& sum)
    CO2_BEG(co2::Task<>, (sum), co2::optional<co2::Result<int>> number;) {
    CO2_AWAIT_SET(number, co2::asResult(HandsOutACopyOnlyAwaiter{}));
    sum += number->value();
}
CO2_END

void asResultAcceptsAnAwaiterThatCanOnlyBeCopied() {
    auto sum = 0;
    co2::syncWait(awaitsACopyOnlyAwaiter(sum));
    CHECK(sum == 4);
    auto const root = co2::syncWait(co2::asResult(HandsOutACopyOnlyAwaiter{}));
    CHECK(root.has_value() && root->value() == 4);
}
#endif

} // namespace

int main() {
    everyWayOfTakingAnOutcomeTakesItOnce();
    aStoppedAwaitEndsTheCoroutine();
    aFailedAwaitDeliversTheErrorToThePromise();
    aValueCompletionContinuesAsUsual();
    awaitCompletionIsAskedOnceBeforeAwaitResume();
    aNonValueCompletionCleansUpInTheSameOrderAsAnException();
    aSuspendedAwaitIsAskedWhenItIsResumed();
    aYieldIsAResumePointToo();
    anLvalueAwaiterIsAskedInPlace();
    aCoroutineThatDoesNotSuspendAtTheEndDestroysItself();
#if CO2_HAS_EXCEPTIONS
    anErrorCodeReachesAStandardPromiseAsSystemError();
    aCapturedExceptionReachesAStandardPromiseUnchanged();
#endif
    valuesStillFlowThroughTheChain();
    anErrorPassesThroughEveryLayer();
    aStoppedTaskEndsEveryAwaiterAndTheRootReturnsEmpty();
#if CO2_HAS_EXCEPTIONS
    theRootThrowsTheErrorAsSystemError();
    anExceptionIsRethrownUnchangedAtTheRoot();
#endif
    joinSeesTheSameThreeOutcomes();
    aDeepChainPropagatesWithoutGrowingTheStack();
    anLvalueTaskPropagatesTheSameWay();
    anAwaiterThatOnlyKnowsThreeMembersStillWorks();
    justErrorAndWithErrorEndTheTaskWithThatError();
    justErrorWorksInAnyPromiseThatHasTheEntry();
#if CO2_HAS_EXCEPTIONS
    justErrorRaisesForACallerThatSkipsAwaitCompletion();
#endif
    asResultTurnsEveryCompletionIntoAValue();
    asResultWrapsAnyAwaitable();
    syncWaitOfAsResultHandsTheOutcomeToOrdinaryCode();
#if CO2_HAS_EXCEPTIONS
    asResultCatchesExceptionsThrownWhileStartingTheOperation();
    asResultCatchesExceptionsThrownWhileGettingTheAwaiter();
#endif
    asResultDestroysEveryInnerAwaiterItBuilt();
    anUnrelatedGetAwaiterInTheAwaitablesNamespaceIsIgnored();
#if CO2_CPLUSPLUS >= 201703L
    asResultAcceptsAnAwaiterThatCanOnlyBeCopied();
#endif
    return 0;
}
