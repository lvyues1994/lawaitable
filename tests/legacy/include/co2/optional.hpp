#pragma once

#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "co2/config.hpp"
#include "co2/contract.hpp"
#include "co2/detail/copy_from.hpp"
#include "co2/detail/value_traits.hpp"

// co2::optional<T>：std::optional 的 C++14 子集。根（syncWait、JoinHandle::join）用它
// 表示"有值 / 已停止"。C++17 起也不换成 std::optional 的别名：头文件在各个标准下的对象布局
// 与类符号必须一致（与 co2::stop_token 相同）。注意：value_or 公开返回类型始终为非 const 的 T
// （C++14 下若 T 含删除移动构造的 CopyOnly 成员，调用端可用 auto const& 延长寿命或直接访问成员，
// C++17 起亦支持 auto 按值接收）；value_or 在 C++14 与 C++17+ 下按各自标准实例化独立符号
// （ValueOrAbi），跨标准目标文件各自直接调用互不覆盖，但跨 -std=c++14 与 -std=c++17+ 共用的非版
// 本化外部 inline 函数体内若含依赖强制复制消除差异的调用，调用方自身弱符号仍受 C++ ODR 合并约
// 束，不属于跨标准混编承诺范围。
//
// 与 std::optional 的差别：
//   - 空的时候 value()、operator* 与 operator-> 是契约违规。std 里 value() 抛
//     bad_optional_access、后两者是未定义行为；这里统一，开不开异常行为相同。
//   - 赋值不走 T 的赋值运算符。来源是 optional 或 T 本身时，已有值的赋值先构造新值、
//     再销毁旧值并把新值放进来（移动不抛就移动，否则复制不抛就复制；两者都可能抛时
//     只有基本保证），因此 opt = *opt 这类自别名赋值、root = *root->next 这类"来源归
//     自己所有"的赋值都是安全的；T 既不能移动也不能复制构造时退回"先销毁再构造"，
//     这时不支持这两种别名（只删除了移动构造的 T 用复制，仍然安全）。从别的类型赋值
//     （opt = 42）在 T(U) 不抛、或 T 的移动与复制都可能抛时先销毁再直接构造，value 不能
//     引用 *this 内部；T(U) 可能抛而 T 能不抛地移动或复制时（std::string 收 const char*）
//     先构造替换对象，构造抛出时保留旧值（codex5#3）。先销毁再构造时构造一抛
//     optional 就空了；先构造替换对象时它抛出目标仍有值，但只在这次构造没改动来源时才是
//     原来的值——自移动 opt = std::move(*opt) 的来源就是目标，移动构造先改动来源再抛出，
//     留下的就是改动后的值，这时只有基本保证（codex4#4）。
//   - 复制构造与复制赋值只在 T 可复制构造时存在，类型特征如实反映 T。
//   - opt = {} 与 std 一样清空（T 是否可复制、是否为标量、是否删除了移动构造都一样）。
//     T 删除了移动构造但可复制时，optional 的移动构造 / 移动赋值退回复制，与 std 相同。
//   - 不是 constexpr，不保留 T 的平凡性；没有 in_place 构造、optional<U> 的转换构造、
//     make_optional、hash 与 swap。

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {

struct nullopt_t {
    explicit constexpr nullopt_t(int) noexcept {}
};

// 命名空间作用域的 constexpr 对象有内部链接；它只按值传递，不会被 odr-use。
constexpr nullopt_t nullopt{0};

template <class T> struct optional;

namespace detail {

template <class T> struct IsOptional : std::false_type {};
template <class T> struct IsOptional<optional<T>> : std::true_type {};

// 能与 optional<T> 做"值比较"的另一侧：不是 optional，也不是 nullopt_t。
template <class U>
using ComparableValue = typename std::enable_if<
    not IsOptional<U>::value && not std::is_same<U, nullopt_t>::value, int>::type;

struct CustomInitTag {};
struct OptionalAccess;

enum class ValueOrAbi : unsigned char { cxx14 = 14, cxx17 = 17 };

#if CO2_CPLUSPLUS >= 201703L
constexpr ValueOrAbi currentValueOrAbi = ValueOrAbi::cxx17;
#else
constexpr ValueOrAbi currentValueOrAbi = ValueOrAbi::cxx14;
#endif

} // namespace detail

template <class T> struct optional {
    static_assert(std::is_object<T>::value && not std::is_array<T>::value,
                  "co2::optional<T> requires a non-array object type");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "co2::optional<T> cannot hold cv-qualified objects");
    static_assert(not std::is_same<T, nullopt_t>::value,
                  "co2::optional<nullopt_t> is not allowed");

    using value_type = T;

    optional() noexcept {}
    optional(nullopt_t) noexcept {}

  private:
    // T 不可复制时下面两个不是复制构造 / 复制赋值，optional 也就不可复制（见 CopyFrom）。
    using CopySource = detail::CopyFrom<optional, std::is_copy_constructible<T>::value>;

    // 移动构造 / 移动赋值从来源取值的方式：T 能移动就移动；T 删除了移动构造但可复制时
    // 退回复制（codex3#7）。std::optional 在这种 T 上让移动操作退出重载决议、右值落到
    // 复制操作上，效果相同；C++14 不能让非模板的特殊成员退出重载决议，所以在函数体里
    // 选。
    using MoveSource = typename std::conditional<detail::CanMoveConstruct<T>::value,
                                                 T&&, T const&>::type;

    // 能否先在别处构造好替换对象、再把它放进存储（assignOver 的别名安全路径）：移动或
    // 复制构造有一个可用即可（codex3#9；之前只看移动，删除了移动构造的 T 落到先销毁再
    // 构造的分支）。
    using Relocatable =
        std::integral_constant<bool, detail::CanMoveConstruct<T>::value ||
                                         std::is_copy_constructible<T>::value>;

    // 把替换对象放进存储的那一步发生在旧值销毁之后，它若抛出 optional 就空了，所以挑
    // 不会抛的路（codex3#1）：移动不抛就移动；否则复制不抛就复制（复制 noexcept、移动
    // 可能抛的 T 因此仍有强保证）；两者都可能抛时用移动（不可移动时用复制），只剩基本
    // 保证——抛出后 optional 为空。要强保证就得在旧值还活着时构造好新值放在别处，
    // 存储只有一份，做不到；std::optional 在这里改用 T 的赋值运算符，co2 有意不用
    // （它不保证别名安全）。
    using CommitSource = typename std::conditional<
        not(detail::CanMoveConstruct<T>::value &&
            detail::IsNothrowMoveConstructible<T>::value) &&
            (detail::IsNothrowCopyConstructible<T>::value ||
             not detail::CanMoveConstruct<T>::value),
        T const&, T&&>::type;

    // 从值赋值时是否先构造替换对象（见 operator=(U&&)），且不依赖来源类型在当前翻译单元是否完整
    // （std::is_class 对前置声明与完整定义同样为真，保证跨翻译单元同一模板实例选择同一分支）：
    //   - 值的类型就是 T：总是先构造替换对象（自别名安全，codex4#2）；
    //   - 别的类型且把替换对象放进存储不会抛（CommitSource noexcept）：当 T(U) 可能抛（codex5#3，
    //     构造抛出时保留旧值），或 T 为非 final 类且来源是类类型（可能派生自 T 并归 *this 所有，
    //     包括只见前置声明的派生类）时，先构造替换对象再无异常放入存储；
    //   - CommitSource 可能抛且来源不是 T：直接先销毁再原地构造，不在 T(U) noexcept 上平白引入
    //     一次可能抛出的移动导致旧值丢失。
    template <class U, class RawU = typename std::decay<U>::type>
    using StagesValueOf = std::integral_constant<
        bool,
        Relocatable::value &&
            (std::is_same<RawU, T>::value ||
             (detail::IsNothrowConstructible<T, CommitSource>::value &&
              (not detail::IsNothrowConstructible<T, U&&>::value ||
               (std::is_class<T>::value && not std::is_final<T>::value &&
                std::is_class<RawU>::value))))>;

  public:
    // 下面四个构造函数都先委托给 optional()，再在函数体里构造元素（codex5#2）：元素构造
    // 好之后，同一完整表达式里的临时对象（隐式转换出的实参，或 T 的复制 / 移动构造函数的
    // 默认实参）仍可能析构抛出。委托的构造函数已经完成，本对象就算构造好了，异常退出时
    // 析构函数照常运行、销毁元素；不委托时构造函数异常退出，析构函数不运行，元素漏了。
    optional(CopySource const& other) : optional() {
        copyConstructFrom(other, std::is_copy_constructible<T>{});
    }

    // 与 std 一致：被移动的一方仍然有值（一个被移走的 T）。
    optional(optional&& other) noexcept(
        detail::IsNothrowConstructible<T, MoveSource>::value)
        : optional() {
        if (other.engaged) construct(static_cast<MoveSource>(other.get()));
    }

    template <class U = T,
              typename std::enable_if<
                  std::is_constructible<T, U&&>::value &&
                      not std::is_same<typename std::decay<U>::type, optional>::value &&
                      not std::is_same<typename std::decay<U>::type, nullopt_t>::value &&
                      std::is_convertible<U&&, T>::value,
                  int>::type = 0>
    optional(U&& value) : optional() {
        construct(std::forward<U>(value));
    }

    template <class U = T,
              typename std::enable_if<
                  std::is_constructible<T, U&&>::value &&
                      not std::is_same<typename std::decay<U>::type, optional>::value &&
                      not std::is_same<typename std::decay<U>::type, nullopt_t>::value &&
                      not std::is_convertible<U&&, T>::value,
                  int>::type = 0>
    explicit optional(U&& value) : optional() {
        construct(std::forward<U>(value));
    }

    optional& operator=(nullopt_t) noexcept {
        reset();
        return *this;
    }

    // other 可能归 *this 的值所有（root = *root->next）：先销毁自己的值会连带销毁
    // other。所以先读 other 的状态，两边都有值时先复制 / 移动出替换对象再销毁旧值
    // （assignOver），之后不再碰 other（codex2#6）。
    optional& operator=(CopySource const& other) {
        return copyAssignFrom(other, std::is_copy_constructible<T>{});
    }

    optional&
    operator=(optional&& other) noexcept(
        detail::IsNothrowConstructible<T, MoveSource>::value) {
        if (this == &other) return *this;
        if (not other.engaged) {
            reset();
        } else if (not engaged) {
            construct(static_cast<MoveSource>(other.get()));
        } else {
            assignOver(static_cast<MoveSource>(other.get()), Relocatable{});
        }
        return *this;
    }

    // T 是标量、U 就是 T 时退出（与 std::optional 相同）：opt = {} 要清空，而不是赋一个
    // 值初始化的 T——{} 到 int 是恒等转换，会胜过 operator=(optional&&)。opt = 5 照常走
    // 转换构造加移动赋值。
    //
    // 已有值时怎么赋（StagesValueOf）：
    //   - U 就是 T：先构造替换对象（opt = *opt、root = **root->next 这类别名只可能出现
    //     在同类型上），异常保证见 assignOver。
    //   - U 是别的类型、T(U) 不抛（opt = 42 给 T(int) noexcept 的 T）：与 cb51fc2 一样先
    //     销毁再直接构造（codex4#2），不多一次 T 的复制 / 移动，赋值不抛。
    //   - U 是别的类型、T(U) 可能抛、T 的移动（或复制）不抛（opt = "text" 给
    //     std::string，或一个向 const char* 转换时会抛的对象）：先构造替换对象再不抛地
    //     放进去（codex5#3）。构造抛出时旧值原样保留（强保证，与 1b6ab7a 之前相同），代价
    //     是多一次不抛的移动。
    //   - 其余（T(U) 可能抛、T 的移动与复制也都可能抛）：先销毁再直接构造，只有基本保证——
    //     构造抛出后 optional 为空。先构造替换对象也救不了：放进存储那一步同样可能抛、
    //     同样留下空的 optional，还多一次可能抛的搬运。
    // 直接构造的两种情形里，value 不能引用 *this 内部的其他类型的对象
    // （opt = opt->name，name 不是 T）——要先复制出来。
    template <class U = T,
              class = typename std::enable_if<
                  std::is_constructible<T, U&&>::value &&
                  not std::is_same<typename std::decay<U>::type, optional>::value &&
                  not std::is_same<typename std::decay<U>::type, nullopt_t>::value &&
                  not(std::is_scalar<T>::value &&
                      std::is_same<typename std::decay<U>::type, T>::value)>::type>
    optional& operator=(U&& value) {
        if (not engaged) {
            construct(std::forward<U>(value));
            return *this;
        }
        assignOver(std::forward<U>(value), StagesValueOf<U>{});
        return *this;
    }

    ~optional() { reset(); }

    bool has_value() const noexcept { return engaged; }
    explicit operator bool() const noexcept { return engaged; }

    T& operator*() & noexcept { return checked(); }
    T const& operator*() const& noexcept { return checked(); }
    T&& operator*() && noexcept { return std::move(checked()); }

    T* operator->() noexcept { return std::addressof(checked()); }
    T const* operator->() const noexcept { return std::addressof(checked()); }

    T& value() & noexcept { return checked(); }
    T const& value() const& noexcept { return checked(); }
    T&& value() && noexcept { return std::move(checked()); }

    template <class U = T, detail::ValueOrAbi Abi = detail::currentValueOrAbi>
    T value_or(U&& fallback) const& {
        if (engaged) return get();
        return convertFallback(std::forward<U>(fallback),
                               std::integral_constant<detail::ValueOrAbi, Abi>{});
    }

    template <class U = T, detail::ValueOrAbi Abi = detail::currentValueOrAbi>
    T value_or(U&& fallback) && {
        if (engaged) return static_cast<MoveSource>(get());
        return convertFallback(std::forward<U>(fallback),
                               std::integral_constant<detail::ValueOrAbi, Abi>{});
    }

    void reset() noexcept {
        if (not engaged) return;
        engaged = false;
        get().~T();
    }

    template <class... Args> T& emplace(Args&&... args) {
        reset();
        return construct(std::forward<Args>(args)...);
    }

  private:
    // 委托给 optional() 后执行自定义原地初始化：若 init 在元素已构造后异常退出，委托构造已
    // 完成，析构函数照常运行清理元素。
    template <class InitFn>
    explicit optional(detail::CustomInitTag, InitFn&& init) : optional() {
        std::forward<InitFn>(init)(*this);
    }

    template <class Arg, bool IsRvalueRef = std::is_rvalue_reference<Arg>::value>
    struct SelectEmplaceFromSource {
        using type = Arg;
    };

    template <class Arg> struct SelectEmplaceFromSource<Arg, true> {
        using type = typename std::conditional<
            not detail::CanDirectConstructFrom<T, Arg>::value &&
                std::is_constructible<T, T const&>::value,
            T const&, Arg>::type;
    };

    template <class Fn> T& emplaceFrom(Fn&& fn) {
        return emplaceFromImpl(
            std::forward<Fn>(fn),
            std::is_rvalue_reference<decltype(std::forward<Fn>(fn)())>{});
    }

    template <class Fn> T& emplaceFromImpl(Fn&& fn, std::false_type) {
        reset();
        T* object;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        engaged = (static_cast<void>(object = ::new (static_cast<void*>(bytes))
                                         T(std::forward<Fn>(fn)())),
                   true);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        return *object;
    }

    template <class Fn> T& emplaceFromImpl(Fn&& fn, std::true_type) {
        using Result = decltype(std::forward<Fn>(fn)());
        using Source = typename SelectEmplaceFromSource<Result>::type;
        reset();
        T* object;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        engaged = (static_cast<void>(
                       object = ::new (static_cast<void*>(bytes))
                           T(static_cast<Source>(std::forward<Fn>(fn)()))),
                   true);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        return *object;
    }

    template <class U>
    using SameTypeCopyFallback = std::integral_constant<
        bool, not std::is_lvalue_reference<U>::value &&
                  std::is_same<typename std::remove_cv<
                                   typename std::remove_reference<U>::type>::type,
                               T>::value &&
                  not detail::CanDirectConstructFrom<T, U&&>::value &&
                  std::is_constructible<T, T const&>::value>;

    template <class U>
    static T convertFallbackCxx17(U&& fallback, std::false_type) {
        return static_cast<T>(std::forward<U>(fallback));
    }

    template <class U>
    static T convertFallbackCxx17(U&& fallback, std::true_type) {
        return static_cast<T const&>(fallback);
    }

    template <class U>
    static T convertFallback(
        U&& fallback,
        std::integral_constant<detail::ValueOrAbi, detail::ValueOrAbi::cxx17>) {
        return optional::convertFallbackCxx17(std::forward<U>(fallback),
                                              SameTypeCopyFallback<U>{});
    }

    // CopyOnly 的 T 在 C++14 下不能经过非 const 按值返回的中间临时对象：仅在内部辅助函数返回
    // 引用或 T const，使外层公开返回类型仍保持 T 且落到 T(T const&) 而非已删除的 T(T&&)。用
    // ValueOrAbi 区分成员模板实例自身符号；跨标准共用的上层非版本化 inline 调用方需自行遵守
    // ODR（见文件头说明）。
    enum class FallbackKind { sameRef, sameCopyConstRef, heteroMove, heteroCopyConst };

    template <class U>
    using SelectFallbackKind = std::integral_constant<
        FallbackKind,
        SameTypeCopyFallback<U>::value
            ? FallbackKind::sameCopyConstRef
            : (not detail::CanMoveConstruct<T>::value &&
                       std::is_same<typename std::decay<U>::type, T>::value &&
                       std::is_convertible<U&&, T>::value
                   ? FallbackKind::sameRef
                   : (detail::CanMoveConstruct<T>::value
                          ? FallbackKind::heteroMove
                          : FallbackKind::heteroCopyConst))>;

    template <class U>
    static U&& convertFallbackCxx14(
        U&& fallback,
        std::integral_constant<FallbackKind, FallbackKind::sameRef>) noexcept {
        return std::forward<U>(fallback);
    }

    template <class U>
    static T const& convertFallbackCxx14(
        U&& fallback,
        std::integral_constant<FallbackKind, FallbackKind::sameCopyConstRef>) noexcept {
        return fallback;
    }

    template <class U>
    static T convertFallbackCxx14(
        U&& fallback, std::integral_constant<FallbackKind, FallbackKind::heteroMove>) {
        return static_cast<T>(std::forward<U>(fallback));
    }

    template <class U>
    static T const convertFallbackCxx14(
        U&& fallback,
        std::integral_constant<FallbackKind, FallbackKind::heteroCopyConst>) {
        T const converted(std::forward<U>(fallback));
        return converted;
    }

    template <class U>
    static auto convertFallback(
        U&& fallback,
        std::integral_constant<detail::ValueOrAbi, detail::ValueOrAbi::cxx14>)
        -> decltype(optional::convertFallbackCxx14(std::forward<U>(fallback),
                                                   SelectFallbackKind<U>{})) {
        return optional::convertFallbackCxx14(std::forward<U>(fallback),
                                              SelectFallbackKind<U>{});
    }

    template <class Source>
    void copyConstructFrom(Source const& other, std::true_type) {
        if (other.engaged) construct(other.get());
    }

    template <class Source>
    void copyConstructFrom(Source const&, std::false_type) noexcept {}

    template <class Source>
    optional& copyAssignFrom(Source const& other, std::true_type) {
        if (this == &other) return *this;
        if (not other.engaged) {
            reset();
        } else if (not engaged) {
            construct(other.get());
        } else {
            assignOver(other.get(), Relocatable{});
        }
        return *this;
    }

    template <class Source>
    optional& copyAssignFrom(Source const&, std::false_type) noexcept {
        return *this;
    }
    // 已有值时的赋值。value 可能就是 *this 里的值或它的一部分（opt = *opt、
    // opt = opt->member），也可能归 *this 的值所有（root = *root->next），先销毁再构造
    // 会读到已经销毁的对象：先在栈上构造替换对象，再销毁旧值、把替换对象放进来。
    // 构造替换对象抛出时旧值仍在、optional 仍有值；但来源若就是旧值或它的一部分（自移动
    // opt = std::move(*opt)），构造在抛出前可能已经改动了来源，留下的是改动后的值
    // （codex4#4）。只有构造不改动来源时，旧值才原样保留。
    template <class U> void assignOver(U&& value, std::true_type) {
        T replacement(std::forward<U>(value));
        reset();
        construct(static_cast<CommitSource>(replacement));
    }

    // T 既不能移动也不能复制（std::atomic、带互斥量的类型）：只能先销毁再构造，不支持
    // value 引用 *this 内部。这类类型本来也拿不出"自身的一部分"去构造另一个自己。
    template <class U> void assignOver(U&& value, std::false_type) {
        reset();
        construct(std::forward<U>(value));
    }

    // 圆括号是有意的：泛型 T 上花括号可能选中 initializer_list 构造函数。
    //
    // engaged 与 placement new 在同一个完整表达式里置位（codex4 扫描，同 codex4#3）：T 的
    // 构造函数要经隐式转换取实参时，转换出的临时对象在完整表达式末尾才析构，它的析构抛出
    // 时 T 已经构造好，optional 必须知道。
    template <class... Args> T& construct(Args&&... args) {
        T* object;
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        engaged = (static_cast<void>(object = ::new (static_cast<void*>(bytes))
                                         T(std::forward<Args>(args)...)),
                   true);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
        return *object;
    }

    T& get() noexcept { return *detail::launderPointer(reinterpret_cast<T*>(bytes)); }
    T const& get() const noexcept {
        return *detail::launderPointer(reinterpret_cast<T const*>(bytes));
    }

    T& checked() noexcept {
        CO2_CONTRACT_CHECK(engaged);
        return get();
    }

    T const& checked() const noexcept {
        CO2_CONTRACT_CHECK(engaged);
        return get();
    }

    alignas(T) unsigned char bytes[sizeof(T)];
    bool engaged{};

    friend struct detail::OptionalAccess;
};

namespace detail {

struct OptionalAccess {
    template <class T, class InitFn> static optional<T> makeCustom(InitFn&& init) {
        return optional<T>(CustomInitTag{}, std::forward<InitFn>(init));
    }

    template <class T, class Fn> static T& emplaceFrom(optional<T>& target, Fn&& fn) {
        return target.emplaceFrom(std::forward<Fn>(fn));
    }
};

} // namespace detail

// ---- 比较：语义与 std::optional 相同，空的 optional 小于任何有值的 ----

template <class T, class U>
auto operator==(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left == *right)) {
    if (left.has_value() != right.has_value()) return false;
    return not left.has_value() || static_cast<bool>(*left == *right);
}

template <class T, class U>
auto operator!=(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left != *right)) {
    if (left.has_value() != right.has_value()) return true;
    return left.has_value() && static_cast<bool>(*left != *right);
}

template <class T, class U>
auto operator<(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left < *right)) {
    return right.has_value() && (not left.has_value() || static_cast<bool>(*left < *right));
}

template <class T, class U>
auto operator>(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left > *right)) {
    return left.has_value() && (not right.has_value() || static_cast<bool>(*left > *right));
}

template <class T, class U>
auto operator<=(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left <= *right)) {
    return not left.has_value() ||
           (right.has_value() && static_cast<bool>(*left <= *right));
}

template <class T, class U>
auto operator>=(optional<T> const& left, optional<U> const& right)
    -> decltype(static_cast<bool>(*left >= *right)) {
    return not right.has_value() ||
           (left.has_value() && static_cast<bool>(*left >= *right));
}

template <class T> bool operator==(optional<T> const& value, nullopt_t) noexcept {
    return not value.has_value();
}
template <class T> bool operator==(nullopt_t, optional<T> const& value) noexcept {
    return not value.has_value();
}
template <class T> bool operator!=(optional<T> const& value, nullopt_t) noexcept {
    return value.has_value();
}
template <class T> bool operator!=(nullopt_t, optional<T> const& value) noexcept {
    return value.has_value();
}
template <class T> bool operator<(optional<T> const&, nullopt_t) noexcept {
    return false;
}
template <class T> bool operator<(nullopt_t, optional<T> const& value) noexcept {
    return value.has_value();
}
template <class T> bool operator>(optional<T> const& value, nullopt_t) noexcept {
    return value.has_value();
}
template <class T> bool operator>(nullopt_t, optional<T> const&) noexcept {
    return false;
}
template <class T> bool operator<=(optional<T> const& value, nullopt_t) noexcept {
    return not value.has_value();
}
template <class T> bool operator<=(nullopt_t, optional<T> const&) noexcept {
    return true;
}
template <class T> bool operator>=(optional<T> const&, nullopt_t) noexcept {
    return true;
}
template <class T> bool operator>=(nullopt_t, optional<T> const& value) noexcept {
    return not value.has_value();
}

template <class T, class U, detail::ComparableValue<U> = 0>
auto operator==(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left == right)) {
    return left.has_value() && static_cast<bool>(*left == right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator==(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left == *right)) {
    return right.has_value() && static_cast<bool>(left == *right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator!=(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left != right)) {
    return not left.has_value() || static_cast<bool>(*left != right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator!=(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left != *right)) {
    return not right.has_value() || static_cast<bool>(left != *right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator<(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left < right)) {
    return not left.has_value() || static_cast<bool>(*left < right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator<(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left < *right)) {
    return right.has_value() && static_cast<bool>(left < *right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator>(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left > right)) {
    return left.has_value() && static_cast<bool>(*left > right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator>(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left > *right)) {
    return not right.has_value() || static_cast<bool>(left > *right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator<=(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left <= right)) {
    return not left.has_value() || static_cast<bool>(*left <= right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator<=(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left <= *right)) {
    return right.has_value() && static_cast<bool>(left <= *right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator>=(optional<T> const& left, U const& right)
    -> decltype(static_cast<bool>(*left >= right)) {
    return left.has_value() && static_cast<bool>(*left >= right);
}
template <class T, class U, detail::ComparableValue<U> = 0>
auto operator>=(U const& left, optional<T> const& right)
    -> decltype(static_cast<bool>(left >= *right)) {
    return not right.has_value() || static_cast<bool>(left >= *right);
}

} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
