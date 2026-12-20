// 边角用例：宏的逃生口、大 awaiter 的堆回落、生成器与 stop_token 的生命周期边界、
// 跨线程的 AsyncGenerator、外部多线程并发提交、嵌套 spawn。

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "co2/async_generator.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/generator.hpp"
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

struct Counters {
    int constructed{};
    int destroyed{};
    int alive() const noexcept { return constructed - destroyed; }
};

struct Tracked {
    explicit Tracked(Counters& counters_) noexcept : counters{&counters_} {
        ++counters->constructed;
    }
    Tracked(Tracked&& other) noexcept : counters{other.counters} {
        ++counters->constructed;
    }
    Tracked(Tracked const&) = delete;
    Tracked& operator=(Tracked const&) = delete;
    Tracked& operator=(Tracked&&) = delete;
    ~Tracked() { ++counters->destroyed; }
    Counters* counters;
};

// ---------------------------------------------------------------------------
// CO2_AWAIT_AS：表达式含 lambda 时 decltype 不可用，显式给出 awaitable 类型。

struct IntCompute {
    int (*function)(int);
    int argument;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const { return function(argument); }
};

int triple(int v) { return v * 3; }

// 花括号不保护宏参数里的逗号，含逗号的表达式要再包一层圆括号。
auto usesAwaitAs(int seed) CO2_BEG(co2::Task<int>, (seed), int value{};) {
    CO2_AWAIT_AS(IntCompute, (IntCompute{&triple, seed}));
    CO2_AWAIT_AS_SET(value, IntCompute,
                     (IntCompute{[](int v) { return v + 1; }, seed}));
    CO2_RETURN(value);
}
CO2_END

void awaitAsAcceptsExpressionsWithLambdas() {
    CHECK(co2::syncWait(usesAwaitAs(41)) == 42);
}

// CO2_AWAIT_AS 给出的类型决定 awaiter 在帧里的形式：左值引用类型就地使用那个对象（与
// CO2_AWAIT 对左值的默认行为相同）；非引用类型则把它复制进帧。后者是一条出路——左值
// 所指的对象活不过挂起点时（例如它属于表达式里的某个临时对象），就要一份副本。
struct SelfAware {
    SelfAware(int& copies_) noexcept : copies{&copies_} {}
    SelfAware(SelfAware const& other) noexcept
        : copies{other.copies}, original{other.original} {
        ++*copies;
    }
    SelfAware& operator=(SelfAware const&) = delete;

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    // 协议调用落在原对象上，还是落在帧里的副本上。
    bool await_resume() const noexcept { return this == original; }

    int* copies;
    SelfAware const* original{this};
};

auto awaitsAsReferenceThenAsValue(SelfAware& awaiter, bool& referenceUsedOriginal,
                                  bool& valueUsedOriginal)
    CO2_BEG(co2::Task<>, (awaiter, referenceUsedOriginal, valueUsedOriginal)) {
    CO2_AWAIT_AS_SET(referenceUsedOriginal, SelfAware&, awaiter);
    CO2_AWAIT_AS_SET(valueUsedOriginal, SelfAware, awaiter);
}
CO2_END

void awaitAsChoosesBetweenInPlaceAndACopy() {
    auto copies = 0;
    SelfAware awaiter{copies};
    auto referenceUsedOriginal = false;
    auto valueUsedOriginal = true;
    co2::syncWait(
        awaitsAsReferenceThenAsValue(awaiter, referenceUsedOriginal, valueUsedOriginal));
    CHECK(referenceUsedOriginal);
    CHECK(not valueUsedOriginal);
    CHECK(copies == 1);
}

// ---------------------------------------------------------------------------
// 局部列表与 CO2_RETURN 的实参里可以有很多顶层逗号（模板实参、花括号初始化）。宏按
// 实参个数选择展开分支，个数上限是 64，而不是早先的 8。

auto manyCommas()
    CO2_BEG((co2::Task<std::array<int, 12>>), (), std::pair<int, int> a{1, 2};
            std::pair<int, int> b{3, 4}; std::pair<int, int> c{5, 6};
            std::pair<int, int> d{7, 8}; std::pair<int, int> e{9, 10};
            std::pair<int, int> f{11, 12};) {
    CO2_RETURN(std::array<int, 12>{{a.first, a.second, b.first, b.second, c.first,
                                    c.second, d.first, d.second, e.first, e.second,
                                    f.first, f.second}});
}
CO2_END

auto manyCommasWithAllocator()
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, std::allocator<unsigned char>{}, (),
                           std::pair<int, int> a{1, 2}; std::pair<int, int> b{3, 4};
                           std::pair<int, int> c{5, 6}; std::pair<int, int> d{7, 8};
                           std::pair<int, int> e{9, 10};
                           std::pair<int, int> f{11, 12};) {
    CO2_RETURN(a.first + b.first + c.first + d.first + e.first + f.second);
}
CO2_END

void macroArgumentsMayContainManyTopLevelCommas() {
    auto const values = *co2::syncWait(manyCommas());
    for (auto index = std::size_t{}; index != values.size(); ++index)
        CHECK(values[index] == static_cast<int>(index) + 1);
    CHECK(co2::syncWait(manyCommasWithAllocator()) == 1 + 3 + 5 + 7 + 9 + 12);
}

// ---------------------------------------------------------------------------
// 大 awaiter 经宏路径回落到堆，语义不变。

struct LargeReady {
    explicit LargeReady(int v) noexcept : value{v} {}
    bool await_ready() const noexcept { return false; }
    bool await_suspend(co2::coroutine_handle<>) const noexcept { return false; }
    int await_resume() const noexcept { return value; }
    int value;
    unsigned char padding[CO2_AWAIT_STORAGE_SIZE * 4U]{};
};

auto awaitsLarge(int v) CO2_BEG(co2::Task<int>, (v), int result{};) {
    static_assert(not co2::detail::AwaitSlot<>::isInline<LargeReady>(),
                  "the awaiter must exceed the inline slot");
    CO2_AWAIT_SET(result, LargeReady{v});
    CO2_AWAIT_SET(result, LargeReady{result + 1});
    CO2_RETURN(result);
}
CO2_END

void largeAwaitersFallBackToTheHeapTransparently() {
    CHECK(co2::syncWait(awaitsLarge(1)) == 2);
}

// ---------------------------------------------------------------------------
// Generator 边界

auto trackedGenerator(Tracked tracked, int limit)
    CO2_BEG(co2::Generator<int>, (tracked, limit), int i{};) {
    for (i = 0; i < limit; ++i)
        CO2_YIELD(i);
}
CO2_END

void unstartedGeneratorReleasesItsParameters() {
    Counters counters;
    {
        auto generator = trackedGenerator(Tracked{counters}, 3);
        CHECK(counters.alive() == 1);
    }
    CHECK(counters.alive() == 0);
}

#if CO2_HAS_EXCEPTIONS
auto throwsBeforeFirstYield() CO2_BEG(co2::Generator<int>, ()) {
    throw ExpectedError{};
    CO2_YIELD(0);
}
CO2_END

void generatorThrowingBeforeTheFirstYieldThrowsFromBegin() {
    auto generator = throwsBeforeFirstYield();
    bool thrown = false;
    try {
        generator.begin();
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
}

auto nestedThrowsBeforeFirstYield() CO2_BEG(co2::Generator<int>, ()) {
    CO2_YIELD(1);
    CO2_YIELD(co2::elements_of(throwsBeforeFirstYield()));
    CO2_YIELD(2);
}
CO2_END

void nestedGeneratorThrowingBeforeItsFirstYieldPropagates() {
    auto generator = nestedThrowsBeforeFirstYield();
    auto it = generator.begin();
    CHECK(*it == 1);
    bool thrown = false;
    try {
        ++it;
    } catch (ExpectedError const&) {
        thrown = true;
    }
    CHECK(thrown);
    CHECK(it == generator.end());
}
#endif

auto stringsByConstRef(std::vector<std::string> const& items)
    CO2_BEG((co2::Generator<std::string const&, std::string>), (items),
            std::size_t i{};) {
    for (i = 0; i < items.size(); ++i)
        CO2_YIELD(items[i]);
}
CO2_END

void explicitValueTypeCopiesOnlyWhenTheConsumerAsks() {
    std::vector<std::string> const items{"a", "bb"};
    std::vector<std::string> copies;
    for (auto const& item : stringsByConstRef(items))
        copies.push_back(item);
    CHECK((copies == items));
    static_assert(
        std::is_same<co2::Generator<std::string const&, std::string>::value_type,
                     std::string>::value,
        "explicit value type");
}

// Generator<T const&> yield const 右值：能绑定 const 右值的只有"记地址"的重载，而宏展开
// 里的临时对象活不过挂起点（设计稿 D10），所以它必须像非 const 右值一样在帧里存一份。

struct Copyable {
    Copyable(Counters& counters_, int const value_) noexcept
        : counters{&counters_}, value{value_} {
        ++counters->constructed;
    }
    Copyable(Copyable const& other) noexcept
        : counters{other.counters}, value{other.value} {
        ++counters->constructed;
    }
    Copyable& operator=(Copyable const&) = delete;
    ~Copyable() { ++counters->destroyed; }
    Counters* counters;
    int value;
};

Copyable const makeConstCopyable(Counters& counters, int const value) {
    return Copyable{counters, value};
}

auto constRvalues(Counters& counters)
    CO2_BEG(co2::Generator<Copyable const&>, (counters), int i{};) {
    for (i = 0; i < 3; ++i)
        CO2_YIELD(makeConstCopyable(counters, i));
}
CO2_END

void constRvaluesYieldedByConstReferenceAreKeptAlive() {
    Counters counters;
    auto seen = 0;
    for (auto const& item : constRvalues(counters)) {
        // 消费者拿到引用时，被引用的对象必须还活着。
        CHECK(counters.alive() == 1);
        CHECK(item.value == seen);
        ++seen;
    }
    CHECK(seen == 3);
    CHECK(counters.alive() == 0);
}

// ---------------------------------------------------------------------------
// AsyncGenerator：生产者在线程池上 yield，消费者在生产者所在线程恢复。

auto poolTicks(co2::ThreadPool& pool, int count)
    CO2_BEG(co2::AsyncGenerator<int>, (pool, count), int i{};) {
    for (i = 0; i < count; ++i) {
        CO2_AWAIT(co2::scheduleOn(pool));
        CO2_YIELD(i);
    }
}
CO2_END

auto consumePoolTicks(co2::ThreadPool& pool, int count,
                      std::set<std::thread::id>& threads)
    CO2_BEG(co2::Task<int>, (pool, count, threads), co2::AsyncGenerator<int> stream;
            bool has{}; int total{};) {
    stream = poolTicks(pool, count);
    CO2_AWAIT_SET(has, stream.next());
    while (has) {
        threads.insert(std::this_thread::get_id());
        CHECK(pool.isWorkerThread());
        total += stream.value();
        CO2_AWAIT_SET(has, stream.next());
    }
    CO2_RETURN(total);
}
CO2_END

void asyncGeneratorConsumerFollowsTheProducerAcrossThreads() {
    co2::ThreadPool pool{2U};
    std::set<std::thread::id> threads;
    CHECK(co2::syncWait(consumePoolTicks(pool, 100, threads)) == 4950);
    CHECK(not threads.empty());
    CHECK(threads.count(std::this_thread::get_id()) == 0U);
}

// AsyncGenerator 的生产者属于消费者的等待链：生产者体内读到的、以及它等待的子 Task
// 继承到的 stop_token，都是发起这次 next() 的消费者的 token。

auto reportsStopRequested() CO2_BEG(co2::Task<bool>, (), co2::stop_token token;) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    CO2_RETURN(token.stop_requested());
}
CO2_END

auto observesToken(std::vector<bool>& possible)
    CO2_BEG(co2::AsyncGenerator<int>, (possible), co2::stop_token token;
            bool childSawStop{};) {
    CO2_AWAIT_SET(token, co2::getStopToken());
    possible.push_back(token.stop_possible());
    CO2_YIELD(token.stop_requested() ? 1 : 0);
    CO2_AWAIT_SET(childSawStop, reportsStopRequested());
    CO2_YIELD(childSawStop ? 1 : 0);
}
CO2_END

auto consumesObserved(co2::stop_source& source, std::vector<bool>& possible)
    CO2_BEG(co2::Task<int>, (source, possible), co2::AsyncGenerator<int> stream;
            bool has{}; int beforeStop{}; int afterStop{};) {
    stream = observesToken(possible);
    CO2_AWAIT_SET(has, stream.next());
    beforeStop = has ? stream.value() : -1;
    source.request_stop();
    CO2_AWAIT_SET(has, stream.next());
    afterStop = has ? stream.value() : -1;
    CO2_RETURN(beforeStop * 10 + afterStop);
}
CO2_END

void asyncGeneratorProducerInheritsTheConsumersStopToken() {
    co2::stop_source source;
    std::vector<bool> possible;
    // 第一个元素在请求停止之前产生（0），第二个由子 Task 在请求之后观察到（1）。
    CHECK(co2::syncWait(consumesObserved(source, possible), source.get_token()) == 1);
    CHECK(possible.size() == 1U && possible[0]);
}

// ---------------------------------------------------------------------------
// stop_token 生命周期边界

void tokensAndCallbacksOutliveTheirSource() {
    int calls = 0;
    co2::stop_token token;
    std::unique_ptr<co2::stop_callback<>> callback;
    {
        co2::stop_source source;
        token = source.get_token();
        callback.reset(new co2::stop_callback<>{token, [&] { ++calls; }});
        CHECK(token.stop_possible());
    }
    // 源已销毁：不可能再请求；回调永不执行；状态由 token/callback 保活并在最后释放。
    CHECK(not token.stop_possible());
    CHECK(not token.stop_requested());
    callback.reset();
    CHECK(calls == 0);
    auto copy = token;
    token = co2::stop_token{};
    CHECK(not copy.stop_possible());
}

void requestAfterEveryTokenIsGoneIsStillWellDefined() {
    co2::stop_source source;
    { auto token = source.get_token(); }
    CHECK(source.request_stop());
    CHECK(source.stop_requested());
    auto late = source.get_token();
    CHECK(late.stop_requested());
}

// ---------------------------------------------------------------------------
// syncWait 接受任意 awaitable

void syncWaitAcceptsBareAwaiters() {
    co2::syncWait(co2::suspend_never{});
    co2::ManualExecutor executor;
    std::thread driver{[&] {
        while (executor.run() == 0U)
            std::this_thread::yield();
    }};
    co2::syncWait(co2::scheduleOn(executor));
    driver.join();
}

// ---------------------------------------------------------------------------
// ThreadPool：默认线程数、外部多线程并发提交、嵌套 spawn

void defaultThreadCountFollowsHardwareConcurrency() {
    co2::ThreadPool pool;
    auto const detected = std::thread::hardware_concurrency();
    CHECK(pool.threadCount() >= 1U);
    if (detected != 0U) CHECK(pool.threadCount() == detected);
}

struct Detached {
    struct promise_type {
        Detached get_return_object() noexcept { return Detached{}; }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
    };
};

struct Completion {
    void signal() {
        std::lock_guard<std::mutex> lock{mutex};
        ++done;
        changed.notify_all();
    }
    void waitFor(int const count) {
        std::unique_lock<std::mutex> lock{mutex};
        changed.wait(lock, [&] { return done >= count; });
    }
    std::mutex mutex;
    std::condition_variable changed;
    int done{};
};

auto externalJob(co2::ThreadPool& pool, Completion& completion, std::atomic<long>& sum,
                 int v) CO2_BEG(Detached, (pool, completion, sum, v)) {
    CO2_AWAIT(co2::scheduleOn(pool));
    sum.fetch_add(v);
    CO2_AWAIT(co2::scheduleOn(pool));
    completion.signal();
}
CO2_END

void manyExternalThreadsSubmitConcurrently() {
    co2::ThreadPool pool{3U};
    Completion completion;
    std::atomic<long> sum{0};
    constexpr int producers = 8;
    constexpr int perProducer = 500;
    std::vector<std::thread> threads;
    for (int p = 0; p < producers; ++p) {
        threads.emplace_back([&, p] {
            for (int i = 0; i < perProducer; ++i)
                externalJob(pool, completion, sum, p * perProducer + i);
        });
    }
    for (auto& thread : threads)
        thread.join();
    completion.waitFor(producers * perProducer);
    long expected = 0;
    for (int i = 0; i < producers * perProducer; ++i)
        expected += i;
    CHECK(sum.load() == expected);
}

auto inner(co2::ThreadPool& pool, int v) CO2_BEG(co2::Task<int>, (pool, v)) {
    CO2_AWAIT(co2::scheduleOn(pool));
    CO2_RETURN(v * 2);
}
CO2_END

auto outer(co2::ThreadPool& pool, int v)
    CO2_BEG(co2::Task<int>, (pool, v), int a{}; int b{};) {
    CO2_AWAIT(co2::scheduleOn(pool));
    CO2_AWAIT_SET(a, co2::spawn(pool, inner(pool, v)));
    CO2_AWAIT_SET(b, co2::spawn(pool, inner(pool, v + 1)));
    CO2_RETURN(a + b);
}
CO2_END

void spawnedTasksMaySpawnAndAwaitOnTheSamePool() {
    co2::ThreadPool pool{2U};
    CHECK(co2::spawn(pool, outer(pool, 1)).join() == 6);
}

// await_resume() 返回引用的 awaiter：结果按值（decay 之后）交给根。
struct ReturnsAReference {
    int value{42};
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int const& await_resume() const noexcept { return value; }
};

auto returnsSeven() CO2_BEG(co2::Task<int>, ()) { CO2_RETURN(7); }
CO2_END

void syncWaitAcceptsReferenceResultsAndLvalueMoveOnlyAwaitables() {
    CHECK(co2::syncWait(ReturnsAReference{}) == 42);

    ReturnsAReference const named{};
    CHECK(co2::syncWait(named) == 42);

    // 左值的 move-only awaitable：等待的是它本身，不拷贝。
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, returnsSeven());
    CHECK(executor.run() == 1U);
    auto const seven = co2::syncWait(handle);
    CHECK(seven.has_value() && *seven == 7);
}

auto returnsABracedPair() CO2_BEG((co2::Task<std::pair<int, int>>), ()) {
    CO2_RETURN({1, 2});
}
CO2_END

void aTaskMayReturnABracedInitializerList() {
    auto const pair = co2::syncWait(returnsABracedPair());
    CHECK(pair.has_value());
    CHECK(pair->first == 1 && pair->second == 2);
}

// next() 挂起期间移动 AsyncGenerator（新旧对象都活着，codex#11）：NextAwaiter 记的是
// 生产者帧，不是包装对象的地址，恢复后照样取得到结果；之后从新对象继续消费。
co2::coroutine_handle<> parkedProducer;

struct ParkProducer {
    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<> const producer) const noexcept {
        parkedProducer = producer;
    }
    void await_resume() const noexcept {}
};

auto parksBeforeEachYield() CO2_BEG(co2::AsyncGenerator<int>, ()) {
    CO2_AWAIT(ParkProducer{});
    CO2_YIELD(42);
    CO2_AWAIT(ParkProducer{});
    CO2_YIELD(43);
}
CO2_END

// 只问 next()，不读 value()：stream 引用的那个包装对象在挂起期间会被移走。
auto advanceOnce(co2::AsyncGenerator<int>& stream)
    CO2_BEG(co2::Task<bool>, (stream), bool has{};) {
    CO2_AWAIT_SET(has, stream.next());
    CO2_RETURN(has);
}
CO2_END

void asyncGeneratorMayBeMovedWhileNextIsSuspended() {
    auto original = parksBeforeEachYield();
    auto first = advanceOnce(original);
    co2::detail::TaskAccess::start(first, co2::noop_coroutine()); // next() 挂起，生产者停车
    CHECK(parkedProducer && not co2::detail::TaskAccess::isDone(first));
    auto moved = std::move(original); // 两个包装对象都活着
    auto const producer = std::exchange(parkedProducer, co2::coroutine_handle<>{});
    producer.resume(); // 生产者 yield 42，消费者恢复
    CHECK(co2::detail::TaskAccess::isDone(first));
    CHECK(co2::detail::TaskAccess::takeResult(first));
    CHECK(not original && moved.value() == 42);

    auto second = advanceOnce(moved);
    co2::detail::TaskAccess::start(second, co2::noop_coroutine());
    std::exchange(parkedProducer, co2::coroutine_handle<>{}).resume();
    CHECK(co2::detail::TaskAccess::takeResult(second));
    CHECK(moved.value() == 43);
}

// Generator 迭代器解引用的 noexcept（codex#13）：reference 是值类型时解引用要复制，复制
// 可能抛出就不能是 noexcept（否则抛出直接 std::terminate）；reference 是引用时不复制。
struct CopyMayThrow {
    explicit CopyMayThrow(int value_) noexcept : value{value_} {}
    CopyMayThrow(CopyMayThrow const& other) : value{other.value} {
#if CO2_HAS_EXCEPTIONS
        if (value == 2) throw ExpectedError{};
#endif
    }
    CopyMayThrow(CopyMayThrow&& other) noexcept : value{other.value} {}
    CopyMayThrow& operator=(CopyMayThrow const&) = delete;
    CopyMayThrow& operator=(CopyMayThrow&&) = delete;
    ~CopyMayThrow() = default;

    int value;
};

template <class G> constexpr bool derefIsNoexcept() {
    return noexcept(*std::declval<typename G::iterator const&>());
}

static_assert(not derefIsNoexcept<co2::Generator<CopyMayThrow, CopyMayThrow>>(),
              "dereferencing copies a value whose copy may throw");
static_assert(derefIsNoexcept<co2::Generator<int, int>>(), "copying an int cannot throw");
static_assert(derefIsNoexcept<co2::Generator<CopyMayThrow>>(),
              "an rvalue-reference reference is not a copy");
static_assert(derefIsNoexcept<co2::Generator<CopyMayThrow const&>>(),
              "an lvalue-reference reference is not a copy");

auto copiesThatMayThrow() CO2_BEG((co2::Generator<CopyMayThrow, CopyMayThrow>), ()) {
    CO2_YIELD(CopyMayThrow{1});
    CO2_YIELD(CopyMayThrow{2});
}
CO2_END

void generatorDereferenceMayThrowWhenItCopies() {
    std::vector<int> seen;
#if CO2_HAS_EXCEPTIONS
    auto caught = false;
    try {
        for (auto const element : copiesThatMayThrow())
            seen.push_back(element.value);
    } catch (ExpectedError const&) {
        caught = true; // 解引用的复制抛出，异常正常传出循环，而不是 std::terminate
    }
    CHECK(caught);
    CHECK(seen == std::vector<int>{1});
#else
    for (auto const element : copiesThatMayThrow())
        seen.push_back(element.value);
    CHECK((seen == std::vector<int>{1, 2}));
#endif
}

#if CO2_HAS_EXCEPTIONS
// CO2_RETURN 写入返回值之后，栈局部的析构抛出（codex2#5）：Task 以错误结束，已经
// 构造的返回值也要析构，不能被错误直接覆盖。
int countedAlive = 0;

struct Counted {
    Counted() noexcept { ++countedAlive; }
    Counted(Counted const&) noexcept { ++countedAlive; }
    Counted(Counted&&) noexcept { ++countedAlive; }
    Counted& operator=(Counted const&) = delete;
    ~Counted() { --countedAlive; }
};

struct ThrowsWhenDestroyed {
    ThrowsWhenDestroyed() = default;
    ThrowsWhenDestroyed(ThrowsWhenDestroyed const&) = delete;
    ThrowsWhenDestroyed& operator=(ThrowsWhenDestroyed const&) = delete;
    ~ThrowsWhenDestroyed() noexcept(false) { throw ExpectedError{}; }
};

auto returnsThenALocalThrows() CO2_BEG(co2::Task<Counted>, ()) {
    {
        ThrowsWhenDestroyed const local{};
        static_cast<void>(local);
        CO2_RETURN(Counted{});
    }
}
CO2_END

void aReturnValueOverriddenByAnExceptionIsDestroyed() {
    auto caught = false;
    try {
        co2::syncWait(returnsThenALocalThrows());
    } catch (ExpectedError const&) {
        caught = true;
    }
    CHECK(caught);
    CHECK(countedAlive == 0);
}
#endif

} // namespace

int main() {
    aTaskMayReturnABracedInitializerList();
    awaitAsAcceptsExpressionsWithLambdas();
    syncWaitAcceptsReferenceResultsAndLvalueMoveOnlyAwaitables();
    awaitAsChoosesBetweenInPlaceAndACopy();
    macroArgumentsMayContainManyTopLevelCommas();
    largeAwaitersFallBackToTheHeapTransparently();
    unstartedGeneratorReleasesItsParameters();
#if CO2_HAS_EXCEPTIONS
    generatorThrowingBeforeTheFirstYieldThrowsFromBegin();
    nestedGeneratorThrowingBeforeItsFirstYieldPropagates();
#endif
    explicitValueTypeCopiesOnlyWhenTheConsumerAsks();
    constRvaluesYieldedByConstReferenceAreKeptAlive();
    asyncGeneratorConsumerFollowsTheProducerAcrossThreads();
    asyncGeneratorProducerInheritsTheConsumersStopToken();
    tokensAndCallbacksOutliveTheirSource();
    requestAfterEveryTokenIsGoneIsStillWellDefined();
    syncWaitAcceptsBareAwaiters();
    defaultThreadCountFollowsHardwareConcurrency();
    manyExternalThreadsSubmitConcurrently();
    spawnedTasksMaySpawnAndAwaitOnTheSamePool();
    asyncGeneratorMayBeMovedWhileNextIsSuspended();
    generatorDereferenceMayThrowWhenItCopies();
#if CO2_HAS_EXCEPTIONS
    aReturnValueOverriddenByAnExceptionIsDestroyed();
#endif
    return 0;
}
