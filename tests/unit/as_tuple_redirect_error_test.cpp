#include <exception>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <tuple>

#include "awaitable/as_tuple.hpp"
#include "awaitable/awaitable.hpp"
#include "awaitable/co_spawn.hpp"
#include "awaitable/detached.hpp"
#include "awaitable/redirect_error.hpp"
#include "awaitable/use_awaitable.hpp"
#include "awaitable/use_future.hpp"
#include "check.hpp"
#include "test_cancellable_ops.hpp"
#include "test_ops.hpp"

namespace {

using ex_t = aw::manual_executor::executor_type;
template <class T> using task = aw::awaitable<T, ex_t>;

auto tuple_of_error(ex_t ex) CO2_BEG(task<bool>, (ex), std::tuple<std::error_code, int> r{};) {
    CO2_AWAIT_SET(r, aw_test::async_error(ex, std::make_error_code(std::errc::timed_out),
                                          aw::as_tuple(aw::use_awaitable)));
    CO2_RETURN(std::get<0>(r) == std::make_error_code(std::errc::timed_out) && std::get<1>(r) == 0);
}
CO2_END

auto redirected(ex_t ex) CO2_BEG(task<bool>, (ex), std::error_code ec{}; int a{}; int b{};) {
    CO2_AWAIT_SET(a, aw_test::async_error(ex, std::make_error_code(std::errc::timed_out),
                                          aw::redirect_error(aw::use_awaitable, ec)));
    if (ec != std::make_error_code(std::errc::timed_out) || a != 0) CO2_RETURN(false);
    CO2_AWAIT_SET(b, aw_test::async_value(ex, 9, aw::redirect_error(aw::use_awaitable, ec)));
    CO2_RETURN(!ec && b == 9);
}
CO2_END

auto child(int v) CO2_BEG(task<int>, (v)) {
    if (v < 0) throw std::runtime_error{"negative"};
    CO2_RETURN(v);
}
CO2_END

// §7.4：拿到子协程的异常而不传播。
auto catches_child(ex_t ex)
    CO2_BEG(task<std::string>, (ex), std::tuple<std::exception_ptr, int> r{}; std::exception_ptr e{};
            int v{};) {
    CO2_AWAIT_SET(r, aw::co_spawn(ex, child(-1), aw::as_tuple(aw::use_awaitable)));
    CO2_AWAIT_SET(v, aw::co_spawn(ex, child(-2), aw::redirect_error(aw::use_awaitable, e)));
    std::string out;
    try {
        std::rethrow_exception(std::get<0>(r));
    } catch (std::runtime_error const& error) {
        out += error.what();
    }
    try {
        std::rethrow_exception(e);
    } catch (std::runtime_error const& error) {
        out += error.what();
    }
    CO2_RETURN(out + std::to_string(v));
}
CO2_END

template <class T, class Awaitable> T run_to_value(aw::manual_executor& ctx, Awaitable a) {
    std::future<T> f = aw::co_spawn(ctx, std::move(a), aw::use_future);
    ctx.run();
    return f.get();
}

void asTupleKeepsTheErrorCode() {
    aw::manual_executor ctx;
    AW_CHECK(run_to_value<bool>(ctx, tuple_of_error(ctx.get_executor())));
}

void redirectErrorWritesTheTarget() {
    aw::manual_executor ctx;
    AW_CHECK(run_to_value<bool>(ctx, redirected(ctx.get_executor())));
}

void childExceptionsCanBeCaptured() {
    aw::manual_executor ctx;
    AW_CHECK(run_to_value<std::string>(ctx, catches_child(ctx.get_executor())) == "negativenegative0");
}

void asTupleWithCallbackAndFuture() {
    aw::manual_executor ctx;
    auto ex = ctx.get_executor();
    std::tuple<std::error_code, int> got{};
    aw_test::async_value(ex, 3, aw::as_tuple([&](std::tuple<std::error_code, int> t) { got = t; }));
    std::future<std::tuple<std::error_code, int>> f = aw_test::async_value(ex, 4, aw::as_tuple(aw::use_future));
    ctx.run();
    AW_CHECK(!std::get<0>(got) && std::get<1>(got) == 3);
    AW_CHECK(std::get<1>(f.get()) == 4);
}

void wrappersForwardAssociations() {
    aw::manual_executor io;
    aw::manual_executor target;
    bool on_target = false;
    auto bound = aw::bind_executor(target.get_executor(), [&](std::tuple<std::error_code, int>) {
        on_target = target.get_executor().running_in_this_thread();
    });
    aw_test::async_value(io.get_executor(), 1, aw::as_tuple(bound));
    io.run();
    AW_CHECK(!on_target && target.pending() == 1U);
    target.run();
    AW_CHECK(on_target);

    aw::cancellation_signal signal;
    auto slot_bound = aw::bind_cancellation_slot(signal.slot(), [](int) {});
    using inner = decltype(slot_bound);
    aw::detail::redirect_error_handler<inner, std::error_code, void(int)> redirect{slot_bound, nullptr};
    aw::detail::as_tuple_handler<decltype(redirect), void(std::error_code, int)> wrapped{redirect};
    AW_CHECK(aw::get_associated_cancellation_slot(wrapped) == signal.slot());
}

// F-09 / B1-EXTRA-02 回归：const 左值与可复用左值外层 token 不掏空内层 handler，constexpr as_tuple 可直接等待。
constexpr auto use_nothrow_awaitable = aw::as_tuple(aw::use_awaitable);

auto await_const_nothrow(ex_t ex) CO2_BEG(task<int>, (ex), std::tuple<std::error_code, int> r{};) {
    CO2_AWAIT_SET(r, aw_test::async_value(ex, 17, use_nothrow_awaitable));
    CO2_RETURN(std::get<1>(r));
}
CO2_END

struct stateful_copyable_cb {
    std::shared_ptr<int> alive;
    int* total;
    stateful_copyable_cb(std::shared_ptr<int> p, int* t) : alive{std::move(p)}, total{t} {}
    stateful_copyable_cb(stateful_copyable_cb const&) = default;
    stateful_copyable_cb(stateful_copyable_cb&& o) noexcept : alive{std::move(o.alive)}, total{o.total} {}
    void operator()(std::tuple<std::error_code, int> r) const {
        AW_CHECK(alive != nullptr);
        *total += *alive + std::get<1>(r);
    }
};

struct stateful_redirect_cb {
    std::shared_ptr<int> alive;
    int* total;
    stateful_redirect_cb(std::shared_ptr<int> p, int* t) : alive{std::move(p)}, total{t} {}
    stateful_redirect_cb(stateful_redirect_cb const&) = default;
    stateful_redirect_cb(stateful_redirect_cb&& o) noexcept : alive{std::move(o.alive)}, total{o.total} {}
    void operator()(int v) const {
        AW_CHECK(alive != nullptr);
        *total += *alive + v;
    }
};

void lvalueAndConstTokensPreserveInnerHandler() {
    aw::manual_executor ctx;
    auto ex = ctx.get_executor();

    // 1. constexpr / const 左值 as_tuple(use_awaitable)
    AW_CHECK(run_to_value<int>(ctx, await_const_nothrow(ex)) == 17);

    // 2. 具名左值 as_tuple 连续使用两次，内层 shared_ptr 不被移空
    int sum = 0;
    auto tuple_tok = aw::as_tuple(stateful_copyable_cb{std::make_shared<int>(10), &sum});
    aw_test::async_value(ex, 1, tuple_tok);
    aw_test::async_value(ex, 2, tuple_tok);
    auto const& const_tuple_tok = tuple_tok;
    aw_test::async_value(ex, 3, const_tuple_tok);
    ctx.run();
    AW_CHECK(sum == 36);

    // 3. 具名左值与 const 左值 redirect_error 连续使用
    std::error_code ec;
    int rsum = 0;
    auto redir_tok = aw::redirect_error(stateful_redirect_cb{std::make_shared<int>(5), &rsum}, ec);
    aw_test::async_value(ex, 4, redir_tok);
    auto const& const_redir_tok = redir_tok;
    aw_test::async_value(ex, 6, const_redir_tok);
    ctx.run();
    AW_CHECK(!ec && rsum == 20);
}

// F-06 回归：bind_executor / bind_cancellation_slot 作为外层适配器与任意完成 token 组合。
auto cancellable_wait(aw_test::manual_event<ex_t>* ev) CO2_BEG(task<void>, (ev)) {
    CO2_AWAIT(ev->async_wait(aw::use_awaitable));
    CO2_RETURN();
}
CO2_END

auto await_with_same_bound_executor(ex_t ex) CO2_BEG(task<int>, (ex), int v{};) {
    CO2_AWAIT_SET(v, aw_test::async_value(ex, 33, aw::bind_executor(ex, aw::use_awaitable)));
    CO2_RETURN(v);
}
CO2_END

// Red #2 回归：在协程内用 bind_cancellation_slot(custom_slot, use_awaitable) 完成操作后自动清槽。
auto await_with_custom_slot(aw_test::manual_event<ex_t>* ev, aw::cancellation_slot slot)
    CO2_BEG(task<void>, (ev, slot)) {
    CO2_AWAIT(ev->async_wait(aw::bind_cancellation_slot(slot, aw::use_awaitable)));
    CO2_RETURN();
}
CO2_END

// Red #2b 回归：即使包裹了 as_tuple / bind_cancellation_slot，initiation 抛出仍能经协程错误通道传播。
struct wrapped_throw_init {
    template <class H> void operator()(H&&) const { throw std::runtime_error{"wrapped init failed"}; }
};
template <class Token> auto async_wrapped_throw(Token&& tok) {
    return aw::async_initiate<Token, void(std::error_code, int)>(wrapped_throw_init{}, tok);
}
auto await_wrapped_throw(aw::cancellation_slot slot)
    CO2_BEG(task<int>, (slot), std::tuple<std::error_code, int> r{};) {
    CO2_AWAIT_SET(r, async_wrapped_throw(aw::bind_cancellation_slot(slot, aw::as_tuple(aw::use_awaitable))));
    CO2_RETURN(std::get<1>(r));
}
CO2_END

// 操作在 slot 上装好处理器后于接管前抛出：自定义 slot 不得残留处理器。
struct install_then_throw_init {
    template <class H> void operator()(H&& h) const {
        aw::cancellation_slot slot = aw::get_associated_cancellation_slot(h);
        if (slot.is_connected()) slot.template emplace<aw_test::noop_cancel_handler>();
        throw std::runtime_error{"install then throw"};
    }
};
template <class Token> auto async_install_then_throw(Token&& tok) {
    return aw::async_initiate<Token, void(std::error_code)>(install_then_throw_init{}, tok);
}
auto await_install_then_throw(aw::cancellation_slot slot) CO2_BEG(task<void>, (slot)) {
    CO2_AWAIT(async_install_then_throw(aw::bind_cancellation_slot(slot, aw::use_awaitable)));
    CO2_RETURN();
}
CO2_END

void bindersComposeInAnyOrder() {
    // 1. bind_executor(ex2, use_future)
    {
        aw::manual_executor io;
        aw::manual_executor other;
        std::future<int> f = aw_test::async_value(
            io.get_executor(), 88, aw::bind_executor(other.get_executor(), aw::use_future));
        io.run();
        AW_CHECK(other.pending() == 1U);
        other.run();
        AW_CHECK(f.get() == 88);
    }

    // 2. bind_cancellation_slot(slot, as_tuple(callback)) 与反向嵌套
    {
        aw::manual_executor ctx;
        aw_test::manual_event<ex_t> ev{ctx.get_executor()};
        aw::cancellation_signal sig;
        bool got_aborted = false;
        ev.async_wait(aw::bind_cancellation_slot(
            sig.slot(), aw::as_tuple([&](std::tuple<std::error_code> t) {
                got_aborted = std::get<0>(t) == aw::error::operation_aborted;
            })));
        sig.emit(aw::cancellation_type::terminal);
        ctx.run();
        AW_CHECK(got_aborted);
    }

    // 3. bind_cancellation_slot(slot, detached) 取消正在运行的 co_spawn
    {
        aw::manual_executor ctx;
        aw_test::manual_event<ex_t> ev{ctx.get_executor()};
        aw::cancellation_signal sig;
        aw::co_spawn(ctx, cancellable_wait(&ev), aw::bind_cancellation_slot(sig.slot(), aw::detached));
        ctx.run();
        AW_CHECK(ev.waiting());
        sig.emit(aw::cancellation_type::terminal);
        bool aborted_rethrown = false;
        try {
            ctx.run();
        } catch (std::system_error const& e) {
            aborted_rethrown = e.code() == aw::error::operation_aborted;
        }
        AW_CHECK(aborted_rethrown);
    }

    // 4. bind_executor(same_ex, use_awaitable) 在协程内合法通过
    {
        aw::manual_executor ctx;
        AW_CHECK(run_to_value<int>(ctx, await_with_same_bound_executor(ctx.get_executor())) == 33);
    }

    // 5. bind_cancellation_slot(custom_slot, use_awaitable) 正常完成后自动清掉 custom_slot，晚到 emit 无害
    {
        aw::cancellation_signal custom_sig;
        {
            aw::manual_executor ctx;
            aw_test::manual_event<ex_t> ev{ctx.get_executor()};
            std::future<void> f =
                aw::co_spawn(ctx, await_with_custom_slot(&ev, custom_sig.slot()), aw::use_future);
            ctx.run();
            AW_CHECK(ev.waiting() && custom_sig.slot().has_handler());
            ev.set();
            ctx.run();
            f.get();
            AW_CHECK(!custom_sig.slot().has_handler());
        }
        custom_sig.emit(aw::cancellation_type::terminal);
    }

    // 6. 包裹 as_tuple + bind_cancellation_slot 后 initiation 抛出仍交付给完成 token
    {
        aw::manual_executor ctx;
        aw::cancellation_signal sig;
        std::future<int> f = aw::co_spawn(ctx, await_wrapped_throw(sig.slot()), aw::use_future);
        ctx.run();
        bool caught = false;
        try {
            static_cast<void>(f.get());
        } catch (std::runtime_error const& e) {
            caught = std::string{e.what()} == "wrapped init failed";
        }
        AW_CHECK(caught);
    }

    // 7. 操作丢弃 bind_cancellation_slot(custom_slot, use_awaitable) 回调时清掉 custom_slot，晚到 emit 无害
    {
        aw::cancellation_signal custom_sig;
        aw::manual_executor ctx;
        {
            aw_test::manual_event<ex_t> ev{ctx.get_executor()};
            aw::co_spawn(ctx, await_with_custom_slot(&ev, custom_sig.slot()), aw::detached);
            ctx.run();
            AW_CHECK(ev.waiting() && custom_sig.slot().has_handler());
        }
        ctx.run();
        AW_CHECK(!custom_sig.slot().has_handler());
        custom_sig.emit(aw::cancellation_type::terminal);
    }

    // 8. initiation 在 custom_slot 上装好处理器后于接管前抛出：清掉 custom_slot，异常照常传播
    {
        aw::cancellation_signal custom_sig;
        aw::manual_executor ctx;
        std::future<void> f = aw::co_spawn(ctx, await_install_then_throw(custom_sig.slot()), aw::use_future);
        ctx.run();
        AW_CHECK(!custom_sig.slot().has_handler());
        bool caught = false;
        try {
            f.get();
        } catch (std::runtime_error const& e) {
            caught = std::string{e.what()} == "install then throw";
        }
        AW_CHECK(caught);
    }
}

} // namespace

int main() {
    asTupleKeepsTheErrorCode();
    redirectErrorWritesTheTarget();
    childExceptionsCanBeCaptured();
    asTupleWithCallbackAndFuture();
    wrappersForwardAssociations();
    lvalueAndConstTokensPreserveInnerHandler();
    bindersComposeInAnyOrder();
    return 0;
}
