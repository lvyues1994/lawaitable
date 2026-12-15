#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>

#include "co2/config.hpp"
#include "co2/detail/value_traits.hpp"

// co2：与 C++20 [thread.stoptoken] 同形的协作式取消：stop_source / stop_token /
// stop_callback。语义逐条对齐标准：
//
//   - request_stop() 原子地"判断并置位"，只有真正发出请求的那次返回 true；
//   - 回调在 request_stop()
//   的调用线程上同步执行；注册时若已请求则在构造函数里立刻执行；
//   - ~stop_callback() 若回调正在另一线程上执行，阻塞到它返回；若回调正在本线程执行
//     （回调销毁了自己的 stop_callback），不阻塞，request_stop() 之后不再触碰该对象；
//   - 回调可以放掉停止状态的其他全部引用——包括销毁正在调用 request_stop() 的那个
//     stop_source 所在的对象（whenAll 的等待者被 child 内联恢复后就会这样）：
//     request_stop() 在派发回调期间自己持有一份状态引用，返回前不再触碰 stop_source；
//   - stop_possible()：已请求，或仍有关联的 stop_source。
//
// 与标准的差别：stop_callback 的 Callback 默认为 std::function<void()>——C++14 没有
// CTAD，lambda 的类型无法拼写。

// 测试钩子：stopPossible() 两次原子读之间的注入点。只有 tests/stop_token_race_tests.cpp
// 在包含本文件之前定义它，用来确定性地复现"两次读之间最后一个 stop_source 请求停止并
// 析构"的交错；其余情况下它是空语句。
#ifndef CO2_DETAIL_STOP_POSSIBLE_TEST_HOOK
#define CO2_DETAIL_STOP_POSSIBLE_TEST_HOOK() static_cast<void>(0)
#endif

namespace co2 {

struct nostopstate_t {
    explicit nostopstate_t() = default;
};

constexpr nostopstate_t nostopstate{};

struct stop_token;
struct stop_source;
template <class Callback = std::function<void()>> struct stop_callback;

namespace detail {

struct EnvStopToken;

// 侵入式回调节点。invoke 是 noexcept 的 thunk：回调抛出即 std::terminate（标准如此）。
struct StopCallbackNode {
    void (*invoke)(StopCallbackNode*) noexcept;
    StopCallbackNode* next{};
    StopCallbackNode* previous{};
    // request_stop
    // 正在执行本节点时指向它栈上的标志；回调若销毁了自己，析构函数把它置真。
    bool* destroyed{};
    bool linked{};
    bool finished{};
};

struct StopState {
    // 所有权引用：token + source + callback（callback 持有 token）。
    std::atomic<std::uint32_t> references{1U};
    std::atomic<std::uint32_t> sources{1U};
    std::atomic<bool> requested{false};

    std::mutex mutex;
    std::condition_variable callbackFinished;
    StopCallbackNode* head{};
    StopCallbackNode* executing{};
    std::thread::id requestingThread;

    void acquire() noexcept { references.fetch_add(1U, std::memory_order_relaxed); }

    void release() noexcept {
        if (references.fetch_sub(1U, std::memory_order_acq_rel) == 1U) delete this;
    }

    bool stopRequested() const noexcept {
        return requested.load(std::memory_order_acquire);
    }

    // 先读 sources 再读 requested。反过来读时，最后一个 stop_source 可能恰好在两次读之间
    // request_stop() 并析构：读到 requested == false、随后 sources == 0，stop_possible()
    // 误报为假，正在构造的 stop_callback 就此不注册，已经请求的停止永远不会调用它。
    // 按现在的顺序：读到 sources == 0 时，这次 acquire 读与最后一次 acq_rel 递减同步，
    // 而 request_stop() 先于那次递减，所以随后读 requested 一定看得到它。
    bool stopPossible() const noexcept {
        auto const hasSource = sources.load(std::memory_order_acquire) != 0U;
        CO2_DETAIL_STOP_POSSIBLE_TEST_HOOK();
        return hasSource || stopRequested();
    }

    bool requestStop() noexcept {
        if (requested.exchange(true, std::memory_order_acq_rel)) return false;
        // 回调可能放掉本状态的其他全部引用：destroyed 标志只保护节点，不保护状态本身。
        // 派发期间自己持有一份，release() 是最后一步——它可能 delete this。
        acquire();
        invokeCallbacks();
        release();
        return true;
    }

    // 返回 false 表示已经请求过：调用方在当前线程上同步执行回调。
    bool tryRegister(StopCallbackNode* const node) noexcept {
        std::lock_guard<std::mutex> lock{mutex};
        if (stopRequested()) return false;
        node->previous = nullptr;
        node->next = head;
        if (head != nullptr) head->previous = node;
        head = node;
        node->linked = true;
        return true;
    }

    void unregister(StopCallbackNode* const node) noexcept {
        std::unique_lock<std::mutex> lock{mutex};
        if (node->linked) {
            unlink(node);
            return;
        }
        if (executing != node) return; // 已执行完毕
        if (requestingThread == std::this_thread::get_id()) {
            // 回调正在本线程执行并销毁了自己：告诉 requestStop 不要再碰节点。
            *node->destroyed = true;
            return;
        }
        callbackFinished.wait(lock, [node] { return node->finished; });
    }

  private:
    void invokeCallbacks() noexcept {
        std::unique_lock<std::mutex> lock{mutex};
        requestingThread = std::this_thread::get_id();
        while (head != nullptr) {
            auto* const node = head;
            unlink(node);
            executing = node;
            auto destroyed = false;
            node->destroyed = &destroyed;
            lock.unlock();
            node->invoke(node);
            lock.lock();
            executing = nullptr;
            if (destroyed) continue; // 回调销毁了自己的 stop_callback：不再触碰节点
            node->destroyed = nullptr;
            node->finished = true;
            callbackFinished.notify_all();
        }
    }

    void unlink(StopCallbackNode* const node) noexcept {
        if (node->previous != nullptr)
            node->previous->next = node->next;
        else
            head = node->next;
        if (node->next != nullptr) node->next->previous = node->previous;
        node->next = nullptr;
        node->previous = nullptr;
        node->linked = false;
    }
};

} // namespace detail

struct stop_token {
    stop_token() noexcept = default;

    stop_token(stop_token const& other) noexcept : state{other.state} {
        if (state != nullptr) state->acquire();
    }

    stop_token(stop_token&& other) noexcept : state{other.state} {
        other.state = nullptr;
    }

    stop_token& operator=(stop_token const& other) noexcept {
        stop_token{other}.swap(*this);
        return *this;
    }

    stop_token& operator=(stop_token&& other) noexcept {
        stop_token{std::move(other)}.swap(*this);
        return *this;
    }

    ~stop_token() {
        if (state != nullptr) state->release();
    }

    void swap(stop_token& other) noexcept { std::swap(state, other.state); }

    bool stop_requested() const noexcept {
        return state != nullptr && state->stopRequested();
    }

    bool stop_possible() const noexcept {
        return state != nullptr && state->stopPossible();
    }

    friend bool operator==(stop_token const& left, stop_token const& right) noexcept {
        return left.state == right.state;
    }

    friend bool operator!=(stop_token const& left, stop_token const& right) noexcept {
        return left.state != right.state;
    }

    friend void swap(stop_token& left, stop_token& right) noexcept { left.swap(right); }

  private:
    explicit stop_token(detail::StopState* const state_) noexcept : state{state_} {
        if (state != nullptr) state->acquire();
    }

    detail::StopState* state{};

    friend struct stop_source;
    friend struct detail::EnvStopToken;
    template <class> friend struct stop_callback;
};

struct stop_source {
    // 分配一个新的停止状态。
    stop_source() : state{new detail::StopState} {}

    explicit stop_source(nostopstate_t) noexcept {}

    stop_source(stop_source const& other) noexcept : state{other.state} {
        if (state != nullptr) {
            state->acquire();
            state->sources.fetch_add(1U, std::memory_order_relaxed);
        }
    }

    stop_source(stop_source&& other) noexcept : state{other.state} {
        other.state = nullptr;
    }

    stop_source& operator=(stop_source const& other) noexcept {
        stop_source{other}.swap(*this);
        return *this;
    }

    stop_source& operator=(stop_source&& other) noexcept {
        stop_source{std::move(other)}.swap(*this);
        return *this;
    }

    ~stop_source() {
        if (state == nullptr) return;
        state->sources.fetch_sub(1U, std::memory_order_acq_rel);
        state->release();
    }

    void swap(stop_source& other) noexcept { std::swap(state, other.state); }

    stop_token get_token() const noexcept { return stop_token{state}; }

    bool stop_possible() const noexcept { return state != nullptr; }

    bool stop_requested() const noexcept {
        return state != nullptr && state->stopRequested();
    }

    // 本次调用真正发出了停止请求时返回 true；回调在本线程上同步执行完毕后返回。
    bool request_stop() noexcept { return state != nullptr && state->requestStop(); }

    friend bool operator==(stop_source const& left, stop_source const& right) noexcept {
        return left.state == right.state;
    }

    friend bool operator!=(stop_source const& left, stop_source const& right) noexcept {
        return left.state != right.state;
    }

    friend void swap(stop_source& left, stop_source& right) noexcept {
        left.swap(right);
    }

  private:
    detail::StopState* state{};
};

template <class Callback> struct stop_callback : private detail::StopCallbackNode {
    using callback_type = Callback;

    // callback 用圆括号初始化，与 std::stop_callback 的"direct-non-list-initializes"一致，
    // 也与约束里的 is_constructible 一致（codex6 扫描）：花括号会在 Callback 带
    // initializer_list 构造函数时选中它。

    template <class C, class = typename std::enable_if<
                           std::is_constructible<Callback, C>::value>::type>
    explicit stop_callback(stop_token const& token_, C&& callback_) noexcept(
        detail::IsNothrowConstructible<Callback, C>::value)
        : detail::StopCallbackNode{&invokeThunk}, token{token_},
          callback(std::forward<C>(callback_)) {
        attach();
    }

    template <class C, class = typename std::enable_if<
                           std::is_constructible<Callback, C>::value>::type>
    explicit stop_callback(stop_token&& token_, C&& callback_) noexcept(
        detail::IsNothrowConstructible<Callback, C>::value)
        : detail::StopCallbackNode{&invokeThunk}, token{std::move(token_)},
          callback(std::forward<C>(callback_)) {
        attach();
    }

    stop_callback(stop_callback const&) = delete;
    stop_callback& operator=(stop_callback const&) = delete;
    stop_callback(stop_callback&&) = delete;
    stop_callback& operator=(stop_callback&&) = delete;

    ~stop_callback() {
        if (registered) token.state->unregister(this);
    }

  private:
    void attach() {
        if (not token.stop_possible()) return; // 永远不会被请求：不注册
        if (token.state->tryRegister(this)) {
            registered = true;
            return;
        }
        invokeThunk(this); // 已经请求过：在当前线程上同步执行
    }

    static void invokeThunk(detail::StopCallbackNode* const node) noexcept {
        std::forward<Callback>(static_cast<stop_callback*>(node)->callback)();
    }

    stop_token token;
    Callback callback;
    bool registered{};
};

namespace detail {

// promise 持有的环境 token：要么自己持有一份引用，要么只借用别人保活的停止状态。
//
// 沿等待链继承 token 是每次 co_await 子 Task 都要做的事。拷贝一个 stop_token 是一对原子
// 引用计数加减；同一棵 Task 树的各个分支在不同线程上各自等待子 Task 时，全都在争用同
// 一条缓存行。而结构化等待保证父 promise 在子协程运行期间一直存在，子协程只需借用父
// 的停止状态，不必计数。不能提供这种保证的来源——根 Task 收到的 token、任意 promise 的
// get_stop_token() 返回值——仍然由本对象持有一份引用。
//
// 一个指针宽：停止状态的地址，最低位记"是否持有引用"。
struct EnvStopToken {
    EnvStopToken() noexcept = default;
    EnvStopToken(EnvStopToken const&) = delete;
    EnvStopToken& operator=(EnvStopToken const&) = delete;

    // 交出自己的那一份引用（或借用关系），变成空的。带着它的 awaiter 靠这个被搬进帧。
    EnvStopToken(EnvStopToken&& other) noexcept : bits{other.bits} { other.bits = 0U; }

    ~EnvStopToken() { reset(); }

    // 接管 token 的那一份引用。
    void own(stop_token token) noexcept {
        reset();
        if (token.state == nullptr) return;
        bits = reinterpret_cast<std::uintptr_t>(token.state) | ownedBit;
        token.state = nullptr;
    }

    // 借用 other 指向的停止状态，不计引用。前置条件：other——或者它所借用的那个拥有者
    // ——在本对象被读取期间一直存在。
    void borrow(EnvStopToken const& other) noexcept {
        reset();
        bits = other.bits & ~static_cast<std::uintptr_t>(ownedBit);
    }

    // 一个独立的、持有引用的 token：交给用户代码、stop_callback 或另起的根。
    stop_token get() const noexcept { return stop_token{state()}; }

    // 有没有停止请求。没有令牌时为假。只读一次原子量，不碰引用计数。
    bool stopRequested() const noexcept {
        auto* const shared = state();
        return shared != nullptr && shared->stopRequested();
    }

    void reset() noexcept {
        if ((bits & ownedBit) != 0U) state()->release();
        bits = 0U;
    }

  private:
    enum : std::uintptr_t { ownedBit = 1U };

    StopState* state() const noexcept {
        static_assert(alignof(StopState) > 1U,
                      "the low bit of a StopState address must be free for the tag");
        return reinterpret_cast<StopState*>(bits & ~static_cast<std::uintptr_t>(ownedBit));
    }

    std::uintptr_t bits{};
};

// 把一个 token 的停止请求转发给另一个 source：stop_callback<ForwardStop> 就是父子
// 取消链的一节。
struct ForwardStop {
    stop_source* source;
    void operator()() const noexcept { source->request_stop(); }
};

} // namespace detail
} // namespace co2
