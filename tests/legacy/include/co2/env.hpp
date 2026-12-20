#pragma once

#include <type_traits>
#include <utility>

#include "co2/coroutine_handle.hpp"
#include "co2/stop_token.hpp"

// co2：协程环境查询（std::execution 的 read_env(get_stop_token) 在 co2 里的拼写）。
//
//   CO2_AWAIT_SET(token, co2::getStopToken());   // 取当前 Task 的 stop_token
//
// 环境沿结构化的等待链传播：Task 等待子 Task 时，子 promise 从父 promise 继承
// stop_token；根（syncWait、spawn）提供初始环境。promise 通过 get_stop_token() 成员
// 参与传播；没有它的 promise（自定义根）向子协程提供一个 stop_possible() 为假的 token。

namespace co2 {

struct GetStopToken {};

inline GetStopToken getStopToken() noexcept { return GetStopToken{}; }

namespace detail {

template <class Promise>
auto stopTokenOfPromise(Promise& promise, int) noexcept
    -> decltype(static_cast<stop_token>(promise.get_stop_token())) {
    return promise.get_stop_token();
}

template <class Promise> stop_token stopTokenOfPromise(Promise&, long) noexcept {
    return stop_token{};
}

template <class Promise>
stop_token stopTokenOfHandle(coroutine_handle<Promise> const handle,
                             std::false_type) noexcept {
    return ::co2::detail::stopTokenOfPromise(handle.promise(), 0);
}

template <class Promise>
stop_token stopTokenOfHandle(coroutine_handle<Promise>, std::true_type) noexcept {
    return stop_token{};
}

// 等待者的 stop_token：类型擦除的 coroutine_handle<> 没有 promise，得到空 token。
template <class Promise>
stop_token stopTokenOf(coroutine_handle<Promise> const handle) noexcept {
    return ::co2::detail::stopTokenOfHandle(handle, std::is_void<Promise>{});
}

// ---- 继承：子协程的环境 token 取自等待它的协程 ----
//
// 等待者是 co2 自己的 promise（提供 envStopToken()）时只借用它的停止状态：等待者在子协程
// 运行期间一直挂着，它的 promise 活得更长，沿链继承因此不碰引用计数。其他 promise 只有
// get_stop_token() 的返回值可用，没人替那个返回值保活，子协程自己持有一份。

template <class Promise>
auto inheritFromPromise(EnvStopToken& into, Promise& awaiting, int) noexcept
    -> decltype(static_cast<EnvStopToken const&>(awaiting.envStopToken()), void()) {
    into.borrow(awaiting.envStopToken());
}

template <class Promise>
void inheritFromPromise(EnvStopToken& into, Promise& awaiting, long) noexcept {
    into.own(::co2::detail::stopTokenOfPromise(awaiting, 0));
}

template <class Promise>
void inheritFromHandle(EnvStopToken& into, coroutine_handle<Promise> const awaiting,
                       std::false_type) noexcept {
    ::co2::detail::inheritFromPromise(into, awaiting.promise(), 0);
}

template <class Promise>
void inheritFromHandle(EnvStopToken& into, coroutine_handle<Promise>,
                       std::true_type) noexcept {
    into.reset();
}

template <class Promise>
void inheritStopToken(EnvStopToken& into,
                      coroutine_handle<Promise> const awaiting) noexcept {
    ::co2::detail::inheritFromHandle(into, awaiting, std::is_void<Promise>{});
}

// 等待者的环境里有没有停止请求。等待者没有令牌（自定义 promise、类型擦除的句柄）时
// 为假。取消点用它：stopIfRequested()。
template <class Promise>
bool stopRequestedOf(coroutine_handle<Promise> const awaiting) noexcept {
    EnvStopToken token;
    ::co2::detail::inheritStopToken(token, awaiting);
    return token.stopRequested();
}

// co_await getStopToken() 的 awaiter：不挂起，返回 promise 持有的 token。
struct StopTokenAwaiter {
    stop_token token;

    bool await_ready() const noexcept { return true; }
    void await_suspend(coroutine_handle<>) const noexcept {}
    stop_token await_resume() noexcept { return std::move(token); }
};

} // namespace detail
} // namespace co2
