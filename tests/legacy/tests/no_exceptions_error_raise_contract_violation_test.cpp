#include <atomic>
#include <cstdlib>
#include <cstring>
#include <system_error>

#include "co2/config.hpp"
#include "co2/error.hpp"

#if CO2_HAS_EXCEPTIONS
#error "this test is for builds with exceptions disabled (CO2_TEST_NO_EXCEPTIONS)"
#endif

namespace {

std::atomic<bool> atExpectedFailurePoint{};

// 预期的违规由 Error::raise() 自己报告（error.hpp），诊断是它那条通用的。
void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected =
        atExpectedFailurePoint.load(std::memory_order_acquire) &&
        std::strstr(violation.file, "error.hpp") != nullptr &&
        std::strstr(violation.condition, "co2::Error::raise() called") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

} // namespace

// 使用者自己调用 Error::raise()：禁用异常的构建里没有异常可抛，是契约违规。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    co2::Error const error{std::make_error_code(std::errc::timed_out)};

    atExpectedFailurePoint.store(true, std::memory_order_release);
    error.raise();
}
