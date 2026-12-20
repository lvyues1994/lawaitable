#pragma once

#include <memory>
#include <string>

#include "co2/async_generator.hpp"
#include "co2/generator.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"

namespace explicit_inst_test {

struct InstantiatedCopyOnly {
    int number;
    explicit InstantiatedCopyOnly(int const n) noexcept : number{n} {}
    InstantiatedCopyOnly(InstantiatedCopyOnly const&) noexcept = default;
    InstantiatedCopyOnly(InstantiatedCopyOnly&&) = delete;
};

// 前置声明的来源类型：一个翻译单元只见前置声明，另一个翻译单元见完整定义，两处必须生成一致的
// optional::operator= 行为。
struct CrossTuUnrelatedSource;

struct CrossTuThrowingMoveValue {
    int value;
    explicit CrossTuThrowingMoveValue(int const v) noexcept : value{v} {}
    CrossTuThrowingMoveValue(CrossTuUnrelatedSource const& src) noexcept;
    CrossTuThrowingMoveValue(CrossTuThrowingMoveValue const&) = delete;
    CrossTuThrowingMoveValue(CrossTuThrowingMoveValue&& other) noexcept(false);
};

struct CrossTuDerivedChild;

struct CrossTuBaseOwner {
    int value;
    std::shared_ptr<void> ownedChild;
    explicit CrossTuBaseOwner(int const v, std::shared_ptr<void> c = {}) noexcept
        : value{v}, ownedChild{std::move(c)} {}
    CrossTuBaseOwner(CrossTuBaseOwner const&) noexcept = default;
    CrossTuBaseOwner(CrossTuDerivedChild const& child) noexcept;
};

void assignUnrelatedWhenIncomplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                   CrossTuUnrelatedSource const& src);
void assignUnrelatedWhenComplete(co2::optional<CrossTuThrowingMoveValue>& target,
                                 CrossTuUnrelatedSource const& src);

void assignDerivedWhenIncomplete(co2::optional<CrossTuBaseOwner>& owner,
                                 CrossTuDerivedChild const& child);
void assignDerivedWhenComplete(co2::optional<CrossTuBaseOwner>& owner,
                               CrossTuDerivedChild const& child);

// 跨翻译单元分配失败返回不完整来源引用 S&：协程所在 TU 仅见 S 的前置声明，另一 TU 定义 S。
struct CrossTuIncompleteFailureSource;

struct MovableFromIncompleteFailureReturn {
    int value{};
    explicit MovableFromIncompleteFailureReturn(int const v) noexcept : value{v} {}
    MovableFromIncompleteFailureReturn(CrossTuIncompleteFailureSource& src) noexcept;
    MovableFromIncompleteFailureReturn(MovableFromIncompleteFailureReturn&&) noexcept =
        default;
    MovableFromIncompleteFailureReturn(MovableFromIncompleteFailureReturn const&) =
        default;

    struct promise_type {
        static void* operator new(std::size_t) noexcept { return nullptr; }
        static void operator delete(void*) noexcept {}
        static CrossTuIncompleteFailureSource&
        get_return_object_on_allocation_failure() noexcept;
        MovableFromIncompleteFailureReturn get_return_object() noexcept {
            return MovableFromIncompleteFailureReturn{0};
        }
        co2::suspend_never initial_suspend() noexcept { return {}; }
        co2::suspend_never final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

MovableFromIncompleteFailureReturn failsWithIncompleteHookInOtherTu();

// P2-1：跨翻译单元对仅前置声明的不完整类型左值调用 syncWait（覆盖标量、void 与不可移动结果）。
struct CrossTuIncompleteSyncOp;

struct CrossTuIntSyncAwaiter {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    int await_resume() const noexcept { return value; }
};

CrossTuIntSyncAwaiter operator_co_await(CrossTuIncompleteSyncOp& op) noexcept;
CrossTuIntSyncAwaiter operator_co_await(CrossTuIncompleteSyncOp const& op) noexcept;

struct CrossTuIncompleteVoidSyncOp;

struct CrossTuVoidSyncAwaiter {
    int* touched;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept { ++(*touched); }
};

CrossTuVoidSyncAwaiter operator_co_await(CrossTuIncompleteVoidSyncOp& op) noexcept;

int waitIncompleteSyncOp(CrossTuIncompleteSyncOp& op);
int waitIncompleteConstSyncOp(CrossTuIncompleteSyncOp const& op);
bool waitIncompleteVoidSyncOp(CrossTuIncompleteVoidSyncOp& op);

#if CO2_CPLUSPLUS >= 201703L
struct CrossTuIncompleteImmovableSyncOp;

struct CrossTuImmovableSyncValue {
    int value;
    explicit CrossTuImmovableSyncValue(int const v) noexcept : value{v} {}
    CrossTuImmovableSyncValue(CrossTuImmovableSyncValue const&) = delete;
    CrossTuImmovableSyncValue(CrossTuImmovableSyncValue&&) = delete;
};

struct CrossTuImmovableSyncAwaiter {
    int value;
    bool await_ready() const noexcept { return true; }
    void await_suspend(co2::coroutine_handle<>) const noexcept {}
    CrossTuImmovableSyncValue await_resume() const noexcept {
        return CrossTuImmovableSyncValue{value};
    }
};

CrossTuImmovableSyncAwaiter
operator_co_await(CrossTuIncompleteImmovableSyncOp& op) noexcept;

int waitIncompleteImmovableSyncOp(CrossTuIncompleteImmovableSyncOp& op);
#endif

} // namespace explicit_inst_test

extern template struct co2::Result<int>;
extern template struct co2::Result<std::string>;
extern template struct co2::Result<std::unique_ptr<int>>;
extern template struct co2::Result<explicit_inst_test::InstantiatedCopyOnly>;
extern template struct co2::optional<int>;
extern template struct co2::optional<std::string>;
extern template struct co2::optional<std::unique_ptr<int>>;
extern template struct co2::Task<int>;
extern template struct co2::Generator<int>;
extern template struct co2::Generator<int (&)[3], int*>;
extern template struct co2::Generator<explicit_inst_test::CrossTuUnrelatedSource&,
                                      explicit_inst_test::CrossTuUnrelatedSource*>;
extern template struct co2::AsyncGenerator<int>;
