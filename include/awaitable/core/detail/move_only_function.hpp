#pragma once

#include <cstddef>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

#include "awaitable/core/contract.hpp"
#include "awaitable/core/detail/over_aligned.hpp"

namespace co2 {
namespace detail {

// F 能否以 Args... 调用并把结果当作 R（R 为 void 时丢弃结果）。C++14 没有 is_invocable_r。
template <class R, class F, class... Args> struct IsCallableAs {
  private:
    template <class G>
    static auto probe(int) -> std::integral_constant<
        bool, std::is_void<R>::value ||
                  std::is_convertible<
                      decltype(std::declval<G&>()(std::declval<Args>()...)), R>::value>;
    template <class> static std::false_type probe(long);

  public:
    static constexpr bool value = decltype(probe<F>(0))::value;
};

template <class Signature> struct MoveOnlyFunction;

template <class T> struct IsMoveOnlyFunction : std::false_type {};
template <class Sig> struct IsMoveOnlyFunction<MoveOnlyFunction<Sig>> : std::true_type {};

template <class T> struct IsStdFunction : std::false_type {};
template <class Sig> struct IsStdFunction<std::function<Sig>> : std::true_type {};

template <class T> struct IsStdMoveOnlyFunction : std::false_type {};
#if defined(__cpp_lib_move_only_function) && __cpp_lib_move_only_function >= 202110L
template <class... Sigs>
struct IsStdMoveOnlyFunction<std::move_only_function<Sigs...>> : std::true_type {};
#endif

// 与 std::function / std::move_only_function 相同：空的函数指针、成员指针或空的类型擦除
// 包装器构造出空的 MoveOnlyFunction；普通用户仿函数即使带 operator bool() 也不在此列。
// 对原始函数引用（非指针）不求值 static_cast<bool>，避免触发 -Waddress。
template <class Raw>
using IsNullableCallable = std::integral_constant<
    bool, (std::is_pointer<Raw>::value &&
           std::is_function<typename std::remove_pointer<Raw>::type>::value) ||
              std::is_member_pointer<Raw>::value || IsMoveOnlyFunction<Raw>::value ||
              IsStdFunction<Raw>::value || IsStdMoveOnlyFunction<Raw>::value>;

template <class T>
bool isEmptyCallableImpl(T const& callable, std::true_type) noexcept {
    return not static_cast<bool>(callable);
}

template <class T>
constexpr bool isEmptyCallableImpl(T const&, std::false_type) noexcept {
    return false;
}

template <class F,
          class Raw = typename std::remove_cv<
              typename std::remove_reference<F>::type>::type>
bool isEmptyCallable(F const& callable) noexcept {
    return ::co2::detail::isEmptyCallableImpl(callable, IsNullableCallable<Raw>{});
}

// 只可移动的类型擦除可调用对象——C++14 没有 std::move_only_function，而 std::function
// 要求可调用对象可拷贝，捕获了 unique_ptr 之类 move-only 对象的闭包放不进去。
//
// 大小与 std::function 相同（4 个指针），内联容量 3 个指针（libstdc++ 的 std::function
// 只有 2 个）。闭包更大、对齐更严、或移动构造会抛出时退化为一次堆分配。移动构造
// noexcept：内联对象靠 F 的 nothrow 移动重定位，堆上的偷指针——这正是内联条件要求
// nothrow-move 的原因，也是 CallbackAwaitable 能在被移进帧槽时保持 noexcept 的依据。
template <class R, class... Args> struct MoveOnlyFunction<R(Args...)> {
    static constexpr std::size_t inlineCapacity = 3U * sizeof(void*);

    template <class F> static constexpr bool isInline() noexcept {
        return sizeof(F) <= inlineCapacity && alignof(F) <= alignof(void*) &&
               std::is_nothrow_move_constructible<F>::value;
    }

    // 用户提供的空构造函数而不是 = default（codex6#5）：下面的构造函数委托给它，委托是
    // 值初始化；默认构造函数不是用户提供的时，值初始化先把整个对象（含内联存储）清零，
    // GCC 多出 pxor 与两次写栈。ops 照样由它的默认成员初始化式置空。
    MoveOnlyFunction() noexcept {}

    // 与 std::function 一样隐式：任何可调用对象都能直接交给它。
    template <class F, class Decayed = typename std::decay<F>::type,
              class = typename std::enable_if<
                  not std::is_same<Decayed, MoveOnlyFunction>::value &&
                  std::is_constructible<Decayed, F&&>::value &&
                  IsCallableAs<R, Decayed, Args...>::value>::type>
    //
    // 先委托给默认构造，ops 由 construct 在 placement new 所在的同一个完整表达式里写入
    // （codex5 扫描，同 codex5#2 / #4）：F 的复制 / 移动构造函数若带默认实参，那个临时
    // 对象在闭包构造好之后才析构。它抛出时本对象已经构造完成、ops 已经指向 F 的表，
    // 析构函数照常销毁闭包。
    MoveOnlyFunction(F&& callable) : MoveOnlyFunction() {
        if (::co2::detail::isEmptyCallable<F>(callable)) return;
        StorageFor<Decayed>::construct(storage, ops, std::forward<F>(callable));
    }

    MoveOnlyFunction(MoveOnlyFunction&& other) noexcept { takeFrom(other); }

    MoveOnlyFunction& operator=(MoveOnlyFunction&& other) noexcept {
        if (this == &other) return *this;
        reset();
        takeFrom(other);
        return *this;
    }

    MoveOnlyFunction(MoveOnlyFunction const&) = delete;
    MoveOnlyFunction& operator=(MoveOnlyFunction const&) = delete;

    ~MoveOnlyFunction() { reset(); }

    explicit operator bool() const noexcept { return ops != nullptr; }

    R operator()(Args... args) {
        CO2_CONTRACT_CHECK(ops != nullptr);
        return ops->invoke(storage, std::forward<Args>(args)...);
    }

    void reset() noexcept {
        if (ops == nullptr) return;
        auto const* const table = ops;
        ops = nullptr;
        table->destroy(storage);
    }

  private:
    // 每个 F 一份静态表；对象里只放一个指针，其余空间全给内联缓冲。
    struct Ops {
        R (*invoke)(void*, Args&&...);
        void (*relocate)(void* to, void* from) noexcept; // 移动构造到 to 并销毁 from
        void (*destroy)(void*) noexcept;
    };

    // R 为 void 时丢弃可调用对象的返回值（与 IsCallableAs 的约定一致）。直接写
    // `return callable(...)` 在 R 为 void、callable 返回 int 时编不过。
    template <class F>
    static R invokeCallable(F& callable, Args&&... args, std::false_type) {
        return callable(std::forward<Args>(args)...);
    }

    template <class F>
    static void invokeCallable(F& callable, Args&&... args, std::true_type) {
        static_cast<void>(callable(std::forward<Args>(args)...));
    }

    template <class F> struct InlineStorage {
        static F& at(void* const slot) noexcept {
            return *::co2::detail::launderPointer(static_cast<F*>(slot));
        }

        template <class G>
        static void construct(void* const slot, Ops const*& ops, G&& callable) {
            ops = (static_cast<void>(::new (slot) F(std::forward<G>(callable))), table());
        }

        static R invoke(void* const slot, Args&&... args) {
            return invokeCallable(at(slot), std::forward<Args>(args)...,
                                  std::is_void<R>{});
        }

        static void relocate(void* const to, void* const from) noexcept {
            ::new (to) F(std::move(at(from)));
            at(from).~F();
        }

        static void destroy(void* const slot) noexcept { at(slot).~F(); }

        static Ops const* table() noexcept {
            static Ops const ops{&invoke, &relocate, &destroy};
            return &ops;
        }
    };

    template <class F> struct HeapStorage {
        static F*& at(void* const slot) noexcept {
            return *::co2::detail::launderPointer(static_cast<F**>(slot));
        }

        // 经 HeapObject 分配：超对齐的 F（alignof > max_align_t）在 C++14 下 new F 拿不到
        // 足够的对齐，HeapObject 在块内手工对齐。
        // 构造 F 时的临时对象在 HeapObject::create 里，由它的守卫处理；ops 照样与存指针
        // 写在同一个表达式里，与内联版一致。
        template <class G>
        static void construct(void* const slot, Ops const*& ops, G&& callable) {
            ops = (static_cast<void>(::new (slot) F* {
                       HeapObject<F>::create(std::forward<G>(callable))}),
                   table());
        }

        static R invoke(void* const slot, Args&&... args) {
            return invokeCallable(*at(slot), std::forward<Args>(args)...,
                                  std::is_void<R>{});
        }

        static void relocate(void* const to, void* const from) noexcept {
            ::new (to) F* {at(from)};
            at(from) = nullptr;
        }

        static void destroy(void* const slot) noexcept {
            HeapObject<F>::destroy(at(slot));
        }

        static Ops const* table() noexcept {
            static Ops const ops{&invoke, &relocate, &destroy};
            return &ops;
        }
    };

    template <class F>
    using StorageFor = typename std::conditional<isInline<F>(), InlineStorage<F>,
                                                 HeapStorage<F>>::type;

    // 前置条件：本对象为空。
    void takeFrom(MoveOnlyFunction& other) noexcept {
        ops = other.ops;
        if (ops == nullptr) return;
        other.ops = nullptr;
        ops->relocate(storage, other.storage);
    }

    alignas(void*) unsigned char storage[inlineCapacity];
    Ops const* ops{};
};

} // namespace detail
} // namespace co2
