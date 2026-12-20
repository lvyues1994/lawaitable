// 编译失败测试：whenAll(std::vector<Task<T>>) 在 T 删除了移动构造时编译期拒绝。
//
// 结果收进 std::vector<T>，它的 reserve / push_back 要求 T 可移动插入。libstdc++ 不检查
// 这一条，libc++ 是硬错误；库在两边给出同一条诊断。这类结果改用变长参数的 whenAll。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时本文件必须编不过；不定义时是对照：同一个类型不删除
// 移动构造，必须能编过。

#include <utility>
#include <vector>

#include "co2/sync_wait.hpp"
#include "co2/task.hpp"
#include "co2/when_all.hpp"

namespace {

struct Value {
    int number;
    explicit Value(int const n) noexcept : number{n} {}
    Value(Value const&) noexcept = default;
#ifdef CO2_EXPECT_COMPILE_FAILURE
    Value(Value&&) = delete;
#else
    Value(Value&&) noexcept = default;
#endif
};

auto makesValue() CO2_BEG(co2::Task<Value>, ()) {
    CO2_RETURN(Value{7});
}
CO2_END

} // namespace

int main() {
    auto tasks = std::vector<co2::Task<Value>>{};
    tasks.push_back(makesValue());
    auto const values = co2::syncWait(co2::whenAll(std::move(tasks)));
    return values.has_value() and values->size() == 1U and (*values)[0].number == 7 ? 0 : 1;
}
