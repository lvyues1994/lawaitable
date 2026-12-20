// 编译失败测试：get_return_object() 返回 promise_type& 时，不可移动也不可复制的返回类型
// 必须在编译期拒绝（不能退回栈上 promise 副本，也无法提前构造后搬出）。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时删除移动构造必须编不过；不定义时保留移动构造作为对照。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct MaybeImmovableTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit MaybeImmovableTask(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

#ifdef CO2_EXPECT_COMPILE_FAILURE
    MaybeImmovableTask(MaybeImmovableTask&&) = delete;
#else
    MaybeImmovableTask(MaybeImmovableTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
#endif
    MaybeImmovableTask(MaybeImmovableTask const&) = delete;
    MaybeImmovableTask& operator=(MaybeImmovableTask const&) = delete;
    MaybeImmovableTask& operator=(MaybeImmovableTask&&) = delete;

    ~MaybeImmovableTask() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int value{};
        promise_type& get_return_object() noexcept { return *this; }
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { value = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesMaybeImmovableTask() CO2_BEG(MaybeImmovableTask, ()) {
    CO2_RETURN(7);
}
CO2_END

} // namespace

int main() {
    auto task = makesMaybeImmovableTask();
    task.handle.resume();
    return task.handle.promise().value == 7 ? 0 : 1;
}
