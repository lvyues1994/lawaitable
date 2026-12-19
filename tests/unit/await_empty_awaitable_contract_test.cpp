// §4.1 / §11：等待默认构造或已被移动掏空的 awaitable 违反非空前置条件（退出码 86）。
#include <cstdlib>
#include <utility>

#include "awaitable/awaitable.hpp"
#include "awaitable/core/contract.hpp"
#include "awaitable/sync_wait.hpp"

namespace {

using ex_t = aw::manual_executor::executor_type;

auto await_empty() CO2_BEG((aw::awaitable<int, ex_t>), (), aw::awaitable<int, ex_t> empty{}; int r{};) {
    CO2_AWAIT_SET(r, std::move(empty));
    CO2_RETURN(r);
}
CO2_END

} // namespace

int main() {
    co2::setContractViolationHandler([](co2::ContractViolation const&) { std::_Exit(86); });
    aw::manual_executor ctx;
    static_cast<void>(aw::sync_wait(ctx, await_empty()));
    return 0;
}
