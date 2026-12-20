#include <atomic>
#include <cstdlib>

#include "co2/coroutine.hpp"
#include "co2/manual_executor.hpp"
#include "co2/spawn.hpp"
#include "co2/task.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

void contractViolationHandler(co2::ContractViolation const&) {
    std::_Exit(atExpectedFailurePoint.load(std::memory_order_acquire) ? 86 : 87);
}

auto answer() CO2_BEG(co2::Task<int>, ()) { CO2_RETURN(1); }
CO2_END

} // namespace

// spawn 的任务已经完成（ready == true）后，第一个 awaiter 已在 await_suspend 中认领结果但尚未
// 执行 await_resume 取走时，第二个 awaiter 再次尝试等待必须由 activeConsumer 当场拦截。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, answer());
    if (executor.run() != 1U) return EXIT_FAILURE;

    auto first = handle.operator_co_await();
    if (first.await_suspend(co2::noop_coroutine())) return EXIT_FAILURE;

    auto second = handle.operator_co_await();
    atExpectedFailurePoint.store(true, std::memory_order_release);
    static_cast<void>(second.await_suspend(co2::noop_coroutine()));
    return EXIT_FAILURE;
}
