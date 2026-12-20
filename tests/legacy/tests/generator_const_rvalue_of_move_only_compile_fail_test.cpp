// 编译失败测试：Generator<T const&> 在 T 不可复制时不能 yield 一个 const 右值（codex#6）。
//
// yielded 是 `T const&` 时，const 右值绑不上 `T&&` 的重载；T 可复制时库存一份副本，
// T 不可复制时既移不动也复制不了，若落到"只记地址"的重载，宏展开里的临时对象在挂起前
// 就析构了，消费者读到的是悬空引用。这个重载因此被删除，在编译期拒绝。
//
// 定义 CO2_EXPECT_COMPILE_FAILURE 时本文件必须编不过；不定义时是对照：同样的生成器
// yield 左值、yield 可复制类型的 const 右值，都必须能编过。

#include <memory>
#include <string>

#include "co2/generator.hpp"

namespace {

std::unique_ptr<int> const makeConstMoveOnly() {
    return std::unique_ptr<int>{new int{42}};
}
std::string const makeConstCopyable() { return std::string{"copyable"}; }

} // namespace

auto moveOnlyValues()
    CO2_BEG(co2::Generator<std::unique_ptr<int> const&>, (),
            std::unique_ptr<int> local{new int{7}};) {
#ifdef CO2_EXPECT_COMPILE_FAILURE
    CO2_YIELD(makeConstMoveOnly());
#else
    CO2_YIELD(local);
#endif
}
CO2_END

auto copyableValues() CO2_BEG(co2::Generator<std::string const&>, ()) {
    CO2_YIELD(makeConstCopyable()); // 可复制：库存副本，合法
}
CO2_END

void useThem();
void useThem() {
    for (auto const& p : moveOnlyValues())
        static_cast<void>(p);
    for (auto const& s : copyableValues())
        static_cast<void>(s);
    // 对照构建里 makeConstMoveOnly 没有别的使用者。调用它，而不是只写函数名：
    // MSVC 对后者报 C4551（function call missing argument list）。
    static_cast<void>(makeConstMoveOnly());
}
