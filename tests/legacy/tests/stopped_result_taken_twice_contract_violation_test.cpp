#include <atomic>
#include <cstdlib>
#include <cstring>

#include "co2/coroutine.hpp"
#include "co2/just.hpp"
#include "co2/manual_executor.hpp"
#include "co2/spawn.hpp"
#include "co2/task.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

// 预期的违规由 Task 报告（task.hpp），诊断写明结果已被取走。
void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "task.hpp") != nullptr &&
                          std::strstr(violation.condition, "already taken") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

auto stops() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::just_stopped());
    CO2_RETURN(0);
}
CO2_END

} // namespace

// "已停止"与值、错误一样只可取走一次。第一次 join() 得到空的 optional；第二次 join()
// 原来又得到一个空的 optional，现在是契约违规。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, stops());
    if (executor.run() != 1U) return EXIT_FAILURE;
    if (handle.join().has_value()) return EXIT_FAILURE;

    atExpectedFailurePoint.store(true, std::memory_order_release);
    static_cast<void>(handle.join());
    return EXIT_FAILURE;
}
