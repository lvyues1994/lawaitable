#include <atomic>
#include <cstdlib>
#include <cstring>

#include "co2/callback.hpp"
#include "co2/coroutine.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "callback.hpp") != nullptr &&
                          std::strstr(violation.condition, "initiate") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

void validInitiate(co2::Continuation<int> done) { done(7); }

auto runsValidCallback() CO2_BEG(co2::Task<int>, (), int value{};) {
    CO2_AWAIT_SET(value, co2::fromCallback<int>(&validInitiate));
    CO2_RETURN(value);
}
CO2_END

} // namespace

// 空的函数指针或空包装器传给 fromCallback 时，在构造 CallbackAwaitable 当场报告契约违规。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    if (co2::syncWait(runsValidCallback()) != 7) return EXIT_FAILURE;

    void (*emptyInitiate)(co2::Continuation<int>) = nullptr;
    atExpectedFailurePoint.store(true, std::memory_order_release);
    auto invalid = co2::fromCallback<int>(emptyInitiate);
    static_cast<void>(invalid);
    return EXIT_FAILURE;
}
