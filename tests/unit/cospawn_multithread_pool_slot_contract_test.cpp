// §6.2 第 7 条 / C4 第 3 条：多线程 thread_pool 上带连接取消 slot 的 co_spawn 须绑定 strand（退出码 86）。
#include <cstdlib>
#include <exception>

#include "awaitable/associated.hpp"
#include "awaitable/cancel/cancellation_signal.hpp"
#include "awaitable/co_spawn.hpp"

namespace {

using pool_ex = aw::thread_pool::executor_type;

auto noop_coro() CO2_BEG((aw::awaitable<void, pool_ex>), ()) {
    CO2_RETURN();
}
CO2_END

} // namespace

int main() {
    co2::setContractViolationHandler([](co2::ContractViolation const&) { std::_Exit(86); });
    aw::thread_pool pool{2U};
    aw::cancellation_signal sig;
    aw::co_spawn(pool, noop_coro(),
                 aw::bind_cancellation_slot(sig.slot(), [](std::exception_ptr) {}));
    return 0;
}
