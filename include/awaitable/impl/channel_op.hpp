#pragma once

#include <atomic>
#include <cstddef>
#include <new>
#include <system_error>
#include <type_traits>
#include <utility>

#include "awaitable/associated.hpp"
#include "awaitable/core/detail/over_aligned.hpp"
#include "awaitable/exec/detail/recycling_allocator.hpp"
#include "awaitable/optional.hpp"

namespace aw {
namespace detail {

// C3 第 2 条 / F-11：构造时一次分配的环形缓冲，支持 C++14 下 alignof(T) > max_align_t 的超对齐元素。
template <class T> class channel_ring_storage {
  public:
    using slot_type = aw::optional<T>;
    static_assert(std::is_nothrow_default_constructible<slot_type>::value,
                  "channel_ring_storage requires noexcept default-constructible optional<T>");

    explicit channel_ring_storage(std::size_t count) : count_{count} {
        if (count == 0U) return;
        constexpr std::size_t max_bytes =
            static_cast<std::size_t>(-1) - alignof(slot_type) - sizeof(void*);
        if (count > max_bytes / sizeof(slot_type)) throw std::bad_alloc{};
        std::size_t const bytes = count * sizeof(slot_type);
        raw_ = allocate_raw(bytes, co2::detail::IsOverAligned<slot_type>{});
        for (std::size_t i = 0U; i != count; ++i) {
            ::new (static_cast<void*>(raw_ + i * sizeof(slot_type))) slot_type();
        }
    }

    channel_ring_storage(channel_ring_storage const&) = delete;
    channel_ring_storage& operator=(channel_ring_storage const&) = delete;

    ~channel_ring_storage() {
        if (raw_ == nullptr) return;
        for (std::size_t i = count_; i != 0U; --i) {
            (*this)[i - 1U].~slot_type();
        }
        deallocate_raw(raw_, co2::detail::IsOverAligned<slot_type>{});
    }

    slot_type& operator[](std::size_t index) noexcept {
        return *co2::detail::launderPointer(
            reinterpret_cast<slot_type*>(raw_ + index * sizeof(slot_type)));
    }

  private:
    static unsigned char* allocate_raw(std::size_t bytes, std::false_type) {
        return static_cast<unsigned char*>(::operator new(bytes));
    }
    static unsigned char* allocate_raw(std::size_t bytes, std::true_type) {
        void* const block =
            ::operator new(co2::detail::overAlignedBlockSize(bytes, alignof(slot_type)));
        return static_cast<unsigned char*>(
            co2::detail::placeOverAligned(block, bytes, alignof(slot_type)));
    }
    static void deallocate_raw(unsigned char* ptr, std::false_type) noexcept { ::operator delete(ptr); }
    static void deallocate_raw(unsigned char* ptr, std::true_type) noexcept {
        ::operator delete(co2::detail::overAlignedBlockOf(ptr));
    }

    unsigned char* raw_{nullptr};
    std::size_t count_{0U};
};

// channel 规格增补 C2：可默认构造的 T 原样交付，否则交付 aw::optional<T>（同主规格 D8）。
template <class T>
using channel_receive_type =
    typename std::conditional<std::is_default_constructible<T>::value, T, aw::optional<T>>::type;

template <class T> T channel_take(aw::optional<T>& v, std::true_type /* 交付 T */) {
    if (v) return T(std::move(*v));
    return T();
}
template <class T> aw::optional<T> channel_take(aw::optional<T>& v, std::false_type /* 交付 optional */) {
    if (v) return aw::optional<T>(std::move(*v));
    return aw::optional<T>();
}
template <class T> channel_receive_type<T> channel_take(aw::optional<T>& v) {
    return channel_take(v, std::integral_constant<bool, std::is_default_constructible<T>::value>{});
}

// 投递出去的完成：回调 + 错误码（+ 接收到的值）。
template <class Handler> struct channel_send_completion {
    Handler handler;
    std::error_code ec;
    void operator()() { handler(ec); }
};

template <class Handler, class T> struct channel_receive_completion {
    Handler handler;
    std::error_code ec;
    aw::optional<T> value;
    void operator()() { handler(ec, channel_take(value)); }
};

template <class Executor, class Handler>
void channel_post_send(Executor const& fallback, Handler&& handler, std::error_code ec) {
    using handler_type = typename std::decay<Handler>::type;
    auto target = get_associated_executor(handler, fallback);
    target.post(channel_send_completion<handler_type>{std::forward<Handler>(handler), ec});
}

template <class T, class Executor, class Handler>
void channel_post_receive(Executor const& fallback, Handler&& handler, std::error_code ec, aw::optional<T> value) {
    using handler_type = typename std::decay<Handler>::type;
    auto target = get_associated_executor(handler, fallback);
    target.post(channel_receive_completion<handler_type, T>{std::forward<Handler>(handler), ec, std::move(value)});
}

// 等待节点状态（C6 扩展）：
// - init：锁外已构造并装好 slot 处理器，尚未入队；
// - queued：已在 channel 锁内挂入等待队列；
// - done：已完成、已取消或已丢弃（slot 处理器读到它后绝不再触碰 channel）；
// - cancel_early：入队加锁前收到 slot 取消请求。
enum class channel_node_state : unsigned char {
    init = 0U,
    queued = 1U,
    done = 2U,
    cancel_early = 3U
};

// 等待节点（C6）。prev / next / value / ec 只在独占阶段或 channel 的锁内修改；
// 节点按引用计数释放：创建/队列方一份，slot 处理器一份。
template <class T> struct channel_node {
    struct vtable {
        void (*complete)(channel_node*); // 移出回调并投递；只调用一次
        void (*discard)(channel_node*) noexcept; // 销毁回调与暂存值而不调用
        void (*free)(channel_node*) noexcept;
    };

    explicit channel_node(vtable const* table, bool sender) noexcept : vt{table}, is_send{sender} {}
    channel_node(channel_node const&) = delete;
    channel_node& operator=(channel_node const&) = delete;

    void complete() { vt->complete(this); }
    void discard() noexcept { vt->discard(this); }
    void add_ref() noexcept { refs.fetch_add(1U, std::memory_order_relaxed); }
    void release() noexcept {
        if (refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) vt->free(this);
    }

    vtable const* vt;
    channel_node* prev{nullptr};
    channel_node* next{nullptr};
    std::atomic<channel_node_state> state{channel_node_state::init};
    std::atomic<unsigned> refs{1U};
    bool is_send;
    std::error_code ec{};
    aw::optional<T> value{}; // 发送方：要发送的值；接收方：交付的值
};

template <class T, class Executor, class Handler, bool Send> struct channel_op final : channel_node<T> {
    using base = channel_node<T>;

    template <class H>
    channel_op(Executor const& ex, H&& h) : base{table(), Send}, fallback{ex}, handler(std::forward<H>(h)) {}

    template <class H>
    channel_op(Executor const& ex, T&& v, H&& h) : base{table(), Send}, fallback{ex} {
        // 先移动构造发送值，再移动构造 handler：若移动 T 抛出，调用方的 handler 尚未被搬走。
        this->value.emplace(std::move(v));
        this->handler.emplace(std::forward<H>(h));
    }

    static void do_complete(base* b) {
        auto* const self = static_cast<channel_op*>(b);
        Handler h(std::move(*self->handler));
        self->handler.reset();
        post(self, std::move(h), std::integral_constant<bool, Send>{});
    }
    static void post(channel_op* self, Handler&& h, std::true_type) {
        self->value.reset();
        channel_post_send(self->fallback, std::move(h), self->ec);
    }
    static void post(channel_op* self, Handler&& h, std::false_type) {
        aw::optional<T> v(std::move(self->value));
        self->value.reset();
        channel_post_receive<T>(self->fallback, std::move(h), self->ec, std::move(v));
    }
    static void do_discard(base* b) noexcept {
        auto* const self = static_cast<channel_op*>(b);
        self->value.reset();
        self->handler.reset();
    }
    static void do_free(base* b) noexcept {
        auto* const self = static_cast<channel_op*>(b);
        self->~channel_op();
        recycling_deallocate(mem_tag::channel_op, self, sizeof(channel_op), alignof(channel_op));
    }

    static typename base::vtable const* table() noexcept {
        static constexpr typename base::vtable instance{&do_complete, &do_discard, &do_free};
        return &instance;
    }

    template <class H> static channel_op* create_receive(Executor const& ex, H&& h) {
        void* const memory = recycling_allocate(mem_tag::channel_op, sizeof(channel_op), alignof(channel_op));
        try {
            return ::new (memory) channel_op(ex, std::forward<H>(h));
        } catch (...) {
            recycling_deallocate(mem_tag::channel_op, memory, sizeof(channel_op), alignof(channel_op));
            throw;
        }
    }

    template <class H> static channel_op* create_send(Executor const& ex, T&& v, H&& h) {
        void* const memory = recycling_allocate(mem_tag::channel_op, sizeof(channel_op), alignof(channel_op));
        try {
            return ::new (memory) channel_op(ex, std::move(v), std::forward<H>(h));
        } catch (...) {
            recycling_deallocate(mem_tag::channel_op, memory, sizeof(channel_op), alignof(channel_op));
            throw;
        }
    }

    Executor fallback;
    aw::optional<Handler> handler;
};

// 侵入式 FIFO，支持从中间摘除（取消）。
template <class T> struct channel_wait_list {
    using node = channel_node<T>;
    node* front{nullptr};
    node* back{nullptr};

    bool empty() const noexcept { return front == nullptr; }
    void push(node* n) noexcept {
        n->prev = back;
        n->next = nullptr;
        if (back != nullptr) {
            back->next = n;
        } else {
            front = n;
        }
        back = n;
    }
    void erase(node* n) noexcept {
        if (n->prev != nullptr) {
            n->prev->next = n->next;
        } else {
            front = n->next;
        }
        if (n->next != nullptr) {
            n->next->prev = n->prev;
        } else {
            back = n->prev;
        }
        n->prev = n->next = nullptr;
    }
    node* pop() noexcept {
        node* const n = front;
        erase(n);
        return n;
    }
};

} // namespace detail
} // namespace aw
