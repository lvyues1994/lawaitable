#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "awaitable/associated.hpp"
#include "awaitable/async_result.hpp"
#include "awaitable/cancel/cancellation_signal.hpp"
#include "awaitable/cancel/cancellation_type.hpp"
#include "awaitable/channel_error.hpp"
#include "awaitable/core/contract.hpp"
#include "awaitable/core/detail/move_only_function.hpp"
#include "awaitable/error.hpp"
#include "awaitable/impl/channel_op.hpp"
// error_code 一律经 make_error_code 构造：GCC 8 + libc++（QNX 7.1）下，从错误码枚举隐式构造会在
// libc++ 的默认实参处触发 -Wzero-as-null-pointer-constant。
#include "awaitable/optional.hpp"

namespace aw {

// channel 规格增补 C3：满队列时的处理。
enum class channel_policy { block, drop_oldest, drop_newest };

// 有界多生产者多消费者 channel（规格增补 C2–C7）。成员函数线程安全（析构与 set_drop_handler 除外）。
// 所有完成都 post 到回调的关联 executor（缺省为 channel 的 executor）。
template <class T, class Executor> class channel {
    static_assert(std::is_object<T>::value && !std::is_const<T>::value,
                  "channel<T>: T must be a non-const object type");
    static_assert(std::is_move_constructible<T>::value, "channel<T>: T must be move constructible");

    using node = detail::channel_node<T>;
    using node_state = detail::channel_node_state;
    using wait_list = detail::channel_wait_list<T>;
    using lock_type = std::unique_lock<std::mutex>;

  public:
    using value_type = T;
    using executor_type = Executor;
    using receive_type = detail::channel_receive_type<T>;

    channel(Executor const& ex, std::size_t capacity, channel_policy policy = channel_policy::block)
        : ex_{ex}, capacity_{capacity}, policy_{policy} {
        // C3 第 1 条：没有缓冲区时“满了就丢”没有意义。
        CO2_CONTRACT_CHECK(capacity != 0U || policy == channel_policy::block);
        ring_.resize(capacity);
    }

    template <class Context, class = decltype(std::declval<Context&>().get_executor())>
    channel(Context& ctx, std::size_t capacity, channel_policy policy = channel_policy::block)
        : channel(ctx.get_executor(), capacity, policy) {}

    channel(channel const&) = delete;
    channel& operator=(channel const&) = delete;

    // C4 第 4 条：挂起的回调被销毁而不调用；不能与其他调用并发。
    ~channel() {
        discard_all(receivers_);
        discard_all(senders_);
    }

    executor_type get_executor() const noexcept { return ex_; }
    std::size_t capacity() const noexcept { return capacity_; }
    channel_policy policy() const noexcept { return policy_; }

    bool is_open() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return open_;
    }
    std::size_t size() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return count_;
    }
    std::uint64_t dropped() const {
        std::lock_guard<std::mutex> lock{mutex_};
        return dropped_;
    }

    // C3 第 5 条：f(T&&) 在发起发送的线程上、锁外调用；须在并发使用之前设置；抛出即 terminate。
    template <class F> void set_drop_handler(F&& f) {
        on_drop_ = co2::detail::MoveOnlyFunction<void(T&&)>(std::forward<F>(f));
    }

    // 完成签名 void(std::error_code)。
    template <class Token> auto async_send(T value, Token&& token) {
        return async_initiate<Token, void(std::error_code)>(initiate_send{this}, token, std::move(value));
    }

    // 完成签名 void(std::error_code, receive_type)。
    template <class Token> auto async_receive(Token&& token) {
        return async_initiate<Token, void(std::error_code, receive_type)>(initiate_receive{this}, token);
    }

    // 值被 channel 接收（入队、交给接收方或按策略丢弃）返回 true；否则不移走 value。
    bool try_send(T&& value) { return try_send_impl(value); }
    bool try_send(T const& value) {
        T copy(value);
        return try_send_impl(copy);
    }

    aw::optional<T> try_receive() {
        wait_list woken;
        woken_guard guard{woken};
        aw::optional<T> out;
        {
            lock_type lock{mutex_};
            if (!take_locked(out, woken)) return out;
        }
        finish_woken(woken);
        return out;
    }

    // C4 第 1 条。幂等。
    void close() {
        wait_list done;
        woken_guard guard{done};
        {
            lock_type lock{mutex_};
            if (!open_) return;
            open_ = false;
            detach_all(receivers_, done, channel_errc::channel_closed);
            detach_all(senders_, done, channel_errc::channel_closed);
        }
        finish_all_aborted_or_closed(done);
    }

    // C4 第 2 条。
    void cancel() {
        wait_list done;
        woken_guard guard{done};
        {
            lock_type lock{mutex_};
            detach_all(receivers_, done, channel_errc::channel_cancelled);
            detach_all(senders_, done, channel_errc::channel_cancelled);
        }
        finish_all_aborted_or_closed(done);
    }

  private:
    // ---- slot 处理器（C4 第 3 条）----
    class cancel_handler {
      public:
        cancel_handler(channel* self, node* n) noexcept : self_{self}, node_{n} {}
        cancel_handler(cancel_handler const&) = delete;
        cancel_handler& operator=(cancel_handler const&) = delete;
        ~cancel_handler() { node_->release(); }

        void operator()(cancellation_type type) {
            if (type == cancellation_type::none) return;
            node_state s = node_->state.load(std::memory_order_acquire);
            if (s == node_state::done || s == node_state::cancel_early) return;
            if (s == node_state::init) {
                if (node_->state.compare_exchange_strong(s, node_state::cancel_early,
                                                         std::memory_order_acq_rel,
                                                         std::memory_order_acquire))
                    return;
                if (s == node_state::done || s == node_state::cancel_early) return;
            }
            self_->cancel_node(node_);
        }

      private:
        channel* self_;
        node* node_;
    };

    struct uncommitted_guard {
        node* n;
        ~uncommitted_guard() {
            if (n != nullptr) {
                n->state.store(node_state::done, std::memory_order_release);
                n->discard();
                n->release();
            }
        }
    };

    struct woken_guard {
        wait_list& list;
        ~woken_guard() { discard_all(list); }
    };

    struct drop_guard {
        channel* self;
        aw::optional<T> discarded{};
        ~drop_guard() { self->handle_dropped(discarded); }
    };

    struct initiate_send {
        channel* self;
        template <class Handler> void operator()(Handler&& handler, T value) const {
            self->start_send(std::forward<Handler>(handler), std::move(value));
        }
    };
    struct initiate_receive {
        channel* self;
        template <class Handler> void operator()(Handler&& handler) const {
            self->start_receive(std::forward<Handler>(handler));
        }
    };

    enum class send_status { closed, delivered, buffered, full, dropped };

    // 锁内：尝试放下 value。先构造目标值再摘除接收节点（F-28）；仅在 senders_ 为空时直接入环以保序（Red #1）。
    send_status send_locked(T& value, node*& woken, aw::optional<T>& discarded) {
        if (!open_) return send_status::closed;
        if (!receivers_.empty()) {
            node* const r = receivers_.front;
            r->value.emplace(std::move(value));
            receivers_.pop();
            r->state.store(node_state::done, std::memory_order_release);
            r->ec = std::error_code{};
            woken = r;
            return send_status::delivered;
        }
        if (senders_.empty() && count_ < capacity_) {
            push_back(std::move(value));
            return send_status::buffered;
        }
        switch (policy_) {
        case channel_policy::block:
            return send_status::full;
        case channel_policy::drop_oldest:
            discarded.emplace(pop_front());
            ++dropped_; // 弹出成功后立即计数，配合锁外 drop_guard 保证异常下计数与回调一致（Red #3）
            push_back(std::move(value));
            return send_status::dropped;
        case channel_policy::drop_newest:
            discarded.emplace(std::move(value));
            ++dropped_;
            return send_status::dropped;
        }
        return send_status::full;
    }

    // 锁内：取一个值，并按 FIFO 把等待发送方补进空出的缓冲槽位（F-28 / Red #1）。
    bool take_locked(aw::optional<T>& out, wait_list& woken) {
        if (count_ != 0U) {
            out.emplace(std::move(*ring_[head_]));
            ring_[head_].reset();
            if (++head_ == capacity_) head_ = 0U;
            --count_;
            while (count_ < capacity_ && !senders_.empty()) {
                node* const s = senders_.front;
                push_back(std::move(*s->value));
                senders_.pop();
                s->state.store(node_state::done, std::memory_order_release);
                s->ec = std::error_code{};
                woken.push(s);
            }
            return true;
        }
        if (!senders_.empty()) { // 容量 0（或此前补位抛异常留下的等待发送方）：直接从队首发送方取值
            node* const s = senders_.front;
            out.emplace(std::move(*s->value));
            senders_.pop();
            s->state.store(node_state::done, std::memory_order_release);
            s->ec = std::error_code{};
            woken.push(s);
            return true;
        }
        return false;
    }

    bool try_send_impl(T& value) {
        drop_guard drop{this};
        node* woken = nullptr;
        send_status status = send_status::closed;
        {
            lock_type lock{mutex_};
            status = send_locked(value, woken, drop.discarded);
        }
        if (status == send_status::closed || status == send_status::full) return false;
        finish(woken);
        return true;
    }

    template <class Handler> void start_send(Handler&& handler, T value) {
        using handler_type = typename std::decay<Handler>::type;
        using op_type = detail::channel_op<T, Executor, handler_type, true>;

        {
            drop_guard drop{this};
            node* woken = nullptr;
            send_status status = send_status::full;
            {
                lock_type lock{mutex_};
                status = send_locked(value, woken, drop.discarded);
            }
            if (status != send_status::full) {
                finish(woken);
                drop.self->handle_dropped(drop.discarded);
                std::error_code const ec = status == send_status::closed
                                               ? make_error_code(channel_errc::channel_closed)
                                               : std::error_code{};
                detail::channel_post_send(ex_, std::forward<Handler>(handler), ec);
                return;
            }
        }

        // C6 / F-04 / F-05：锁外查询 slot、构造含有效 value 的节点并安装取消处理器。
        cancellation_slot slot = get_associated_cancellation_slot(handler);
        op_type* const n = op_type::create_send(ex_, std::move(value), std::forward<Handler>(handler));
        uncommitted_guard guard{n};
        install_slot_outside_lock(slot, n);

        drop_guard drop{this};
        node* woken = nullptr;
        {
            lock_type lock{mutex_};
            if (n->state.load(std::memory_order_acquire) == node_state::cancel_early) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = error::make_error_code(error::operation_aborted);
                lock.unlock();
                guard.n = nullptr;
                finish(n);
                return;
            }

            send_status const status = send_locked(*n->value, woken, drop.discarded);
            if (status != send_status::full) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = status == send_status::closed ? make_error_code(channel_errc::channel_closed)
                                                      : std::error_code{};
                lock.unlock();
                // Red #2：先完成对端唤醒与 drop 回调，最后移交 guard.n 并 finish(n)，保证异常下 n 不泄漏。
                finish(woken);
                drop.self->handle_dropped(drop.discarded);
                guard.n = nullptr;
                finish(n);
                return;
            }

            node_state expected = node_state::init;
            if (!n->state.compare_exchange_strong(expected, node_state::queued, std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = error::make_error_code(error::operation_aborted);
                lock.unlock();
                guard.n = nullptr;
                finish(n);
                return;
            }

            senders_.push(n);
            guard.n = nullptr;
        }
    }

    template <class Handler> void start_receive(Handler&& handler) {
        using handler_type = typename std::decay<Handler>::type;
        using op_type = detail::channel_op<T, Executor, handler_type, false>;

        {
            wait_list woken;
            woken_guard wguard{woken};
            aw::optional<T> out;
            bool immediate_open_empty = false;
            {
                lock_type lock{mutex_};
                if (take_locked(out, woken)) {
                    lock.unlock();
                    finish_woken(woken);
                    detail::channel_post_receive<T>(ex_, std::forward<Handler>(handler), std::error_code{},
                                                    std::move(out));
                    return;
                }
                if (!open_) {
                    lock.unlock();
                    detail::channel_post_receive<T>(ex_, std::forward<Handler>(handler),
                                                    make_error_code(channel_errc::channel_closed),
                                                    aw::optional<T>{});
                    return;
                }
                immediate_open_empty = true;
            }
            static_cast<void>(immediate_open_empty);
        }

        // C6 / F-05：锁外构造接收节点并安装取消处理器。
        cancellation_slot slot = get_associated_cancellation_slot(handler);
        op_type* const n = op_type::create_receive(ex_, std::forward<Handler>(handler));
        uncommitted_guard guard{n};
        install_slot_outside_lock(slot, n);

        wait_list woken;
        woken_guard wguard{woken};
        {
            lock_type lock{mutex_};
            if (n->state.load(std::memory_order_acquire) == node_state::cancel_early) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = error::make_error_code(error::operation_aborted);
                lock.unlock();
                guard.n = nullptr;
                finish(n);
                return;
            }

            if (take_locked(n->value, woken)) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = std::error_code{};
                lock.unlock();
                finish_woken(woken);
                guard.n = nullptr;
                finish(n);
                return;
            }
            if (!open_) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = make_error_code(channel_errc::channel_closed);
                lock.unlock();
                guard.n = nullptr;
                finish(n);
                return;
            }

            node_state expected = node_state::init;
            if (!n->state.compare_exchange_strong(expected, node_state::queued, std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
                n->state.store(node_state::done, std::memory_order_release);
                n->ec = error::make_error_code(error::operation_aborted);
                lock.unlock();
                guard.n = nullptr;
                finish(n);
                return;
            }

            receivers_.push(n);
            guard.n = nullptr;
        }
    }

    void install_slot_outside_lock(cancellation_slot& slot, node* n) {
        if (!slot.is_connected()) return;
        n->add_ref();
        try {
            slot.template emplace<cancel_handler>(this, n);
        } catch (...) {
            n->release();
            throw;
        }
    }

    void cancel_node(node* n) {
        lock_type lock{mutex_};
        if (n->state.load(std::memory_order_relaxed) != node_state::queued) return;
        (n->is_send ? senders_ : receivers_).erase(n);
        n->state.store(node_state::done, std::memory_order_release);
        n->ec = error::make_error_code(error::operation_aborted);
        lock.unlock();
        n->value.reset(); // C6：锁外析构被取消的发送值
        finish(n);
    }

    void detach_all(wait_list& list, wait_list& done, channel_errc e) {
        while (!list.empty()) {
            node* const n = list.pop();
            n->state.store(node_state::done, std::memory_order_release);
            n->ec = make_error_code(e);
            done.push(n);
        }
    }

    static void finish_woken(wait_list& woken) {
        while (!woken.empty()) {
            finish(woken.pop());
        }
    }

    static void finish_all_aborted_or_closed(wait_list& done) {
        while (!done.empty()) {
            node* const n = done.pop();
            n->value.reset(); // 关闭 / 取消时等待中的发送值在锁外丢弃
            finish(n);
        }
    }

    // 锁外：投递完成，释放队列持有的那份引用。
    static void finish(node* n) {
        if (n == nullptr) return;
        struct release_guard {
            node* n;
            ~release_guard() { n->release(); }
        } guard{n};
        n->complete();
    }

    void handle_dropped(aw::optional<T>& discarded) noexcept {
        if (!discarded) return;
        if (on_drop_) on_drop_(std::move(*discarded)); // noexcept：抛出即 terminate
        discarded.reset();
    }

    static void discard_all(wait_list& list) noexcept {
        while (!list.empty()) {
            node* const n = list.pop();
            n->state.store(node_state::done, std::memory_order_release);
            n->discard();
            n->release();
        }
    }

    void push_back(T&& value) {
        std::size_t index = head_ + count_;
        if (index >= capacity_) index -= capacity_;
        ring_[index].emplace(std::move(value));
        ++count_;
    }
    T pop_front() {
        T value(std::move(*ring_[head_]));
        ring_[head_].reset();
        if (++head_ == capacity_) head_ = 0U;
        --count_;
        return value;
    }

    mutable std::mutex mutex_;
    Executor ex_;
    std::size_t capacity_;
    channel_policy policy_;
    std::vector<aw::optional<T>> ring_;
    std::size_t head_{0U};
    std::size_t count_{0U};
    bool open_{true};
    std::uint64_t dropped_{0U};
    wait_list receivers_;
    wait_list senders_;
    co2::detail::MoveOnlyFunction<void(T&&)> on_drop_;
};

} // namespace aw
