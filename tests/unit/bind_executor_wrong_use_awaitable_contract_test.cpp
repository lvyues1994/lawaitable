// §7.3 / F-06：用 bind_executor 将 use_awaitable 改绑到另一个执行上下文实例属于契约违规（退出码 86）。
#include <cstdlib>

#include "awaitable/associated.hpp"
#include "awaitable/awaitable.hpp"
#include "awaitable/core/contract.hpp"
#include "awaitable/sync_wait.hpp"
#include "awaitable/use_awaitable.hpp"
#include "test_ops.hpp"

namespace {

using ex_t = aw::manual_executor::executor_type;

auto rebind_to_other(ex_t io_ex, ex_t wrong_ex) CO2_BEG((aw::awaitable<int, ex_t>), (io_ex, wrong_ex), int v{};) {
    CO2_AWAIT_SET(v, aw_test::async_value(io_ex, 1, aw::bind_executor(wrong_ex, aw::use_awaitable)));
    CO2_RETURN(v);
}
CO2_END

} // namespace

int main() {
    co2::setContractViolationHandler([](co2::ContractViolation const&) { std::_Exit(86); });
    aw::manual_executor ctx1;
    aw::manual_executor ctx2;
    static_cast<void>(aw::sync_wait(ctx1, rebind_to_other(ctx1.get_executor(), ctx2.get_executor())));
    return 0;
}
