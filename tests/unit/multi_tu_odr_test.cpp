#include "multi_tu_odr_support.hpp"

#include <tuple>
#include <utility>

#include "check.hpp"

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

int main_tu_run_all() {
    using namespace aw::awaitable_operators;
    aw::manual_executor ctx;
    auto both = leaf_val(1) && leaf_val(2);
    auto tup = aw::sync_wait(ctx, std::move(both));

    auto either = leaf_val(3) || leaf_val(4);
    auto var = aw::sync_wait(ctx, std::move(either));

    aw::sync_wait(ctx, leaf_void() && leaf_void());
    int const v = var.index() == 0U ? aw::get<0>(var) : aw::get<1>(var);
    return std::get<0>(tup) + std::get<1>(tup) + v;
}

} // namespace

int main() {
    aw_multi_tu_test::snapshot const other = aw_multi_tu_test::other_tu_snapshot();

    // Error categories and error_code equality across TUs (C++14/17/20)
    AW_CHECK(other.aw_cat_addr == &aw::error::category());
    AW_CHECK(other.ch_cat_addr == &aw::channel_category());
    AW_CHECK(other.aborted_ec == aw::error::make_error_code(aw::error::operation_aborted));
    AW_CHECK(other.closed_ec == aw::make_error_code(aw::channel_errc::channel_closed));

    // Single program-wide tag addresses across ALL TUs in C++14, C++17, AND C++20!
    AW_CHECK(other.use_awaitable_addr == &aw::use_awaitable);
    AW_CHECK(other.detached_addr == &aw::detached);
    AW_CHECK(other.use_future_addr == &aw::use_future);
    AW_CHECK(other.coro_executor_addr == &aw::this_coro::executor);
    AW_CHECK(other.coro_cancel_state_addr == &aw::this_coro::cancellation_state);
    AW_CHECK(other.nullopt_addr == &aw::nullopt);
    AW_CHECK(other.nostopstate_addr == &aw::nostopstate);
    AW_CHECK(other.inline_use_awaitable_addr == aw_multi_tu_test::inline_use_awaitable_address());
    AW_CHECK(other.inline_use_awaitable_addr == &aw::use_awaitable);

    AW_CHECK(main_tu_run_all() == 6);
    AW_CHECK(aw_multi_tu_test::other_tu_run_all() == 42);
    return 0;
}
