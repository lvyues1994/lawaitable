#include "multi_tu_odr_support.hpp"

#include <tuple>
#include <utility>

namespace {

using ex_t = aw::manual_executor::executor_type;

auto leaf_val(int x) CO2_BEG((aw::awaitable<int, ex_t>), (x)) {
    CO2_RETURN(x);
}
CO2_END

auto leaf_void() CO2_BEG((aw::awaitable<void, ex_t>), ()) {
    CO2_RETURN();
}
CO2_END

} // namespace

namespace aw_multi_tu_test {

snapshot other_tu_snapshot() {
    return snapshot{
        &aw::use_awaitable,
        &aw::detached,
        &aw::use_future,
        &aw::this_coro::executor,
        &aw::this_coro::cancellation_state,
        &aw::nullopt,
        &aw::nostopstate,
        inline_use_awaitable_address(),
        &aw::error::category(),
        &aw::channel_category(),
        aw::error::make_error_code(aw::error::operation_aborted),
        aw::make_error_code(aw::channel_errc::channel_closed),
    };
}

int other_tu_run_all() {
    using namespace aw::awaitable_operators;
    aw::manual_executor ctx;
    aw::channel<int, ex_t> ch{ctx, 2U};
    static_cast<void>(ch.try_send(7));
    auto got = ch.try_receive();

    auto both = leaf_val(10) && leaf_val(20);
    auto tup = aw::sync_wait(ctx, std::move(both));

    auto either = leaf_val(5) || leaf_val(6);
    auto var = aw::sync_wait(ctx, std::move(either));

    aw::sync_wait(ctx, leaf_void() && leaf_void());
    int const v = var.index() == 0U ? aw::get<0>(var) : aw::get<1>(var);
    return std::get<0>(tup) + std::get<1>(tup) + v + (got ? *got : 0);
}

} // namespace aw_multi_tu_test
