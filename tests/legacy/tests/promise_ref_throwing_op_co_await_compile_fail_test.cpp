// 编译失败测试（X9-1 MODE13）：get_return_object() 返回 promise_type& 时，即使
// initial_suspend() 自身标了 noexcept，若其返回的 awaitable 的 operator_co_await()
// 未标 noexcept，也必须在编译期拒绝，防止初始挂起阶段抛异常导致返回对象与帧守卫双重销毁。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时去掉 operator_co_await 的 noexcept 必须编不过；
// 不定义时带 noexcept 作为对照。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct InitialSuspendWrapper {
#ifdef CO2_EXPECT_COMPILE_FAILURE
    co2::suspend_always operator_co_await() const { return {}; }
#else
    co2::suspend_always operator_co_await() const noexcept { return {}; }
#endif
};

struct TaskWithWrappedInitialSuspend {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskWithWrappedInitialSuspend(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    TaskWithWrappedInitialSuspend(TaskWithWrappedInitialSuspend&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskWithWrappedInitialSuspend(TaskWithWrappedInitialSuspend const&) = delete;
    TaskWithWrappedInitialSuspend& operator=(TaskWithWrappedInitialSuspend const&) = delete;
    TaskWithWrappedInitialSuspend& operator=(TaskWithWrappedInitialSuspend&&) = delete;

    ~TaskWithWrappedInitialSuspend() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int value{};
        promise_type& get_return_object() noexcept { return *this; }
        InitialSuspendWrapper initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesTaskWithWrappedInitial() CO2_BEG(TaskWithWrappedInitialSuspend, ()) {
    CO2_RETURN(19);
}
CO2_END

} // namespace

int main() {
    auto task = makesTaskWithWrappedInitial();
    task.handle.resume();
    return task.handle.promise().value == 19 ? 0 : 1;
}
