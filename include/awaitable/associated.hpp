#pragma once

#include <type_traits>
#include <utility>

#include "awaitable/async_result.hpp"
#include "awaitable/cancel/cancellation_signal.hpp"
#include "awaitable/core/contract.hpp"

namespace aw {

// ---- associated_executor ----

template <class T, class Default, class = void> struct associated_executor_impl {
    using type = Default;
    static type get(T const&, Default const& d) noexcept { return d; }
};
template <class T, class Default>
struct associated_executor_impl<T, Default,
                                decltype(static_cast<void>(std::declval<T const&>().get_executor()),
                                         static_cast<void>(sizeof(typename T::executor_type)))> {
    using type = typename T::executor_type;
    static type get(T const& t, Default const&) noexcept { return t.get_executor(); }
};

template <class T, class Default> struct associated_executor : associated_executor_impl<T, Default> {};

template <class T, class Default>
typename associated_executor<T, Default>::type get_associated_executor(T const& t, Default const& d) {
    return associated_executor<T, Default>::get(t, d);
}

// ---- associated_cancellation_slot ----

template <class T, class = void> struct associated_cancellation_slot_impl {
    static cancellation_slot get(T const&) noexcept { return cancellation_slot{}; }
};
template <class T>
struct associated_cancellation_slot_impl<
    T, decltype(static_cast<void>(std::declval<T const&>().get_cancellation_slot()))> {
    static cancellation_slot get(T const& t) noexcept { return t.get_cancellation_slot(); }
};

template <class T> struct associated_cancellation_slot : associated_cancellation_slot_impl<T> {};

template <class T> cancellation_slot get_associated_cancellation_slot(T const& t) {
    return associated_cancellation_slot<T>::get(t);
}

// ---- 绑定器 ----

template <class Handler, class Executor> class executor_binder {
  public:
    using executor_type = Executor;
    template <class H>
    executor_binder(Executor const& ex, H&& h) : executor_{ex}, handler_(std::forward<H>(h)) {}
    executor_type get_executor() const noexcept { return executor_; }
    Handler& get() noexcept { return handler_; }
    Handler const& get() const noexcept { return handler_; }
    template <class... Args>
    auto operator()(Args&&... args) -> decltype(std::declval<Handler&>()(std::forward<Args>(args)...)) {
        return handler_(std::forward<Args>(args)...);
    }
    template <class H = Handler, class... Args>
    auto operator()(Args&&... args) const
        -> decltype(std::declval<H const&>()(std::forward<Args>(args)...)) {
        return handler_(std::forward<Args>(args)...);
    }

  private:
    Executor executor_;
    Handler handler_;
};

template <class Executor, class H>
executor_binder<typename std::decay<H>::type, Executor> bind_executor(Executor const& ex, H&& h) {
    return executor_binder<typename std::decay<H>::type, Executor>{ex, std::forward<H>(h)};
}

namespace detail {

// 绑定器的所有权标记：移动时转移，被移走或已调用的绑定器析构时不再清槽。
struct binder_ownership {
    bool owns{true};
    binder_ownership() noexcept = default;
    binder_ownership(binder_ownership const&) noexcept = default;
    binder_ownership(binder_ownership&& other) noexcept : owns{other.owns} { other.owns = false; }
    binder_ownership& operator=(binder_ownership const&) noexcept = default;
    binder_ownership& operator=(binder_ownership&& other) noexcept {
        owns = other.owns;
        other.owns = false;
        return *this;
    }
};

struct unassociated_executor {};

struct clear_slot_op {
    explicit clear_slot_op(cancellation_slot s) noexcept : slot{s} {}
    clear_slot_op(clear_slot_op const&) = delete;
    clear_slot_op& operator=(clear_slot_op const&) = delete;
    clear_slot_op(clear_slot_op&& other) noexcept : slot{other.slot} {
        other.slot = cancellation_slot{};
    }
    clear_slot_op& operator=(clear_slot_op&&) = delete;
    ~clear_slot_op() { clear(); }
    void operator()() { clear(); }

  private:
    void clear() {
        cancellation_slot pending = slot;
        slot = cancellation_slot{};
        if (pending.is_connected()) pending.clear();
    }
    cancellation_slot slot;
};

} // namespace detail

template <class Handler> class cancellation_slot_binder {
  public:
    template <class H>
    cancellation_slot_binder(cancellation_slot slot, H&& h) : slot_{slot}, handler_(std::forward<H>(h)) {}
    cancellation_slot_binder(cancellation_slot_binder const&) = default;
    cancellation_slot_binder(cancellation_slot_binder&&) = default;
    cancellation_slot_binder& operator=(cancellation_slot_binder const&) = default;
    cancellation_slot_binder& operator=(cancellation_slot_binder&&) = default;
    // 操作丢弃回调或 initiation 在接管前抛出：同样清掉自定义 slot 上的处理器，避免其指向已销毁的操作。
    ~cancellation_slot_binder() {
        if (ownership_.owns) clear_abandoned(detail::has_pinned_executor<Handler>{});
    }
    cancellation_slot get_cancellation_slot() const noexcept { return slot_; }
    Handler& get() noexcept { return handler_; }
    Handler const& get() const noexcept { return handler_; }

    template <class... Args>
    auto operator()(Args&&... args) -> decltype(std::declval<Handler&>()(std::forward<Args>(args)...)) {
        ownership_.owns = false;
        clear_if_pinned(detail::has_pinned_executor<Handler>{});
        return handler_(std::forward<Args>(args)...);
    }
    template <class H = Handler, class... Args>
    auto operator()(Args&&... args) const
        -> decltype(std::declval<H const&>()(std::forward<Args>(args)...)) {
        clear_if_pinned(detail::has_pinned_executor<Handler>{});
        return handler_(std::forward<Args>(args)...);
    }

  private:
    void clear_if_pinned(std::false_type) const noexcept {}
    void clear_if_pinned(std::true_type) const {
        if (slot_.is_connected()) cancellation_slot{slot_}.clear();
    }

    void clear_abandoned(std::false_type) noexcept {}
    // 自定义 slot 与协程恢复串行于同一 executor：不在其线程上时投递清理。
    void clear_abandoned(std::true_type) noexcept {
        if (!slot_.is_connected()) return;
        auto ex = get_associated_executor(handler_, detail::unassociated_executor{});
        if (!ex.running_in_this_thread()) {
            try {
                ex.post(detail::clear_slot_op{slot_});
                return;
            } catch (...) {
            }
        }
        slot_.clear();
    }

    cancellation_slot slot_;
    Handler handler_;
    detail::binder_ownership ownership_;
};

template <class H>
cancellation_slot_binder<typename std::decay<H>::type> bind_cancellation_slot(cancellation_slot slot,
                                                                              H&& h) {
    return cancellation_slot_binder<typename std::decay<H>::type>{slot, std::forward<H>(h)};
}

// 绑定器转发另一种关联。
template <class Handler, class Executor>
struct associated_cancellation_slot<executor_binder<Handler, Executor>> {
    static cancellation_slot get(executor_binder<Handler, Executor> const& b) noexcept {
        return get_associated_cancellation_slot(b.get());
    }
};
template <class Handler, class Default>
struct associated_executor<cancellation_slot_binder<Handler>, Default> {
    using type = typename associated_executor<Handler, Default>::type;
    static type get(cancellation_slot_binder<Handler> const& b, Default const& d) noexcept {
        return associated_executor<Handler, Default>::get(b.get(), d);
    }
};

namespace detail {

template <class Handler, class Executor>
struct has_pinned_executor<executor_binder<Handler, Executor>> : has_pinned_executor<Handler> {};
template <class Handler>
struct has_pinned_executor<cancellation_slot_binder<Handler>> : has_pinned_executor<Handler> {};

template <class Executor, class Handler>
void check_pinned_executor(Executor const&, Handler const&, std::false_type) noexcept {}

template <class Executor, class Handler>
void check_pinned_executor(Executor const& ex, Handler const& h, std::true_type) {
    using pinned_type = typename associated_executor<Handler, Executor>::type;
    static_assert(std::is_same<Executor, pinned_type>::value,
                  "bind_executor: cannot rebind use_awaitable to a different executor type (§7.3)");
    CO2_CONTRACT_CHECK(ex == get_associated_executor(h, ex));
}

template <class Initiation, class Executor> struct executor_binder_initiation {
    Initiation init;
    Executor ex;
    template <class Handler, class... Args> void operator()(Handler&& handler, Args&&... args) {
        using handler_type = typename std::decay<Handler>::type;
        check_pinned_executor(ex, handler, has_pinned_executor<handler_type>{});
        std::move(init)(executor_binder<handler_type, Executor>{ex, std::forward<Handler>(handler)},
                        std::forward<Args>(args)...);
    }
};

template <class Initiation> struct cancellation_slot_binder_initiation {
    Initiation init;
    cancellation_slot slot;
    template <class Handler, class... Args> void operator()(Handler&& handler, Args&&... args) {
        using handler_type = typename std::decay<Handler>::type;
        std::move(init)(cancellation_slot_binder<handler_type>{slot, std::forward<Handler>(handler)},
                        std::forward<Args>(args)...);
    }
};

} // namespace detail

// F-06：使 bind_executor / bind_cancellation_slot 作为外层完成 token 适配器与 use_future /
// detached / as_tuple / redirect_error 等任意顺序组合。
template <class Token, class Executor, class Signature>
struct async_result<executor_binder<Token, Executor>, Signature> {
    template <class Initiation, class RawToken, class... Args>
    static auto initiate(Initiation&& init, RawToken&& token, Args&&... args) {
        return async_initiate<detail::forward_like_t<RawToken, Token>, Signature>(
            detail::executor_binder_initiation<typename std::decay<Initiation>::type, Executor>{
                std::forward<Initiation>(init), token.get_executor()},
            token.get(), std::forward<Args>(args)...);
    }
};

template <class Token, class Signature> struct async_result<cancellation_slot_binder<Token>, Signature> {
    template <class Initiation, class RawToken, class... Args>
    static auto initiate(Initiation&& init, RawToken&& token, Args&&... args) {
        return async_initiate<detail::forward_like_t<RawToken, Token>, Signature>(
            detail::cancellation_slot_binder_initiation<typename std::decay<Initiation>::type>{
                std::forward<Initiation>(init), token.get_cancellation_slot()},
            token.get(), std::forward<Args>(args)...);
    }
};

} // namespace aw
