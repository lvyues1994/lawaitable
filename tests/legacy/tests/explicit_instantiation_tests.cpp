#include "explicit_instantiation_tests.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

namespace explicit_inst_test {

struct CrossTuUnrelatedSource {
    int number;
};

int throwingMovesCalled = 0;

CrossTuThrowingMoveValue::CrossTuThrowingMoveValue(
    CrossTuUnrelatedSource const& src) noexcept
    : value{src.number} {}

CrossTuThrowingMoveValue::CrossTuThrowingMoveValue(
    CrossTuThrowingMoveValue&& other) noexcept(false)
    : value{other.value} {
    ++throwingMovesCalled;
#if CO2_HAS_EXCEPTIONS
    throw 99;
#endif
}

struct CrossTuDerivedChild : CrossTuBaseOwner {
    bool alive{true};
    explicit CrossTuDerivedChild(int const v) noexcept : CrossTuBaseOwner{v} {}
    ~CrossTuDerivedChild() { alive = false; }
};

CrossTuBaseOwner::CrossTuBaseOwner(CrossTuDerivedChild const& child) noexcept
    : value{child.alive ? child.value : -1} {}

// 本翻译单元在两个来源类型已经完整定义之后实例化同一组 optional::operator=。
void assignUnrelatedWhenComplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                 CrossTuUnrelatedSource const& src) {
    target = src;
}

void assignDerivedWhenComplete(co2::optional<CrossTuBaseOwner>& owner,
                               CrossTuDerivedChild const& child) {
    owner = child;
}

struct CrossTuIncompleteFailureSource {
    int code{8};
};

CrossTuIncompleteFailureSource globalCrossTuIncompleteFailureSource{};

MovableFromIncompleteFailureReturn::MovableFromIncompleteFailureReturn(
    CrossTuIncompleteFailureSource& src) noexcept
    : value{src.code} {}

CrossTuIncompleteFailureSource& MovableFromIncompleteFailureReturn::promise_type::
    get_return_object_on_allocation_failure() noexcept {
    return globalCrossTuIncompleteFailureSource;
}

struct CrossTuIncompleteSyncOp {
    int number;
};

CrossTuIntSyncAwaiter operator_co_await(CrossTuIncompleteSyncOp& op) noexcept {
    return CrossTuIntSyncAwaiter{op.number + 1};
}

CrossTuIntSyncAwaiter operator_co_await(CrossTuIncompleteSyncOp const& op) noexcept {
    return CrossTuIntSyncAwaiter{op.number + 2};
}

struct CrossTuIncompleteVoidSyncOp {
    int touched{};
};

CrossTuVoidSyncAwaiter operator_co_await(CrossTuIncompleteVoidSyncOp& op) noexcept {
    return CrossTuVoidSyncAwaiter{&op.touched};
}

#if CO2_CPLUSPLUS >= 201703L
struct CrossTuIncompleteImmovableSyncOp {
    int number;
};

CrossTuImmovableSyncAwaiter
operator_co_await(CrossTuIncompleteImmovableSyncOp& op) noexcept {
    return CrossTuImmovableSyncAwaiter{op.number + 3};
}
#endif

} // namespace explicit_inst_test

int main() {
    using namespace explicit_inst_test;

    co2::Result<int> const intRes{42};
    co2::Result<std::string> const strRes{std::string{"ok"}};
    co2::Result<std::unique_ptr<int>> ptrRes{std::unique_ptr<int>{new int{7}}};
    InstantiatedCopyOnly const copyOnlySrc{13};
    co2::Result<InstantiatedCopyOnly> const copyOnlyRes{copyOnlySrc};
    co2::optional<int> const intOpt{9};
    co2::optional<std::unique_ptr<int>> const ptrOpt{std::unique_ptr<int>{new int{5}}};

    if (intRes.value() != 42 || strRes.value() != "ok" || *ptrRes.value() != 7 ||
        copyOnlyRes.value().number != 13 || *intOpt != 9 || **ptrOpt != 5)
        return EXIT_FAILURE;

    // 不相关来源 + 移动会抛：前置声明 TU 与完整定义 TU 都必须直接原地构造（0 次移动、不丢值）。
    co2::optional<CrossTuThrowingMoveValue> optA;
    optA.emplace(1);
    CrossTuUnrelatedSource const srcA{51};
    assignUnrelatedWhenIncomplete(optA, srcA);
    if (not optA.has_value() || optA->value != 51 || throwingMovesCalled != 0)
        return EXIT_FAILURE;

    co2::optional<CrossTuThrowingMoveValue> optB;
    optB.emplace(2);
    CrossTuUnrelatedSource const srcB{52};
    assignUnrelatedWhenComplete(optB, srcB);
    if (not optB.has_value() || optB->value != 52 || throwingMovesCalled != 0)
        return EXIT_FAILURE;

    // 真实派生自别名：前置声明 TU 与完整定义 TU 都必须先构造替换值，不提前析构 ownedChild。
    auto childA = std::make_shared<CrossTuDerivedChild>(61);
    auto* const rawA = childA.get();
    co2::optional<CrossTuBaseOwner> ownerA{CrossTuBaseOwner{1, std::move(childA)}};
    assignDerivedWhenIncomplete(ownerA, *rawA);
    if (not ownerA.has_value() || ownerA->value != 61) return EXIT_FAILURE;

    auto childB = std::make_shared<CrossTuDerivedChild>(62);
    auto* const rawB = childB.get();
    co2::optional<CrossTuBaseOwner> ownerB{CrossTuBaseOwner{2, std::move(childB)}};
    assignDerivedWhenComplete(ownerB, *rawB);
    if (not ownerB.has_value() || ownerB->value != 62) return EXIT_FAILURE;

    if (failsWithIncompleteHookInOtherTu().value != 8) return EXIT_FAILURE;

    CrossTuIncompleteSyncOp syncOp{40};
    if (waitIncompleteSyncOp(syncOp) != 41) return EXIT_FAILURE;
    if (waitIncompleteConstSyncOp(syncOp) != 42) return EXIT_FAILURE;

    CrossTuIncompleteVoidSyncOp voidOp{};
    if (not waitIncompleteVoidSyncOp(voidOp) || voidOp.touched != 1)
        return EXIT_FAILURE;

#if CO2_CPLUSPLUS >= 201703L
    CrossTuIncompleteImmovableSyncOp immOp{50};
    if (waitIncompleteImmovableSyncOp(immOp) != 53) return EXIT_FAILURE;
#endif

    std::cout << "explicit instantiation and cross-TU tests passed\n";
    return 0;
}
