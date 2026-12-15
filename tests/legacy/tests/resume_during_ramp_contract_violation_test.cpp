#include <atomic>
#include <cstdlib>

#include "co2/coroutine.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

void contractViolationHandler(co2::ContractViolation const&) {
    std::_Exit(atExpectedFailurePoint.load(std::memory_order_acquire) ? 86 : 87);
}

struct PrematureResumeTask {
    struct promise_type {
        PrematureResumeTask get_return_object() {
            atExpectedFailurePoint.store(true, std::memory_order_release);
            co2::coroutine_handle<promise_type>::from_promise(*this).resume();
            return PrematureResumeTask{};
        }
        co2::suspend_always initial_suspend() const noexcept { return {}; }
        co2::suspend_always final_suspend() const noexcept { return {}; }
        void return_void() const noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() const noexcept {}
#endif
    };
};

auto premature() CO2_BEG(PrematureResumeTask, ()) { CO2_RETURN(); }
CO2_END

} // namespace

// ramp 阶段（get_return_object / initial_suspend / await_ready）协程尚未挂起，
// 调用 resume() 属于恢复运行中的协程，由契约检查拦截。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    static_cast<void>(premature());
    return EXIT_FAILURE;
}
