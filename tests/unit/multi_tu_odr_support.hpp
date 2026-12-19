#pragma once

#include <system_error>

#include <awaitable.hpp>

namespace aw_multi_tu_test {

struct snapshot {
    void const* use_awaitable_addr;
    void const* detached_addr;
    void const* use_future_addr;
    void const* coro_executor_addr;
    void const* coro_cancel_state_addr;
    void const* nullopt_addr;
    void const* nostopstate_addr;
    void const* inline_use_awaitable_addr;
    std::error_category const* aw_cat_addr;
    std::error_category const* ch_cat_addr;
    std::error_code aborted_ec;
    std::error_code closed_ec;
};

template <class Tag> AW_DETAIL_NOINLINE void const* tag_addr_via_template(Tag const& t) noexcept {
    return &t;
}

AW_DETAIL_NOINLINE inline void const* inline_use_awaitable_address() noexcept {
    return tag_addr_via_template(aw::use_awaitable);
}

snapshot other_tu_snapshot();
int other_tu_run_all();

} // namespace aw_multi_tu_test
