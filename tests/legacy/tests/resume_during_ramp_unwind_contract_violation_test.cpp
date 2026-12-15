#include <atomic>
#include <cstdlib>

#include "co2/coroutine.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};

void contractViolationHandler(co2::ContractViolation const&) {
    std::_Exit(atExpectedFailurePoint.load(std::memory_order_acquire) ? 86 : 87);
}

struct ResumeOnUnwindTask {
    struct promise_type;
    using Handle = co2::coroutine_handle<promise_type>;

    Handle handle{};

    explicit ResumeOnUnwindTask(Handle const h) noexcept : handle{h} {}
    ResumeOnUnwindTask(ResumeOnUnwindTask&& other) noexcept : handle{other.handle} {
        other.handle = nullptr;
    }
    ResumeOnUnwindTask(ResumeOnUnwindTask const&) = delete;

    ~ResumeOnUnwindTask() {
        if (handle) {
            atExpectedFailurePoint.store(true, std::memory_order_release);
            handle.resume();
        }
    }

    struct promise_type {
        ResumeOnUnwindTask get_return_object() noexcept {
            return ResumeOnUnwindTask{Handle::from_promise(*this)};
        }
        co2::suspend_always initial_suspend() { throw 1; }
        co2::suspend_always final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept {}
    };
};

auto triggersUnwindResume() CO2_BEG(ResumeOnUnwindTask, ()) { CO2_RETURN(); }
CO2_END

} // namespace

// initial_suspend 抛异常退栈期间，返回对象析构只允许调用 destroy()；
// 若误调 resume()，由 failResumeDuringRampUnwind 契约检查拦截。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    try {
        static_cast<void>(triggersUnwindResume());
    } catch (...) {
    }
    return EXIT_FAILURE;
}
