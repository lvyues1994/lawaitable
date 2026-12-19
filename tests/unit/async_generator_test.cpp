#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "awaitable/as_tuple.hpp"
#include "awaitable/async_generator.hpp"
#include "awaitable/awaitable.hpp"
#include "awaitable/cancel/stop_token_adapter.hpp"
#include "awaitable/channel.hpp"
#include "awaitable/co_spawn.hpp"
#include "awaitable/detached.hpp"
#include "awaitable/this_coro.hpp"
#include "awaitable/use_awaitable.hpp"
#include "awaitable/use_future.hpp"
#include "check.hpp"
#include "counting_new.hpp"
#include "test_cancellable_ops.hpp"
#include "test_ops.hpp"

namespace {

using ex_t = aw::manual_executor::executor_type;
template <class T> using task = aw::awaitable<T, ex_t>;
template <class T> using gen = aw::async_generator<T, ex_t>;

auto numbers(int n) CO2_BEG((gen<int>), (n), int i{};) {
    for (i = 0; i != n; ++i) CO2_YIELD(i);
    CO2_RETURN();
}
CO2_END

// 生成器体内等待异步操作：走与 awaitable 相同的桥接。
auto async_numbers(ex_t ex, int n) CO2_BEG((gen<int>), (ex, n), int i{}; int v{};) {
    for (i = 0; i != n; ++i) {
        CO2_AWAIT_SET(v, aw_test::async_value(ex, i * 10, aw::use_awaitable));
        CO2_YIELD(v);
    }
    CO2_RETURN();
}
CO2_END

auto words() CO2_BEG((gen<std::string>), ()) {
    CO2_YIELD(std::string{"a"});
    CO2_YIELD(std::string{"b"});
    CO2_RETURN();
}
CO2_END

auto throws_after_one() CO2_BEG((gen<int>), ()) {
    CO2_YIELD(1);
    throw std::runtime_error{"gen"};
}
CO2_END

// 生成器看到的 executor 是消费者执行线程的 executor。
auto executor_probe(ex_t expected, bool* same) CO2_BEG((gen<int>), (expected, same), ex_t ex{};) {
    CO2_AWAIT_SET(ex, aw::this_coro::executor);
    *same = ex == expected;
    CO2_YIELD(0);
    CO2_RETURN();
}
CO2_END

auto sum(gen<int> g) CO2_BEG(task<int>, (g), aw::optional<int> v{}; int total{};) {
    for (;;) {
        CO2_AWAIT_SET(v, g.next());
        if (!v) break;
        total += *v;
    }
    CO2_RETURN(total);
}
CO2_END

auto concat(gen<std::string> g) CO2_BEG(task<std::string>, (g), aw::optional<std::string> v{}; std::string s{};) {
    for (;;) {
        CO2_AWAIT_SET(v, g.next());
        if (!v) break;
        s += *v;
    }
    CO2_RETURN(s);
}
CO2_END

auto first_then_error(gen<int> g) CO2_BEG(task<int>, (g), aw::optional<int> v{};) {
    CO2_AWAIT_SET(v, g.next());
    if (!v || *v != 1) CO2_RETURN(-1);
    CO2_AWAIT_SET(v, g.next()); // 重抛 "gen"
    CO2_RETURN(-2);
}
CO2_END

// 只取前两个，然后丢弃停在 yield 处的生成器。
auto take_two(gen<int> g) CO2_BEG(task<int>, (g), aw::optional<int> a{}; aw::optional<int> b{};) {
    CO2_AWAIT_SET(a, g.next());
    CO2_AWAIT_SET(b, g.next());
    CO2_RETURN(*a + *b);
}
CO2_END

template <class T> T run(aw::manual_executor& ctx, task<T> a) {
    auto f = aw::co_spawn(ctx, std::move(a), aw::use_future);
    ctx.run();
    return f.get();
}

void sums() {
    aw::manual_executor ctx;
    AW_CHECK(run(ctx, sum(numbers(5))) == 10);
    AW_CHECK(run(ctx, sum(async_numbers(ctx.get_executor(), 4))) == 60);
    AW_CHECK(run(ctx, sum(numbers(0))) == 0);
}

void rvalues_are_moved() { 
    aw::manual_executor ctx;
    AW_CHECK(run(ctx, concat(words())) == "ab");
}

void body_exception_reaches_consumer() {
    aw::manual_executor ctx;
    auto f = aw::co_spawn(ctx, first_then_error(throws_after_one()), aw::use_future);
    ctx.run();
    try {
        static_cast<void>(f.get());
        AW_CHECK(false);
    } catch (std::runtime_error const& e) {
        AW_CHECK(std::string{e.what()} == "gen");
    }
}

void destroy_at_yield_and_unstarted() {
    aw::manual_executor ctx;
    AW_CHECK(run(ctx, take_two(numbers(100))) == 1);
    { gen<int> unstarted = numbers(3); }
}

void generator_shares_consumer_executor() {
    aw::manual_executor ctx;
    bool same = false;
    AW_CHECK(run(ctx, sum(executor_probe(ctx.get_executor(), &same))) == 0);
    AW_CHECK(same);
}

// §9.3：稳态下一次 yield 零分配。
auto count_yields(gen<int> g, long* news) CO2_BEG(task<int>, (g, news), aw::optional<int> v{}; int n{}; long before{};) {
    CO2_AWAIT_SET(v, g.next());
    before = aw_test::new_calls().load();
    for (;;) {
        CO2_AWAIT_SET(v, g.next());
        if (!v) break;
        ++n;
    }
    *news = aw_test::new_calls().load() - before;
    CO2_RETURN(n);
}
CO2_END

void yield_does_not_allocate() {
    aw::manual_executor ctx;
    long news = -1;
    AW_CHECK(run(ctx, count_yields(numbers(1001), &news)) == 1000);
    AW_CHECK(news == 0);
}

// Move-only T (F-22)
auto move_only_ptrs() CO2_BEG((gen<std::unique_ptr<int>>), ()) {
    CO2_YIELD(std::unique_ptr<int>{new int{10}});
    CO2_YIELD(std::unique_ptr<int>{new int{25}});
    CO2_RETURN();
}
CO2_END

auto sum_ptrs(gen<std::unique_ptr<int>> g)
    CO2_BEG(task<int>, (g), aw::optional<std::unique_ptr<int>> p{}; int total{};) {
    for (;;) {
        CO2_AWAIT_SET(p, g.next());
        if (!p) break;
        total += **p;
    }
    CO2_RETURN(total);
}
CO2_END

std::string const make_const_string() { return std::string{"const_prvalue_safe"}; }

auto const_rvalue_gen() CO2_BEG((gen<std::string>), ()) {
    CO2_YIELD(make_const_string());
    CO2_RETURN();
}
CO2_END

using ptr_vec = std::vector<std::unique_ptr<int>>;
auto vec_of_ptrs_gen() CO2_BEG((gen<ptr_vec>), (), ptr_vec batch{};) {
    batch.emplace_back(new int{100});
    batch.emplace_back(new int{23});
    CO2_YIELD(std::move(batch));
    CO2_RETURN();
}
CO2_END

auto sum_vec_of_ptrs(gen<ptr_vec> g)
    CO2_BEG(task<int>, (g), aw::optional<ptr_vec> batch{}; int total{};) {
    for (;;) {
        CO2_AWAIT_SET(batch, g.next());
        if (!batch) break;
        for (auto const& p : *batch) total += *p;
    }
    CO2_RETURN(total);
}
CO2_END

void move_only_and_const_rvalue_yield() {
    aw::manual_executor ctx;
    AW_CHECK(run(ctx, sum_ptrs(move_only_ptrs())) == 35);
    AW_CHECK(run(ctx, sum_vec_of_ptrs(vec_of_ptrs_gen())) == 123);
    AW_CHECK(run(ctx, concat(const_rvalue_gen())) == "const_prvalue_safe");
}

// Abandoned execution thread with active generator (F-19: frame-local, param, and borrowed)
auto parked_gen(aw::channel<int, ex_t>* ch)
    CO2_BEG((gen<int>), (ch), std::tuple<std::error_code, int> r{};) {
    CO2_AWAIT_SET(r, ch->async_receive(aw::as_tuple(aw::use_awaitable)));
    if (!std::get<0>(r)) CO2_YIELD(std::get<1>(r));
    CO2_RETURN();
}
CO2_END

auto consume_local_gen(aw::channel<int, ex_t>* ch)
    CO2_BEG(task<void>, (ch), gen<int> g{parked_gen(ch)}; aw::optional<int> v{};) {
    CO2_AWAIT_SET(v, g.next());
    CO2_RETURN();
}
CO2_END

auto consume_param_gen(gen<int> g) CO2_BEG(task<void>, (g), aw::optional<int> v{};) {
    CO2_AWAIT_SET(v, g.next());
    CO2_RETURN();
}
CO2_END

auto consume_borrowed_gen(gen<int>* g) CO2_BEG(task<void>, (g), aw::optional<int> v{};) {
    CO2_AWAIT_SET(v, g->next());
    CO2_RETURN();
}
CO2_END

void abandoned_thread_unwinds_active_generator_cleanly() {
    // 1. Frame-local & param-owned generators unwound when channel drops pending waiters
    {
        aw::manual_executor ctx;
        {
            aw::channel<int, ex_t> ch{ctx, 1U};
            aw::co_spawn(ctx, consume_local_gen(&ch), aw::detached);
            aw::co_spawn(ctx, consume_param_gen(parked_gen(&ch)), aw::detached);
            ctx.run(); // both generators suspend inside ch.async_receive
        } // ~channel discards handlers -> unwind_through_executor posts entry_owner
        ctx.run(); // unwinds both consumer stacks cleanly without contract violation
    }

    // 2. Caller-borrowed generator outliving abandoned consumer execution thread
    {
        gen<int> borrowed;
        {
            aw::manual_executor ctx;
            aw::channel<int, ex_t> ch{ctx, 1U};
            borrowed = parked_gen(&ch);
            aw::co_spawn(ctx, consume_borrowed_gen(&borrowed), aw::detached);
            ctx.run();
        } // ch & ctx destroy and unwind consumer; borrowed remains valid to destroy afterwards
    }
}

} // namespace

int main() {
    sums();
    rvalues_are_moved();
    body_exception_reaches_consumer();
    destroy_at_yield_and_unstarted();
    generator_shares_consumer_executor();
    yield_does_not_allocate();
    move_only_and_const_rvalue_yield();
    abandoned_thread_unwinds_active_generator_cleanly();
    return 0;
}
