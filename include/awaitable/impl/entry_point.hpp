#pragma once

#include <atomic>
#include <cstddef>
#include <exception>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/associated.hpp"
#include "awaitable/awaitable.hpp"
#include "awaitable/cancel/cancellation_signal.hpp"
#include "awaitable/core/contract.hpp"
#include "awaitable/exec/detail/recycling_allocator.hpp"
#include "awaitable/exec/detail/thread_context.hpp"
#include "awaitable/optional.hpp"

namespace aw {
namespace detail {

template <class T> struct spawn_value {
    using type = typename std::conditional<std::is_default_constructible<T>::value, T,
                                           aw::optional<T>>::type;
};
template <class T> using spawn_value_t = typename spawn_value<T>::type;

template <class T> struct spawn_signature { using type = void(std::exception_ptr, spawn_value_t<T>); };
template <> struct spawn_signature<void> { using type = void(std::exception_ptr); };

// 异常交给回调后入口帧和被移走的 op 都不留副本（exception_handoff）：否则副本可能在投递线程上晚于消费方释放异常对象，
// 而 libstdc++ 的异常引用计数在未插桩的 .so 里，TSan 会把这次释放报成数据竞争。
// 注意成员顺序：v 排在 handler 之前，构造 deliver_op 时先初始化 v，若移动 v 抛出则 handler_ 尚未触碰。
template <class Handler, class V> struct deliver_op {
    V v;
    Handler handler;
    exception_handoff e;
    void operator()() { handler(e.take(), std::move(v)); }
};
template <class Handler> struct deliver_void_op {
    Handler handler;
    exception_handoff e;
    void operator()() { handler(e.take()); }
};

class spawn_cancellation_bridge;

struct bridge_ref {
    spawn_cancellation_bridge* bridge;
    explicit bridge_ref(spawn_cancellation_bridge* b) noexcept : bridge{b} {}
    bridge_ref(bridge_ref&& other) noexcept : bridge{other.bridge} { other.bridge = nullptr; }
    bridge_ref(bridge_ref const&) = delete;
    bridge_ref& operator=(bridge_ref const&) = delete;
    ~bridge_ref();
};

// 在协程的 executor 上 emit（§6.2 第 7 条）。
struct spawn_emit_op {
    bridge_ref ref;
    cancellation_type type;
    void operator()();
};

// §8.2：token 带关联 slot 时的取消桥。slot 处理器和入口帧各持一个引用；入口帧交付或销毁前调
// deactivate()，用互斥锁与跨线程 post 互斥，确保完成回调返回后不再向可能已销毁的 Executor 投递（F-01）。
class spawn_cancellation_bridge {
  public:
    static spawn_cancellation_bridge* create() {
        void* const memory = recycling_allocate(mem_tag::cancellation_signal,
                                                sizeof(spawn_cancellation_bridge),
                                                alignof(spawn_cancellation_bridge));
        return ::new (memory) spawn_cancellation_bridge;
    }

    void add_ref() noexcept { refs_.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept {
        if (refs_.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            this->~spawn_cancellation_bridge();
            recycling_deallocate(mem_tag::cancellation_signal, this, sizeof(spawn_cancellation_bridge),
                                 alignof(spawn_cancellation_bridge));
        }
    }

    void deactivate() noexcept {
        if (!active_.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock{mutex_};
        active_.store(false, std::memory_order_release);
    }

    bool is_active() const noexcept { return active_.load(std::memory_order_acquire); }

    template <class Executor> void emit_or_post(Executor const& ex, cancellation_type type) {
        if (!is_active()) return;
        if (ex.running_in_this_thread()) {
            // 已在串行化的目标 executor 线程上，直接触发内部 signal，不持锁重入。
            signal_.emit(type);
            return;
        }
        std::lock_guard<std::mutex> lock{mutex_};
        if (!active_.load(std::memory_order_relaxed)) return;
        add_ref();
        ex.post(spawn_emit_op{bridge_ref{this}, type});
    }

    cancellation_signal& signal() noexcept { return signal_; }

  private:
    spawn_cancellation_bridge() noexcept = default;
    spawn_cancellation_bridge(spawn_cancellation_bridge const&) = delete;
    spawn_cancellation_bridge& operator=(spawn_cancellation_bridge const&) = delete;
    ~spawn_cancellation_bridge() = default;

    std::atomic<unsigned> refs_{1U};
    std::atomic<bool> active_{true};
    std::mutex mutex_;
    cancellation_signal signal_;
};

inline bridge_ref::~bridge_ref() {
    if (bridge != nullptr) bridge->release();
}

inline void spawn_emit_op::operator()() {
    if (ref.bridge->is_active()) ref.bridge->signal().emit(type);
}

// 装在 token 的 slot 上：可以在任何线程被 emit。
template <class Executor> struct spawn_cancellation_handler {
    bridge_ref ref;
    Executor ex;
    spawn_cancellation_handler(spawn_cancellation_bridge* bridge, Executor const& e) noexcept
        : ref{bridge}, ex{e} {
        bridge->add_ref();
    }
    void operator()(cancellation_type type) { ref.bridge->emit_or_post(ex, type); }
};

// 入口帧内存的两种来源：co_spawn 从回收缓存单独分配；运算符的组状态把入口帧嵌在自己的
// 那一块里（验收修订第 2 项），入口帧销毁时只析构、再通知所有者。
struct recycled_entry_storage {
    void release(void* memory, std::size_t size, std::size_t align) noexcept {
        recycling_deallocate(mem_tag::awaitable_frame, memory, size, align);
    }
};
template <class Owner> struct owned_entry_storage {
    Owner* owner;
    void release(void*, std::size_t, std::size_t) noexcept { owner->release_child(); }
};

// §7.2：手写入口帧。状态机：开始（压入用户帧）→ 运行中 → [启动期完成：先 post] → 交付。
template <class Executor, class T, class Handler, class Storage>
class entry_frame_impl final : public entry_frame_base<Executor>, private Storage {
    using base = entry_frame_base<Executor>;

  public:
    template <class H>
    static entry_frame_impl* create(Executor const& ex, awaitable<T, Executor> user, H&& handler) {
        void* const memory = recycling_allocate(mem_tag::awaitable_frame, sizeof(entry_frame_impl),
                                                alignof(entry_frame_impl));
        try {
            return ::new (memory) entry_frame_impl(ex, std::move(user), std::forward<H>(handler));
        } catch (...) {
            recycling_deallocate(mem_tag::awaitable_frame, memory, sizeof(entry_frame_impl),
                                 alignof(entry_frame_impl));
            throw;
        }
    }

    // 在调用方给的内存里构造；父 slot 直接用调用方的（不经取消桥）。
    template <class H>
    static entry_frame_impl* construct_at(void* memory, Storage storage, Executor const& ex,
                                          cancellation_slot parent, awaitable<T, Executor> user, H&& handler) {
        return ::new (memory)
            entry_frame_impl(storage, ex, parent, std::move(user), std::forward<H>(handler));
    }

    void hold_bridge(spawn_cancellation_bridge* bridge) {
        bridge_ = bridge;
        this->use_parent_slot(bridge->signal().slot());
    }

  private:
    enum class state : unsigned char { start, running, deliver };

    template <class H>
    entry_frame_impl(Executor const& ex, awaitable<T, Executor> user, H&& handler)
        : base{ex}, user_{std::move(user)}, handler_(std::forward<H>(handler)) {
        this->block_.header =
            co2::detail::FrameHeader{&destroy_entry, &step_entry, co2::detail::FrameState::suspended};
    }
    template <class H>
    entry_frame_impl(Storage storage, Executor const& ex, cancellation_slot parent, awaitable<T, Executor> user,
                     H&& handler)
        : base{ex, parent}, Storage(storage), user_{std::move(user)}, handler_(std::forward<H>(handler)) {
        this->block_.header =
            co2::detail::FrameHeader{&destroy_entry, &step_entry, co2::detail::FrameState::suspended};
    }
    ~entry_frame_impl() {
        if (bridge_ != nullptr) {
            bridge_->deactivate();
            this->parent_slot_.clear();
            this->parent_slot_ = cancellation_slot{};
            bridge_->release();
        }
    }

    static entry_frame_impl* from(co2::detail::FrameHeader* header) noexcept {
        return static_cast<entry_frame_impl*>(
            reinterpret_cast<typename base::header_block*>(header)->self);
    }

    static void destroy_entry(co2::detail::FrameHeader* header) noexcept {
        entry_frame_impl* const self = from(header);
        Storage storage(static_cast<Storage&>(*self));
        self->~entry_frame_impl();
        storage.release(self, sizeof(entry_frame_impl), alignof(entry_frame_impl));
    }

    static co2::detail::FrameHeader* step_entry(co2::detail::FrameHeader* header) {
        from(header)->step();
        return nullptr;
    }

    void step() {
        switch (state_) {
        case state::start:
            CO2_CONTRACT_CHECK(user_.valid());
            state_ = state::running;
            user_.frame_->push_frame(this);
            return;
        case state::running:
            if (launching_marker() == static_cast<void const*>(static_cast<base*>(this))) {
                state_ = state::deliver;
                this->after_suspend(&reschedule_via_post, this);
                return;
            }
            deliver();
            return;
        case state::deliver:
            deliver();
            return;
        }
    }

    // §7.3 第 4 条：启动期同步完成，先 post 回 executor，再交付。
    static void reschedule_via_post(void* arg) {
        entry_frame_impl* const self = static_cast<entry_frame_impl*>(arg);
        awaitable_thread<Executor>* const thread = self->detach_thread();
        Executor ex = self->executor_;
        ex.post(resume_thread_op<Executor>{awaitable_thread<Executor>{std::move(*thread)}});
    }

    void deactivate_bridge() noexcept {
        if (bridge_ != nullptr) bridge_->deactivate();
    }

    static Handler&& touch_handler(bool& touched, Handler& h) noexcept {
        touched = true;
        return std::move(h);
    }

    void deliver() {
        deactivate_bridge();
        deliver(std::is_void<T>{});
    }

    void deliver(std::false_type) {
        using value_type = spawn_value_t<T>;
        using op_type = deliver_op<Handler, value_type>;

        std::exception_ptr e;
        aw::optional<value_type> result;
        {
            awaitable<T, Executor> done{std::move(user_)};
            try {
                result.emplace(done.frame_->get());
            } catch (...) {
                e = std::current_exception();
            }
        } // 用户帧在交付前归还缓存

        if (!e) {
            bool handler_touched = false;
            try {
                auto target = get_associated_executor(handler_, this->executor_);
                // op_type 聚合初始化按成员顺序求值：先移动 *result，成功后再标记并移动 handler_。
                // 若移动 *result 抛出，handler_ 完好无损，转入下方异常交付；一旦触碰 handler_，不再重试。
                op_type op{std::move(*result), touch_handler(handler_touched, handler_), exception_handoff{}};
                target.dispatch(std::move(op));
                this->pop_frame();
                return;
            } catch (...) {
                if (handler_touched) {
                    this->pending_exception_.store(std::current_exception());
                    this->pop_frame();
                    return;
                }
                e = std::current_exception();
            }
        }

        try {
            auto target = get_associated_executor(handler_, this->executor_);
            op_type op{value_type(), std::move(handler_), exception_handoff{take_exception(e)}};
            target.dispatch(std::move(op));
        } catch (...) {
            this->pending_exception_.store(std::current_exception());
        }
        this->pop_frame();
    }

    void deliver(std::true_type) {
        std::exception_ptr e;
        {
            awaitable<T, Executor> done{std::move(user_)};
            try {
                done.frame_->get();
            } catch (...) {
                e = std::current_exception();
            }
        }
        try {
            auto target = get_associated_executor(handler_, this->executor_);
            deliver_void_op<Handler> op{std::move(handler_), exception_handoff{take_exception(e)}};
            target.dispatch(std::move(op));
        } catch (...) {
            this->pending_exception_.store(std::current_exception());
        }
        this->pop_frame();
    }

    awaitable<T, Executor> user_;
    Handler handler_;
    state state_{state::start};
    spawn_cancellation_bridge* bridge_{nullptr};
};

template <class Executor> struct launch_op {
    awaitable_thread<Executor> thread;
    void operator()() { thread.launch(); }
};

template <class Executor> struct initiate_co_spawn {
    Executor ex;

    template <class Handler, class T> void operator()(Handler&& handler, awaitable<T, Executor> a) const {
        using handler_type = typename std::decay<Handler>::type;
        cancellation_slot const slot = get_associated_cancellation_slot(handler);
        if (slot.is_connected()) {
            // §6.2 第 7 条 / C4 第 3 条：多线程 thread_pool 上带外部取消 slot 的协程须绑定 strand。
            CO2_CONTRACT_CHECK(executor_serializes_execution(ex));
        }
        auto* const entry = entry_frame_impl<Executor, T, handler_type>::create(
            ex, std::move(a), std::forward<Handler>(handler));
        awaitable_thread<Executor> thread{entry};
        if (slot.is_connected()) {
            spawn_cancellation_bridge* const bridge = spawn_cancellation_bridge::create();
            entry->hold_bridge(bridge); // 入口帧的引用
            cancellation_slot{slot}.template emplace<spawn_cancellation_handler<Executor>>(bridge, ex);
        }
        // §7.3 第 3 条：先 dispatch 到 ex，再 launch。
        ex.dispatch(launch_op<Executor>{std::move(thread)});
    }
};

} // namespace detail
} // namespace aw
