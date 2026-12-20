// 编译失败测试：await_resume() 返回内置数组的引用时，syncWait 在编译期拒绝（codex2#2）。
//
// 结果按值交出，decay 会把数组引用变成指向 awaiter 成员的指针；awaiter 在 syncWait 返回
// 之前就析构了，调用方拿到的是悬空指针。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时本文件必须编不过；不定义时是对照：返回 std::array、
// 返回数组元素的引用，都必须能编过。

#include <array>

#include "co2/sync_wait.hpp"

namespace {

struct ArrayAwaiter {
    int values[3] = {1, 2, 3};
    std::array<int, 3> owned{{1, 2, 3}};

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
#ifdef CO2_EXPECT_COMPILE_FAILURE
    int const (&await_resume() const noexcept)[3] { return values; }
#else
    std::array<int, 3> const& await_resume() const noexcept { return owned; }
#endif
};

struct ElementAwaiter {
    int values[3] = {1, 2, 3};

    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int const& await_resume() const noexcept { return values[1]; }
};

} // namespace

int main() {
    auto const array = co2::syncWait(ArrayAwaiter{});
    auto const element = co2::syncWait(ElementAwaiter{});
    return array.has_value() && element.has_value() ? 0 : 1;
}
