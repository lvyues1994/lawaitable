// 编译失败测试：await_resume() 返回内置数组的引用时，asResult 在编译期拒绝（codex2#2 的
// 同类）。
//
// Result 按值保存结果，decay 会把数组引用变成指向内层 awaiter 成员的指针；awaiter 在
// await_resume 之后随即析构，协程体里读到的是悬空指针。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时本文件必须编不过；不定义时是对照：返回 std::array
// 的引用必须能编过。

#include <array>

#include "co2/as_result.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"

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

#ifdef CO2_EXPECT_COMPILE_FAILURE
// 丢弃结果（codex3#5）：接收槽的类型不能参与。原来写成
// CO2_AWAIT_SET(result, …) 且 result 是 optional<Result<std::array<int, 3>>>，没有这层
// 保护时实际结果是 Result<int const*>，光是赋值类型不匹配就编不过，测试照样"通过"。
// 现在只有 asResult 自己的 static_assert 能让这里编不过。
auto readsTheArray() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::asResult(ArrayAwaiter{}));
    CO2_RETURN(0);
}
CO2_END
#else
auto readsTheArray()
    CO2_BEG(co2::Task<int>, (), co2::optional<co2::Result<std::array<int, 3>>> result;) {
    CO2_AWAIT_SET(result, co2::asResult(ArrayAwaiter{}));
    CO2_RETURN(result->value()[0]);
}
CO2_END
#endif

} // namespace

int main() { return co2::syncWait(readsTheArray()).has_value() ? 0 : 1; }
