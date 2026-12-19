#pragma once

#include <cstddef>

#include "awaitable/core/config.hpp"

#if CO2_CPLUSPLUS >= 201703L
#include <variant>
namespace aw {
using std::bad_variant_access;
using std::get;
using std::get_if;
using std::in_place_index_t;
using std::monostate;
using std::variant;
using std::variant_npos;
template <std::size_t I> constexpr std::in_place_index_t<I> in_place_index() noexcept {
    return std::in_place_index_t<I>{};
}
} // namespace aw
#else
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace aw {

struct monostate {};

constexpr std::size_t variant_npos = static_cast<std::size_t>(-1);

template <std::size_t I> struct in_place_index_t {
    explicit constexpr in_place_index_t() noexcept = default;
};
template <std::size_t I> constexpr in_place_index_t<I> in_place_index() noexcept {
    return in_place_index_t<I>{};
}

struct bad_variant_access : std::logic_error {
    bad_variant_access() : std::logic_error{"bad variant access"} {}
};

namespace detail {

template <std::size_t I, class... Ts> struct nth_type;
template <class T, class... Ts> struct nth_type<0, T, Ts...> { using type = T; };
template <std::size_t I, class T, class... Ts> struct nth_type<I, T, Ts...> {
    using type = typename nth_type<I - 1, Ts...>::type;
};

template <std::size_t A, std::size_t... Rest> struct max_of {
    static constexpr std::size_t value = A > max_of<Rest...>::value ? A : max_of<Rest...>::value;
};
template <std::size_t A> struct max_of<A> { static constexpr std::size_t value = A; };

template <bool... Bs> struct all_true : std::true_type {};
template <bool B, bool... Rest>
struct all_true<B, Rest...> : std::integral_constant<bool, B && all_true<Rest...>::value> {};

template <class... Ts> struct variant_ops;
template <> struct variant_ops<> {
    static void destroy(std::size_t, void*) noexcept {}
    static void move(std::size_t, void*, void*) {}
    static void copy(std::size_t, void*, void const*) {}
};
template <class T, class... Ts> struct variant_ops<T, Ts...> {
    static void destroy(std::size_t index, void* p) noexcept {
        if (index == 0U) {
            static_cast<T*>(p)->~T();
        } else {
            variant_ops<Ts...>::destroy(index - 1U, p);
        }
    }
    static void move(std::size_t index, void* to, void* from) {
        if (index == 0U) {
            T* constructed = nullptr;
            try {
                constructed = ::new (to) T(std::move(*static_cast<T*>(from)));
            } catch (...) {
                if (constructed != nullptr) constructed->~T();
                throw;
            }
        } else {
            variant_ops<Ts...>::move(index - 1U, to, from);
        }
    }
    static void copy(std::size_t index, void* to, void const* from) {
        if (index == 0U) {
            T* constructed = nullptr;
            try {
                constructed = ::new (to) T(*static_cast<T const*>(from));
            } catch (...) {
                if (constructed != nullptr) constructed->~T();
                throw;
            }
        } else {
            variant_ops<Ts...>::copy(index - 1U, to, from);
        }
    }
};

template <class... Ts> class variant_storage {
    static_assert(sizeof...(Ts) > 0U, "aw::variant needs at least one alternative");

  public:
    variant_storage() noexcept {}
    ~variant_storage() { reset(); }

    variant_storage(variant_storage const&) = delete;
    variant_storage& operator=(variant_storage const&) = delete;
    variant_storage(variant_storage&&) = delete;
    variant_storage& operator=(variant_storage&&) = delete;

    void reset() noexcept {
        if (index_ != variant_npos) {
            variant_ops<Ts...>::destroy(index_, storage_);
            index_ = variant_npos;
        }
    }

  protected:
    template <std::size_t I, class... Args> void construct_at(Args&&... args) {
        static_assert(I < sizeof...(Ts), "aw::variant alternative index out of bounds");
        using alternative = typename nth_type<I, Ts...>::type;
        index_ = (static_cast<void>(::new (static_cast<void*>(storage_))
                                        alternative(std::forward<Args>(args)...)),
                  I);
    }

    void move_from(variant_storage&& other) {
        if (other.index_ != variant_npos) {
            variant_ops<Ts...>::move(other.index_, storage_, other.storage_);
            index_ = other.index_;
        }
    }

    void copy_from(variant_storage const& other) {
        if (other.index_ != variant_npos) {
            variant_ops<Ts...>::copy(other.index_, storage_, other.storage_);
            index_ = other.index_;
        }
    }

    alignas(max_of<alignof(Ts)...>::value) unsigned char storage_[max_of<sizeof(Ts)...>::value];
    std::size_t index_{variant_npos};
};

template <bool Moveable, class... Ts> class variant_move_base : public variant_storage<Ts...> {
    static constexpr bool nothrow_move =
        all_true<std::is_nothrow_move_constructible<Ts>::value...>::value;

  public:
    variant_move_base() noexcept = default;
    variant_move_base(variant_move_base const&) = delete;
    variant_move_base& operator=(variant_move_base const&) = delete;

    variant_move_base(variant_move_base&& other) noexcept(nothrow_move) : variant_storage<Ts...>{} {
        this->move_from(std::move(other));
    }

    variant_move_base& operator=(variant_move_base&& other) noexcept(nothrow_move) {
        if (this != &other) {
            this->reset();
            this->move_from(std::move(other));
        }
        return *this;
    }
};

template <class... Ts> class variant_move_base<false, Ts...> : public variant_storage<Ts...> {
  public:
    variant_move_base() noexcept = default;
    variant_move_base(variant_move_base const&) = delete;
    variant_move_base& operator=(variant_move_base const&) = delete;
    variant_move_base(variant_move_base&&) = delete;
    variant_move_base& operator=(variant_move_base&&) = delete;
};

template <bool Copyable, class... Ts>
class variant_copy_base
    : public variant_move_base<all_true<std::is_move_constructible<Ts>::value...>::value, Ts...> {
    using base = variant_move_base<all_true<std::is_move_constructible<Ts>::value...>::value, Ts...>;

  public:
    variant_copy_base() noexcept = default;
    variant_copy_base(variant_copy_base const& other) : base{} { this->copy_from(other); }
    variant_copy_base(variant_copy_base&&) = default;

    variant_copy_base& operator=(variant_copy_base const& other) {
        if (this != &other) {
            this->reset();
            this->copy_from(other);
        }
        return *this;
    }
    variant_copy_base& operator=(variant_copy_base&&) = default;
};

template <class... Ts>
class variant_copy_base<false, Ts...>
    : public variant_move_base<all_true<std::is_move_constructible<Ts>::value...>::value, Ts...> {
  public:
    variant_copy_base() noexcept = default;
    variant_copy_base(variant_copy_base const&) = delete;
    variant_copy_base(variant_copy_base&&) = default;
    variant_copy_base& operator=(variant_copy_base const&) = delete;
    variant_copy_base& operator=(variant_copy_base&&) = default;
};

} // namespace detail

template <class... Ts>
class variant
    : private detail::variant_copy_base<
          detail::all_true<std::is_copy_constructible<Ts>::value...>::value, Ts...> {
    static_assert(sizeof...(Ts) > 0U, "aw::variant needs at least one alternative");
    using first_type = typename detail::nth_type<0, Ts...>::type;

  public:
    template <class F = first_type,
              typename std::enable_if<std::is_default_constructible<F>::value, int>::type = 0>
    variant() noexcept(std::is_nothrow_default_constructible<F>::value) {
        this->template construct_at<0U>();
    }

    template <std::size_t I, class... Args> explicit variant(in_place_index_t<I>, Args&&... args) {
        this->template construct_at<I>(std::forward<Args>(args)...);
    }

    variant(variant const&) = default;
    variant(variant&&) = default;
    variant& operator=(variant const&) = default;
    variant& operator=(variant&&) = default;
    ~variant() = default;

    std::size_t index() const noexcept { return this->index_; }
    bool valueless_by_exception() const noexcept { return this->index_ == variant_npos; }

    template <std::size_t I> typename detail::nth_type<I, Ts...>::type* get_ptr() noexcept {
        static_assert(I < sizeof...(Ts), "aw::variant alternative index out of bounds");
        using alternative = typename detail::nth_type<I, Ts...>::type;
        return this->index_ == I ? reinterpret_cast<alternative*>(this->storage_) : nullptr;
    }

    template <std::size_t I>
    typename detail::nth_type<I, Ts...>::type const* get_ptr() const noexcept {
        static_assert(I < sizeof...(Ts), "aw::variant alternative index out of bounds");
        using alternative = typename detail::nth_type<I, Ts...>::type;
        return this->index_ == I ? reinterpret_cast<alternative const*>(this->storage_) : nullptr;
    }
};

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type& get(variant<Ts...>& v) {
    auto* p = v.template get_ptr<I>();
    if (p == nullptr) throw bad_variant_access{};
    return *p;
}

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type const& get(variant<Ts...> const& v) {
    auto const* p = v.template get_ptr<I>();
    if (p == nullptr) throw bad_variant_access{};
    return *p;
}

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type&& get(variant<Ts...>&& v) {
    return std::move(get<I>(v));
}

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type const&& get(variant<Ts...> const&& v) {
    return std::move(get<I>(v));
}

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type* get_if(variant<Ts...>* v) noexcept {
    return v == nullptr ? nullptr : v->template get_ptr<I>();
}

template <std::size_t I, class... Ts>
typename detail::nth_type<I, Ts...>::type const* get_if(variant<Ts...> const* v) noexcept {
    return v == nullptr ? nullptr : v->template get_ptr<I>();
}

} // namespace aw
#endif
