#pragma once

#include <condition_variable>
#include <mutex>
#include <type_traits>
#include <utility>

#include "co2/as_result.hpp"
#include "co2/config.hpp"
#include "co2/contract.hpp"
#include "co2/coroutine.hpp"
#include "co2/coroutine_handle.hpp"
#include "co2/detail/late_init.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/task.hpp"

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {
namespace detail {

struct SyncWaitState {
    std::mutex mutex;
    std::condition_variable wakeup;
    bool finished{};

    void markFinished() noexcept {
        // 在锁内通知：state 住在 syncWait 的栈上，等待线程一旦看到 finished
        // 就会销毁它。
        std::lock_guard<std::mutex> lock{mutex};
        finished = true;
        wakeup.notify_one();
    }

    void wait() {
        std::unique_lock<std::mutex> lock{mutex};
        wakeup.wait(lock, [this] { return finished; });
    }
};

// Task 的续体：一个手写的、不占堆的协程帧——被 resume 时标记完成并把控制交回 resumer。
// 标准布局，FrameHeader 是首成员，因此句柄地址就是帧地址。
struct SyncWaitCompletion {
    FrameHeader header;
    SyncWaitState* state;

    explicit SyncWaitCompletion(SyncWaitState& state_) noexcept
        : header{&noopDestroy, &complete, FrameState::suspended}, state{&state_} {}

    coroutine_handle<> handle() noexcept {
        return coroutine_handle<>::from_address(&header);
    }

    static FrameHeader* complete(FrameHeader* const header) {
        static_assert(std::is_standard_layout<SyncWaitCompletion>::value,
                      "the completion frame must stay standard-layout");
        reinterpret_cast<SyncWaitCompletion*>(header)->state->markFinished();
        return nullptr;
    }
};

} // namespace detail

// 在调用线程上阻塞直到 Task 完成。Task 在调用线程上内联启动；之后它在哪里运行由它自己
// 的 scheduleOn 决定，完成时通过对称转移唤醒等待线程。`token` 成为 Task 树的根
// stop_token（体内 CO2_AWAIT_SET(t, getStopToken()) 可见）。
//
// 返回值照 std::execution::sync_wait：结果放在 co2::optional 里，Task<void> 是
// co2::optional<co2::Unit>；空的 optional 表示已停止；Task 的异常在这里重抛。
//
// 与 sync_wait 一样，它就是阻塞：在 scheduler 的工作线程上调用会占住该线程，Task 若依赖
// 这个线程就会死锁。
template <class T>
detail::RootResult<T> syncWait(Task<T> task, stop_token token = {}) {
    CO2_CONTRACT_CHECK(task);
    detail::SyncWaitState state;
    detail::SyncWaitCompletion completion{state};
    detail::TaskAccess::start(task, completion.handle(), std::move(token));
    state.wait();
    return detail::TaskAccess::takeRootResult(task);
}

namespace detail {

template <class T>
optional<Result<T>> syncWaitTaskAsResult(Task<T>& task, stop_token token) {
    CO2_CONTRACT_CHECK(task);
    auto const frame = TaskAccess::frameOf(task);
    SyncWaitState state;
    SyncWaitCompletion completion{state};
    TaskAccess::start(task, completion.handle(), std::move(token));
    state.wait();
    return optional<Result<T>>(TaskAccess::takeOutcomeOf(frame));
}

} // namespace detail

// asResult(Task) 的同步等待：三种结果都作为值交给调用方，不抛异常。它直接读 Task 的
// 结果，不像下面的通用重载那样再包一层协程——禁用异常的工程里这是根上的主路径，不能
// 每次多分配一个帧。asResult 自己不会以已停止完成，所以返回的 optional 总是有值的；
// 保留 optional 是为了与其他根同形。左值与右值 Task 均走此路径（C++14 下同样支持 CopyOnly）。
template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>> wrapped, stop_token token = {}) {
    return ::co2::detail::syncWaitTaskAsResult(wrapped.awaitable, std::move(token));
}

template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>&>&& wrapped, stop_token token = {}) {
    return ::co2::detail::syncWaitTaskAsResult(wrapped.awaitable, std::move(token));
}

template <class T>
optional<Result<T>> syncWait(AsResult<Task<T>&&>&& wrapped, stop_token token = {}) {
    Task<T> owned{std::move(wrapped.awaitable)};
    return ::co2::detail::syncWaitTaskAsResult(owned, std::move(token));
}

namespace detail {

template <class T> struct IsTask : std::false_type {};
template <class T> struct IsTask<Task<T>> : std::true_type {};

// awaitable 的 await_resume() 类型（非 void 时做 decay、拒绝数组引用，见 AwaitedValue；
// 不经过任何 await_transform）。
template <class Awaitable>
using AwaitResultOf = typename AwaitedValue<
    decltype(std::declval<AwaiterOf<Awaitable>&>().await_resume())>::type;

// 把任意 awaitable 包成 Task：syncWait(whenAll(...)) 这类用法多一个帧。左值 awaitable
// 以引用形式捕获，免去对 move-only 对象（如 JoinHandle）的拷贝；右值 awaitable 通过
// CapturedSyncWaitAwaitable 以圆括号直接初始化拥有，兼容仅提供 explicit 移动构造或
// CopyOnly 的右值 awaitable。
enum class SyncWaitCaptureKind : unsigned char {
    borrowRef,
    directMove,
    copyConstRef
};

template <class Awaitable, bool IsLvalue = std::is_lvalue_reference<Awaitable>::value>
struct SelectSyncWaitCaptureKind {
    static constexpr SyncWaitCaptureKind value = SyncWaitCaptureKind::borrowRef;
    static constexpr bool capturable = true;
};

template <class Awaitable> struct SelectSyncWaitCaptureKind<Awaitable, false> {
    using Raw = typename std::remove_reference<Awaitable>::type;
    using PlainRaw = typename std::remove_cv<Raw>::type;
    static constexpr bool directMove = CanDirectConstructFrom<Raw, Awaitable&&>::value;
    static constexpr bool copyConstRef =
        not directMove && std::is_constructible<Raw, PlainRaw const&>::value;
    static constexpr SyncWaitCaptureKind value =
        directMove     ? SyncWaitCaptureKind::directMove
        : copyConstRef ? SyncWaitCaptureKind::copyConstRef
                       : SyncWaitCaptureKind::borrowRef;
    static constexpr bool capturable = directMove || copyConstRef;
};

template <class Awaitable,
          SyncWaitCaptureKind Kind = SelectSyncWaitCaptureKind<Awaitable>::value>
struct CapturedSyncWaitAwaitable {
    Awaitable&& ref;
    explicit CapturedSyncWaitAwaitable(Awaitable&& awaitable) noexcept
        : ref{std::forward<Awaitable>(awaitable)} {}
    CapturedSyncWaitAwaitable(CapturedSyncWaitAwaitable&& other) noexcept
        : ref{std::forward<Awaitable>(other.ref)} {}
    Awaitable&& get() noexcept { return std::forward<Awaitable>(ref); }
};

template <class Awaitable>
struct CapturedSyncWaitAwaitable<Awaitable, SyncWaitCaptureKind::directMove> {
    using Raw = typename std::remove_reference<Awaitable>::type;
    Raw owned;
    explicit CapturedSyncWaitAwaitable(Awaitable&& awaitable)
        : owned(std::forward<Awaitable>(awaitable)) {}
    CapturedSyncWaitAwaitable(CapturedSyncWaitAwaitable&& other) noexcept(
        IsNothrowConstructible<Raw, Awaitable&&>::value)
        : owned(static_cast<Awaitable&&>(other.owned)) {}
    Awaitable&& get() noexcept { return static_cast<Awaitable&&>(owned); }
};

template <class Awaitable>
struct CapturedSyncWaitAwaitable<Awaitable, SyncWaitCaptureKind::copyConstRef> {
    using Raw = typename std::remove_reference<Awaitable>::type;
    using PlainRaw = typename std::remove_cv<Raw>::type;
    Raw owned;
    explicit CapturedSyncWaitAwaitable(Awaitable&& awaitable)
        : owned(static_cast<PlainRaw const&>(awaitable)) {}
    CapturedSyncWaitAwaitable(CapturedSyncWaitAwaitable&& other) noexcept(
        IsNothrowConstructible<Raw, PlainRaw const&>::value)
        : owned(static_cast<PlainRaw const&>(other.owned)) {}
    Awaitable&& get() noexcept { return static_cast<Awaitable&&>(owned); }
};

template <class R, class Awaitable>
auto awaitableToTask(CapturedSyncWaitAwaitable<Awaitable> awaitable)
    CO2_BEG((Task<R>), (awaitable), ResultStorage<R> result;) {
    CO2_AWAIT_SET(result, awaitable.get());
    CO2_RETURN(result.moveOrCopy());
}
CO2_END

template <class Awaitable>
auto awaitableToVoidTask(CapturedSyncWaitAwaitable<Awaitable> awaitable)
    CO2_BEG(Task<void>, (awaitable)) {
    CO2_AWAIT(awaitable.get());
}
CO2_END

template <class R, class Awaitable>
Task<R> wrapAwaitable(Awaitable&& awaitable, std::false_type) {
    return ::co2::detail::awaitableToTask<R, Awaitable>(
        CapturedSyncWaitAwaitable<Awaitable>(std::forward<Awaitable>(awaitable)));
}

template <class R, class Awaitable>
Task<void> wrapAwaitable(Awaitable&& awaitable, std::true_type) {
    return ::co2::detail::awaitableToVoidTask<Awaitable>(
        CapturedSyncWaitAwaitable<Awaitable>(std::forward<Awaitable>(awaitable)));
}

#if CO2_CPLUSPLUS >= 201703L
template <class Awaited, class Awaiter> struct DirectEmplaceAwaiterRef {
    LateInit<Awaiter>* holder{};
    RootResult<Awaited>* destination{};

    explicit DirectEmplaceAwaiterRef(LateInit<Awaiter>* const holder_,
                                     RootResult<Awaited>* const destination_) noexcept
        : holder{holder_}, destination{destination_} {}

    DirectEmplaceAwaiterRef(DirectEmplaceAwaiterRef&& other) noexcept
        : holder{other.holder}, destination{other.destination} {
        other.holder = nullptr;
    }

    DirectEmplaceAwaiterRef(DirectEmplaceAwaiterRef const&) = delete;
    DirectEmplaceAwaiterRef& operator=(DirectEmplaceAwaiterRef const&) = delete;
    DirectEmplaceAwaiterRef& operator=(DirectEmplaceAwaiterRef&&) = delete;

    ~DirectEmplaceAwaiterRef() {
        if (holder != nullptr) holder->reset();
    }

    bool await_ready() { return static_cast<bool>(holder->get().await_ready()); }

    template <class Promise>
    auto await_suspend(coroutine_handle<Promise> const handle)
        -> decltype(std::declval<Awaiter&>().await_suspend(handle)) {
        return holder->get().await_suspend(handle);
    }

    template <class A = Awaiter>
    auto await_completion() -> decltype(std::declval<A&>().await_completion()) {
        return holder->get().await_completion();
    }

    void await_resume() { resumeInto(std::is_void<Awaited>{}); }

  private:
    void resumeInto(std::false_type) {
        OptionalAccess::emplaceFrom(
            *destination,
            [this]() -> decltype(auto) { return holder->get().await_resume(); });
    }

    void resumeInto(std::true_type) {
        holder->get().await_resume();
        destination->emplace();
    }
};

template <class Awaitable,
          SyncWaitCaptureKind Kind = SelectSyncWaitCaptureKind<Awaitable>::value>
struct SyncWaitOperand {
    Awaitable&& ref;
    explicit SyncWaitOperand(Awaitable&& awaitable) noexcept
        : ref{std::forward<Awaitable>(awaitable)} {}
    Awaitable&& get() noexcept { return std::forward<Awaitable>(ref); }
};

template <class Awaitable>
struct SyncWaitOperand<Awaitable, SyncWaitCaptureKind::directMove> {
    using Raw = typename std::remove_reference<Awaitable>::type;
    Raw owned;
    explicit SyncWaitOperand(Awaitable&& awaitable)
        : owned(std::forward<Awaitable>(awaitable)) {}
    Awaitable&& get() noexcept { return static_cast<Awaitable&&>(owned); }
};

template <class Awaitable>
struct SyncWaitOperand<Awaitable, SyncWaitCaptureKind::copyConstRef> {
    using Raw = typename std::remove_reference<Awaitable>::type;
    using PlainRaw = typename std::remove_cv<Raw>::type;
    Raw owned;
    explicit SyncWaitOperand(Awaitable&& awaitable)
        : owned(static_cast<PlainRaw const&>(awaitable)) {}
    Awaitable&& get() noexcept { return static_cast<Awaitable&&>(owned); }
};

template <class RawAwaiter> struct DirectAwaiterTraits {
    using Stored = typename std::remove_cv<RawAwaiter>::type;

    template <class Awaitable>
    static void emplace(LateInit<Stored>& holder, Awaitable&& awaitable) {
        holder.emplaceFrom([&]() -> decltype(auto) {
            return ::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable));
        });
    }
};

template <class U> struct DirectAwaiterTraits<U&> {
    using Stored = AwaiterRef<U>;

    template <class Awaitable>
    static void emplace(LateInit<Stored>& holder, Awaitable&& awaitable) {
        holder.emplaceFrom([&]() {
            return Stored(::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable)));
        });
    }
};

template <class U, class PlainU = typename std::remove_cv<U>::type,
          int Mode = CanDirectConstructFrom<PlainU, U&&>::value            ? 0
                     : std::is_constructible<PlainU, PlainU const&>::value ? 1
                                                                           : 2>
struct DirectRvalueAwaiterTraits {
    using Stored = PlainU;

    template <class Awaitable>
    static void emplace(LateInit<Stored>& holder, Awaitable&& awaitable) {
        holder.emplaceFrom([&]() -> decltype(auto) {
            return ::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable));
        });
    }
};

template <class U, class PlainU> struct DirectRvalueAwaiterTraits<U, PlainU, 1> {
    using Stored = PlainU;

    template <class Awaitable>
    static void emplace(LateInit<Stored>& holder, Awaitable&& awaitable) {
        holder.emplaceFrom([&]() -> PlainU const& {
            return ::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable));
        });
    }
};

template <class U, class PlainU> struct DirectRvalueAwaiterTraits<U, PlainU, 2> {
    using Stored = AwaiterRef<U>;

    template <class Awaitable>
    static void emplace(LateInit<Stored>& holder, Awaitable&& awaitable) {
        holder.emplaceFrom([&]() {
            U&& bound = ::co2::detail::getAwaiter(std::forward<Awaitable>(awaitable));
            return Stored(bound);
        });
    }
};

template <class U>
struct DirectAwaiterTraits<U&&> : DirectRvalueAwaiterTraits<U> {};

template <class Awaitable> struct CanWrapAwaiterInTask : std::true_type {};

template <class U>
struct CanWrapAwaiterInTask<U&&>
    : CanDirectConstructFrom<typename std::remove_cv<U>::type, U&&> {};

template <class Awaited, class Awaitable, class Traits,
          class Awaiter = typename Traits::Stored>
auto driveDirectEmplaceAwaitable(Awaitable&& awaitable, LateInit<Awaiter>& holder,
                                 RootResult<Awaited>& destination)
    CO2_BEG(Task<void>, (awaitable, holder, destination)) {
    Traits::emplace(holder, std::forward<Awaitable>(awaitable));
    CO2_AWAIT((DirectEmplaceAwaiterRef<Awaited, Awaiter>{
        std::addressof(holder), std::addressof(destination)}));
}
CO2_END

template <class Awaited, class Awaitable>
RootResult<Awaited> syncWaitAwaitable(Awaitable&& awaitable, stop_token token,
                                      std::true_type) {
    return ::co2::syncWait(
        ::co2::detail::wrapAwaitable<Awaited>(std::forward<Awaitable>(awaitable),
                                              std::is_void<Awaited>{}),
        std::move(token));
}

template <class Awaited, class Awaitable>
optional<Awaited> syncWaitDirectImpl(Awaitable&& awaitable, stop_token token,
                                     std::false_type) {
    return OptionalAccess::makeCustom<Awaited>([&](optional<Awaited>& destination) {
        using RawAwaiter =
            decltype(::co2::detail::getAwaiter(std::declval<Awaitable>()));
        using Traits = DirectAwaiterTraits<RawAwaiter>;
        using Awaiter = typename Traits::Stored;
        SyncWaitOperand<Awaitable> operand(std::forward<Awaitable>(awaitable));
        LateInit<Awaiter> awaiter;
        auto driver =
            ::co2::detail::driveDirectEmplaceAwaitable<Awaited, Awaitable, Traits>(
                operand.get(), awaiter, destination);
        static_cast<void>(::co2::syncWait(std::move(driver), std::move(token)));
    });
}

template <class Awaited, class Awaitable>
RootResult<void> syncWaitDirectImpl(Awaitable&& awaitable, stop_token token,
                                    std::true_type) {
    RootResult<void> destination;
    using RawAwaiter = decltype(::co2::detail::getAwaiter(std::declval<Awaitable>()));
    using Traits = DirectAwaiterTraits<RawAwaiter>;
    using Awaiter = typename Traits::Stored;
    SyncWaitOperand<Awaitable> operand(std::forward<Awaitable>(awaitable));
    LateInit<Awaiter> awaiter;
    auto driver = ::co2::detail::driveDirectEmplaceAwaitable<void, Awaitable, Traits>(
        operand.get(), awaiter, destination);
    static_cast<void>(::co2::syncWait(std::move(driver), std::move(token)));
    return destination;
}

template <class Awaited, class Awaitable>
RootResult<Awaited> syncWaitAwaitable(Awaitable&& awaitable, stop_token token,
                                      std::false_type) {
    return ::co2::detail::syncWaitDirectImpl<Awaited>(
        std::forward<Awaitable>(awaitable), std::move(token), std::is_void<Awaited>{});
}
#endif

} // namespace detail

// 任意 awaitable 的同步等待：在一个临时 Task 里 co_await 它。C++17 起若结果类型不能整体移动
// （如 CopyOnly、不可移动对象、或同时含 CopyOnly 与 vector<unique_ptr> 的混合 tuple），或右值
// awaitable 自身不可移动也不可复制，则在阻塞栈帧上持有/借用 awaitable 并在恢复点把结果直接构造
// 进返回的 optional 存储后再唤醒调用线程。
template <class Awaitable, class = typename std::enable_if<not detail::IsTask<
                               typename std::decay<Awaitable>::type>::value>::type>
detail::RootResult<detail::AwaitResultOf<Awaitable>> syncWait(Awaitable&& awaitable,
                                                              stop_token token = {}) {
    using Awaited = detail::AwaitResultOf<Awaitable>;
#if CO2_CPLUSPLUS >= 201703L
    using RawAwaiter = decltype(::co2::detail::getAwaiter(std::declval<Awaitable>()));
    constexpr bool awaitableCapturable =
        detail::SelectSyncWaitCaptureKind<Awaitable>::capturable;
    constexpr bool relocatable =
        (std::is_void<Awaited>::value || detail::CanMoveConstruct<Awaited>::value) &&
        awaitableCapturable && detail::CanWrapAwaiterInTask<RawAwaiter>::value;
    return ::co2::detail::syncWaitAwaitable<Awaited>(
        std::forward<Awaitable>(awaitable), std::move(token),
        std::integral_constant<bool, relocatable>{});
#else
    return ::co2::syncWait(
        detail::wrapAwaitable<Awaited>(std::forward<Awaitable>(awaitable),
                                       std::is_void<Awaited>{}),
        std::move(token));
#endif
}

} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
