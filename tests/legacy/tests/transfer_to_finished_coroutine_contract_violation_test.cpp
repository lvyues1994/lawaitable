#include <atomic>
#include <cstdlib>
#include <cstring>

#include "co2/coroutine.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

// 预期的违规由 resume() 的转移循环报告（coroutine_handle.hpp），而且是循环里那一条
// 检查，不是入口处的。
void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "coroutine_handle.hpp") != nullptr &&
                          std::strstr(violation.condition, "current->state") != nullptr;
    std::_Exit(expected ? 86 : 87);
}

// final_suspend 的 await_suspend 把自己的句柄交回去：对称转移到一个已经停在 final
// suspend point 的协程。标准里这是未定义行为；co2 原来对它调用 step()，在已经销毁局部
// 的帧上重入状态机（实测是死循环）。
struct Returned {
    struct promise_type {
        Returned get_return_object() {
            return Returned{co2::coroutine_handle<promise_type>::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() noexcept { return {}; }

        struct TransferToSelf {
            bool await_ready() const noexcept { return false; }
            co2::coroutine_handle<>
            await_suspend(co2::coroutine_handle<promise_type> const self) const noexcept {
                atExpectedFailurePoint.store(true, std::memory_order_release);
                return self;
            }
            void await_resume() const noexcept {}
        };
        TransferToSelf final_suspend() noexcept { return {}; }

        void return_void() noexcept {}
#if CO2_HAS_EXCEPTIONS
        void unhandled_exception() noexcept { std::abort(); }
#endif
    };

    co2::coroutine_handle<promise_type> handle;
};

auto finishes() CO2_BEG(Returned, ()) { CO2_RETURN(); }
CO2_END

} // namespace

int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    auto returned = finishes();
    returned.handle.resume();
    return EXIT_FAILURE;
}
