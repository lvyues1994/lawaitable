// 编译失败测试：异型返回类型下 get_return_object() 按值返回 promise_type 的基类（对象切片）
// 必须被编译期拒绝。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时按值返回 PromiseBase 必须编不过；不定义时返回
// PromiseBase& 作为对照，必须能正常编译运行。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct PromiseBase {
    int baseValue{11};
};

struct TaskFromPromiseBase {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskFromPromiseBase(PromiseBase const& base) noexcept
        : handle{Handle::from_promise(
              static_cast<promise_type&>(const_cast<PromiseBase&>(base)))} {}

    TaskFromPromiseBase(TaskFromPromiseBase&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskFromPromiseBase(TaskFromPromiseBase const&) = delete;
    TaskFromPromiseBase& operator=(TaskFromPromiseBase const&) = delete;
    TaskFromPromiseBase& operator=(TaskFromPromiseBase&&) = delete;

    ~TaskFromPromiseBase() {
        if (handle) handle.destroy();
    }

    struct promise_type : PromiseBase {
#ifdef CO2_EXPECT_COMPILE_FAILURE
        PromiseBase get_return_object() noexcept { return *this; }
#else
        PromiseBase& get_return_object() noexcept { return *this; }
#endif
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { baseValue = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesTaskFromBase() CO2_BEG(TaskFromPromiseBase, ()) {
    CO2_RETURN(42);
}
CO2_END

} // namespace

int main() {
    auto task = makesTaskFromBase();
    task.handle.resume();
    return task.handle.promise().baseValue == 42 ? 0 : 1;
}
