// 编译失败测试（P1·2）：get_return_object() 返回 promise_type& 时，按值存储的初始 awaiter
// 若同时提供 noexcept 的 Handle&& 重载与非 noexcept 的 Handle const& 重载，由于实际执行
// 传入具名 const 左值句柄，静态检查必须与实际调用一致地拒绝该组合。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时 Handle const& 重载不带 noexcept 必须编不过；
// 不定义时 Handle const& 重载带 noexcept（即使 Handle&& 重载不带 noexcept）作为对照必须编过。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct TaskWithOverloadedAwaitSuspend {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskWithOverloadedAwaitSuspend(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    TaskWithOverloadedAwaitSuspend(TaskWithOverloadedAwaitSuspend&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskWithOverloadedAwaitSuspend(TaskWithOverloadedAwaitSuspend const&) = delete;
    TaskWithOverloadedAwaitSuspend&
    operator=(TaskWithOverloadedAwaitSuspend const&) = delete;
    TaskWithOverloadedAwaitSuspend& operator=(TaskWithOverloadedAwaitSuspend&&) = delete;

    ~TaskWithOverloadedAwaitSuspend() {
        if (handle) handle.destroy();
    }

    struct InitialAwaiter {
        bool await_ready() const noexcept { return false; }
#ifdef CO2_EXPECT_COMPILE_FAILURE
        void await_suspend(Handle&&) const noexcept {}
        void await_suspend(Handle const&) const {}
#else
        void await_suspend(Handle&&) const {}
        void await_suspend(Handle const&) const noexcept {}
#endif
        void await_resume() const noexcept {}
    };

    struct promise_type {
        int value{};
        promise_type& get_return_object() noexcept { return *this; }
        InitialAwaiter initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesOverloadedSuspendTask() CO2_BEG(TaskWithOverloadedAwaitSuspend, ()) {
    CO2_RETURN(47);
}
CO2_END

} // namespace

int main() {
    auto task = makesOverloadedSuspendTask();
    task.handle.resume();
    return task.handle.promise().value == 47 ? 0 : 1;
}
