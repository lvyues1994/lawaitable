// 编译失败测试（X9-1 MODE14）：get_return_object() 返回 promise_type& 时，若初始挂起
// awaiter 迁入帧内槽的移动构造未标 noexcept，必须在编译期拒绝。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时去掉 awaiter 移动构造的 noexcept 必须编不过；
// 不定义时带 noexcept 作为对照。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct CustomInitialAwaiter {
    CustomInitialAwaiter() noexcept = default;
#ifdef CO2_EXPECT_COMPILE_FAILURE
    CustomInitialAwaiter(CustomInitialAwaiter&&) {}
#else
    CustomInitialAwaiter(CustomInitialAwaiter&&) noexcept {}
#endif
    CustomInitialAwaiter(CustomInitialAwaiter const&) = delete;

    bool await_ready() const noexcept { return false; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

struct InitialAwaitableProducingAwaiter {
    CustomInitialAwaiter operator_co_await() const noexcept {
        return CustomInitialAwaiter{};
    }
};

struct TaskWithMovableInitialAwaiter {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskWithMovableInitialAwaiter(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    TaskWithMovableInitialAwaiter(TaskWithMovableInitialAwaiter&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskWithMovableInitialAwaiter(TaskWithMovableInitialAwaiter const&) = delete;
    TaskWithMovableInitialAwaiter& operator=(TaskWithMovableInitialAwaiter const&) = delete;
    TaskWithMovableInitialAwaiter& operator=(TaskWithMovableInitialAwaiter&&) = delete;

    ~TaskWithMovableInitialAwaiter() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int value{};
        promise_type& get_return_object() noexcept { return *this; }
        InitialAwaitableProducingAwaiter initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesTaskWithMovableInitial() CO2_BEG(TaskWithMovableInitialAwaiter, ()) {
    CO2_RETURN(23);
}
CO2_END

} // namespace

int main() {
    auto task = makesTaskWithMovableInitial();
    task.handle.resume();
    return task.handle.promise().value == 23 ? 0 : 1;
}
