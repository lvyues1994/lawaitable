#pragma once

#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/cancel/cancellation_type.hpp"
#include "awaitable/exec/detail/recycling_allocator.hpp"

namespace aw {
namespace detail {

struct cancellation_memory {
    void* ptr{nullptr};
    std::size_t size{0U};
    std::size_t align{alignof(std::max_align_t)};
};

class cancellation_handler_base {
  public:
    virtual void call(cancellation_type type) = 0;
    // 析构自身，返回所占内存（地址、大小与对齐），由调用方决定复用还是归还。
    virtual cancellation_memory destroy() noexcept = 0;

  protected:
    virtual ~cancellation_handler_base() = default;
};

template <class Handler> class cancellation_handler final : public cancellation_handler_base {
  public:
    template <class... Args>
    explicit cancellation_handler(std::size_t size, std::size_t align, Args&&... args)
        : handler_(std::forward<Args>(args)...), size_{size}, align_{align} {}

    void call(cancellation_type type) override { handler_(type); }

    cancellation_memory destroy() noexcept override {
        cancellation_memory const memory{this, size_, align_};
        this->~cancellation_handler();
        return memory;
    }

    Handler& handler() noexcept { return handler_; }

  private:
    ~cancellation_handler() override = default;

    Handler handler_;
    std::size_t size_;
    std::size_t align_;
};

} // namespace detail

class cancellation_slot;

class cancellation_signal {
  public:
    cancellation_signal() noexcept = default;
    cancellation_signal(cancellation_signal const&) = delete;
    cancellation_signal& operator=(cancellation_signal const&) = delete;
    ~cancellation_signal() {
        if (handler_ != nullptr) {
            detail::cancellation_memory const memory = handler_->destroy();
            detail::recycling_deallocate(detail::mem_tag::cancellation_signal, memory.ptr,
                                         memory.size, memory.align);
        }
    }

    void emit(cancellation_type type) {
        if (handler_ != nullptr) handler_->call(type);
    }

    cancellation_slot slot() noexcept;

  private:
    detail::cancellation_handler_base* handler_{nullptr};
};

class cancellation_slot {
  public:
    constexpr cancellation_slot() noexcept = default;

    template <class H, class... Args> H& emplace(Args&&... args) {
        using handler_type = detail::cancellation_handler<H>;
        detail::cancellation_memory const memory =
            prepare_memory(sizeof(handler_type), alignof(handler_type));
        handler_type* handler = nullptr;
        try {
            handler = ::new (memory.ptr)
                handler_type(memory.size, memory.align, std::forward<Args>(args)...);
        } catch (...) {
            detail::recycling_deallocate(detail::mem_tag::cancellation_signal, memory.ptr,
                                         memory.size, memory.align);
            throw;
        }
        *handler_ = handler;
        return handler->handler();
    }

    template <class H> typename std::decay<H>::type& assign(H&& handler) {
        return emplace<typename std::decay<H>::type>(std::forward<H>(handler));
    }

    void clear() {
        if (handler_ != nullptr && *handler_ != nullptr) {
            detail::cancellation_memory const memory = (*handler_)->destroy();
            *handler_ = nullptr;
            detail::recycling_deallocate(detail::mem_tag::cancellation_signal, memory.ptr,
                                         memory.size, memory.align);
        }
    }

    bool is_connected() const noexcept { return handler_ != nullptr; }
    bool has_handler() const noexcept { return handler_ != nullptr && *handler_ != nullptr; }

    friend bool operator==(cancellation_slot const& a, cancellation_slot const& b) noexcept {
        return a.handler_ == b.handler_;
    }
    friend bool operator!=(cancellation_slot const& a, cancellation_slot const& b) noexcept {
        return !(a == b);
    }

  private:
    friend class cancellation_signal;
    explicit cancellation_slot(detail::cancellation_handler_base** handler) noexcept
        : handler_{handler} {}

    // 旧处理器的块够大、对齐合适（且同属普通对齐或兼容的超对齐）就复用（asio cancellation_signal.hpp:150-198）。
    detail::cancellation_memory prepare_memory(std::size_t size, std::size_t align) {
        detail::cancellation_memory memory{};
        if (*handler_ != nullptr) {
            memory = (*handler_)->destroy();
            *handler_ = nullptr;
        }
        bool const old_over = memory.align > alignof(std::max_align_t);
        bool const req_over = align > alignof(std::max_align_t);
        if (memory.ptr == nullptr || old_over != req_over || size > memory.size ||
            (reinterpret_cast<std::uintptr_t>(memory.ptr) & (align - 1U)) != 0U) {
            if (memory.ptr != nullptr)
                detail::recycling_deallocate(detail::mem_tag::cancellation_signal, memory.ptr,
                                             memory.size, memory.align);
            memory.ptr =
                detail::recycling_allocate(detail::mem_tag::cancellation_signal, size, align);
            memory.size = size;
            memory.align = align;
        }
        return memory;
    }

    detail::cancellation_handler_base** handler_{nullptr};
};

inline cancellation_slot cancellation_signal::slot() noexcept { return cancellation_slot{&handler_}; }

} // namespace aw
