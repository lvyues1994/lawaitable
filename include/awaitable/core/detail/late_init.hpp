#pragma once

#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/core/contract.hpp"

namespace co2 {
namespace detail {

// 稍后就地构造一次的载荷，载荷本身可以不可移动（如 stop_callback）。持有者只允许在
// 载荷尚未构造时被移动——awaiter 被移进帧的 awaiter 槽发生在启动之前，正是这种情形。
template <class T> struct LateInit {
    static_assert(std::is_object<T>::value && not std::is_array<T>::value,
                  "LateInit<T> requires a non-array object type");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "LateInit<T> cannot hold cv-qualified objects");

    LateInit() noexcept = default;

    LateInit(LateInit&& other) noexcept { CO2_CONTRACT_CHECK(not other.engaged); }

    LateInit(LateInit const&) = delete;
    LateInit& operator=(LateInit const&) = delete;
    LateInit& operator=(LateInit&&) = delete;

    ~LateInit() { reset(); }

    bool hasValue() const noexcept { return engaged; }

    template <class... Args> T& emplace(Args&&... args) {
        CO2_CONTRACT_CHECK(not engaged);
        // engaged 与构造在同一个完整表达式里置位，见 optional 的 construct。
        T* value;
        engaged = (static_cast<void>(value = ::new (static_cast<void*>(bytes))
                                         T(std::forward<Args>(args)...)),
                   true);
        return *value;
    }

    // 由工厂返回纯右值直接原地初始化（C++17 起不经移动构造，删除了移动构造的迭代器也能放入）。
    template <class Factory> T& emplaceFrom(Factory&& factory) {
        CO2_CONTRACT_CHECK(not engaged);
        T* value;
        engaged = (static_cast<void>(value = ::new (static_cast<void*>(bytes))
                                         T(std::forward<Factory>(factory)())),
                   true);
        return *value;
    }

    T& get() noexcept {
        CO2_CONTRACT_CHECK(engaged);
        return *::co2::detail::launderPointer(reinterpret_cast<T*>(bytes));
    }

    void reset() noexcept {
        if (not engaged) return;
        engaged = false;
        ::co2::detail::launderPointer(reinterpret_cast<T*>(bytes))->~T();
    }

  private:
    alignas(T) unsigned char bytes[sizeof(T)];
    bool engaged{};
};

} // namespace detail
} // namespace co2
