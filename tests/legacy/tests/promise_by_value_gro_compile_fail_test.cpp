// 编译失败测试：异型返回类型下 get_return_object() 按值返回 promise_type 自身必须被编译期拒绝。
//
// 按值返回 promise_type 会产生栈上临时副本，返回对象若在转换构造函数里调用
// coroutine_handle::from_promise 将拿到临时副本地址并在返回后悬空。正确写法是返回
// promise_type&（或 const& / &&）。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时本文件必须编不过；不定义时返回 promise_type& 作为对照，
// 必须能正常编译运行。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct TaskFromPromise {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskFromPromise(promise_type& p) noexcept
        : handle{Handle::from_promise(p)} {}

    TaskFromPromise(TaskFromPromise&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskFromPromise(TaskFromPromise const&) = delete;
    TaskFromPromise& operator=(TaskFromPromise const&) = delete;
    TaskFromPromise& operator=(TaskFromPromise&&) = delete;

    ~TaskFromPromise() {
        if (handle) handle.destroy();
    }

    struct promise_type {
        int result{};

#ifdef CO2_EXPECT_COMPILE_FAILURE
        promise_type get_return_object() noexcept { return *this; }
#else
        promise_type& get_return_object() noexcept { return *this; }
#endif
        co2::suspend_always initial_suspend() noexcept { return {}; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_value(int const v) noexcept { result = v; }
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept {}
#endif
    };
};

auto makesTaskFromPromise() CO2_BEG(TaskFromPromise, ()) {
    CO2_RETURN(42);
}
CO2_END

} // namespace

int main() {
    auto task = makesTaskFromPromise();
    task.handle.resume();
    return task.handle.promise().result == 42 ? 0 : 1;
}
