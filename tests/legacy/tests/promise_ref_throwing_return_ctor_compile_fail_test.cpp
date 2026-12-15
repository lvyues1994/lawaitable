// 编译失败测试（P1·1b）：get_return_object() 返回 promise_type& 时，即使返回对象构造函数
// 自身标了 noexcept 且 initial_suspend() 全程 noexcept，若其默认实参临时对象的析构函数为
// noexcept(false)，也必须在编译期拒绝，防止完整表达式末尾临时对象析构抛出时返回对象与
// ramp 帧守卫双重清理同一帧。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时默认实参析构 noexcept(false) 必须编不过；
// 不定义时默认实参析构 noexcept 作为对照。

#include "co2/coroutine.hpp"
#include "co2/dsl.hpp"

namespace {

struct DefaultArgGuard {
#ifdef CO2_EXPECT_COMPILE_FAILURE
    ~DefaultArgGuard() noexcept(false) {}
#else
    ~DefaultArgGuard() noexcept {}
#endif
};

#ifdef CO2_EXPECT_COMPILE_FAILURE
// 部分 MSVC 版本的 noexcept 表达式会忽略默认实参临时对象的 noexcept(false) 析构（见
// regression_guard_tests.cpp 的 compilerTracksDefaultArgDtorNoexcept）。这类编译器上库的
// 静态检查无从触发，这里显式编译失败并说明原因，避免该测试误报；GCC / Clang 上本断言成立，
// 编译失败仍由库的静态检查产生。
struct DefaultArgProbe {
    DefaultArgProbe(int, DefaultArgGuard const& = DefaultArgGuard{}) noexcept {}
};
static_assert(not co2::detail::IsNothrowConstructible<DefaultArgProbe, int>::value,
              "this compiler ignores noexcept(false) destructors of default-argument "
              "temporaries, so the library check cannot fire here; it is covered on "
              "GCC and Clang");
#endif

struct TaskWithDefaultArgCtor {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit TaskWithDefaultArgCtor(promise_type& p,
                                    DefaultArgGuard const& = DefaultArgGuard{}) noexcept
        : handle{Handle::from_promise(p)} {}

    TaskWithDefaultArgCtor(TaskWithDefaultArgCtor&& other) noexcept
        : handle{other.handle} {
        other.handle = nullptr;
    }
    TaskWithDefaultArgCtor(TaskWithDefaultArgCtor const&) = delete;
    TaskWithDefaultArgCtor& operator=(TaskWithDefaultArgCtor const&) = delete;
    TaskWithDefaultArgCtor& operator=(TaskWithDefaultArgCtor&&) = delete;

    ~TaskWithDefaultArgCtor() {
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

auto makesTaskWithDefaultArg() CO2_BEG(TaskWithDefaultArgCtor, ()) {
    CO2_RETURN(31);
}
CO2_END

} // namespace

int main() {
    auto task = makesTaskWithDefaultArg();
    task.handle.resume();
    return task.handle.promise().value == 31 ? 0 : 1;
}
