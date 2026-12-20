// co2 v2：spawn / JoinHandle，以及 stop_token 沿 Task 树的传播。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include "co2/coroutine.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/env.hpp"
#include "co2/manual_executor.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/scheduler.hpp"
#include "co2/spawn.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/thread_pool.hpp"
#include "co2/unstoppable.hpp"

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

struct ExpectedError : std::runtime_error {
    ExpectedError() : std::runtime_error{"expected"} {}
};

struct Guard {
    explicit Guard(std::atomic<int>& destroyed_) noexcept : destroyed{&destroyed_} {}
    Guard(Guard const&) = delete;
    Guard& operator=(Guard const&) = delete;
    ~Guard() { destroyed->fetch_add(1); }
    std::atomic<int>* destroyed;
};

// ---------------------------------------------------------------------------
// 基本 spawn / join

auto answer(int value) CO2_BEG(co2::Task<int>, (value)) { CO2_RETURN(value); }
CO2_END

auto touch(std::atomic<int>& counter) CO2_BEG(co2::Task<>, (counter)) {
    counter.fetch_add(1);
    CO2_RETURN();
}
CO2_END

void spawnOnAManualExecutorStartsWhenItRuns() {
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, answer(5));
    CHECK(handle);
    CHECK(not handle.isReady());
    CHECK(executor.pending() == 1U);
    CHECK(executor.run() == 1U);
    CHECK(handle.isReady());
    CHECK(handle.join() == 5);
}

void spawnOnAThreadPoolJoinsFromTheCallingThread() {
    co2::ThreadPool pool{2U};
    std::atomic<int> counter{0};
    auto first = co2::spawn(pool, answer(7));
    auto second = co2::spawn(pool, touch(counter));
    CHECK(first.join() == 7);
    second.join();
    CHECK(counter.load() == 1);
}

// join() 的返回值与 syncWait 同形：结果放在 optional 里，void 用 Unit 占位。
void joinReturnsAnOptional() {
    co2::ManualExecutor executor;
    std::atomic<int> counter{0};
    auto value = co2::spawn(executor, answer(5));
    auto done = co2::spawn(executor, touch(counter));
    static_assert(std::is_same<decltype(value.join()), co2::optional<int>>::value,
                  "JoinHandle<int>::join() must return co2::optional<int>");
    static_assert(
        std::is_same<decltype(done.join()), co2::optional<co2::Unit>>::value,
        "JoinHandle<void>::join() must return co2::optional<co2::Unit>");
    CHECK(executor.run() == 2U);

    co2::optional<int> const joined = value.join();
    CHECK(joined.has_value());
    CHECK(*joined == 5);
    CHECK(done.join().has_value());
    CHECK(counter.load() == 1);
}

#if CO2_HAS_EXCEPTIONS
auto failing() CO2_BEG(co2::Task<int>, ()) {
    throw ExpectedError{};
    CO2_RETURN(0);
}
CO2_END

void joinRethrowsTheTaskException() {
    co2::ThreadPool pool{1U};
    auto handle = co2::spawn(pool, failing());
    bool thrown = false;
    try {
        handle.join();
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
}
#endif

auto uniqueAnswer() CO2_BEG(co2::Task<std::unique_ptr<int>>, ()) {
    CO2_RETURN(std::unique_ptr<int>{new int{9}});
}
CO2_END

void joinMovesOutMoveOnlyResults() {
    co2::ThreadPool pool{1U};
    auto result = *co2::spawn(pool, uniqueAnswer()).join();
    CHECK(result != nullptr && *result == 9);
}

// ---------------------------------------------------------------------------
// 在协程里等待 JoinHandle

auto awaitsHandles(co2::ThreadPool& pool)
    CO2_BEG(co2::Task<int>, (pool), co2::JoinHandle<int> borrowed; int first{};
            int second{};) {
    borrowed = co2::spawn(pool, answer(1));
    CO2_AWAIT_SET(first, borrowed);                     // 左值：借用
    CO2_AWAIT_SET(second, co2::spawn(pool, answer(2))); // 右值：拥有
    CHECK(borrowed.isReady());
    CO2_RETURN(first + second);
}
CO2_END

void joinHandlesAreAwaitable() {
    co2::ThreadPool pool{2U};
    CHECK(co2::syncWait(awaitsHandles(pool)) == 3);
}

auto awaitsReadyHandle(co2::JoinHandle<int>& handle)
    CO2_BEG(co2::Task<int>, (handle), int value{};) {
    CO2_AWAIT_SET(value, handle);
    CO2_RETURN(value);
}
CO2_END

void awaitingAnAlreadyCompletedHandleDoesNotSuspend() {
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, answer(4));
    CHECK(executor.run() == 1U);
    CHECK(co2::syncWait(awaitsReadyHandle(handle)) == 4);
}

// ---------------------------------------------------------------------------
// stop_token：请求、观察、传播

// 自己轮询令牌、自己决定什么时候结束。scheduleOn 是取消点，所以这里的 hop 用
// unstoppable 包住：否则协程会在 hop 回来时就以已停止结束，走不到下面的 CO2_RETURN。
auto spinUntilStopped(co2::ThreadPool& pool)
    CO2_BEG(co2::Task<int>, (pool), co2::stop_token token; int hops{};) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    CHECK(token.stop_possible());
    while (not token.stop_requested()) {
        ++hops;
        CO2_AWAIT(co2::unstoppable(co2::scheduleOn(pool)));
    }
    CO2_RETURN(hops);
}
CO2_END

void requestStopIsObservedThroughGetStopToken() {
    co2::ThreadPool pool{2U};
    auto handle = co2::spawn(pool, spinUntilStopped(pool));
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    CHECK(not handle.isReady());
    CHECK(handle.requestStop());
    CHECK(handle.getStopToken().stop_requested());
    CHECK(handle.join() >= 0);
}

auto hopsForever(co2::ThreadPool& pool) CO2_BEG(co2::Task<int>, (pool)) {
    for (;;)
        CO2_AWAIT(co2::scheduleOn(pool));
}
CO2_END

// 不轮询也能取消：scheduleOn 是取消点，停止请求之后的下一次 hop 回来时 Task 以已停止
// 结束，join() 返回空的 optional。
void requestStopEndsAHoppingTaskAtItsNextHop() {
    co2::ThreadPool pool{2U};
    auto handle = co2::spawn(pool, hopsForever(pool));
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    CHECK(not handle.isReady());
    CHECK(handle.requestStop());
    CHECK(not handle.join().has_value());
}

auto guardedSpin(co2::ThreadPool& pool, std::atomic<int>& destroyed)
    CO2_BEG(co2::Task<>, (pool, destroyed), co2::detail::ResultStorage<Guard> guard;
            co2::stop_token token;) {
    guard.emplace(destroyed);
    CO2_AWAIT_SET(token, co2::getStopToken());
    while (not token.stop_requested())
        CO2_AWAIT(co2::scheduleOn(pool));
}
CO2_END

void droppingAJoinHandleRequestsStopAndDetaches() {
    std::atomic<int> destroyed{0};
    {
        co2::ThreadPool pool{2U};
        for (int i = 0; i < 8; ++i)
            co2::spawn(pool, guardedSpin(pool, destroyed));
        // 句柄已全部丢弃：每个 Task 收到停止请求，在下一次 hop 回来时以已停止结束，帧被
        // 销毁——线程池析构会排空。
    }
    CHECK(destroyed.load() == 8);
}

auto reportsToken(co2::stop_token& seen) CO2_BEG(co2::Task<>, (seen)) {
    CO2_AWAIT_SET(seen, co2::getStopToken());
}
CO2_END

auto parentOf(co2::stop_token& parentSeen, co2::stop_token& childSeen)
    CO2_BEG(co2::Task<>, (parentSeen, childSeen)) {
    CO2_AWAIT_SET(parentSeen, co2::getStopToken());
    CO2_AWAIT(reportsToken(childSeen));
}
CO2_END

void childTasksInheritTheParentsToken() {
    co2::stop_source source;
    co2::stop_token parentSeen;
    co2::stop_token childSeen;
    co2::syncWait(parentOf(parentSeen, childSeen), source.get_token());
    CHECK(parentSeen == source.get_token());
    CHECK(childSeen == source.get_token());

    co2::stop_token rootless;
    co2::syncWait(reportsToken(rootless));
    CHECK(not rootless.stop_possible());
}

// 自定义的根 promise：get_stop_token() 每次返回一个临时 token，它的 stop_source 随即销毁。
// 子 Task 沿 co2 自己的 promise 继承时只借用父的停止状态；但这里没有别人替这个返回值
// 保活，子 Task 必须自己持有一份，否则挂起之后再读就是悬空指针。
struct ForeignRoot {
    struct promise_type {
        ForeignRoot get_return_object() noexcept {
            return ForeignRoot{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
        co2::stop_token get_stop_token() const { return co2::stop_source{}.get_token(); }
    };
    co2::coroutine_handle<promise_type> handle;
};

auto readsTokenAfterSuspending(co2::ManualExecutor& executor, bool& possible)
    CO2_BEG(co2::Task<>, (executor, possible), co2::stop_token token;) {
    CO2_AWAIT(co2::scheduleOn(executor));
    CO2_AWAIT_SET(token, co2::getStopToken());
    possible = token.stop_possible();
}
CO2_END

auto grandchildReadsToken(co2::ManualExecutor& executor, bool& possible)
    CO2_BEG(co2::Task<>, (executor, possible)) {
    CO2_AWAIT(readsTokenAfterSuspending(executor, possible));
}
CO2_END

auto foreignRoot(co2::ManualExecutor& executor, bool& possible)
    CO2_BEG(ForeignRoot, (executor, possible)) {
    CO2_AWAIT(grandchildReadsToken(executor, possible));
}
CO2_END

void descendantsOfAForeignPromiseKeepTheInheritedTokenAlive() {
    co2::ManualExecutor executor;
    auto possible = true;
    auto root = foreignRoot(executor, possible);
    CHECK(executor.run() == 1U);
    CHECK(root.handle.done());
    // 源早已销毁：token 仍然可读，只是不可能再被请求。
    CHECK(not possible);
    root.handle.destroy();
}

void spawnForwardsTheParentsStopRequest() {
    co2::ThreadPool pool{2U};
    co2::stop_source parent;
    auto handle = co2::spawn(pool, spinUntilStopped(pool), parent.get_token());
    CHECK(handle.getStopToken() != parent.get_token());
    std::this_thread::sleep_for(std::chrono::milliseconds{2});
    CHECK(parent.request_stop());
    CHECK(handle.getStopToken().stop_requested());
    CHECK(handle.join() >= 0);
}

void spawnWithAnAlreadyStoppedParentStartsStopped() {
    co2::ThreadPool pool{1U};
    co2::stop_source parent;
    parent.request_stop();
    auto handle = co2::spawn(pool, spinUntilStopped(pool), parent.get_token());
    CHECK(handle.join() == 0);
}

// 析构时请求停止是为了让还在跑的 Task 尽快收尾；Task 已经完成就没有可停止的东西，
// 之前拿走的 token 也不该在事后变成"已请求"。
void destroyingACompletedJoinHandleDoesNotRequestStop() {
    co2::ManualExecutor executor;
    co2::stop_token token;
    {
        auto handle = co2::spawn(executor, answer(1));
        token = handle.getStopToken();
        executor.run();
        CHECK(handle.join() == 1);
    }
    CHECK(not token.stop_requested());
}

void joinHandlesAreMovable() {
    co2::ThreadPool pool{1U};
    auto first = co2::spawn(pool, answer(3));
    co2::JoinHandle<int> second;
    CHECK(first && not second);
    second = std::move(first);
    CHECK(not first && second);
    auto third{std::move(second)};
    CHECK(third.join() == 3);
}

// 借用等待（CO2_AWAIT 左值 JoinHandle）挂起期间移动 JoinHandle（新旧都活着，codex#12）：
// 等待者记的是任务帧，不是 JoinHandle 里 Task 成员的地址，完成后照样取得到结果。
auto answerLater() CO2_BEG(co2::Task<int>, ()) { CO2_RETURN(5); }
CO2_END

auto borrowsTheHandle(co2::JoinHandle<int>& handle)
    CO2_BEG(co2::Task<int>, (handle), int value{};) {
    CO2_AWAIT_SET(value, handle); // 左值：借用，不取走所有权
    CO2_RETURN(value);
}
CO2_END

void aJoinHandleMayBeMovedWhileABorrowedAwaitIsSuspended() {
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, answerLater());
    auto waiter = borrowsTheHandle(handle);
    co2::detail::TaskAccess::start(waiter, co2::noop_coroutine()); // 挂在 handle 上
    CHECK(not co2::detail::TaskAccess::isDone(waiter));
    auto moved = std::move(handle); // 两个 JoinHandle 都活着
    executor.run();                 // 被 spawn 的任务完成，恢复等待者
    CHECK(co2::detail::TaskAccess::isDone(waiter));
    CHECK(co2::detail::TaskAccess::takeResult(waiter) == 5);
}

} // namespace

int main() {
    spawnOnAManualExecutorStartsWhenItRuns();
    spawnOnAThreadPoolJoinsFromTheCallingThread();
    joinReturnsAnOptional();
#if CO2_HAS_EXCEPTIONS
    joinRethrowsTheTaskException();
#endif
    joinMovesOutMoveOnlyResults();
    joinHandlesAreAwaitable();
    awaitingAnAlreadyCompletedHandleDoesNotSuspend();
    requestStopIsObservedThroughGetStopToken();
    requestStopEndsAHoppingTaskAtItsNextHop();
    droppingAJoinHandleRequestsStopAndDetaches();
    childTasksInheritTheParentsToken();
    descendantsOfAForeignPromiseKeepTheInheritedTokenAlive();
    spawnForwardsTheParentsStopRequest();
    spawnWithAnAlreadyStoppedParentStartsStopped();
    destroyingACompletedJoinHandleDoesNotRequestStop();
    joinHandlesAreMovable();
    aJoinHandleMayBeMovedWhileABorrowedAwaitIsSuspended();
    return 0;
}
