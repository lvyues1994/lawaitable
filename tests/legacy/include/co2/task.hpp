#pragma once

#include <exception>
#include <type_traits>
#include <utility>

#include <memory>
#include <new>

#include "co2/completion.hpp"
#include "co2/contract.hpp"
#include "co2/coroutine.hpp"
#include "co2/detail/value_traits.hpp"
#include "co2/env.hpp"
#include "co2/error.hpp"
#include "co2/just.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/stop_token.hpp"

// co2：惰性、单消费者的 Task<T>。promise 与 cppcoro::task 逐字同形：
//   initial_suspend = suspend_always；等待者在 await_suspend 里记下自己的句柄并对称
//   转移进 child；child 的 final_suspend 对称转移回等待者。惰性启动让"完成 vs 挂起"
//   没有竞争窗口，因此 Task 不需要任何原子量。
//
// 环境：promise 持有一个 stop_token。等待子 Task 时子 promise 从父 promise 继承它
// （await_suspend 收到的是带类型的 coroutine_handle<ParentPromise>，与 std::execution
// 的 task 查询父环境的方式相同）；根由 syncWait / spawn 提供。体内用
// CO2_AWAIT_SET(token, co2::getStopToken()) 读取。继承是借用而不是拷贝：父在子运行期间
// 一直挂着，子 promise 只记下父的停止状态，不碰引用计数（detail::EnvStopToken）。
//
// 三种完成方式（docs/design/completion-channels.md）：Task 以值、错误或已停止结束。
// 错误与已停止按值沿等待链向上传——等待它的协程不再往下执行，以同样的结果结束——只在
// 根（syncWait、JoinHandle::join）上变回异常或空的 optional。协程体里抛出的异常在
// unhandled_exception() 里被捕获成一个 Error，此后同样按值传，中间各层不再重抛。
//
// 销毁契约（标准规则）：一个已经启动、尚未完成的 Task 不能销毁——它挂起在某个操作
// 上，而操作只有完成后才能销毁其状态。co2 把这条未定义行为报告为契约违规。取消是
// 协作式的：请求 stop → 操作提前完成 → Task 走到 final suspend → owner 销毁。

namespace co2 {

template <class T = void> struct Task;

namespace detail {

struct TaskAccess;

// Task 的结果。empty：还没结束，或者值已经被取走。
enum class TaskState : unsigned char { empty, value, error, stopped };

// 值与错误共用的一块存储，自己不带标记：哪个成员活着由 TaskPromise::state 说明。两者
// 互斥，分开存是白占空间；标记放在 promise 里则是为了和 started 挨在一起，共占一个对齐
// 单位。于是 promise 与从前只存 exception_ptr 的时候一样大，帧不变大。
template <class T> union TaskStorage {
    TaskStorage() noexcept {}
    ~TaskStorage() {}

    T value;
    Error error;
};

template <> union TaskStorage<void> {
    TaskStorage() noexcept {}
    ~TaskStorage() {}

    Error error;
};

struct EmptyTupleStage {};

// return_value 构造结果时的来源：std::forward<Value>(value)。只有一处例外——同型的非
// volatile 右值构造不了 U、而 U 能从 U const& 复制时（典型是删除了移动构造、只能复制的
// 类型），退回按 U const& 复制。其余情形保留 C(C&)、C(volatile C&)、C(C const&&) 与
// C(volatile C&&) 的原重载选择。
template <class U, class Value,
          bool SameType = std::is_same<
              typename std::remove_cv<typename std::remove_reference<Value>::type>::type,
              U>::value>
struct TaskReturnSource {
    using type = Value&&;
};

template <class U, class Value> struct TaskReturnSource<U, Value, true> {
    using RawValue = typename std::remove_reference<Value>::type;
    using type = typename std::conditional<
        not CanDirectConstructFrom<U, Value&&>::value &&
            not std::is_lvalue_reference<Value>::value &&
            not std::is_volatile<RawValue>::value &&
            std::is_constructible<U, U const&>::value,
        U const&, Value&&>::type;
};

template <class U, class Value, bool IsVoid = std::is_void<U>::value>
struct CanConstructTaskReturn
    : CanDirectConstructFrom<U, typename TaskReturnSource<U, Value>::type> {};

template <class U, class Value>
struct CanConstructTaskReturn<U, Value, true> : std::false_type {};

template <class T>
using IsStrictCopyOnly =
    std::integral_constant<bool, not CanMoveConstruct<T>::value &&
                                     not std::is_constructible<T, T const&&>::value &&
                                     std::is_constructible<T, T const&>::value>;

template <class T>
using TupleElementResult = typename std::conditional<
    CanMoveConstruct<T>::value, T,
    typename std::conditional<IsStrictCopyOnly<T>::value, T const&, T const>::type>::type;

template <class T> struct TaskPromise;

// 协程返回协议按名称查找，不能同时声明 return_void 和 return_value，即便有 SFINAE。
template <class T> struct TaskReturn {
    // 与 std::execution::task 相同（[task.promise]）：以 std::forward<Value>(value) 直接
    // 初始化结果，按可构造性做 SFINAE 约束而不要求隐式转换，explicit 构造函数与转换函数
    // 同样参与；Value 默认为 T，所以 CO2_RETURN({1, 2}) 可用。圆括号是有意的：泛型 T 上
    // 花括号可能选中 initializer_list 构造函数。比标准多接受一种写法，见 TaskReturnSource。
    // state 与构造在同一个完整表达式里置位（codex4 扫描）：U 的构造函数经隐式转换取实参
    // 时，转换出的临时对象的析构若抛出，值已经构造好，fail() 要看到 state 为 value 才会
    // 先销毁它。
    template <class Value = T, class U = T,
              class = typename std::enable_if<
                  CanConstructTaskReturn<U, Value>::value>::type>
    void return_value(Value&& value) {
        using Source = typename TaskReturnSource<U, Value>::type;
        auto& promise = static_cast<TaskPromise<T>&>(*this);
        void* const at = std::addressof(promise.storage.value);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        promise.state = (static_cast<void>(::new (at) U(static_cast<Source>(value))),
                         TaskState::value);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }
};

template <> struct TaskReturn<void> {
    void return_void() noexcept;
};

template <class T> struct TaskPromise : TaskReturn<T> {
    static_assert(std::is_void<T>::value ||
                      (std::is_object<T>::value && not std::is_array<T>::value &&
                       not std::is_const<T>::value && not std::is_volatile<T>::value),
                  "co2::Task<T> requires void or a cv-unqualified non-array object type");

    // 声明构造函数是为了让它不是聚合类型。聚合在 C++20 起可以用圆括号初始化，"能用参数
    // 副本构造 promise 就传入"的规则会因此拿协程的第一个参数去初始化 continuation。
    // 用户提供的空构造函数（codex6 扫描）：ramp 以 Promise() 构造 promise，那是值初始化；
    // = default 时先把整个 promise（含结果存储）清零。成员都有自己的初始化。
    TaskPromise() noexcept {}
    TaskPromise(TaskPromise const&) = delete;
    TaskPromise& operator=(TaskPromise const&) = delete;

    ~TaskPromise() {
        if (state == TaskState::value)
            destroyValue(std::is_void<T>{});
        else if (state == TaskState::error)
            storage.error.~Error();
    }

    Task<T> get_return_object() noexcept;

    suspend_always initial_suspend() noexcept { return {}; }

    struct FinalAwaiter {
        bool await_ready() const noexcept { return false; }

        coroutine_handle<>
        await_suspend(coroutine_handle<TaskPromise> const self) noexcept {
            auto const next = self.promise().continuation;
            return next ? next : noop_coroutine();
        }

        void await_resume() const noexcept {}
    };

    FinalAwaiter final_suspend() noexcept { return {}; }

#if CO2_HAS_EXCEPTIONS
    // 异常只在这里被捕获一次；之后它是一个按值传的 Error，到根上才重新抛出。
    void unhandled_exception() noexcept { fail(Error{std::current_exception()}); }
#endif

    // 等待的操作出错 / 已停止（或者体内 CO2_AWAIT(just_error(e)) 之类）：本 Task 以同样的
    // 结果结束。由恢复点在协程体收尾之后调用，见 FrameCore::finishUnlessValue。
    void return_error(Error error) noexcept { fail(std::move(error)); }
    void return_stopped() noexcept { state = TaskState::stopped; }

    // CO2_YIELD(co2::with_error(e))：P3552 的拼写，效果同 CO2_AWAIT(co2::just_error(e))。
    // Task 不能 yield 别的东西。
    JustError yield_value(WithError failure) noexcept {
        return JustError{std::move(failure.error)};
    }

    // ---- 环境 ----

    stop_token get_stop_token() const noexcept { return stopToken.get(); }

    // 子协程从这里借用，不拷贝 token（见 env.hpp 的 inheritStopToken）。
    EnvStopToken const& envStopToken() const noexcept { return stopToken; }

    // co_await getStopToken()：不挂起，交出本 Task 的 token。
    StopTokenAwaiter await_transform(GetStopToken) noexcept {
        return StopTokenAwaiter{stopToken.get()};
    }

    // 其余 awaitable 原样等待（标准：promise 一旦有 await_transform 就必须覆盖全部）。
    template <class Awaitable>
    Awaitable&& await_transform(Awaitable&& awaitable) noexcept {
        return std::forward<Awaitable>(awaitable);
    }

    // 这个 Task 是怎么结束的。给认识 await_completion() 的等待者用：错误与已停止在这里
    // 被取走，与值一样只可一次。结果已被取走（empty）时报告"有值"，由随后的 result()
    // 诊断为"结果已被取走"。
    Completion completion() noexcept {
        if (state == TaskState::stopped) {
            takeStopped();
            return Completion::stopped();
        }
        if (state == TaskState::error) return Completion::error(takeError());
        return Completion::value();
    }

    // 取走错误，只可一次，与取值相同：之后本 Task 没有结果可给。前置条件：state 是 error。
    Error takeError() noexcept {
        Error taken{std::move(storage.error)};
        storage.error.~Error();
        state = TaskState::empty;
        return taken;
    }

    // 取走"已停止"，只可一次。前置条件：state 是 stopped。
    void takeStopped() noexcept { state = TaskState::empty; }

    // 取走值，只可一次。它同时是不认识 await_completion() 的调用方的兜底（手写的包装
    // awaiter、原生 co_await 都直接调用 await_resume()）：错误在这里变回异常，与从前
    // 一样；已停止没有值可给，是契约违规。
    TakenValue<T> result() {
        if (state != TaskState::value) failToGiveValue();
        return takeValue(std::is_void<T>{});
    }

    // 直接把值就地构造进支持 emplace() 的接收方（如 RootResult）：避免经过按值返回，
    // 让删除了移动构造、只能复制的 T 在 C++14 下也能走通 syncWait / join()。
    template <class Receiver, class U = T>
    void emplaceValueInto(Receiver& receiver) {
        if (state != TaskState::value) failToGiveValue();
        using Source = typename std::conditional<CanMoveConstruct<U>::value,
                                                 U&&, U const&>::type;
        receiver.emplace(static_cast<Source>(storage.value));
        storage.value.~U();
        state = TaskState::empty;
    }

    template <class U = T> Result<U> takeValueIntoResult() {
        if (state != TaskState::value) failToGiveValue();
        using Source = typename std::conditional<CanMoveConstruct<U>::value,
                                                 U&&, U const&>::type;
        Result<U> result(static_cast<Source>(storage.value));
        storage.value.~U();
        state = TaskState::empty;
        return result;
    }

    coroutine_handle<> continuation;
    TaskStorage<T> storage;
    EnvStopToken stopToken; // 根持有引用；被等待的子 Task 借用等待者的
    TaskState state{TaskState::empty};
    bool started{};

    friend struct detail::TaskAccess;

  private:
    // result() 没有值可给的三种情况，单独放在一个函数里：每次 await 都经过 result()，
    // 热路径只剩一次比较（Clang 把整个 result() 写在一处时不再内联 await_resume，每次
    // await 多 13 条指令）。错误照旧在这里抛出（禁用异常时是契约违规）；另两种是契约
    // 违规，分开报：Task 已经结束而 state 为 empty 只能是结果被取走过——值、错误、
    // 已停止都只可取走一次。
    [[noreturn]] void failToGiveValue() {
        if (state == TaskState::error)
            CO2_DETAIL_RAISE_OR_FAIL(
                takeError(), "a failed co2::Task was awaited by a caller that does not ask "
                             "await_completion() (a wrapper awaiter or native co_await); "
                             "forward await_completion(), or await co2::asResult(task)");
        if (state == TaskState::stopped)
            CO2_CONTRACT_FAIL("co2::Task finished stopped and has no value to give; the "
                              "caller does not ask await_completion()");
        CO2_CONTRACT_FAIL("co2::Task result already taken: its value, error or stopped "
                          "outcome can be taken only once");
    }

    // 返回值已经写入之后也可能失败：CO2_RETURN 先 return_value，再离开协程体作用域；
    // 此时栈局部的 noexcept(false) 析构抛出，经 unhandled_exception 走到这里
    // （codex2#5）。先销毁那个值再换成错误，否则它的析构永远不会执行。
    void fail(Error error) noexcept {
        if (state == TaskState::value) destroyValue(std::is_void<T>{});
        ::new (static_cast<void*>(std::addressof(storage.error))) Error{std::move(error)};
        state = TaskState::error;
    }

    // 移动构造抛出时值留在原处、state 不变，析构函数仍会清理。
    template <class U = T> TakenValue<U> takeValue(std::false_type) {
        return takeValueImpl<U>(CanMoveConstruct<U>{});
    }

    template <class U> U takeValueImpl(std::true_type) {
        U result(std::move(storage.value));
        storage.value.~U();
        state = TaskState::empty;
        return result;
    }

    template <class U> TakenValue<U> takeValueImpl(std::false_type) {
        U const result(storage.value);
        storage.value.~U();
        state = TaskState::empty;
        return result;
    }

    void takeValue(std::true_type) noexcept { state = TaskState::empty; }

    template <class U = T> void destroyValue(std::false_type) noexcept {
        storage.value.~U();
    }

    void destroyValue(std::true_type) noexcept {}
};

inline void TaskReturn<void>::return_void() noexcept {
    static_cast<TaskPromise<void>&>(*this).state = TaskState::value;
}

// 等待一个 Task：记下等待者，对称转移进 Task；Task 完成时 FinalAwaiter 转移回来。
// 它不拥有帧——拥有者是 Task 对象（右值等待时 Task 本身就在 awaiter 槽里）。
template <class T> struct TaskAwaiter {
    coroutine_handle<TaskPromise<T>> handle;

    bool await_ready() const noexcept { return not handle || handle.done(); }

    // 带类型的父句柄：子 Task 从父 promise 继承环境。
    template <class ParentPromise>
    coroutine_handle<>
    await_suspend(coroutine_handle<ParentPromise> const awaiting) noexcept {
        auto& promise = handle.promise();
        CO2_CONTRACT_CHECK(not promise.started);
        promise.continuation = awaiting;
        ::co2::detail::inheritStopToken(promise.stopToken, awaiting);
        promise.started = true;
        return handle;
    }

    T await_resume() {
        CO2_CONTRACT_CHECK(handle);
        return handle.promise().result();
    }

    Completion await_completion() noexcept {
        CO2_CONTRACT_CHECK(handle);
        return handle.promise().completion();
    }
};

} // namespace detail

template <class T> struct Task {
    using promise_type = detail::TaskPromise<T>;

    Task() noexcept = default;

    Task(Task&& other) noexcept : handle{other.handle} { other.handle = nullptr; }

    Task& operator=(Task&& other) noexcept {
        if (this == &other) return *this;
        reset();
        handle = other.handle;
        other.handle = nullptr;
        return *this;
    }

    Task(Task const&) = delete;
    Task& operator=(Task const&) = delete;

    ~Task() { reset(); }

    explicit operator bool() const noexcept { return static_cast<bool>(handle); }

    // ---- 等待 ----
    //
    // 右值（CO2_AWAIT(makeTask()) / CO2_AWAIT(std::move(task))）：Task 本身就是
    // awaiter，被移进等待者的 awaiter 槽，child 帧随槽一起在 await_resume 之后销毁。
    // 宏展开里的临时对象活不过挂起点（设计稿 D10），所以右值路径必须由 awaiter 拥有帧。
    bool await_ready() const noexcept { return awaiter().await_ready(); }

    template <class ParentPromise>
    coroutine_handle<>
    await_suspend(coroutine_handle<ParentPromise> const awaiting) noexcept {
        return awaiter().await_suspend(awaiting);
    }

    T await_resume() {
        CO2_CONTRACT_CHECK(handle);
        return handle.promise().result();
    }

    Completion await_completion() noexcept { return awaiter().await_completion(); }

    // 左值（CO2_AWAIT(task)）：借用句柄，Task 继续拥有帧。
    detail::TaskAwaiter<T> operator_co_await() & noexcept { return awaiter(); }

  private:
    explicit Task(coroutine_handle<promise_type> const handle_) noexcept
        : handle{handle_} {}

    detail::TaskAwaiter<T> awaiter() const noexcept {
        return detail::TaskAwaiter<T>{handle};
    }

    void reset() noexcept {
        if (not handle) return;
        // 已启动却未完成的 Task 挂起在某个操作上，销毁它是未定义行为。
        CO2_CONTRACT_CHECK(not handle.promise().started || handle.done());
        handle.destroy();
        handle = nullptr;
    }

    coroutine_handle<promise_type> handle;

    friend struct detail::TaskPromise<T>;
    friend struct detail::TaskAccess;
};

namespace detail {

template <class T> Task<T> TaskPromise<T>::get_return_object() noexcept {
    return Task<T>{coroutine_handle<TaskPromise>::from_promise(*this)};
}

// 根（syncWait、JoinHandle::join）交给普通代码的类型：结果放进 optional，空表示已停止。
// void 没有值可放，用 Unit 占位，这样 Task<void> 的根与其他根同形。
template <class T> struct RootValue { using type = T; };
template <> struct RootValue<void> { using type = Unit; };
template <class T> using RootResult = optional<typename RootValue<T>::type>;

// 根适配器（syncWait、spawn）启动 Task 的唯一入口：设置续体与根环境，然后恢复
// （或交给 scheduler 恢复）。
struct TaskAccess {
    template <class T>
    static void start(Task<T>& task, coroutine_handle<> const continuation,
                      stop_token token = {}) {
        arm(task, continuation, std::move(token)).resume();
    }

    // 惰性 Task 停在初始挂起点，本身就是一个可排队的句柄：第一次恢复直接发生在
    // scheduler 的线程上，不需要额外的跳板帧。
    template <class T>
    static coroutine_handle<> arm(Task<T>& task, coroutine_handle<> const continuation,
                                  stop_token token = {}) noexcept {
        CO2_CONTRACT_CHECK(task.handle && not task.handle.promise().started);
        auto& promise = task.handle.promise();
        promise.continuation = continuation;
        promise.stopToken.own(std::move(token));
        promise.started = true;
        return task.handle;
    }

    template <class T> static bool isDone(Task<T> const& task) noexcept {
        return task.handle && task.handle.done();
    }

    // 帧本身（不拥有）。借用等待者记它而不是 Task 对象的地址：持有 Task 的对象被移动时
    // 帧不动。
    template <class T>
    static coroutine_handle<TaskPromise<T>> frameOf(Task<T>& task) noexcept {
        return task.handle;
    }

    template <class T>
    static T takeResultOf(coroutine_handle<TaskPromise<T>> const frame) {
        CO2_CONTRACT_CHECK(frame && frame.done());
        return frame.promise().result();
    }

    template <class T>
    static TakenValue<T>
    takeForwardedResultOf(coroutine_handle<TaskPromise<T>> const frame) {
        CO2_CONTRACT_CHECK(frame && frame.done());
        return frame.promise().result();
    }

    template <class T>
    static Completion
    completionOfFrame(coroutine_handle<TaskPromise<T>> const frame) noexcept {
        CO2_CONTRACT_CHECK(frame && frame.done());
        return frame.promise().completion();
    }

    template <class T> static T takeResult(Task<T>& task) {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        return task.handle.promise().result();
    }

    template <class T> static TakenValue<T> takeForwardedResult(Task<T>& task) {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        return task.handle.promise().result();
    }

    template <class T>
    static TupleElementResult<T> takeTupleElement(Task<T>& task, EmptyTupleStage) {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        auto& promise = task.handle.promise();
        if (promise.state != TaskState::value) promise.failToGiveValue();
        return promise.template takeValueImpl<T>(CanMoveConstruct<T>{});
    }

    template <class T, class StageSlot>
    static T const& takeTupleElement(Task<T>& task, StageSlot& stage) {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        task.handle.promise().emplaceValueInto(stage.staged);
        return stage.staged.get();
    }

    // 根取走结果（只可一次，已停止也算）：已停止是空的 optional，错误在这里变回异常。
    template <class T> static RootResult<T> takeRootResult(Task<T>& task) {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        auto& promise = task.handle.promise();
        if (promise.state == TaskState::stopped) {
            promise.takeStopped();
            return RootResult<T>{};
        }
        if (promise.state == TaskState::error)
            CO2_DETAIL_RAISE_OR_FAIL(
                promise.takeError(),
                "a co2::Task error reached a root (syncWait / JoinHandle::join) that can "
                "only report it by throwing; take it as a value with "
                "co2::syncWait(co2::asResult(task))");
        return takeRootResult(task, std::is_void<T>{});
    }

    template <class T> static TaskState stateOf(Task<T> const& task) noexcept {
        CO2_CONTRACT_CHECK(task.handle);
        return task.handle.promise().state;
    }

    // 这个 Task 是怎么结束的；错误在这里被取走。持有 Task 的 awaiter（JoinHandle、
    // whenAll）用它实现自己的 await_completion()。
    template <class T> static Completion completionOf(Task<T>& task) noexcept {
        CO2_CONTRACT_CHECK(task.handle && task.handle.done());
        return task.handle.promise().completion();
    }

    // 把结果整个取成值（只可一次）：三种结果都不抛。asResult(Task) 的根用它。Result<T>
    // 用圆括号构造，理由见 result.hpp（codex6#2）。按帧句柄提取结果，允许左值 Task 在运行
    // 期间将所有权移交给其他存活的宿主对象。
    template <class T>
    static Result<T> takeOutcomeOf(coroutine_handle<TaskPromise<T>> const frame) {
        CO2_CONTRACT_CHECK(frame && frame.done());
        auto& promise = frame.promise();
        if (promise.state == TaskState::stopped) {
            promise.takeStopped();
            return Result<T>::stopped();
        }
        if (promise.state == TaskState::error) return Result<T>(promise.takeError());
        return valueAsResultOf(frame, std::is_void<T>{});
    }

    template <class T> static Result<T> takeOutcome(Task<T>& task) {
        return takeOutcomeOf(task.handle);
    }

    template <class T> static bool hasError(Task<T> const& task) noexcept {
        return task.handle && task.handle.promise().state == TaskState::error;
    }

    // 错误与值一样只可取走一次：抛出之前先取走。
    template <class T> static void rethrowError(Task<T>& task) {
        CO2_CONTRACT_CHECK(hasError(task));
        CO2_DETAIL_RAISE_OR_FAIL(
            task.handle.promise().takeError(),
            "a failed whenAll was awaited by a caller that does not ask "
            "await_completion(); forward await_completion(), or await "
            "co2::asResult(whenAll(...))");
    }

    // 交出帧的所有权（类型擦除）：调用方负责在完成后 destroy()。
    template <class T> static coroutine_handle<> release(Task<T>& task) noexcept {
        auto const handle = task.handle;
        task.handle = nullptr;
        return handle;
    }

  private:
    template <class T>
    static RootResult<T> takeRootResult(Task<T>& task, std::false_type) {
        RootResult<T> result;
        task.handle.promise().emplaceValueInto(result);
        return result;
    }

    static RootResult<void> takeRootResult(Task<void>& task, std::true_type) {
        takeResult(task);
        return RootResult<void>{Unit{}};
    }

    // 取值时 T 的移动 / 复制构造抛出：与 asResult 的其他路径一样接成错误。
    template <class T>
    static Result<T> valueAsResultOf(coroutine_handle<TaskPromise<T>> const frame,
                                     std::false_type) {
#if CO2_HAS_EXCEPTIONS
        try {
            return frame.promise().takeValueIntoResult();
        } catch (...) {
            return Result<T>(Error{std::current_exception()});
        }
#else
        return frame.promise().takeValueIntoResult();
#endif
    }

    static Result<void> valueAsResultOf(coroutine_handle<TaskPromise<void>> const frame,
                                        std::true_type) {
        takeResultOf(frame);
        return Result<void>{};
    }
};

} // namespace detail
} // namespace co2
