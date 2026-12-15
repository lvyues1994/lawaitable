// fromCallback / Continuation：回调式 API → awaiter。同步完成不挂起、异步完成在回调线程
// 恢复、两方竞争、异常两条通道、stop_token 接入 API 的 cancel、void 与 move-only 结果。

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "co2/callback.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/manual_executor.hpp"
#include "co2/scheduler.hpp"
#include "co2/spawn.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/thread_pool.hpp"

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

// 续体的异常出口只在有异常的构建里存在；值、错误码、已停止三个出口两种构建都有。
template <class C, class = void> struct HasSetException : std::false_type {};
template <class C>
struct HasSetException<C, decltype(static_cast<void>(std::declval<C&>().setException(
                              std::declval<std::exception_ptr>())))>
    : std::true_type {};

static_assert(HasSetException<co2::Continuation<int>>::value ==
                  (CO2_HAS_EXCEPTIONS != 0),
              "Continuation::setException exists exactly when the build has exceptions");

// 模拟的回调式 API：把 handler 存起来，由测试代码在任意线程上触发；支持 cancel。
struct FakeApi {
    void asyncGet(std::function<void(int)> handler) {
        std::lock_guard<std::mutex> lock{mutex};
        pending = std::move(handler);
    }

    void asyncGetWithCancel(std::function<void(bool, int)> handler) {
        std::lock_guard<std::mutex> lock{mutex};
        pendingCancellable = std::move(handler);
    }

    void fire(int value) {
        std::function<void(int)> handler;
        {
            std::lock_guard<std::mutex> lock{mutex};
            handler = std::move(pending);
            pending = nullptr;
        }
        if (handler) handler(value);
    }

    void cancel() {
        std::function<void(bool, int)> handler;
        {
            std::lock_guard<std::mutex> lock{mutex};
            handler = std::move(pendingCancellable);
            pendingCancellable = nullptr;
        }
        if (handler) handler(true, 0);
    }

    void fireCancellable(int value) {
        std::function<void(bool, int)> handler;
        {
            std::lock_guard<std::mutex> lock{mutex};
            handler = std::move(pendingCancellable);
            pendingCancellable = nullptr;
        }
        if (handler) handler(false, value);
    }

    bool hasPending() {
        std::lock_guard<std::mutex> lock{mutex};
        return static_cast<bool>(pending) || static_cast<bool>(pendingCancellable);
    }

    std::mutex mutex;
    std::function<void(int)> pending;
    std::function<void(bool, int)> pendingCancellable;
};

// ---------------------------------------------------------------------------
// 同步完成

auto immediate(int v) CO2_BEG(co2::Task<int>, (v), int got{};) {
    CO2_AWAIT_AS_SET(
        got, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>([this](co2::Continuation<int> done) { done(v); }));
    CO2_RETURN(got);
}
CO2_END

void synchronousCompletionDoesNotSuspend() {
    // 同步完成的 Task 在 start 返回时就已经 done：说明 await_suspend 返回了 false。
    auto task = immediate(7);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    CHECK(co2::detail::TaskAccess::isDone(task));
    CHECK(co2::detail::TaskAccess::takeResult(task) == 7);
}

auto immediateVoid(int& counter) CO2_BEG(co2::Task<>, (counter)) {
    CO2_AWAIT_AS(co2::CallbackAwaitable<void>,
                 co2::fromCallback<void>([this](co2::Continuation<void> done) {
                     ++counter;
                     done();
                 }));
    ++counter;
}
CO2_END

void voidContinuationTakesNoArguments() {
    int counter = 0;
    co2::syncWait(immediateVoid(counter));
    CHECK(counter == 2);
}

using PairResult = std::pair<int, std::string>;

auto pairResult() CO2_BEG(co2::Task<PairResult>, (), PairResult got;) {
    // 类型与表达式都含逗号：各自用括号包裹。
    CO2_AWAIT_AS_SET(
        got, (co2::CallbackAwaitable<std::pair<int, std::string>>),
        (co2::fromCallback<PairResult>([](co2::Continuation<PairResult> done) {
            done(3, "three"); // 多参数就地构造 T
        })));
    CO2_RETURN(std::move(got));
}
CO2_END

auto uniqueResult()
    CO2_BEG(co2::Task<std::unique_ptr<int>>, (), std::unique_ptr<int> got;) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<std::unique_ptr<int>>,
                     co2::fromCallback<std::unique_ptr<int>>(
                         [](co2::Continuation<std::unique_ptr<int>> done) {
                             done(std::unique_ptr<int>{new int{9}});
                         }));
    CO2_RETURN(std::move(got));
}
CO2_END

void resultsAreConstructedInPlaceAndMovedOut() {
    auto const pair = *co2::syncWait(pairResult());
    CHECK(pair.first == 3 && pair.second == "three");
    auto unique = *co2::syncWait(uniqueResult());
    CHECK(unique != nullptr && *unique == 9);
}

// ---------------------------------------------------------------------------
// 异步完成：在回调线程上恢复

auto viaApi(FakeApi& api, std::thread::id& resumedOn)
    CO2_BEG(co2::Task<int>, (api, resumedOn), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this](co2::Continuation<int> done) {
                         api.asyncGet([done](int value) mutable { done(value); });
                     }));
    resumedOn = std::this_thread::get_id();
    CO2_RETURN(got);
}
CO2_END

void asynchronousCompletionResumesOnTheCallbackThread() {
    FakeApi api;
    auto resumedOn = std::thread::id{};
    auto task = viaApi(api, resumedOn);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    CHECK(not co2::detail::TaskAccess::isDone(task));
    CHECK(api.hasPending());

    std::thread callbackThread{[&] { api.fire(42); }};
    auto const callbackThreadId = callbackThread.get_id();
    callbackThread.join();
    CHECK(co2::detail::TaskAccess::isDone(task));
    CHECK(resumedOn == callbackThreadId);
    CHECK(co2::detail::TaskAccess::takeResult(task) == 42);
}

void syncWaitWakesFromACallbackThread() {
    FakeApi api;
    auto resumedOn = std::thread::id{};
    std::thread driver{[&] {
        while (not api.hasPending())
            std::this_thread::yield();
        api.fire(5);
    }};
    CHECK(co2::syncWait(viaApi(api, resumedOn)) == 5);
    driver.join();
}

// 两方竞争：initiate 里直接起线程完成，续体可能先于 await_suspend
// 收尾到达，也可能后到。
auto racing(std::vector<std::thread>& threads)
    CO2_BEG(co2::Task<int>, (threads), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this](co2::Continuation<int> done) {
                         threads.emplace_back([done]() mutable { done(1); });
                     }));
    CO2_RETURN(got);
}
CO2_END

void completionRacingWithSuspensionIsResolvedEitherWay() {
    for (int round = 0; round < 500; ++round) {
        std::vector<std::thread> threads;
        CHECK(co2::syncWait(racing(threads)) == 1);
        for (auto& thread : threads)
            thread.join();
    }
}

// ---------------------------------------------------------------------------
// 异常两条通道

#if CO2_HAS_EXCEPTIONS
auto initiateThrows() CO2_BEG(co2::Task<int>, (), int got{};) {
    CO2_AWAIT_AS_SET(
        got, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>([](co2::Continuation<int>) { throw ExpectedError{}; }));
    CO2_RETURN(got);
}
CO2_END

void exceptionsFromInitiateAreDeliveredIntoTheCoroutine() {
    bool thrown = false;
    try {
        co2::syncWait(initiateThrows());
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
}

auto completesWithException(FakeApi& api) CO2_BEG(co2::Task<int>, (api), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this](co2::Continuation<int> done) {
                         api.asyncGet([done](int) mutable {
                             done.setException(
                                 std::make_exception_ptr(ExpectedError{}));
                         });
                     }));
    CO2_RETURN(got);
}
CO2_END

void setExceptionIsRethrownByAwaitResume() {
    FakeApi api;
    auto task = completesWithException(api);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    api.fire(0);
    CHECK(co2::detail::TaskAccess::isDone(task));
    bool thrown = false;
    try {
        co2::detail::TaskAccess::takeResult(task);
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
}

// T 的构造函数抛出：续体已被 claim，异常改走异常通道，等待仍然完成（否则协程会永远
// 挂在这个 await 上）。
struct ThrowsOnConstruction {
    explicit ThrowsOnConstruction(int) { throw ExpectedError{}; }
};

auto resultConstructorThrows(FakeApi& api)
    CO2_BEG(co2::Task<int>, (api), co2::detail::ResultStorage<ThrowsOnConstruction> got;) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<ThrowsOnConstruction>,
                     co2::fromCallback<ThrowsOnConstruction>(
                         [this](co2::Continuation<ThrowsOnConstruction> done) {
                             api.asyncGet([done](int const value) mutable {
                                 done(value); // 就地构造 T 时抛出
                             });
                         }));
    CO2_RETURN(0);
}
CO2_END

void throwingResultConstructorCompletesTheAwaitWithTheException() {
    FakeApi api;
    auto task = resultConstructorThrows(api);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    CHECK(not co2::detail::TaskAccess::isDone(task));
    api.fire(0); // 回调方不需要捕获任何东西
    CHECK(co2::detail::TaskAccess::isDone(task));
    bool thrown = false;
    try {
        co2::detail::TaskAccess::takeResult(task);
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
}

// T 构造好之后，同一完整表达式里的临时对象析构抛出（codex5 扫描）：T 的构造函数只接受
// Ticket const&，续体收到的是 Source，转换出的 Ticket 在 T 构造好之后析构并抛出。T 要被
// 销毁，异常照常交付——之前异常写进与值共用的存储，覆盖了活着的 T。
int liveFromTicket = 0;
bool ticketThrows = false;

struct TicketSource {};

struct Ticket {
    Ticket(TicketSource) noexcept {} // 有意隐式
    Ticket(Ticket const&) noexcept = default;
    Ticket& operator=(Ticket const&) = delete;
    ~Ticket() noexcept(false) {
        if (ticketThrows) {
            ticketThrows = false;
            throw ExpectedError{};
        }
    }
};

struct FromTicket {
    FromTicket(Ticket const&) noexcept { ++liveFromTicket; } // 有意隐式
    FromTicket(FromTicket&&) noexcept { ++liveFromTicket; }
    FromTicket& operator=(FromTicket const&) = delete;
    ~FromTicket() { --liveFromTicket; }
};

auto resultFromATicket()
    CO2_BEG(co2::Task<int>, (), co2::detail::ResultStorage<FromTicket> got;) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<FromTicket>,
                     co2::fromCallback<FromTicket>(
                         [](co2::Continuation<FromTicket> done) {
                             ticketThrows = true;
                             done(TicketSource{});
                         }));
    CO2_RETURN(0);
}
CO2_END

void aThrowingConversionTemporaryDestroysTheConstructedResult() {
    liveFromTicket = 0;
    bool thrown = false;
    try {
        static_cast<void>(co2::syncWait(resultFromATicket()));
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
    CHECK(liveFromTicket == 0);
}
#endif

// ---------------------------------------------------------------------------
// 结果的生命周期：awaiter 里的 T 没有自己的 engaged 标志，"有没有对象"记在原子状态字
// 的 HasValue 位上。这里核对每条路径上构造与析构都恰好配对。

struct Tracked {
    static std::atomic<int> live;
    static std::atomic<int> constructed;
#if CO2_HAS_EXCEPTIONS
    static bool throwOnMove; // 只在单线程用例里改动
#endif

    explicit Tracked(int const payload_) : payload{payload_} {
        ++live;
        ++constructed;
    }

    Tracked(Tracked&& other) : payload{other.payload} {
#if CO2_HAS_EXCEPTIONS
        if (throwOnMove) throw ExpectedError{};
#endif
        ++live;
        ++constructed;
    }

    Tracked(Tracked const&) = delete;
    Tracked& operator=(Tracked const&) = delete;
    Tracked& operator=(Tracked&&) = delete;

    ~Tracked() { --live; }

    int payload;
};

std::atomic<int> Tracked::live{0};
std::atomic<int> Tracked::constructed{0};
#if CO2_HAS_EXCEPTIONS
bool Tracked::throwOnMove = false;
#endif

auto trackedSynchronously(int v)
    CO2_BEG(co2::Task<int>, (v), co2::detail::ResultStorage<Tracked> got;) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<Tracked>,
                     co2::fromCallback<Tracked>(
                         [this](co2::Continuation<Tracked> done) { done(v); }));
    CO2_RETURN(got.get().payload);
}
CO2_END

// 续体在另一线程上调用，结果在那里就地构造、在恢复后的协程里取走。
auto trackedFromAnotherThread(std::vector<std::thread>& threads, int v)
    CO2_BEG(co2::Task<int>, (threads, v), co2::detail::ResultStorage<Tracked> got;) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<Tracked>,
                     co2::fromCallback<Tracked>([this](co2::Continuation<Tracked> done) {
                         threads.emplace_back([done, this]() mutable { done(v); });
                     }));
    CO2_RETURN(got.get().payload);
}
CO2_END

void resultIsConstructedOnceAndDestroyedOnce() {
    Tracked::constructed = 0;
    CHECK(co2::syncWait(trackedSynchronously(7)) == 7);
    CHECK(Tracked::live == 0);
    // 就地构造 1 次 + await_resume 移出 1 次 + 帧局部 got 接收 1 次。
    CHECK(Tracked::constructed == 3);

    for (int round = 0; round < 200; ++round) {
        Tracked::constructed = 0;
        std::vector<std::thread> threads;
        CHECK(co2::syncWait(trackedFromAnotherThread(threads, round)) == round);
        for (auto& thread : threads)
            thread.join();
        CHECK(Tracked::live == 0);
        CHECK(Tracked::constructed == 3);
    }
}

#if CO2_HAS_EXCEPTIONS
// await_resume 移出结果时移动构造抛出：异常进入协程体，留在 awaiter 里的那一份由
// awaiter 的析构函数清理，不重复析构。
struct ThrowOnMoveScope {
    ThrowOnMoveScope() { Tracked::throwOnMove = true; }
    ~ThrowOnMoveScope() { Tracked::throwOnMove = false; }
};

void throwingMoveOutOfTheAwaiterIsCleanedUpExactlyOnce() {
    Tracked::constructed = 0;
    bool thrown = false;
    {
        ThrowOnMoveScope const scope;
        try {
            co2::syncWait(trackedSynchronously(1));
        } catch (ExpectedError const&) {
            thrown = true;
        }
    }
    CHECK(thrown);
    CHECK(Tracked::live == 0);
    CHECK(Tracked::constructed == 1); // 只有就地构造的那一份
}

// 续体先到再调 setException：错误通道优先，不会有结果对象残留。
auto voidCompletesWithException() CO2_BEG(co2::Task<>, ()) {
    CO2_AWAIT_AS(co2::CallbackAwaitable<void>,
                 co2::fromCallback<void>([](co2::Continuation<void> done) {
                     done.setException(std::make_exception_ptr(ExpectedError{}));
                 }));
    CO2_RETURN();
}
CO2_END
#endif

auto voidCompletesFromAnotherThread(std::vector<std::thread>& threads, int& hits)
    CO2_BEG(co2::Task<>, (threads, hits)) {
    CO2_AWAIT_AS(co2::CallbackAwaitable<void>,
                 co2::fromCallback<void>([this](co2::Continuation<void> done) {
                     threads.emplace_back([done]() mutable { done(); });
                 }));
    ++hits;
    CO2_RETURN();
}
CO2_END

void voidResultsTakeBothChannels() {
#if CO2_HAS_EXCEPTIONS
    bool thrown = false;
    try {
        co2::syncWait(voidCompletesWithException());
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
#endif

    int hits = 0;
    for (int round = 0; round < 200; ++round) {
        std::vector<std::thread> threads;
        co2::syncWait(voidCompletesFromAnotherThread(threads, hits));
        for (auto& thread : threads)
            thread.join();
    }
    CHECK(hits == 200);
}

// ---------------------------------------------------------------------------
// stop_token 接到 API 的 cancel

auto cancellable(FakeApi& api, co2::ThreadPool& pool)
    CO2_BEG(co2::Task<int>, (api, pool), int got{};) {
    CO2_AWAIT(co2::scheduleOn(pool));
    CO2_AWAIT_AS_SET(
        got, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>([this](co2::Continuation<int> done,
                                      co2::stop_token token) {
            // 用 shared_ptr 让 stop_callback 活到回调为止：回调到达时释放它。
            auto guard =
                std::make_shared<co2::stop_callback<>>(token, [this] { api.cancel(); });
            api.asyncGetWithCancel([done, guard](bool cancelled, int value) mutable {
                guard.reset();
                if (cancelled)
                    done.setStopped();
                else
                    done(value);
            });
        }));
    CO2_RETURN(got);
}
CO2_END

void stopRequestReachesTheApiThroughTheInitiateToken() {
    co2::ThreadPool pool{1U};
    FakeApi api;
    auto handle = co2::spawn(pool, cancellable(api, pool));
    while (not api.hasPending())
        std::this_thread::yield();
    CHECK(not handle.isReady());
    // → stop_callback → api.cancel() → API 以"已取消"回调 → 续体 setStopped()
    CHECK(handle.requestStop());
    CHECK(not handle.join().has_value());
}

void normalCompletionWinsWhenNoStopIsRequested() {
    co2::ThreadPool pool{1U};
    FakeApi api;
    auto handle = co2::spawn(pool, cancellable(api, pool));
    while (not api.hasPending())
        std::this_thread::yield();
    api.fireCancellable(11);
    CHECK(handle.join() == 11);
}

auto tokenless(co2::stop_token& seen) CO2_BEG(co2::Task<int>, (seen), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>(
                         [this](co2::Continuation<int> done, co2::stop_token token) {
                             seen = token;
                             done(1);
                         }));
    CO2_RETURN(got);
}
CO2_END

void initiateReceivesTheCoroutinesToken() {
    co2::stop_source source;
    co2::stop_token seen;
    CHECK(co2::syncWait(tokenless(seen), source.get_token()) == 1);
    CHECK(seen == source.get_token());
    co2::stop_token rootless;
    CHECK(co2::syncWait(tokenless(rootless)) == 1);
    CHECK(not rootless.stop_possible());
}

// ---------------------------------------------------------------------------
// move-only 闭包：initiate 以 MoveOnlyFunction 保存，捕获 unique_ptr 也能编译；awaiter
// 的布局与内联性由 allocation_tests 核对。

auto ownsItsPayload(std::unique_ptr<int> payload)
    CO2_BEG(co2::Task<int>, (payload), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([p = std::move(payload)](
                                                co2::Continuation<int> done) mutable {
                         done(*p);
                         p.reset();
                     }));
    CO2_RETURN(got);
}
CO2_END

auto ownsItsPayloadWithToken(std::unique_ptr<int> payload, bool& sawToken)
    CO2_BEG(co2::Task<int>, (payload, sawToken), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this, p = std::move(payload)](
                                                co2::Continuation<int> done,
                                                co2::stop_token token) mutable {
                         sawToken = token.stop_possible();
                         done(*p * 2);
                     }));
    CO2_RETURN(got);
}
CO2_END

void moveOnlyInitiateClosuresAreAccepted() {
    CHECK(co2::syncWait(ownsItsPayload(std::unique_ptr<int>{new int{5}})) == 5);
    bool sawToken = false;
    co2::stop_source source;
    CHECK(co2::syncWait(ownsItsPayloadWithToken(std::unique_ptr<int>{new int{6}},
                                                sawToken),
                        source.get_token()) == 12);
    CHECK(sawToken);
}

// ---------------------------------------------------------------------------
// 泛型 lambda 与作为 API 包装函数被别的协程等待

auto genericInitiate(int v) CO2_BEG(co2::Task<int>, (v), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this](auto done) { done(v * 2); }));
    CO2_RETURN(got);
}
CO2_END

auto callsWrapper(FakeApi& api, std::thread::id& resumedOn)
    CO2_BEG(co2::Task<int>, (api, resumedOn), int a{}; int b{};) {
    CO2_AWAIT_SET(a, genericInitiate(4));
    CO2_AWAIT_SET(b, viaApi(api, resumedOn));
    CO2_RETURN(a + b);
}
CO2_END

void wrappedApisComposeLikeAnyTask() {
    FakeApi api;
    auto resumedOn = std::thread::id{};
    std::thread driver{[&] {
        while (not api.hasPending())
            std::this_thread::yield();
        api.fire(2);
    }};
    CHECK(co2::syncWait(callsWrapper(api, resumedOn)) == 10);
    driver.join();
}

// 续体被存进 ManualExecutor 驱动的回调里：完成在驱动线程上发生。
auto viaExecutorCallback(co2::ManualExecutor& executor,
                         std::vector<std::function<void()>>& queue)
    CO2_BEG(co2::Task<int>, (executor, queue), int got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>([this](co2::Continuation<int> done) {
                         queue.push_back([done]() mutable { done(21); });
                     }));
    CO2_AWAIT(co2::scheduleOn(executor)); // 回到"事件循环"线程的显式方式
    CO2_RETURN(got * 2);
}
CO2_END

void continuationCanBeStoredAndInvokedLater() {
    co2::ManualExecutor executor;
    std::vector<std::function<void()>> queue;
    auto task = viaExecutorCallback(executor, queue);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    CHECK(queue.size() == 1U);
    queue.front()();
    CHECK(not co2::detail::TaskAccess::isDone(task));
    CHECK(executor.run() == 1U);
    CHECK(co2::detail::TaskAccess::takeResult(task) == 42);
}

// 接收 stop_token 的 initiate 返回非 void 值时照常忽略返回值；超对齐的闭包落到堆上时
// 必须保持其对齐要求。
struct alignas(64) OverAlignedInitiate {
    int value;
    int operator()(co2::Continuation<int> done, co2::stop_token) const {
        auto const address = reinterpret_cast<std::uintptr_t>(this);
        CHECK(address % 64U == 0U);
        done(value);
        return value;
    }
};

auto viaNonVoidAndOverAlignedInitiate()
    CO2_BEG(co2::Task<int>, (), int first{}; int second{};) {
    CO2_AWAIT_AS_SET(
        first, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>([](co2::Continuation<int> done, co2::stop_token) {
            done(20);
            return 999;
        }));
    CO2_AWAIT_AS_SET(second, co2::CallbackAwaitable<int>,
                     co2::fromCallback<int>(OverAlignedInitiate{22}));
    CO2_RETURN(first + second);
}
CO2_END

void initiateMayReturnNonVoidAndBeOverAligned() {
    for (int round = 0; round < 16; ++round)
        CHECK(co2::syncWait(viaNonVoidAndOverAlignedInitiate()) == 42);
}

} // namespace

int main() {
    synchronousCompletionDoesNotSuspend();
    initiateMayReturnNonVoidAndBeOverAligned();
    voidContinuationTakesNoArguments();
    resultsAreConstructedInPlaceAndMovedOut();
    asynchronousCompletionResumesOnTheCallbackThread();
    syncWaitWakesFromACallbackThread();
    completionRacingWithSuspensionIsResolvedEitherWay();
#if CO2_HAS_EXCEPTIONS
    exceptionsFromInitiateAreDeliveredIntoTheCoroutine();
    setExceptionIsRethrownByAwaitResume();
    throwingResultConstructorCompletesTheAwaitWithTheException();
    aThrowingConversionTemporaryDestroysTheConstructedResult();
#endif
    resultIsConstructedOnceAndDestroyedOnce();
#if CO2_HAS_EXCEPTIONS
    throwingMoveOutOfTheAwaiterIsCleanedUpExactlyOnce();
#endif
    voidResultsTakeBothChannels();
    stopRequestReachesTheApiThroughTheInitiateToken();
    normalCompletionWinsWhenNoStopIsRequested();
    initiateReceivesTheCoroutinesToken();
    moveOnlyInitiateClosuresAreAccepted();
    wrappedApisComposeLikeAnyTask();
    continuationCanBeStoredAndInvokedLater();
    return 0;
}
