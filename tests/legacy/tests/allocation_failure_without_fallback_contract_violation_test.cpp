#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>

#include "co2/coroutine.hpp"
#include "co2/sync_wait.hpp"
#include "co2/task.hpp"

namespace {

std::atomic<bool> atExpectedFailurePoint{};
std::atomic<bool> failAllocation{};

// 预期的违规由 startCoroutineWith 报告（frame.hpp），诊断说的是分配。
void contractViolationHandler(co2::ContractViolation const& violation) {
    auto const expected = atExpectedFailurePoint.load(std::memory_order_acquire) &&
                          std::strstr(violation.file, "frame.hpp") != nullptr &&
                          std::strstr(violation.condition, "allocation returned null") !=
                              nullptr;
    std::_Exit(expected ? 86 : 87);
}

// 以返回空报告失败、从不抛出的 allocator（禁用异常的工程里常见，EASTL 之类）。
template <class Value> struct NullOnFailureAllocator {
    using value_type = Value;
    NullOnFailureAllocator() noexcept = default;
    template <class U> NullOnFailureAllocator(NullOnFailureAllocator<U> const&) noexcept {}
    Value* allocate(std::size_t const count) noexcept {
        if (failAllocation.load(std::memory_order_relaxed)) return nullptr;
        return static_cast<Value*>(std::malloc(count * sizeof(Value)));
    }
    void deallocate(Value* const pointer, std::size_t) noexcept { std::free(pointer); }
    template <class U> struct rebind { using other = NullOnFailureAllocator<U>; };
    friend bool operator==(NullOnFailureAllocator, NullOnFailureAllocator) noexcept {
        return true;
    }
    friend bool operator!=(NullOnFailureAllocator, NullOnFailureAllocator) noexcept {
        return false;
    }
};

auto answer(NullOnFailureAllocator<unsigned char> allocator)
    CO2_BEG_WITH_ALLOCATOR(co2::Task<int>, allocator, ()) {
    CO2_RETURN(42);
}
CO2_END

} // namespace

// co2::Task 没有 get_return_object_on_allocation_failure：allocator 返回空时无从交出
// 失败，报告契约违规，而不是在空指针上构造帧（原来是 SEGV）。两种构建都是如此。
int main() {
    co2::setContractViolationHandler(&contractViolationHandler);
    if (co2::syncWait(answer(NullOnFailureAllocator<unsigned char>{})) != 42)
        return EXIT_FAILURE;

    failAllocation.store(true, std::memory_order_relaxed);
    atExpectedFailurePoint.store(true, std::memory_order_release);
    static_cast<void>(answer(NullOnFailureAllocator<unsigned char>{}));
    return EXIT_FAILURE;
}
