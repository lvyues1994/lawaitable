#pragma once

#include <initializer_list>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

#include "co2/config.hpp"
#include "co2/contract.hpp"
#include "co2/detail/copy_from.hpp"
#include "co2/detail/value_traits.hpp"
#include "co2/error.hpp"

// co2::Result<T>：一个操作的三种结果之一——值、错误（co2::Error）、已停止。
// CO2_AWAIT_SET(r, co2::asResult(x)) 得到它；普通的 CO2_AWAIT 不产生它，而是把错误与
// 已停止向上传播。T 可以是 void。
//
// co2::Unit：空的值类型。Task<void> 的根返回 co2::optional<co2::Unit>，与非 void 的根
// 同形。

// 使用者的类型里有总是抛出的操作（构造、析构、await_suspend 等）时，它内联进来之后本文件
// 里排在后面的语句不可达，MSVC 把 C4702 报到这里的行号上；见 config.hpp。
CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702)

namespace co2 {

struct Unit {
    friend bool operator==(Unit, Unit) noexcept { return true; }
    friend bool operator!=(Unit, Unit) noexcept { return false; }
};

template <class T> struct Result;

namespace detail {
// Result<std::initializer_list<E>> 的内部载荷传递载体：构造函数私有且仅对 Result
// 开放，避免把 std::reference_wrapper 等外部类型暴露成公开构造函数。
template <class List> struct ResultListCarrier {
    List value;
    operator List() const noexcept { return value; }

  private:
    template <class> friend struct ::co2::Result;
    explicit ResultListCarrier(List const list) noexcept : value(list) {}
};

template <class T> struct ResultValueArgument { using type = T; };
template <class E> struct ResultValueArgument<std::initializer_list<E>> {
    using Element = E;
    using List = std::initializer_list<E>;
    using type = ResultListCarrier<List>;
};
} // namespace detail

template <class T> struct Result {
  private:
    using ValueArgument = typename detail::ResultValueArgument<T>::type;
    using HasCopyOnlyFallback =
        std::integral_constant<bool, not detail::CanMoveConstruct<T>::value &&
                                         std::is_copy_constructible<T>::value>;
    using ValueByValue =
        detail::EnableTypeIf<ValueArgument, detail::CanMoveConstruct<T>::value, 0>;
    using CopyOnlyConstSource =
        detail::EnableTypeIf<ValueArgument, HasCopyOnlyFallback::value, 1>;
    using CopySource = detail::CopyFrom<Result, std::is_copy_constructible<T>::value>;
    using MoveSource = typename std::conditional<detail::CanMoveConstruct<T>::value,
                                                 T&&, T const&>::type;
    using CommitSource = typename std::conditional<
        not(detail::CanMoveConstruct<T>::value &&
            detail::IsNothrowMoveConstructible<T>::value) &&
            (detail::IsNothrowCopyConstructible<T>::value ||
             not detail::CanMoveConstruct<T>::value),
        T const&, T&&>::type;

  public:
    static_assert(std::is_object<T>::value && not std::is_array<T>::value,
                  "co2::Result<T> requires void or a non-array object type");
    static_assert(not std::is_const<T>::value && not std::is_volatile<T>::value,
                  "co2::Result<T> cannot hold cv-qualified objects");
    static_assert(not std::is_same<T, Error>::value,
                  "co2::Result<co2::Error> is not allowed: its value and its error "
                  "would be indistinguishable");

    using value_type = T;

    // 可移动载荷保留原有的按值非模板构造及其重载优先级（标量不触发 ODR 使用、支持 volatile
    // 与 V(V&) / V(volatile V&) 左值构造）。删除了移动构造的 CopyOnly 载荷回退到按 const&
    // 非模板构造，并保留可变 / volatile 左值的直接构造重载。
    //
    // 放进值的构造函数先委托给"已停止"，再在函数体里构造值，state 与 placement new
    // 写在同一个完整表达式里（codex5#5）：T 的移动 / 复制构造函数若带默认实参，那个临时
    // 对象在值构造好之后才析构。它抛出时委托的构造函数已经完成，析构函数照常运行，state
    // 已是 value，值被销毁；不委托时构造函数异常退出，析构函数不运行，值漏了。
    Result(ValueByValue value) noexcept(
        detail::IsNothrowConstructible<T, CommitSource>::value)
        : Result(Stopped{}) {
        constructFromByValue(value, detail::CanMoveConstruct<T>{});
    }

    Result(CopyOnlyConstSource const& value) noexcept(
        detail::IsNothrowCopyConstructible<T>::value)
        : Result(Stopped{}) {
        constructFromCopyOnly(value, HasCopyOnlyFallback{});
    }

    template <class V,
              typename std::enable_if<
                  not detail::CanMoveConstruct<T>::value &&
                      std::is_same<typename std::remove_cv<V>::type, T>::value &&
                      not std::is_const<V>::value &&
                      std::is_constructible<T, V&>::value,
                  int>::type = 0>
    Result(V& value) noexcept(detail::IsNothrowConstructible<T, V&>::value)
        : Result(Stopped{}) {
        constructValue(value);
    }

    // 已有的列表或显式的嵌套列表按 T 接收，参数类型不参与模板推导。
    template <class U = T>
    Result(typename detail::ResultValueArgument<U>::List const& values) noexcept
        : Result(ValueArgument(values)) {}

    // 空的 {} 仍表示空列表，普通默认构造仍不可用。CopyDisabled 没有可用的构造函数。
    template <class U = T, class = typename detail::ResultValueArgument<U>::List>
    Result(std::initializer_list<detail::CopyDisabled>) noexcept
        : Result(ValueArgument(T{})) {}

    // 保留 Result<initializer_list<int>>{1, 2}（供同一完整表达式内即时消费；作为非拥有视图，
    // 其底层数组必须活过结果的使用，见 [dcl.init.list]/6）。从裸列表推导实际元素类型，
    // 可隐式转为 Error 的元素留给错误构造函数。
    template <class U = T, class E = typename detail::ResultValueArgument<U>::Element,
              typename std::enable_if<std::is_same<T, std::initializer_list<E>>::value &&
                                          not std::is_convertible<E, Error>::value &&
                                          not std::is_convertible<E&, Error>::value &&
                                          not std::is_convertible<E const&, Error>::value,
                                      int>::type = 0>
    Result(std::initializer_list<E>&& values) noexcept : Result(ValueArgument(values)) {}

    Result(Error error) noexcept : state{State::error} { constructError(std::move(error)); }

    // 错误码枚举直接构造出"错误"，理由同 Error 的枚举构造函数。
    //
    // 例外：T 是能由这个枚举**隐式**转换得到的类类型（典型是
    // Result<std::error_code>）时构造编不过。否则 Result<std::error_code>{errc} 静默成了
    // "错误"，而调用方多半想要的是值；调用方必须写明 T{code} 或 Error{code}。
    //
    // 只看隐式转换：T 只有 explicit T(Enum) 时，枚举本来就不能隐式变成 T，Result(T)
    // 在这里不可行；若也让位，return Errc::gone; 从 Result<T> 返回错误就编不过了
    // （codex2#4）。
    //
    // 只看类类型：算术类型 T 也能由非作用域枚举隐式转换（整型提升），但那不是 T 声明了
    // 接受错误码。若不分类别一概让位，Result<int> r = my::timed_out; 就会悄悄变成
    // 值 110。
    //
    // 按实参本身的值类别判断（codex3#8），但构造函数本身按值接收（codex4#1）：按值时
    // 静态常量（static constexpr Errc fallback）只读值、不被 odr-use，类外不定义也能
    // 链接；位域里的枚举也能直接传。值类别交给下面那个删除的转发引用重载：只在实参
    // 本身（E&&）能隐式变成类类型 T 时参与，与按值的构造同为精确匹配、谁也不比谁更
    // 特殊，构造于是编不过——与 Result<std::error_code>{errc} 一样要求写明 T{code} 或
    // Error{code}。它不参与时只剩按值的这一个，照常构造出"错误"。被删除的重载从不被
    // 调用，引用也就从不绑定。
    template <class Enum, class = typename std::enable_if<
                              std::is_error_code_enum<Enum>::value>::type>
    Result(Enum const code) noexcept : Result(Error(code)) {}

    template <class E, class Enum = typename std::decay<E>::type,
              class = typename std::enable_if<
                  std::is_error_code_enum<Enum>::value && std::is_class<T>::value &&
                  std::is_convertible<E&&, T>::value>::type>
    Result(E&& code) = delete;

    static Result stopped() noexcept { return Result(Stopped{}); }

    // T 不可复制时这不是复制构造函数，Result 也就不可复制（见 CopyFrom）。按分支派发：
    // 消费方显式实例化 template struct Result<T>; 时，被替换成占位类型的构造函数体也合法。
    Result(CopySource const& other) : Result(Stopped{}) {
        copyConstructFrom(other, std::is_copy_constructible<T>{});
    }

    Result(Result&& other) noexcept(
        detail::IsNothrowConstructible<T, MoveSource>::value)
        : Result(Stopped{}) {
        if (other.state == State::value)
            constructValue(static_cast<MoveSource>(other.storage.value));
        else if (other.state == State::error)
            constructError(std::move(other.storage.error));
    }

    // 按值接收（先构造替换副本 other，天然保持自别名安全），再销毁旧值并按 CommitSource
    // 放进存储：移动不抛就移动；移动可能抛而复制不抛（或只可复制）就用复制。
    Result& operator=(Result other) noexcept(
        detail::IsNothrowConstructible<T, MoveSource>::value &&
        detail::IsNothrowConstructible<T, CommitSource>::value) {
        destroy();
        state = State::stopped;
        if (other.state == State::value)
            constructValue(static_cast<CommitSource>(other.storage.value));
        else if (other.state == State::error)
            constructError(std::move(other.storage.error));
        return *this;
    }

    ~Result() { destroy(); }

    bool hasValue() const noexcept { return state == State::value; }
    bool hasError() const noexcept { return state == State::error; }
    bool isStopped() const noexcept { return state == State::stopped; }
    explicit operator bool() const noexcept { return state == State::value; }

    // 前置条件：hasValue()。
    T& value() & noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return storage.value;
    }

    T const& value() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return storage.value;
    }

    T&& value() && noexcept {
        CO2_CONTRACT_CHECK(state == State::value);
        return std::move(storage.value);
    }

    // 前置条件：hasError()。
    Error const& error() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return storage.error;
    }

    Error&& error() && noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return std::move(storage.error);
    }

  private:
    struct Stopped {};
    enum class State : unsigned char { value, error, stopped };

    explicit Result(Stopped) noexcept : state{State::stopped} {}

    void destroy() noexcept {
        if (state == State::value)
            storage.value.~T();
        else if (state == State::error)
            storage.error.~Error();
    }

    template <class Source>
    void constructFromByValue(Source& value, std::true_type) {
        constructValue(decodeByValue(value, std::is_same<ValueArgument, T>{}));
    }

    template <class Source>
    void constructFromByValue(Source&, std::false_type) noexcept {}

    template <class Source>
    static CommitSource decodeByValue(Source& value, std::true_type) noexcept {
        return static_cast<CommitSource>(value);
    }

    template <class Source>
    static Source&& decodeByValue(Source& value, std::false_type) noexcept {
        return std::move(value);
    }

    template <class Source>
    void constructFromCopyOnly(Source const& value, std::true_type) {
        constructValue(value);
    }

    template <class Source>
    void constructFromCopyOnly(Source const&, std::false_type) noexcept {}

    template <class Source>
    void copyConstructFrom(Source const& other, std::true_type) {
        if (other.state == State::value)
            constructValue(other.storage.value);
        else if (other.state == State::error)
            constructError(other.storage.error);
    }

    template <class Source>
    void copyConstructFrom(Source const&, std::false_type) noexcept {}

    template <class Source> void constructValue(Source&& source) {
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winit-list-lifetime"
#endif
        state = (static_cast<void>(::new (static_cast<void*>(
                     std::addressof(storage.value))) T(std::forward<Source>(source))),
                 State::value);
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
    }

    template <class Source> void constructError(Source&& source) noexcept {
        state = (static_cast<void>(::new (static_cast<void*>(std::addressof(
                     storage.error))) Error{std::forward<Source>(source)}),
                 State::error);
    }

    union Storage {
        Storage() noexcept {}
        ~Storage() {}
        T value;
        Error error;
    } storage;
    State state;
};

#if CO2_CPLUSPLUS >= 201703L
template <class T> Result(T) -> Result<T>;
#endif

template <> struct Result<void> {
    using value_type = void;

    Result() noexcept : state{State::value} {}

    Result(Error error) noexcept : state{State::error} {
        ::new (static_cast<void*>(std::addressof(storage.error))) Error{std::move(error)};
    }

    template <class Enum, class = typename std::enable_if<
                              std::is_error_code_enum<Enum>::value>::type>
    Result(Enum const code) noexcept : Result(Error(code)) {}

    static Result stopped() noexcept { return Result(Stopped{}); }

    Result(Result const& other) noexcept : state{other.state} {
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{other.storage.error};
    }

    Result(Result&& other) noexcept : state{other.state} {
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{std::move(other.storage.error)};
    }

    Result& operator=(Result other) noexcept {
        destroy();
        state = other.state;
        if (state == State::error)
            ::new (static_cast<void*>(std::addressof(storage.error)))
                Error{std::move(other.storage.error)};
        return *this;
    }

    ~Result() { destroy(); }

    bool hasValue() const noexcept { return state == State::value; }
    bool hasError() const noexcept { return state == State::error; }
    bool isStopped() const noexcept { return state == State::stopped; }
    explicit operator bool() const noexcept { return state == State::value; }

    // 前置条件：hasValue()。
    void value() const noexcept { CO2_CONTRACT_CHECK(state == State::value); }

    // 前置条件：hasError()。
    Error const& error() const& noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return storage.error;
    }

    Error&& error() && noexcept {
        CO2_CONTRACT_CHECK(state == State::error);
        return std::move(storage.error);
    }

  private:
    struct Stopped {};
    enum class State : unsigned char { value, error, stopped };

    explicit Result(Stopped) noexcept : state{State::stopped} {}

    void destroy() noexcept {
        if (state == State::error) storage.error.~Error();
    }

    union Storage {
        Storage() noexcept {}
        ~Storage() {}
        Error error;
    } storage;
    State state;
};

// 布局钉死（与 Error 一起）：两种构建下大小相同。
static_assert(sizeof(Result<int>) == sizeof(Error) + alignof(Error),
              "co2::Result<int> must be an Error plus one alignment unit in both builds");
static_assert(sizeof(Result<void>) == sizeof(Error) + alignof(Error),
              "co2::Result<void> must be an Error plus one alignment unit in both builds");

} // namespace co2

CO2_DETAIL_MSVC_WARNING_POP
