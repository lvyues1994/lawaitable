#include <atomic>
#include <cstdlib>
#include <cstring>

#include "co2/as_result.hpp"
#include "co2/callback.hpp"
#include "co2/coroutine.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};
bool firstRun = true;

void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "callback.hpp") != nullptr &&
                          std::strstr(violation.condition, "Started") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

co2::CallbackAwaitable<int> makeStoppedOnceCallback() {
    return co2::fromCallback<int>([](co2::Continuation<int> done) {
        if (not firstRun) std::_Exit(88); // 第二次等待不得进入 initiate
        firstRun = false;
        done.setStopped();
    });
}

auto awaitsCallbackTwice()
    CO2_BEG(co2::Task<void>, (),
            co2::CallbackAwaitable<int> callback{makeStoppedOnceCallback()};
            co2::optional<co2::Result<int>> first;
            co2::optional<co2::Result<int>> second;) {
    CO2_AWAIT_SET(first, co2::asResult(callback));
    if (not first.has_value() || not first->isStopped()) std::_Exit(89);
    atExpectedFailurePoint.store(true, std::memory_order_release);
    CO2_AWAIT_SET(second, co2::asResult(callback));
}
CO2_END

} // namespace

// CallbackAwaitable 是一次性操作状态：首次等待完成后，再次等待同一对象是契约违规，在进入
// initiate 之前就被拦截。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    static_cast<void>(co2::syncWait(awaitsCallbackTwice()));
    return EXIT_FAILURE;
}
