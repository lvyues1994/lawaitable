#pragma once

#include <cassert>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/core/config.hpp"
#include "awaitable/core/detail/value_traits.hpp"

namespace co2 {
namespace detail {

// 一格可空的结果存储：就地构造、借出引用、整体取走。T 为 void 时退化为一个"已完成"
// 标志，因此每个 promise、每个组合器和每个协程体只需要写一份，不再为 void 手写第二
// 套。它也是帧局部结果的首选容器：帧成员必须可默认构造，而 T 未必可以。
template <class T> struct ResultStorage {
    static_assert(std::is_object<T>::value, "ResultStorage<T> requires an object type");
    static_assert(not std::is_array<T>::value, "ResultStorage<T> cannot hold arrays");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "ResultStorage<T> cannot hold cv-qualified objects");

    // 用户提供的空构造函数而不是 = default（codex6#5）：移动构造委托给它，委托是值初始化；
    // = default 时值初始化先把 sizeof(T) 字节的存储整个清零。engaged 照样由它的默认成员
    // 初始化式置为 false。
    ResultStorage() noexcept {}

  private:
    // 与 optional 同形：T 删除了移动构造但可复制时退回复制；已有值赋值写回存储时，
    // 移动可能抛而复制不抛则改用复制，避免目标丢失原值。
    using MoveSource = typename std::conditional<CanMoveConstruct<T>::value,
                                                 T&&, T const&>::type;

    using Relocatable =
        std::integral_constant<bool, CanMoveConstruct<T>::value ||
                                         std::is_copy_constructible<T>::value>;

    using CommitSource = typename std::conditional<
        not(CanMoveConstruct<T>::value &&
            IsNothrowMoveConstructible<T>::value) &&
            (IsNothrowCopyConstructible<T>::value ||
             not CanMoveConstruct<T>::value),
        T const&, T&&>::type;

  public:
    // 先委托给默认构造（codex5 扫描，同 codex5#2）：T 的移动构造函数若带默认实参，那个
    // 临时对象在值构造好之后才析构；委托完成后本对象已构造，异常退出时析构函数照常运行。
    ResultStorage(ResultStorage&& other) noexcept(
        IsNothrowConstructible<T, MoveSource>::value)
        : ResultStorage() {
        if (other.engaged) {
            emplace(static_cast<MoveSource>(other.get()));
            other.reset();
        }
    }

    ResultStorage& operator=(ResultStorage&& other) noexcept(
        IsNothrowConstructible<T, MoveSource>::value) {
        if (this == &other) return *this;
        if (not other.engaged) {
            reset();
        } else if (not engaged) {
            emplace(static_cast<MoveSource>(other.get()));
            other.reset();
        } else {
            moveAssignOver(other, Relocatable{});
        }
        return *this;
    }

    // 让 `CO2_AWAIT_SET(storage, awaiter)` 能把 await_resume() 的返回值直接构造进来。
    // 已有值时先构造替换对象再销毁旧值：value 可能引用本存储里的值（自别名）。
    template <class U = T,
              class = typename std::enable_if<CanMoveConstruct<U>::value>::type>
    ResultStorage& operator=(T&& value) {
        if (not engaged) {
            emplace(std::move(value));
            return *this;
        }
        T replacement(std::move(value));
        reset();
        emplace(static_cast<CommitSource>(replacement));
        return *this;
    }

    // 复制左值，以及显式删除了移动构造函数的 T 的右值。
    template <class U = T,
              class = typename std::enable_if<std::is_copy_constructible<U>::value>::type>
    ResultStorage& operator=(T const& value) {
        if (not engaged) {
            emplace(value);
            return *this;
        }
        T replacement(value);
        reset();
        emplace(static_cast<CommitSource>(replacement));
        return *this;
    }

    ResultStorage(ResultStorage const&) = delete;
    ResultStorage& operator=(ResultStorage const&) = delete;

    ~ResultStorage() { reset(); }

    bool hasValue() const noexcept { return engaged; }
    explicit operator bool() const noexcept { return engaged; }

    template <class... Args> T& emplace(Args&&... args) {
        assert(not engaged);
        // engaged 与构造在同一个完整表达式里置位，见 optional 的 construct。
        T* result;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        engaged = (static_cast<void>(result = ::new (static_cast<void*>(bytes))
                                         T(std::forward<Args>(args)...)),
                   true);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        return *result;
    }

    T& get() noexcept {
        assert(engaged);
        return *::co2::detail::launderPointer(reinterpret_cast<T*>(bytes));
    }

    T const& get() const noexcept {
        assert(engaged);
        return *::co2::detail::launderPointer(reinterpret_cast<T const*>(bytes));
    }

    // 以移动（或不可移动时以复制）源引用交出对象，供 CO2_RETURN 等直接构造到目标
    // 而不产生中间对象。对象仍保持 engaged，由持有者随后 reset() 或析构。
    MoveSource moveOrCopy() noexcept {
        assert(engaged);
        return static_cast<MoveSource>(get());
    }

    // 移动构造抛出时对象保持 engaged，析构仍会清理。圆括号是有意的：泛型 T 上花括号
    // 可能选中 initializer_list 构造函数。T 删除移动构造但可复制时退回复制（C++17 起
    // 返回值直接物化，无需移动）。
    T take() {
        assert(engaged);
        return takeImpl(CanMoveConstruct<T>{});
    }

    void reset() noexcept {
        if (not engaged) return;
        engaged = false;
        ::co2::detail::launderPointer(reinterpret_cast<T*>(bytes))->~T();
    }

  private:
    // 两边都有值时先搬出替换对象再销毁旧值：other 可能归 *this 的值所有（如树节点）。
    // 代价同 optional::operator=：独立存储赋值多一次 CommitSource 转移；移动可能抛且无
    // noexcept 复制时，第二次移动抛出则两边均为空（基本保证）。
    void moveAssignOver(ResultStorage& other, std::true_type) {
        T replacement(static_cast<MoveSource>(other.get()));
        other.reset();
        reset();
        emplace(static_cast<CommitSource>(replacement));
    }

    void moveAssignOver(ResultStorage& other, std::false_type) {
        reset();
        emplace(static_cast<MoveSource>(other.get()));
        other.reset();
    }

    T takeImpl(std::true_type) {
        T result(std::move(get()));
        reset();
        return result;
    }

    TakenValue<T> takeImpl(std::false_type) {
        T const result(get());
        reset();
        return result;
    }

    alignas(T) unsigned char bytes[sizeof(T)];
    bool engaged{};
};

template <> struct ResultStorage<void> {
    ResultStorage() noexcept = default;

    ResultStorage(ResultStorage&& other) noexcept : engaged{other.engaged} {
        other.engaged = false;
    }

    ResultStorage& operator=(ResultStorage&& other) noexcept {
        engaged = other.engaged;
        if (this != &other) other.engaged = false;
        return *this;
    }

    ResultStorage(ResultStorage const&) = delete;
    ResultStorage& operator=(ResultStorage const&) = delete;

    bool hasValue() const noexcept { return engaged; }
    explicit operator bool() const noexcept { return engaged; }

    void emplace() noexcept {
        assert(not engaged);
        engaged = true;
    }

    void get() const noexcept { assert(engaged); }

    void take() noexcept {
        assert(engaged);
        engaged = false;
    }

    void reset() noexcept { engaged = false; }

  private:
    bool engaged{};
};

} // namespace detail
} // namespace co2
