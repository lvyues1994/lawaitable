// 分配计数：把"零分配热路径"从口头承诺变成断言。全局 operator new 计数，逐个操作
// 检查分配次数。

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <new>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "co2/as_result.hpp"
#include "co2/callback.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/await_slot.hpp"
#include "co2/generator.hpp"
#include "co2/manual_executor.hpp"
#include "co2/scheduler.hpp"
#include "co2/spawn.hpp"
#include "co2/stop_token.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/thread_pool.hpp"
#include "co2/when_all.hpp"

// ThreadSanitizer 的运行时自带 operator new/delete，不能再替换；分配计数在它下面也
// 没有意义，直接跳过。
#if defined(__SANITIZE_THREAD__)
#define CO2_TEST_UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define CO2_TEST_UNDER_TSAN 1
#endif
#endif

#if defined(CO2_TEST_UNDER_TSAN)

int main() {
    std::cout << "allocation tests skipped under ThreadSanitizer\n";
    return 0;
}

#else

namespace {

std::atomic<long> allocations{0};
std::atomic<long> allocatedBytes{0};
std::atomic<long> deallocations{0};

long allocationsSoFar() noexcept { return allocations.load(std::memory_order_relaxed); }

long deallocationsSoFar() noexcept {
    return deallocations.load(std::memory_order_relaxed);
}

long bytesSoFar() noexcept { return allocatedBytes.load(std::memory_order_relaxed); }

// 运行 `body` 期间经全局 operator new 分配的字节数。
template <class Body> long bytesAllocatedBy(Body&& body) {
    auto const before = bytesSoFar();
    body();
    return bytesSoFar() - before;
}

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

#define CHECK_ALLOCATIONS(expected, ...)                                               \
    do {                                                                               \
        auto const before_ = allocationsSoFar();                                       \
        __VA_ARGS__;                                                                   \
        auto const count_ = allocationsSoFar() - before_;                              \
        if (count_ != (expected)) {                                                    \
            std::cerr << "allocation mismatch at line " << __LINE__ << ": expected "   \
                      << (expected) << ", got " << count_ << '\n';                     \
            std::exit(EXIT_FAILURE);                                                   \
        }                                                                              \
    } while (false)

// ---------------------------------------------------------------------------

auto counting(int limit) CO2_BEG(co2::Generator<int>, (limit), int index{};) {
    for (index = 0; index < limit; ++index)
        CO2_YIELD(index);
}
CO2_END

void generatorIterationDoesNotAllocate() {
    auto generator = counting(10000); // 一次：帧
    long total = 0;
    CHECK_ALLOCATIONS(0, for (auto value : generator) total += value);
    CHECK(total == 10000L * 9999L / 2L);
}

auto yieldsNestedGeneratorRvalueRef(co2::Generator<int>&& inner)
    CO2_BEG(co2::Generator<int>, (inner)) {
    CO2_YIELD((co2::detail::ElementsOf<co2::Generator<int>&&>{std::move(inner)}));
}
CO2_END

void elementsOfRvalueGeneratorAdoptsDirectlyWithoutWrapperFrame() {
    auto inner = counting(5);
    auto outer = yieldsNestedGeneratorRvalueRef(std::move(inner));
    int sum = 0;
    CHECK_ALLOCATIONS(0, for (auto value : outer) sum += value);
    CHECK(sum == 10);
}

auto leaf(int v) CO2_BEG(co2::Task<int>, (v)) { CO2_RETURN(v); }
CO2_END

auto awaitsLeaf(int v) CO2_BEG(co2::Task<int>, (v), int r{};) {
    CO2_AWAIT_SET(r, leaf(v)); // 一次：子帧
    CO2_RETURN(r);
}
CO2_END

void taskCreationIsExactlyOneAllocationPerFrame() {
    CHECK_ALLOCATIONS(1, { auto task = leaf(1); });
    // 外层帧 + 子帧 = 2；syncWait 自身不分配（续体帧在栈上）。
    CHECK_ALLOCATIONS(2, CHECK(co2::syncWait(awaitsLeaf(2)) == 2));
}

auto movesSelfOwner(co2::Task<int>& source, co2::Task<int>& dest, int value)
    CO2_BEG(co2::Task<int>, (source, dest, value)) {
    dest = std::move(source);
    CO2_RETURN(value);
}
CO2_END

void syncWaitOfAsResultTaskAddsNoFrame() {
    // 只有 Task 自己的帧。syncWait(awaitable) 的通用重载会为非 Task 的 awaitable 再包
    // 一层协程；asResult(Task) 有专门的重载，直接读 Task 的结果（左值与右值 Task 相同）。
    CHECK_ALLOCATIONS(1, CHECK(co2::syncWait(co2::asResult(leaf(2)))->value() == 2));
    auto lvalueTask = leaf(3);
    CHECK_ALLOCATIONS(0, CHECK(co2::syncWait(co2::asResult(lvalueTask))->value() == 3));
    co2::Task<int> source;
    co2::Task<int> dest;
    source = movesSelfOwner(source, dest, 42);
    CHECK_ALLOCATIONS(0, CHECK(co2::syncWait(co2::asResult(source))->value() == 42));
    CHECK(not static_cast<bool>(source));
    CHECK(static_cast<bool>(dest));
}

auto hops(co2::Scheduler& scheduler, int count)
    CO2_BEG(co2::Task<int>, (scheduler, count), int done{};) {
    while (done < count) {
        CO2_AWAIT(co2::scheduleOn(scheduler));
        ++done;
    }
    CO2_RETURN(done);
}
CO2_END

void manualExecutorHopsDoNotAllocateInSteadyState() {
    co2::ManualExecutor executor;
    // 预热：deque 的第一个块。
    {
        auto task = hops(executor, 1);
        co2::detail::TaskAccess::start(task, co2::noop_coroutine());
        executor.run();
    }
    auto task = hops(executor, 1000);
    co2::detail::TaskAccess::start(task, co2::noop_coroutine());
    CHECK_ALLOCATIONS(0, CHECK(executor.run() == 1000U));
    CHECK(co2::detail::TaskAccess::takeResult(task) == 1000);
}

void threadPoolHopsDoNotAllocateInSteadyState() {
    co2::ThreadPool pool{2U};
    co2::spawn(pool, hops(pool, 100)).join(); // 预热：全局队列的第一个块
    // 工作线程上的 10000 次 hop 走本地队列，零分配；spawn 本身是帧 + JoinState +
    // stop 状态三次。
    CHECK_ALLOCATIONS(3, CHECK(co2::spawn(pool, hops(pool, 10000)).join() == 10000));
}

void stopTokenOperationsAllocateOnlyTheState() {
    co2::stop_source source; // 一次：状态
    CHECK_ALLOCATIONS(0, {
        auto token = source.get_token();
        auto copy = token;
        auto other = source;
        CHECK(copy.stop_possible() && other.stop_possible());
    });
    int calls = 0;
    struct Callback {
        int* calls;
        void operator()() const noexcept { ++*calls; }
    };
    CHECK_ALLOCATIONS(0, {
        co2::stop_callback<Callback> callback{source.get_token(), Callback{&calls}};
        CHECK(source.request_stop());
    });
    CHECK(calls == 1);
}

void whenAllTupleAllocatesChildFramesStopStateAndAwaiterSlot() {
    // 3 个子帧 + 1 个 stop 状态 + 1 次 awaiter 槽回落（awaiter 内嵌每个 child
    // 的续体帧， 远大于 64 字节的内联槽）；syncWait(awaitable) 另需 1 个包装 Task 帧。
    CHECK_ALLOCATIONS(6, {
        auto const results = *co2::syncWait(co2::whenAll(leaf(1), leaf(2), leaf(3)));
        CHECK(std::get<0>(results) + std::get<1>(results) + std::get<2>(results) == 6);
    });
}

auto awaitsWhenAll() CO2_BEG(co2::Task<int>, (), std::tuple<int, int> r;) {
    CO2_AWAIT_SET(r, co2::whenAll(leaf(1), leaf(2)));
    CO2_RETURN(std::get<0>(r) + std::get<1>(r));
}
CO2_END

void whenAllInsideATaskAllocatesChildFramesStopStateAndAwaiterSlot() {
    // 外层帧 1 + 子帧 2 + stop 状态 1 + awaiter 槽回落 1。
    CHECK_ALLOCATIONS(5, CHECK(co2::syncWait(awaitsWhenAll()) == 3));
}

// CallbackAwaitable<T> 的布局：MoveOnlyFunction（4 指针）+ 句柄 + 结果 + 原子状态字。
// 结果的三种形态——值、错误码、捕获的异常——共用一块存储，哪一种活着由状态字里的标志
// 说明；这块存储至少有一个 std::error_code 那么大（2 个指针）。所以结果不超过 2 个指针
// 宽的 awaiter 都正好是 8 个指针，放得进内联 awaiter 槽，exception_ptr 是 1 个指针
// （libstdc++ / libc++）还是 2 个（MSVC）都一样。
struct TwoWords {
    void const* words[2];
};
static_assert(sizeof(co2::CallbackAwaitable<int>) == 8U * sizeof(void*),
              "CallbackAwaitable<int> must be exactly eight words");
static_assert(sizeof(co2::CallbackAwaitable<void>) == 8U * sizeof(void*),
              "CallbackAwaitable<void> must be exactly eight words");
static_assert(sizeof(co2::CallbackAwaitable<TwoWords>) == 8U * sizeof(void*),
              "a two-word result must share its storage with the error");
static_assert(co2::detail::AwaitSlot<>::isInline<co2::CallbackAwaitable<int>>(),
              "CallbackAwaitable<int> must stay within the inline awaiter slot");
static_assert(co2::detail::AwaitSlot<>::isInline<co2::CallbackAwaitable<void>>(),
              "CallbackAwaitable<void> must stay within the inline awaiter slot");
static_assert(co2::detail::AwaitSlot<>::isInline<co2::CallbackAwaitable<TwoWords>>(),
              "a two-word result must stay within the inline awaiter slot");

auto viaCallback(int v) CO2_BEG(co2::Task<int>, (v), int got{};) {
    // 闭包只捕获 this：落在 MoveOnlyFunction 的内联缓冲里，不分配。
    CO2_AWAIT_AS_SET(
        got, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>([this](co2::Continuation<int> done) { done(v); }));
    CO2_RETURN(got);
}
CO2_END

void callbackAwaiterAllocatesNothingBeyondTheFrame() {
    CHECK_ALLOCATIONS(1, CHECK(co2::syncWait(viaCallback(6)) == 6));
}

auto viaVoidCallback(int& counter) CO2_BEG(co2::Task<>, (counter)) {
    CO2_AWAIT_AS(co2::CallbackAwaitable<void>,
                 co2::fromCallback<void>([this](co2::Continuation<void> done) {
                     ++counter;
                     done();
                 }));
    CO2_RETURN();
}
CO2_END

void voidCallbackAwaiterAllocatesNothingBeyondTheFrame() {
    int counter = 0;
    CHECK_ALLOCATIONS(1, co2::syncWait(viaVoidCallback(counter)));
    CHECK(counter == 1);
}

// 结果类型超过内联槽时 awaiter 退化为一次堆分配，行为不变。8 个指针大小的结果在任何
// 平台都放不进：5 指针 + 8 指针 > 8 指针。
struct WideResult {
    void const* words[8];
};
static_assert(not co2::detail::AwaitSlot<>::isInline<co2::CallbackAwaitable<WideResult>>(),
              "an eight-word result must push the callback awaiter out of the slot");

int const wideSentinel = 0;

auto viaWideCallback() CO2_BEG(co2::Task<WideResult>, (), WideResult got{};) {
    CO2_AWAIT_AS_SET(got, co2::CallbackAwaitable<WideResult>,
                     co2::fromCallback<WideResult>([](co2::Continuation<WideResult> done) {
                         WideResult result{};
                         result.words[7] = &wideSentinel;
                         done(result);
                     }));
    CO2_RETURN(got);
}
CO2_END

void oversizedCallbackAwaiterFallsBackToOneHeapAllocation() {
    // 帧 1 + awaiter 槽回落 1。
    CHECK_ALLOCATIONS(2, CHECK(co2::syncWait(viaWideCallback())->words[7] == &wideSentinel));
}

auto viaCallbackWithLargeClosure(std::unique_ptr<int> payload, int a, int b)
    CO2_BEG(co2::Task<int>, (payload, a, b), int got{};) {
    // 捕获 unique_ptr + 一个指针 + 一个 int（补齐后 24 字节）：正好是 3 个指针的内联
    // 容量上限，不分配；move-only 捕获也照常编译。
    CO2_AWAIT_AS_SET(
        got, co2::CallbackAwaitable<int>,
        co2::fromCallback<int>(
            [p = std::move(payload), pad = static_cast<void*>(nullptr), sum = a + b](
                co2::Continuation<int> done, co2::stop_token) mutable {
                done(*p + sum + (pad == nullptr ? 0 : 1));
            }));
    CO2_RETURN(got);
}
CO2_END

void callbackAwaiterKeepsAThreePointerClosureInline() {
    // 帧 1 次；unique_ptr 的 new int 在计数块之外。
    auto payload = std::unique_ptr<int>{new int{1}};
    CHECK_ALLOCATIONS(
        1, CHECK(co2::syncWait(viaCallbackWithLargeClosure(std::move(payload), 2, 3)) ==
                 6));
}

// ---------------------------------------------------------------------------
// 帧的大小：小协程的帧不该被用不上的固定开销撑大。

// 带状态的 allocator（一个指针）：必须在帧里留一份副本，释放时要用。
template <class Value> struct TaggedAllocator {
    using value_type = Value;
    int* tag;
    explicit TaggedAllocator(int& tag_) noexcept : tag{&tag_} {}
    template <class U>
    TaggedAllocator(TaggedAllocator<U> const& other) noexcept : tag{other.tag} {}
    Value* allocate(std::size_t const count) {
        return static_cast<Value*>(::operator new(count * sizeof(Value)));
    }
    void deallocate(Value* const pointer, std::size_t) noexcept {
        ::operator delete(pointer);
    }
    template <class U> struct rebind { using other = TaggedAllocator<U>; };
};

auto leafWithTaggedAllocator(TaggedAllocator<unsigned char> allocator, int v)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, (v)) {
    CO2_RETURN(v);
}
CO2_END

// 与 counting() 同形状（一个 int 参数、一个 int 局部）的 Task。
auto countingTask(int limit) CO2_BEG(co2::Task<int>, (limit), int index{};) {
    for (index = 0; index < limit; ++index)
        CO2_AWAIT(co2::suspend_never{});
    CO2_RETURN(index);
}
CO2_END

auto yieldsWideLvalue(WideResult& item)
    CO2_BEG(co2::Generator<WideResult&>, (item)) {
    CO2_YIELD(item);
}
CO2_END

auto yieldsWideConstLvalue(WideResult const& item)
    CO2_BEG(co2::Generator<WideResult const&>, (item)) {
    CO2_YIELD(item);
}
CO2_END

void framesCarryNoUnusedFixedOverhead() {
    auto tag = 0;
    auto const defaultBytes = bytesAllocatedBy([] { auto task = leaf(1); });
    auto const taggedBytes = bytesAllocatedBy([&] {
        auto task = leafWithTaggedAllocator(TaggedAllocator<unsigned char>{tag}, 1);
    });
    // 空的 allocator（std::allocator）不占帧；带状态的才占。
    CHECK(defaultBytes < taggedBytes);

    // 生成器体内禁止 co_await，它的 awaiter 最大两个指针：帧里不带 8 指针的通用 awaiter
    // 槽，比同形状的 Task 帧小。
    static_assert(co2::detail::AwaitStorageSize<co2::Generator<int>::promise_type>::value ==
                      2U * sizeof(void*),
                  "generator frames carry a two-pointer awaiter slot");
    auto const generatorBytes = bytesAllocatedBy([] { auto generator = counting(1); });
    auto const taskBytes = bytesAllocatedBy([] { auto task = countingTask(1); });
    CHECK(generatorBytes < taskBytes);

    // 非 const 左值引用生成器只保存元素指针，不在帧内为元素预留 ResultStorage。
    WideResult wide{};
    auto const wideLvalueGeneratorBytes =
        bytesAllocatedBy([&] { auto generator = yieldsWideLvalue(wide); });
    auto const wideConstLvalueGeneratorBytes =
        bytesAllocatedBy([&] { auto generator = yieldsWideConstLvalue(wide); });
    CHECK(wideLvalueGeneratorBytes < wideConstLvalueGeneratorBytes);
    CHECK(wideLvalueGeneratorBytes <= generatorBytes);

#if defined(__x86_64__) && defined(__GLIBCXX__)
    // 具体数字只在这个 ABI 上钉住：防止帧在不知不觉中变大。
    CHECK(defaultBytes == 176);
    CHECK(taskBytes == 176);
    CHECK(generatorBytes == 144);
#endif
}

void spawnIsTwoAllocationsBeyondTheFrame() {
    // 帧 + JoinState + 它自己的 stop 状态。
    co2::ManualExecutor executor;
    {
        auto warmUp = co2::spawn(executor, leaf(0)); // 队列的首次扩容
        executor.run();
        warmUp.join();
    }
    CHECK_ALLOCATIONS(3, {
        auto handle = co2::spawn(executor, leaf(4));
        executor.run();
        CHECK(handle.join() == 4);
    });
}

// 超对齐的 awaiter 在堆上手工对齐：先要一整块，再在块里构造。reset() 归还那一块；构造
// 抛出时那一块也必须归还，槽保持为空。异常类型是空的结构体：std::runtime_error 自己会
// 分配，干扰计数。
#if CO2_HAS_EXCEPTIONS
struct ConstructionFailed {};
#endif

struct alignas(64) OverAlignedThrowsOnMove {
    explicit OverAlignedThrowsOnMove(bool const armed_) noexcept : armed{armed_} {}
    OverAlignedThrowsOnMove(OverAlignedThrowsOnMove&& other) : armed{other.armed} {
#if CO2_HAS_EXCEPTIONS
        if (armed) throw ConstructionFailed{};
#endif
    }

    bool armed;
};

void anOverAlignedAwaiterAlwaysReturnsItsBlock() {
    static_assert(not co2::detail::AwaitSlot<>::isInline<OverAlignedThrowsOnMove>(),
                  "over-aligned awaiters never stay inline");
    co2::detail::AwaitSlot<> slot;
    auto const allocationsBefore = allocationsSoFar();
    auto const deallocationsBefore = deallocationsSoFar();

    // 构造成功：那一块留在槽里，reset() 归还。
    slot.emplace<OverAlignedThrowsOnMove>(OverAlignedThrowsOnMove{false});
    CHECK(slot.hasValue());
    CHECK(allocationsSoFar() - allocationsBefore == 1);
    CHECK(deallocationsSoFar() - deallocationsBefore == 0);
    slot.reset();
    CHECK(deallocationsSoFar() - deallocationsBefore == 1);

#if CO2_HAS_EXCEPTIONS
    // 构造抛出：那一块当场归还，槽保持为空。
    auto thrown = false;
    try {
        slot.emplace<OverAlignedThrowsOnMove>(OverAlignedThrowsOnMove{true});
    } catch (ConstructionFailed const&) {
        thrown = true;
    }
    CHECK(thrown);
    CHECK(not slot.hasValue());
    CHECK(allocationsSoFar() - allocationsBefore == 2);
    CHECK(deallocationsSoFar() - deallocationsBefore == 2);
#endif
}

#if CO2_CPLUSPLUS >= 201703L
struct ImmovableAllocPayload {
    int value;
    bool frameAliveAtResume;
    explicit ImmovableAllocPayload(int const v, bool const alive) noexcept
        : value{v}, frameAliveAtResume{alive} {}
    ImmovableAllocPayload(ImmovableAllocPayload const&) = delete;
    ImmovableAllocPayload(ImmovableAllocPayload&&) = delete;
    ImmovableAllocPayload& operator=(ImmovableAllocPayload const&) = delete;
    ImmovableAllocPayload& operator=(ImmovableAllocPayload&&) = delete;
};

struct ImmovableAllocProbeAwaiter {
    long deallocationsAtSuspend{};

    bool await_ready() const noexcept { return false; }

    bool await_suspend(co2::coroutine_handle<>) noexcept {
        deallocationsAtSuspend = deallocationsSoFar();
        return false;
    }

    ImmovableAllocPayload await_resume() const noexcept {
        return ImmovableAllocPayload{42, deallocationsSoFar() == deallocationsAtSuspend};
    }
};

void syncWaitOfImmovableResultKeepsFrameAliveDuringResumeWithOneAllocation() {
    auto const deallocationsBefore = deallocationsSoFar();
    CHECK_ALLOCATIONS(1, {
        auto const got = co2::syncWait(ImmovableAllocProbeAwaiter{});
        CHECK(got.has_value() && got->value == 42 && got->frameAliveAtResume);
    });
    CHECK(deallocationsSoFar() - deallocationsBefore == 1);
}
#endif

} // namespace

// 计数的全局 operator new/delete。
// GCC 在 -O2/-O3 下会把下面的 operator delete 内联，看到 free() 作用于 operator new 返回的
// 指针就报 -Wmismatched-new-delete——它不知道这里的 operator new 本身就是 malloc 实现的。
// 这是替换全局分配函数时的已知误报，只在本文件里关掉。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif

void* operator new(std::size_t const size) {
    allocations.fetch_add(1, std::memory_order_relaxed);
    allocatedBytes.fetch_add(static_cast<long>(size), std::memory_order_relaxed);
    if (auto* const pointer = std::malloc(size == 0U ? 1U : size)) return pointer;
#if CO2_HAS_EXCEPTIONS
    throw std::bad_alloc{};
#else
    std::abort();
#endif
}

void operator delete(void* const pointer) noexcept {
    if (pointer != nullptr) deallocations.fetch_add(1, std::memory_order_relaxed);
    std::free(pointer);
}

void operator delete(void* const pointer, std::size_t) noexcept {
    if (pointer != nullptr) deallocations.fetch_add(1, std::memory_order_relaxed);
    std::free(pointer);
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

int main() {
    // valgrind 等工具会用自己的 operator new 插入到本文件的替换之前：那时计数为零，
    // 断言没有意义，跳过。
    {
        auto const before = allocationsSoFar();
        std::unique_ptr<int> probe{new int{0}};
        if (allocationsSoFar() == before) {
            std::cout << "allocation tests skipped: operator new is interposed\n";
            return 0;
        }
    }
    generatorIterationDoesNotAllocate();
    elementsOfRvalueGeneratorAdoptsDirectlyWithoutWrapperFrame();
    taskCreationIsExactlyOneAllocationPerFrame();
    syncWaitOfAsResultTaskAddsNoFrame();
    manualExecutorHopsDoNotAllocateInSteadyState();
    threadPoolHopsDoNotAllocateInSteadyState();
    stopTokenOperationsAllocateOnlyTheState();
    whenAllTupleAllocatesChildFramesStopStateAndAwaiterSlot();
    whenAllInsideATaskAllocatesChildFramesStopStateAndAwaiterSlot();
    callbackAwaiterAllocatesNothingBeyondTheFrame();
    voidCallbackAwaiterAllocatesNothingBeyondTheFrame();
    oversizedCallbackAwaiterFallsBackToOneHeapAllocation();
    callbackAwaiterKeepsAThreePointerClosureInline();
    framesCarryNoUnusedFixedOverhead();
    anOverAlignedAwaiterAlwaysReturnsItsBlock();
    spawnIsTwoAllocationsBeyondTheFrame();
#if CO2_CPLUSPLUS >= 201703L
    syncWaitOfImmovableResultKeepsFrameAliveDuringResumeWithOneAllocation();
#endif
    return 0;
}

#endif
