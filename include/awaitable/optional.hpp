#pragma once

#include "awaitable/core/config.hpp"

#if CO2_CPLUSPLUS >= 201703L
#include <optional>
namespace aw {
using std::bad_optional_access;
using std::nullopt;
using std::nullopt_t;
using std::optional;
} // namespace aw
#else
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace aw {

struct nullopt_t {
    explicit constexpr nullopt_t(int) noexcept {}
};
namespace detail {
template <class Dummy = void> struct nullopt_holder {
    static constexpr nullopt_t value{0};
};
template <class Dummy> constexpr nullopt_t nullopt_holder<Dummy>::value;
} // namespace detail
namespace {
constexpr nullopt_t const& nullopt = detail::nullopt_holder<>::value;
}

struct bad_optional_access : std::logic_error {
    bad_optional_access() : std::logic_error{"bad optional access"} {}
};

template <class T> class optional;

namespace detail {

// Short-circuiting C++14 conjunction / negation so greedy T constructors cannot recurse into optional<T>.
template <class...> struct opt_conj : std::true_type {};
template <class B1> struct opt_conj<B1> : B1 {};
template <class B1, class... Bn>
struct opt_conj<B1, Bn...> : std::conditional<B1::value, opt_conj<Bn...>, B1>::type {};

template <class B> struct opt_neg : std::integral_constant<bool, !B::value> {};

template <class T> class optional_storage {
    static_assert(std::is_object<T>::value && !std::is_array<T>::value &&
                      !std::is_same<typename std::remove_cv<T>::type, nullopt_t>::value,
                  "aw::optional<T> requires a non-array object type");

  public:
    optional_storage() noexcept {}
    ~optional_storage() { reset(); }

    optional_storage(optional_storage const&) = delete;
    optional_storage& operator=(optional_storage const&) = delete;
    optional_storage(optional_storage&&) = delete;
    optional_storage& operator=(optional_storage&&) = delete;

    void reset() noexcept {
        if (engaged_) {
            ptr()->~T();
            engaged_ = false;
        }
    }

  protected:
    template <class... Args> void construct(Args&&... args) {
        engaged_ = (static_cast<void>(::new (static_cast<void*>(storage_)) T(std::forward<Args>(args)...)),
                    true);
    }

    void copy_from(optional_storage const& other) {
        if (other.engaged_) construct(*other.ptr());
    }

    void move_from(optional_storage&& other) {
        if (other.engaged_) construct(std::move(*other.ptr()));
    }

    T* ptr() noexcept { return reinterpret_cast<T*>(storage_); }
    T const* ptr() const noexcept { return reinterpret_cast<T const*>(storage_); }

    alignas(T) unsigned char storage_[sizeof(T)];
    bool engaged_{false};
};

template <class T, bool MoveConstructible = std::is_move_constructible<T>::value>
class optional_move_base : public optional_storage<T> {
  public:
    optional_move_base() noexcept = default;
    optional_move_base(optional_move_base const&) = delete;
    optional_move_base& operator=(optional_move_base const&) = delete;

    optional_move_base(optional_move_base&& other) noexcept(std::is_nothrow_move_constructible<T>::value)
        : optional_storage<T>{} {
        this->move_from(std::move(other));
    }

    optional_move_base& operator=(optional_move_base&& other) noexcept(
        std::is_nothrow_move_constructible<T>::value) {
        if (this != &other) {
            this->reset();
            this->move_from(std::move(other));
        }
        return *this;
    }
};

template <class T> class optional_move_base<T, false> : public optional_storage<T> {
  public:
    optional_move_base() noexcept = default;
    optional_move_base(optional_move_base const&) = delete;
    optional_move_base& operator=(optional_move_base const&) = delete;
    optional_move_base(optional_move_base&&) = delete;
    optional_move_base& operator=(optional_move_base&&) = delete;
};

template <class T, bool CopyConstructible = std::is_copy_constructible<T>::value>
class optional_copy_base : public optional_move_base<T> {
  public:
    optional_copy_base() noexcept = default;
    optional_copy_base(optional_copy_base const& other) : optional_move_base<T>{} { this->copy_from(other); }
    optional_copy_base(optional_copy_base&&) = default;

    optional_copy_base& operator=(optional_copy_base const& other) {
        if (this != &other) {
            this->reset();
            this->copy_from(other);
        }
        return *this;
    }
    optional_copy_base& operator=(optional_copy_base&&) = default;
};

template <class T> class optional_copy_base<T, false> : public optional_move_base<T> {
  public:
    optional_copy_base() noexcept = default;
    optional_copy_base(optional_copy_base const&) = delete;
    optional_copy_base(optional_copy_base&&) = default;
    optional_copy_base& operator=(optional_copy_base const&) = delete;
    optional_copy_base& operator=(optional_copy_base&&) = default;
};

} // namespace detail

template <class T> class optional : private detail::optional_copy_base<T> {
    using base = detail::optional_copy_base<T>;

  public:
    using value_type = T;

    optional() noexcept = default;
    optional(nullopt_t) noexcept {}

    template <class U = T,
              typename std::enable_if<
                  detail::opt_conj<detail::opt_neg<std::is_same<typename std::decay<U>::type, optional>>,
                                   detail::opt_neg<std::is_same<typename std::decay<U>::type, nullopt_t>>,
                                   std::is_constructible<T, U&&>,
                                   std::is_convertible<U&&, T>>::value,
                  int>::type = 0>
    optional(U&& value) {
        this->construct(std::forward<U>(value));
    }

    template <class U = T,
              typename std::enable_if<
                  detail::opt_conj<detail::opt_neg<std::is_same<typename std::decay<U>::type, optional>>,
                                   detail::opt_neg<std::is_same<typename std::decay<U>::type, nullopt_t>>,
                                   std::is_constructible<T, U&&>,
                                   detail::opt_neg<std::is_convertible<U&&, T>>>::value,
                  int>::type = 0>
    explicit optional(U&& value) {
        this->construct(std::forward<U>(value));
    }

    optional(optional const&) = default;
    optional(optional&&) = default;
    ~optional() = default;

    optional& operator=(nullopt_t) noexcept {
        this->reset();
        return *this;
    }
    optional& operator=(optional const&) = default;
    optional& operator=(optional&&) = default;

    bool has_value() const noexcept { return this->engaged_; }
    explicit operator bool() const noexcept { return this->engaged_; }

    T& operator*() & noexcept { return *this->ptr(); }
    T const& operator*() const& noexcept { return *this->ptr(); }
    T&& operator*() && noexcept { return std::move(*this->ptr()); }
    T const&& operator*() const&& noexcept { return std::move(*this->ptr()); }
    T* operator->() noexcept { return this->ptr(); }
    T const* operator->() const noexcept { return this->ptr(); }

    T& value() & {
        if (!this->engaged_) throw bad_optional_access{};
        return *this->ptr();
    }
    T const& value() const& {
        if (!this->engaged_) throw bad_optional_access{};
        return *this->ptr();
    }
    T&& value() && {
        if (!this->engaged_) throw bad_optional_access{};
        return std::move(*this->ptr());
    }
    T const&& value() const&& {
        if (!this->engaged_) throw bad_optional_access{};
        return std::move(*this->ptr());
    }

    template <class... Args> T& emplace(Args&&... args) {
        this->reset();
        this->construct(std::forward<Args>(args)...);
        return *this->ptr();
    }

    using base::reset;
};

} // namespace aw
#endif
