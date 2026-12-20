#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>

#include "awaitable/core/config.hpp"
#include "awaitable/core/contract.hpp"

#if CO2_CPLUSPLUS >= 202002L
#include <compare>
#endif

// co2 核心：与 C++20 [coroutine.handle] 同形的非拥有句柄。
//
// 帧头是所有协程帧的标准布局前缀（见 detail/frame.hpp）。句柄只保存指向帧头的指针；
// resume()/destroy() 通过帧头里的函数指针分派，promise() 与 from_promise() 通过
// 标准布局前缀的固定偏移计算，不依赖任何 ABI 假设。

namespace co2 {

template <class Promise = void> struct coroutine_handle;

namespace detail {

// 协程帧的状态。`done` 表示停在 final suspend point；`running` 只用于契约诊断：
// 恢复正在运行的协程、销毁正在运行的协程都是标准意义上的未定义行为，这里报告为
// 契约违规。
//
// 三种状态合在一个字节里，"可以 resume"恰好是 0：resume() 每一跳的前置条件检查
// 只是一次加载加一次与 0 的比较。原来是两个 bool，每跳两次加载两次比较。两者
// 互斥——帧停在 final suspend point 时不在运行——所以合并不丢信息。
enum class FrameState : unsigned char { suspended = 0, running = 1, done = 2 };

// 协程帧头。`step` 运行到下一个挂起点并返回对称转移目标（可能为空）；`destroy`
// 销毁协程状态。
struct FrameHeader {
    void (*destroy)(FrameHeader*) noexcept;
    FrameHeader* (*step)(FrameHeader*);
    FrameState state;
};

struct FrameAddressTag {};

struct HandleAccess;

} // namespace detail

template <> struct coroutine_handle<void> {
    constexpr coroutine_handle() noexcept = default;
    constexpr coroutine_handle(std::nullptr_t) noexcept {}

    coroutine_handle& operator=(std::nullptr_t) noexcept {
        frame = nullptr;
        return *this;
    }

    constexpr void* address() const noexcept { return frame; }

    static constexpr coroutine_handle from_address(void* const address) noexcept {
        return address == nullptr
                   ? coroutine_handle{}
                   : coroutine_handle{detail::FrameAddressTag{},
                                      static_cast<detail::FrameHeader*>(address)};
    }

    constexpr explicit operator bool() const noexcept { return frame != nullptr; }

    // 前置条件：句柄非空。
    bool done() const noexcept {
        CO2_CONTRACT_CHECK(frame != nullptr);
        return frame->state == detail::FrameState::done;
    }

    void operator()() const { resume(); }

    // 前置条件：协程挂起且未 done。对称转移在这里以迭代实现：await_suspend 返回的
    // 目标由同一个循环继续驱动，栈深不随转移链增长（标准靠尾调用达到同样效果）。
    // 转移目标与入口句柄适用同一条前置条件，所以在循环里逐跳检查：await_suspend 返回
    // 已经 done 或正在运行的协程是用户代码的未定义行为，这里把它报成契约违规，而不是
    // 在已经销毁局部的帧上重入状态机。noop_coroutine() 与手写的帧（syncWait、join、
    // whenAll 的 child）恒处于 suspended，不会误报。检查本身是一次加载加一次比较；
    // reportContractViolation 是 [[noreturn]]，编译器已经把失败分支排到循环之外。
    void resume() const {
        CO2_CONTRACT_CHECK(frame != nullptr);
        auto* current = frame;
        while (current != nullptr) {
            CO2_CONTRACT_CHECK(current->state == detail::FrameState::suspended);
            current = current->step(current);
        }
    }

    // 前置条件：协程挂起（含停在 final suspend point）。
    void destroy() const noexcept {
        CO2_CONTRACT_CHECK(frame != nullptr &&
                           frame->state != detail::FrameState::running);
        frame->destroy(frame);
    }

    friend constexpr bool operator==(coroutine_handle const left,
                                     coroutine_handle const right) noexcept {
        return left.frame == right.frame;
    }

    friend constexpr bool operator!=(coroutine_handle const left,
                                     coroutine_handle const right) noexcept {
        return not(left == right);
    }

    friend constexpr bool operator<(coroutine_handle const left,
                                    coroutine_handle const right) noexcept {
        // 按帧头指针自身的类型比较：经由 void const* 比较在 MSVC 上不是常量表达式。
        return std::less<detail::FrameHeader const*>{}(left.frame, right.frame);
    }

    friend constexpr bool operator>(coroutine_handle const left,
                                    coroutine_handle const right) noexcept {
        return right < left;
    }

    friend constexpr bool operator<=(coroutine_handle const left,
                                     coroutine_handle const right) noexcept {
        return not(right < left);
    }

    friend constexpr bool operator>=(coroutine_handle const left,
                                     coroutine_handle const right) noexcept {
        return not(left < right);
    }

#if CO2_CPLUSPLUS >= 202002L && defined(__cpp_lib_three_way_comparison) && \
    __cpp_lib_three_way_comparison >= 201907L
    friend constexpr std::strong_ordering
    operator<=>(coroutine_handle const left, coroutine_handle const right) noexcept {
        return std::compare_three_way{}(left.frame, right.frame);
    }
#endif

  protected:
    constexpr coroutine_handle(detail::FrameAddressTag,
                               detail::FrameHeader* const frame_) noexcept
        : frame{frame_} {}

    detail::FrameHeader* frame{};

    friend struct detail::HandleAccess;
};

namespace detail {

// 帧的标准布局前缀：帧头在偏移 0，promise 存储紧随其后。CoroutineFrame 把它作为
// 第一个成员，因此 FrameHeader*、FramePrefix* 与帧对象地址三者相同。
// promise 的存储。
//
// 标准布局的 promise（库里的全部 promise，以及绝大多数自定义的）是匿名 union 的成员：
// 在这个成员的位置上 placement new 出来的对象就是这个成员，之后按成员名访问即可，
// 不需要 std::launder（std::optional 的通行实现也是这样存放值）。这是热路径：
// coroutine_handle::promise()、协程体里的 promise() 每次 await 都要走好几回，GCC 对
// launder 的结果做不了存储转发与别名分析，C++17 下每次 await 会多出十几条指令。
//
// 其余的 promise 放在字节数组里：union 里放一个非标准布局的成员会让整个前缀失去标准
// 布局，而帧头 → 前缀的转换依赖它。从字节数组取回对象按标准要经 launder。
template <class Promise, bool = std::is_standard_layout<Promise>::value>
struct PromiseStorage {
    // 不构造、不析构 union 成员：promise 由帧显式构造（constructPromiseFor）与销毁。
    PromiseStorage() noexcept {}
    ~PromiseStorage() {}

    void* address() noexcept { return std::addressof(value); }
    Promise& get() noexcept { return value; }

    union {
        Promise value;
    };
};

template <class Promise> struct PromiseStorage<Promise, false> {
    void* address() noexcept { return bytes; }
    Promise& get() noexcept {
        return *::co2::detail::launderPointer(reinterpret_cast<Promise*>(bytes));
    }

    alignas(Promise) unsigned char bytes[sizeof(Promise)];
};

template <class Promise> struct FramePrefix {
    FrameHeader header;
    PromiseStorage<Promise> promise;
};

template <class Promise> Promise& promiseOf(FrameHeader* const header) noexcept {
    using Plain = typename std::remove_cv<Promise>::type;
    static_assert(std::is_standard_layout<FramePrefix<Plain>>::value,
                  "FramePrefix must stay standard-layout");
    auto* const prefix = reinterpret_cast<FramePrefix<Plain>*>(header);
    return prefix->promise.get();
}

template <class Promise> FrameHeader* headerOfPromise(Promise& promise) noexcept {
    using Plain = typename std::remove_cv<Promise>::type;
    auto& plain = const_cast<Plain&>(promise);
    auto* const bytes = reinterpret_cast<unsigned char*>(std::addressof(plain)) -
                        offsetof(FramePrefix<Plain>, promise);
    return reinterpret_cast<FrameHeader*>(bytes);
}

struct HandleAccess {
    static FrameHeader* header(coroutine_handle<> const handle) noexcept {
        return handle.frame;
    }
};

} // namespace detail

template <class Promise> struct coroutine_handle : coroutine_handle<void> {
    constexpr coroutine_handle() noexcept = default;
    constexpr coroutine_handle(std::nullptr_t) noexcept {}

    coroutine_handle& operator=(std::nullptr_t) noexcept {
        this->frame = nullptr;
        return *this;
    }

    static constexpr coroutine_handle from_address(void* const address) noexcept {
        return address == nullptr
                   ? coroutine_handle{}
                   : coroutine_handle{detail::FrameAddressTag{},
                                      static_cast<detail::FrameHeader*>(address)};
    }

    static coroutine_handle from_promise(Promise& promise) noexcept {
        return from_address(detail::headerOfPromise(promise));
    }

    Promise& promise() const noexcept {
        CO2_CONTRACT_CHECK(this->frame != nullptr);
        return detail::promiseOf<Promise>(this->frame);
    }

  private:
    constexpr coroutine_handle(detail::FrameAddressTag const tag,
                               detail::FrameHeader* const frame_) noexcept
        : coroutine_handle<void>{tag, frame_} {}
};

struct suspend_always {
    constexpr bool await_ready() const noexcept { return false; }
    constexpr void await_suspend(coroutine_handle<>) const noexcept {}
    constexpr void await_resume() const noexcept {}
};

struct suspend_never {
    constexpr bool await_ready() const noexcept { return true; }
    constexpr void await_suspend(coroutine_handle<>) const noexcept {}
    constexpr void await_resume() const noexcept {}
};

namespace detail {

inline void noopDestroy(FrameHeader*) noexcept {}
inline FrameHeader* noopStep(FrameHeader*) { return nullptr; }

} // namespace detail

// resume() 无操作、destroy() 无操作、done() 恒假。await_suspend 返回它等价于
// "挂起并把控制交回 resumer"。
inline coroutine_handle<> noop_coroutine() noexcept {
    static detail::FrameHeader noop{&detail::noopDestroy, &detail::noopStep,
                                    detail::FrameState::suspended};
    return coroutine_handle<>::from_address(&noop);
}

// 只能按返回类型解析 promise（宏拿不到完整参数类型列表）。默认取
// Return::promise_type，允许特化。
template <class Return, class = void> struct coroutine_traits {
    using promise_type = typename Return::promise_type;
};

} // namespace co2

namespace std {

template <class Promise> struct hash<::co2::coroutine_handle<Promise>> {
    std::size_t operator()(::co2::coroutine_handle<Promise> const handle) const noexcept {
        return std::hash<void*>{}(handle.address());
    }
};

} // namespace std
