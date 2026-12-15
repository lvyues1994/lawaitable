#pragma once

#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/core/config.hpp"

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {
namespace detail {

// 一格无标志的原始存储：只提供对齐的字节和 construct / get / destroy，"里面是否有对象"
// 由持有者自己记录。ResultStorage 多带一个 engaged 标志；当持有者已经有一个状态字（例
// 如 CallbackAwaitable 的原子 state）时，这个标志是多余的一格填充。T 为 void 时退化为
// 空类型，三个操作都是空操作，调用方不必为 void 另写一份。
template <class T> struct Uninitialized {
    static_assert(std::is_object<T>::value, "Uninitialized<T> requires an object type");
    static_assert(not std::is_array<T>::value, "Uninitialized<T> cannot hold arrays");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "Uninitialized<T> cannot hold cv-qualified objects");

    Uninitialized() noexcept = default;

    // 复制字节不等于复制对象；持有者按自己的状态决定怎么搬。
    Uninitialized(Uninitialized const&) = delete;
    Uninitialized& operator=(Uninitialized const&) = delete;

    template <class... Args> T& construct(Args&&... args) {
        return *::new (static_cast<void*>(bytes)) T(std::forward<Args>(args)...);
    }

    // 同 construct，另在 placement new 所在的同一个完整表达式里把 built 置为真（codex5
    // 扫描）：T 的构造函数要经隐式转换取实参、或 T 的复制 / 移动构造函数带默认实参时，
    // 那个临时对象在 T 构造好之后才析构；它抛出时持有者要靠 built 知道 T 已经构造。
    template <class... Args> void constructNoting(bool& built, Args&&... args) {
        built = (static_cast<void>(::new (static_cast<void*>(bytes))
                                       T(std::forward<Args>(args)...)),
                 true);
    }

    T& get() noexcept {
        return *::co2::detail::launderPointer(reinterpret_cast<T*>(bytes));
    }
    T const& get() const noexcept {
        return *::co2::detail::launderPointer(reinterpret_cast<T const*>(bytes));
    }

    void destroy() noexcept { get().~T(); }

  private:
    alignas(T) unsigned char bytes[sizeof(T)];
};

template <> struct Uninitialized<void> {
    Uninitialized() noexcept = default;
    Uninitialized(Uninitialized const&) = delete;
    Uninitialized& operator=(Uninitialized const&) = delete;

    void construct() noexcept {}
    void constructNoting(bool& built) noexcept { built = true; }
    void get() const noexcept {}
    void destroy() noexcept {}
};

} // namespace detail
} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
