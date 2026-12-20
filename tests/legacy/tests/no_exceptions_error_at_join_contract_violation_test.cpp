#include <atomic>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "co2/config.hpp"
#include "co2/coroutine.hpp"
#include "co2/just.hpp"
#include "co2/manual_executor.hpp"
#include "co2/spawn.hpp"
#include "co2/task.hpp"

#if CO2_HAS_EXCEPTIONS
#error "this test is for builds with exceptions disabled (CO2_TEST_NO_EXCEPTIONS)"
#endif

namespace {

std::atomic<bool> atExpectedFailurePoint{};

// 预期的违规由根取结果的地方报告（task.hpp 的 takeRootResult），与 syncWait 是同一处。
void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "task.hpp") != nullptr &&
                          std::strstr(violation.condition, "reached a root") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

auto fails() CO2_BEG(co2::Task<int>, ()) {
    CO2_AWAIT(co2::just_error(std::make_error_code(std::errc::timed_out)));
    CO2_RETURN(0);
}
CO2_END

} // namespace

// JoinHandle::join() 也是根：禁用异常的构建里错误到了这里是契约违规。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    co2::ManualExecutor executor;
    auto handle = co2::spawn(executor, fails());
    if (executor.run() != 1U) return EXIT_FAILURE;

    atExpectedFailurePoint.store(true, std::memory_order_release);
    static_cast<void>(handle.join());
    return EXIT_FAILURE;
}
