// §6.2 第 7 条 / §6.3：在多线程 thread_pool（未绑定 strand）上使用 || / && 违反取消串行契约（退出码 86）。
#include <cstdlib>

#include "awaitable/operators.hpp"
#include "awaitable/sync_wait.hpp"
#include "awaitable/variant.hpp"

namespace {

using namespace aw::awaitable_operators;
using pool_ex = aw::thread_pool::executor_type;

auto leaf(int v) CO2_BEG((aw::awaitable<int, pool_ex>), (v)) {
    CO2_RETURN(v);
}
CO2_END

auto unserialized_or() CO2_BEG((aw::awaitable<int, pool_ex>), (), aw::variant<int, int> r{};) {
    CO2_AWAIT_SET(r, leaf(1) || leaf(2));
    CO2_RETURN(r.index() == 0U ? aw::get<0>(r) : aw::get<1>(r));
}
CO2_END

} // namespace

int main() {
    co2::setContractViolationHandler([](co2::ContractViolation const&) { std::_Exit(86); });
    aw::thread_pool pool{2U};
    static_cast<void>(aw::sync_wait(pool.get_executor(), unserialized_or()));
    return 0;
}
