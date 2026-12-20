// 三种完成方式用到的词汇类型：co2::optional<T>、co2::Error、co2::Completion、
// co2::Result<T> 与 co2::Unit。这里只测类型本身，不涉及协程。

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "co2/completion.hpp"
#include "co2/detail/result_storage.hpp"
#include "co2/error.hpp"
#include "co2/optional.hpp"
#include "co2/result.hpp"
#include "sample_errc.hpp"

// 非作用域的错误码枚举（asio 的 basic_errors 就是这种写法）：能隐式转成 int、long。
namespace legacy {
enum basic_errors { timed_out = 110 };
inline std::error_code make_error_code(basic_errors const code) noexcept {
    return std::error_code{static_cast<int>(code), std::generic_category()};
}
} // namespace legacy

namespace std {
template <> struct is_error_code_enum<legacy::basic_errors> : true_type {};
} // namespace std

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

// 统计存活对象数：每次构造 +1，每次析构 -1。
struct Tracked {
    explicit Tracked(int& live_) noexcept : live{&live_} { ++*live; }
    Tracked(Tracked const& other) noexcept : live{other.live} { ++*live; }
    Tracked& operator=(Tracked const&) = delete;
    ~Tracked() { --*live; }

    int* live;
};

// ---------------------------------------------------------------------------
// optional

void anEmptyOptionalHasNoValue() {
    auto const byDefault = co2::optional<int>{};
    co2::optional<int> const fromNullopt = co2::nullopt;
    CHECK(not byDefault.has_value());
    CHECK(not byDefault);
    CHECK(not fromNullopt.has_value());
    CHECK(byDefault == co2::nullopt);
    CHECK(co2::nullopt == byDefault);
    CHECK(byDefault == fromNullopt);
    CHECK(byDefault.value_or(7) == 7);
}

void anOptionalConvertsFromAndComparesWithItsValue() {
    co2::optional<int> answer = 42;
    CHECK(answer.has_value());
    CHECK(answer);
    CHECK(*answer == 42);
    CHECK(answer.value() == 42);
    CHECK(answer == 42);
    CHECK(42 == answer);
    CHECK(answer != 41);
    CHECK(answer != co2::nullopt);
    CHECK(answer.value_or(7) == 42);

    *answer = 43;
    CHECK(answer == 43);

    co2::optional<std::string> text = std::string{"abc"};
    CHECK(text->size() == 3U);
    CHECK(text == std::string{"abc"});
}

void anOptionalOwnsExactlyOneValue() {
    auto live = 0;
    {
        co2::optional<Tracked> first = Tracked{live};
        CHECK(live == 1);

        auto copy = first;
        CHECK(live == 2);

        // 与 std 一致：被移动的一方仍然有值。
        auto moved = std::move(copy);
        CHECK(live == 3);
        CHECK(copy.has_value());

        moved.reset();
        CHECK(live == 2);
        CHECK(not moved.has_value());
        moved.reset();
        CHECK(live == 2);

        moved.emplace(live);
        CHECK(live == 3);
        moved.emplace(live);
        CHECK(live == 3);

        moved = co2::nullopt;
        CHECK(live == 2);

        moved = first;
        CHECK(live == 3);
        moved = std::move(first);
        CHECK(live == 3);
        moved = Tracked{live};
        CHECK(live == 3);
    }
    CHECK(live == 0);
}

void anOptionalHoldsMoveOnlyValues() {
    co2::optional<std::unique_ptr<int>> owner = std::unique_ptr<int>{new int{5}};
    CHECK(owner.has_value());
    CHECK(**owner == 5);

    auto moved = std::move(owner);
    CHECK(**moved == 5);
    CHECK(owner.has_value() && *owner == nullptr);

    auto taken = *std::move(moved);
    CHECK(*taken == 5);
    auto const fallback =
        co2::optional<std::unique_ptr<int>>{}.value_or(std::unique_ptr<int>{});
    CHECK(fallback == nullptr);
}

void optionalsOrderLikeStdOptional() {
    auto const empty = co2::optional<int>{};
    co2::optional<int> const one = 1;
    co2::optional<int> const two = 2;

    // 空的 optional 小于任何有值的。
    CHECK(empty < one);
    CHECK(one > empty);
    CHECK(empty <= empty);
    CHECK(empty >= empty);
    CHECK(one < two);
    CHECK(two >= one);
    CHECK(one != two);
    CHECK(not(one == empty));

    CHECK(empty < 0);
    CHECK(not(empty >= 0));
    CHECK(one >= 1);
    CHECK(one <= 1);
    CHECK(0 < one);
    CHECK(2 > one);
    CHECK(empty != 0);

    CHECK(not(empty < co2::nullopt));
    CHECK(co2::nullopt < one);
    CHECK(one > co2::nullopt);
    CHECK(empty <= co2::nullopt);
    CHECK(co2::nullopt >= empty);

    // 不同的值类型之间也能比较。
    CHECK(co2::optional<long>{1L} == one);
}

// ---------------------------------------------------------------------------
// Error

#if defined(__x86_64__) && (defined(__GLIBCXX__) || defined(_LIBCPP_VERSION))
// 错误码的两个字段与 exception_ptr 共用存储：Error 不比 error_code 大。
static_assert(sizeof(co2::Error) == sizeof(std::error_code),
              "co2::Error must stay as small as std::error_code");
#endif

// 只有 std::error_code 与错误码枚举能隐式变成 Error。
static_assert(not std::is_convertible<int, co2::Error>::value,
              "an integer must not convert to co2::Error");
static_assert(not std::is_convertible<std::exception_ptr, co2::Error>::value,
              "capturing an exception as co2::Error must be explicit");

// 装异常的那一半只在有异常的构建里存在（config.hpp 的 CO2_HAS_EXCEPTIONS）。
template <class E, class = void> struct HasExceptionAccessor : std::false_type {};
template <class E>
struct HasExceptionAccessor<
    E, decltype(static_cast<void>(std::declval<E const&>().exception()))>
    : std::true_type {};

static_assert(HasExceptionAccessor<co2::Error>::value == (CO2_HAS_EXCEPTIONS != 0),
              "Error::exception() exists exactly when the build has exceptions");
static_assert(std::is_constructible<co2::Error, std::exception_ptr>::value ==
                  (CO2_HAS_EXCEPTIONS != 0),
              "an Error captures an exception exactly when the build has exceptions");

bool acceptsError(co2::Error const& error, std::error_code const expected) {
    return error.code() == expected;
}

void anErrorHoldsACode() {
    co2::Error const error = std::make_error_code(std::errc::timed_out);
    CHECK(error.code() == std::errc::timed_out);
#if CO2_HAS_EXCEPTIONS
    CHECK(error.exception() == nullptr);
#endif
}

void anErrorConvertsFromAnErrorCodeEnum() {
    co2::Error const error = sample::Errc::retry_later;
    CHECK(error.code() == sample::Errc::retry_later);
    CHECK(error.code().message() == "retry later");
    CHECK(acceptsError(sample::Errc::gone, sample::Errc::gone));
}

void errorCodesCopyMoveAndAssign() {
    co2::Error first = sample::Errc::retry_later;
    co2::Error second = sample::Errc::gone;

    auto copy = first;
    CHECK(copy.code() == sample::Errc::retry_later);
    CHECK(first.code() == sample::Errc::retry_later);

    auto moved = std::move(copy);
    CHECK(moved.code() == sample::Errc::retry_later);

    moved = second;
    CHECK(moved.code() == sample::Errc::gone);

    second = std::move(first);
    CHECK(second.code() == sample::Errc::retry_later);
}

#if CO2_HAS_EXCEPTIONS
void anErrorHoldsAnException() {
    auto const error = co2::Error{std::make_exception_ptr(std::runtime_error{"boom"})};
    CHECK(error.code() == co2::Errc::unhandled_exception);
    CHECK(std::strcmp(error.code().category().name(), "co2") == 0);
    CHECK(error.code().message() == "unhandled exception");
    CHECK(error.exception() != nullptr);
}

void raiseRethrowsTheOriginalExceptionOrThrowsSystemError() {
    auto const captured =
        co2::Error{std::make_exception_ptr(std::runtime_error{"boom"})};
    auto sawOriginal = false;
    try {
        captured.raise();
    } catch (std::runtime_error const& exception) {
        sawOriginal = std::strcmp(exception.what(), "boom") == 0;
    }
    CHECK(sawOriginal);

    co2::Error const code = sample::Errc::gone;
    auto sawSystemError = false;
    try {
        code.raise();
    } catch (std::system_error const& exception) {
        sawSystemError = exception.code() == sample::Errc::gone;
    }
    CHECK(sawSystemError);
}

void errorsCopyMoveAndAssignAcrossBothKinds() {
    auto exception = co2::Error{std::make_exception_ptr(std::runtime_error{"boom"})};
    co2::Error code = sample::Errc::retry_later;

    auto copy = exception;
    CHECK(copy.exception() == exception.exception());

    // 被移动的一方只保证还能析构和赋值：它的内容取决于标准库的 exception_ptr 移动之后
    // 留下什么，这里不检查。
    auto moved = std::move(copy);
    CHECK(moved.exception() == exception.exception());

    moved = code;
    CHECK(moved.code() == sample::Errc::retry_later);
    CHECK(moved.exception() == nullptr);

    code = exception;
    CHECK(code.exception() == exception.exception());
}
#endif

// ---------------------------------------------------------------------------
// Completion

void aCompletionIsExactlyOneOfThreeKinds() {
    auto const value = co2::Completion::value();
    CHECK(value.isValue() && not value.isStopped() && not value.hasError());

    auto const stopped = co2::Completion::stopped();
    CHECK(stopped.isStopped() && not stopped.isValue() && not stopped.hasError());

    auto failed = co2::Completion::error(sample::Errc::gone);
    CHECK(failed.hasError() && not failed.isValue() && not failed.isStopped());
    CHECK(failed.error().code() == sample::Errc::gone);

    auto copy = failed;
    CHECK(copy.hasError() && copy.error().code() == sample::Errc::gone);

    copy = stopped;
    CHECK(copy.isStopped());
    copy = std::move(failed);
    CHECK(copy.hasError());

    co2::Error const taken = std::move(copy).error();
    CHECK(taken.code() == sample::Errc::gone);
}

// ---------------------------------------------------------------------------
// Result 与 Unit

co2::Result<int> parse(int const input) {
    if (input < 0) return sample::Errc::gone; // 错误码枚举直接构造出"错误"
    if (input == 0) return co2::Result<int>::stopped();
    return input * 2;
}

void aResultIsAValueAnErrorOrStopped() {
    auto const value = parse(21);
    CHECK(value.hasValue() && not value.hasError() && not value.isStopped());
    CHECK(value);
    CHECK(value.value() == 42);

    auto const error = parse(-1);
    CHECK(error.hasError() && not error.hasValue() && not error.isStopped());
    CHECK(not error);
    CHECK(error.error().code() == sample::Errc::gone);

    auto const stopped = parse(0);
    CHECK(stopped.isStopped() && not stopped.hasValue() && not stopped.hasError());
    CHECK(not stopped);
}

void aResultOwnsExactlyOneValue() {
    auto live = 0;
    {
        co2::Result<Tracked> first = Tracked{live};
        CHECK(live == 1);

        auto copy = first;
        CHECK(live == 2);

        auto moved = std::move(copy);
        CHECK(live == 3);

        moved = co2::Result<Tracked>::stopped();
        CHECK(live == 2);
        CHECK(moved.isStopped());

        moved = co2::Error{sample::Errc::retry_later};
        CHECK(live == 2);
        CHECK(moved.hasError());

        moved = first;
        CHECK(live == 3);
        CHECK(moved.hasValue());
    }
    CHECK(live == 0);
}

void aResultHoldsMoveOnlyValuesAndVoid() {
    co2::Result<std::unique_ptr<int>> owner = std::unique_ptr<int>{new int{5}};
    auto moved = std::move(owner);
    auto taken = std::move(moved).value();
    CHECK(*taken == 5);

    auto const done = co2::Result<void>{};
    CHECK(done.hasValue());
    done.value();

    co2::Result<void> failed = sample::Errc::retry_later;
    CHECK(failed.hasError());
    CHECK(failed.error().code() == sample::Errc::retry_later);

    failed = co2::Result<void>::stopped();
    CHECK(failed.isStopped());
    failed = done;
    CHECK(failed.hasValue());
}

void anOptionalValueAssignmentHandlesSelfAliasing() {
    // 64 个字符：超出短字符串优化，旧值销毁后读它会读到已释放的堆内存（ASan 可见）。
    co2::optional<std::string> text = std::string(64U, 'a');
    text = *text;
    CHECK(text.has_value());
    CHECK(*text == std::string(64U, 'a'));

    text = std::move(*text);
    CHECK(text.has_value());
    CHECK(*text == std::string(64U, 'a'));

    co2::optional<std::string> sub = std::string(64U, 'b');
    sub = sub->substr(0U, 32U);
    CHECK(*sub == std::string(32U, 'b'));

    struct Pair {
        std::string first;
        std::string second;
    };
    co2::optional<Pair> pair = Pair{std::string(32U, 'x'), std::string(32U, 'y')};
    pair = Pair{pair->second, pair->first};
    CHECK(pair->first == std::string(32U, 'y'));
    CHECK(pair->second == std::string(32U, 'x'));
}

// 复制 noexcept、移动可能抛出的 T（codex3#1）：两边都有值的复制赋值与值赋值先复制出
// 替换对象，销毁旧值之后要用复制而不是会抛的移动把它放进来，否则抛出时目标变空。
// 关异常的构建里移动不能真的抛，就数它被调用了几次。
int throwingMoves = 0;

struct CopyNoexceptMoveMayThrow {
    explicit CopyNoexceptMoveMayThrow(int value_) noexcept : value{value_} {}
    CopyNoexceptMoveMayThrow(CopyNoexceptMoveMayThrow const& other) noexcept
        : value{other.value} {}
    CopyNoexceptMoveMayThrow(CopyNoexceptMoveMayThrow&& other) noexcept(false)
        : value{other.value} {
        ++throwingMoves;
#if CO2_HAS_EXCEPTIONS
        throw std::runtime_error{"move"};
#endif
    }
    CopyNoexceptMoveMayThrow& operator=(CopyNoexceptMoveMayThrow const&) = delete;

    int value;
};

void assignmentDoesNotLoseTheTargetWhenOnlyTheMoveMayThrow() {
    co2::optional<CopyNoexceptMoveMayThrow> target;
    target.emplace(1);
    co2::optional<CopyNoexceptMoveMayThrow> source;
    source.emplace(10);
    target = source; // 复制赋值
    CHECK(target.has_value() && target->value == 10);

    CopyNoexceptMoveMayThrow const value{20};
    target = value; // 值赋值
    CHECK(target.has_value() && target->value == 20);
    CHECK(throwingMoves == 0);
}

// 不能移动的 T 仍然能从 U 赋值（退回"先销毁再构造"）。
void anOptionalOfANonMovableTypeAcceptsValueAssignment() {
    static_assert(not std::is_move_constructible<std::atomic<int>>::value,
                  "the test needs a type that cannot be moved");
    co2::optional<std::atomic<int>> counter;
    counter = 5;
    CHECK(counter.has_value());
    CHECK(counter->load() == 5);
    counter = 7;
    CHECK(counter->load() == 7);
}

void aResultStorageAssignmentHandlesSelfAliasing() {
    co2::detail::ResultStorage<std::string> stored;
    stored = std::string(64U, 'c');
    stored = std::move(stored.get());
    CHECK(stored.hasValue());
    CHECK(stored.get() == std::string(64U, 'c'));
}

void aResultOfErrorCodeRequiresExplicitDisambiguationAndSupportsRvalueError() {
    // Result<std::error_code> 的值本身就是错误码：枚举不能静默地构造出"错误"。
    static_assert(
        not std::is_convertible<sample::Errc, co2::Result<std::error_code>>::value,
        "an error_code enum must not silently construct an error Result<std::error_code>");

    co2::Result<std::error_code> const asValue{std::error_code{sample::Errc::gone}};
    CHECK(asValue.hasValue());
    CHECK(asValue.value() == sample::Errc::gone);

    co2::Result<std::error_code> asError{co2::Error{sample::Errc::retry_later}};
    CHECK(asError.hasError());
    co2::Error movedError = std::move(asError).error();
    CHECK(movedError.code() == sample::Errc::retry_later);

    co2::Result<void> voidFailed = sample::Errc::gone;
    co2::Error movedVoidError = std::move(voidFailed).error();
    CHECK(movedVoidError.code() == sample::Errc::gone);
}

// 算术类型的 T：非作用域错误码枚举照样构造出"错误"，不会经整型转换变成值。
void anUnscopedErrorEnumStillMakesAnErrorForArithmeticValues() {
    co2::Result<int> const asInt = legacy::timed_out;
    CHECK(asInt.hasError());
    CHECK(asInt.error().code() == legacy::timed_out);

    co2::Result<long> const asLong = legacy::timed_out;
    CHECK(asLong.hasError());

    co2::Result<int> const explicitValue{static_cast<int>(legacy::timed_out)};
    CHECK(explicitValue.hasValue());
    CHECK(explicitValue.value() == 110);
}

// T 只能由错误码枚举显式构造：枚举不会隐式变成 T，return Errc::gone 照常返回错误
// （codex2#4；877c738 曾让它编不过）。T 能由枚举隐式构造时仍然二义，见上面的
// Result<std::error_code>。
struct ExplicitFromErrc {
    explicit ExplicitFromErrc(sample::Errc const from) noexcept : code{from} {}
    sample::Errc code;
};

struct ImplicitFromErrc {
    ImplicitFromErrc(sample::Errc const from) noexcept : code{from} {}
    sample::Errc code;
};

co2::Result<ExplicitFromErrc> loadExplicit() { return sample::Errc::gone; }

static_assert(std::is_convertible<sample::Errc, co2::Result<ExplicitFromErrc>>::value,
              "an explicit-only T leaves the error_code enum constructor in place");
static_assert(
    not std::is_constructible<co2::Result<ImplicitFromErrc>, sample::Errc>::value,
    "an implicitly constructible T still makes the enum ambiguous");

// T 只能由某一种值类别的枚举隐式构造（codex3#8）：按实参本身的值类别判断。实参能隐式
// 变成 T 时与 ImplicitFromErrc 一样二义；不能时照常构造出"错误"。
struct ImplicitFromErrcRvalue {
    ImplicitFromErrcRvalue(sample::Errc&& from) noexcept : code{from} {}
    sample::Errc code;
};

struct ImplicitFromErrcLvalue {
    ImplicitFromErrcLvalue(sample::Errc& from) noexcept : code{from} {}
    sample::Errc code;
};

static_assert(
    not std::is_constructible<co2::Result<ImplicitFromErrcRvalue>, sample::Errc>::value,
    "a T implicitly constructible from an rvalue enum makes an rvalue enum ambiguous");
static_assert(
    not std::is_constructible<co2::Result<ImplicitFromErrcLvalue>, sample::Errc&>::value,
    "a T implicitly constructible from an lvalue enum makes an lvalue enum ambiguous");

void anErrorEnumMakesAnErrorWhenTCannotTakeThatValueCategory() {
    sample::Errc lvalue = sample::Errc::gone;
    co2::Result<ImplicitFromErrcRvalue> const fromLvalue{lvalue};
    CHECK(fromLvalue.hasError() && fromLvalue.error().code() == sample::Errc::gone);
    co2::Result<ImplicitFromErrcLvalue> const fromRvalue{sample::Errc::retry_later};
    CHECK(fromRvalue.hasError() &&
          fromRvalue.error().code() == sample::Errc::retry_later);
    sample::Errc const constLvalue = sample::Errc::gone;
    co2::Result<ImplicitFromErrcLvalue> const fromConst{constLvalue};
    CHECK(fromConst.hasError());
}

// 类内的静态枚举常量（类外不定义）与位域里的枚举（codex4#1）：枚举构造函数按值接收，
// 只读值，不 odr-use 常量，也不绑定位域。1b6ab7a 用转发引用接收，前者在 -O0 下链接
// 失败（undefined reference），后者编译失败。
struct StatusWithFallback {
    static constexpr sample::Errc fallback = sample::Errc::gone;
    static constexpr legacy::basic_errors legacyFallback = legacy::timed_out;
};

struct PackedStatus {
    legacy::basic_errors code : 8;
};

co2::Result<int> loadFallback() { return StatusWithFallback::fallback; }
co2::Result<int> loadLegacyFallback() { return StatusWithFallback::legacyFallback; }

void anErrorEnumConstantOrBitFieldMakesAnError() {
    auto const fallback = loadFallback();
    CHECK(fallback.hasError() && fallback.error().code() == sample::Errc::gone);
    auto const legacyFallback = loadLegacyFallback();
    CHECK(legacyFallback.hasError() &&
          legacyFallback.error().code() == legacy::timed_out); // 不是值 110

    PackedStatus packed{legacy::timed_out}; // 非 const：转发引用推导出 basic_errors&
    co2::Result<int> const fromBitField{packed.code};
    CHECK(fromBitField.hasError() && fromBitField.error().code() == legacy::timed_out);
}

void anErrorEnumMakesAnErrorWhenTIsOnlyExplicitlyConstructibleFromIt() {
    auto const loaded = loadExplicit();
    CHECK(loaded.hasError());
    CHECK(loaded.error().code() == sample::Errc::gone);

    co2::Result<ExplicitFromErrc> const asValue{
        ExplicitFromErrc{sample::Errc::retry_later}};
    CHECK(asValue.hasValue() && asValue.value().code == sample::Errc::retry_later);
}

void unitIsAnEmptyValue() {
    CHECK(co2::Unit{} == co2::Unit{});
    CHECK(not(co2::Unit{} != co2::Unit{}));
    co2::optional<co2::Unit> const done = co2::Unit{};
    CHECK(done.has_value());
    CHECK(done == co2::Unit{});
}

// 就地构造与 operator-> 取的是对象的真实地址（codex#14）：值类型重载了 operator&
// （返回别处，或者干脆删掉）时，Result 与 optional 都不能经过它。
struct AddressDecoy {
    int value;
};
AddressDecoy decoyTarget{-1};

struct RedirectsItsAddress {
    explicit RedirectsItsAddress(int value_) noexcept : value{value_} {}
    // 重载的 operator& 指向别处：经它就地构造会把对象建到 decoyTarget 上。
    AddressDecoy* operator&() noexcept { return &decoyTarget; }
    AddressDecoy const* operator&() const noexcept { return &decoyTarget; }

    int value;
};

struct NoAddressOf {
    explicit NoAddressOf(int value_) noexcept : value{value_} {}
    void operator&() const = delete;

    int value;
};

void resultsAndOptionalsIgnoreAnOverloadedAddressOf() {
    co2::Result<RedirectsItsAddress> redirected{RedirectsItsAddress{7}};
    CHECK(redirected.hasValue() && redirected.value().value == 7);
    CHECK(decoyTarget.value == -1);
    auto copied = redirected;
    auto moved = std::move(copied);
    moved = std::move(redirected);
    CHECK(moved.value().value == 7 && decoyTarget.value == -1);

    // 删掉 operator& 的类型：任何一处经过它都编译不过。
    co2::Result<NoAddressOf> result{NoAddressOf{3}};
    auto resultCopy = result;
    auto resultMoved = std::move(resultCopy);
    resultMoved = std::move(result);
    CHECK(resultMoved.value().value == 3);

    co2::optional<NoAddressOf> optional{NoAddressOf{4}};
    CHECK(optional->value == 4);
    auto const& constOptional = optional;
    CHECK(constOptional->value == 4);
}

// 复制特征如实反映 T（codex#15）：T 不可复制时 optional<T> / Result<T> 也不可复制。
// vector 扩容按 move_if_noexcept 选择：移动可能抛出、又"看起来可复制"时会选中复制，
// 实例化一个编不过的复制构造。
struct MoveMayThrow {
    explicit MoveMayThrow(int value_) noexcept : value{value_} {}
    MoveMayThrow(MoveMayThrow const&) = delete;
    MoveMayThrow& operator=(MoveMayThrow const&) = delete;
    MoveMayThrow(MoveMayThrow&& other) noexcept(false) : value{other.value} {}
    MoveMayThrow& operator=(MoveMayThrow&&) = delete;
    ~MoveMayThrow() = default;

    int value;
};

static_assert(not std::is_copy_constructible<co2::optional<MoveMayThrow>>::value,
              "optional<T> is not copyable when T is not");
static_assert(not std::is_copy_assignable<co2::optional<MoveMayThrow>>::value,
              "optional<T> is not copy-assignable when T is not copyable");
static_assert(std::is_move_constructible<co2::optional<MoveMayThrow>>::value,
              "optional<T> is still movable");
static_assert(not std::is_copy_constructible<co2::optional<std::unique_ptr<int>>>::value,
              "optional<unique_ptr> is not copyable");
static_assert(std::is_copy_constructible<co2::optional<std::string>>::value &&
                  std::is_copy_assignable<co2::optional<std::string>>::value,
              "optional<T> is copyable when T is");
static_assert(not std::is_copy_constructible<co2::Result<MoveMayThrow>>::value,
              "Result<T> is not copyable when T is not");
static_assert(not std::is_copy_assignable<co2::Result<MoveMayThrow>>::value,
              "Result<T> is not copy-assignable when T is not copyable");
static_assert(std::is_move_constructible<co2::Result<MoveMayThrow>>::value &&
                  std::is_move_assignable<co2::Result<MoveMayThrow>>::value,
              "Result<T> is still movable");
static_assert(not std::is_copy_constructible<co2::Result<std::unique_ptr<int>>>::value,
              "Result<unique_ptr> is not copyable");
static_assert(std::is_copy_constructible<co2::Result<std::string>>::value &&
                  std::is_copy_assignable<co2::Result<std::string>>::value,
              "Result<T> is copyable when T is");
static_assert(std::is_copy_constructible<co2::Result<void>>::value,
              "Result<void> is copyable");
// 布局不因此改变。
static_assert(sizeof(co2::optional<MoveMayThrow>) == 2 * sizeof(int),
              "optional<T> is still a T plus a flag");

void containersOfNonCopyableOptionalsAndResultsGrowByMoving() {
    std::vector<co2::optional<MoveMayThrow>> optionals;
    optionals.emplace_back(MoveMayThrow{1});
    optionals.reserve(16); // 修复前：选中复制构造，编译失败
    optionals.emplace_back(MoveMayThrow{2});
    CHECK(optionals.size() == 2U && optionals[0]->value == 1 && optionals[1]->value == 2);

    std::vector<co2::Result<MoveMayThrow>> results;
    results.emplace_back(MoveMayThrow{3});
    results.reserve(16);
    CHECK(results.size() == 1U && results[0].value().value == 3);
}

// opt = {} 清空，与 std::optional 相同（codex2#3）：不可复制的 T 曾因 CopyDisabled 参与
// 重载决议而二义；标量 T 曾选中赋值模板，得到一个值初始化的 T（cb51fc2 起）。
template <class T> bool bracesClear(T value) {
    co2::optional<T> engaged{std::move(value)};
    engaged = {};
    co2::optional<T> empty;
    empty = {};
    return not engaged.has_value() && not empty.has_value();
}

void bracesClearAnOptional() {
    CHECK(bracesClear(std::unique_ptr<int>{new int{5}}));
    CHECK(bracesClear(MoveMayThrow{6}));
    CHECK(bracesClear(7));
    CHECK(bracesClear(std::string{"eight"}));
    co2::optional<int> assigned;
    assigned = 9; // 标量的值赋值照常可用
    CHECK(assigned.has_value() && *assigned == 9);
}

// 从别的类型的值赋值（codex4#2）：o = 42 先销毁再直接构造，不经过替换对象。T(int)
// noexcept、T 的复制 / 移动会抛时，赋值不抛、得到 42。6bcacee 让删除了移动构造的 T 也走
// 替换对象（复制抛出、o 变空）；可移动的 T 从 1eb028c 起就如此（移动抛出、o 变空）。
// 关异常的构建里复制 / 移动不能真的抛，就数它们被调用了几次。
bool relocationsArmed = false;
int armedRelocations = 0;

void relocateOrThrow() noexcept(false) {
    if (not relocationsArmed) return;
    ++armedRelocations;
#if CO2_HAS_EXCEPTIONS
    throw std::runtime_error{"relocation"};
#endif
}

struct ThrowingCopyFromInt {
    explicit ThrowingCopyFromInt(int v) noexcept : value{v} {}
    ThrowingCopyFromInt(ThrowingCopyFromInt const& other) noexcept(false)
        : value{other.value} {
        relocateOrThrow();
    }
    ThrowingCopyFromInt(ThrowingCopyFromInt&&) = delete;
    int value;
};

struct ThrowingMoveFromInt {
    explicit ThrowingMoveFromInt(int v) noexcept : value{v} {}
    ThrowingMoveFromInt(ThrowingMoveFromInt const& other) noexcept(false)
        : value{other.value} {
        relocateOrThrow();
    }
    ThrowingMoveFromInt(ThrowingMoveFromInt&& other) noexcept(false)
        : value{other.value} {
        relocateOrThrow();
    }
    int value;
};

template <class T> bool assignsAnIntDirectly() {
    co2::optional<T> target;
    target.emplace(3);
    armedRelocations = 0;
    relocationsArmed = true;
#if CO2_HAS_EXCEPTIONS
    try {
        target = 42;
    } catch (std::runtime_error const&) {
    }
#else
    target = 42;
#endif
    relocationsArmed = false;
    return armedRelocations == 0 && target.has_value() && target->value == 42;
}

void assignmentFromAnotherTypeConstructsInPlace() {
    CHECK(assignsAnIntDirectly<ThrowingCopyFromInt>());
    CHECK(assignsAnIntDirectly<ThrowingMoveFromInt>());
}

// 删除了移动构造、但可复制的 T：optional 的移动构造 / 移动赋值退回复制，opt = {} 照常
// 清空（codex3#7，与 std::optional 一致）。
struct CopyOnly {
    explicit CopyOnly(int v) : value{v} {}
    CopyOnly(CopyOnly const&) = default;
    CopyOnly(CopyOnly&&) = delete;
    CopyOnly& operator=(CopyOnly const&) = default;
    CopyOnly& operator=(CopyOnly&&) = delete;
    int value;
};

static_assert(std::is_move_constructible<co2::optional<CopyOnly>>::value &&
                  std::is_move_assignable<co2::optional<CopyOnly>>::value,
              "a copy-only value still lets the optional be moved, by copying");

void anOptionalOfACopyOnlyTypeMovesByCopying() {
    co2::optional<CopyOnly> source;
    source.emplace(6);
    co2::optional<CopyOnly> moved{std::move(source)};
    CHECK(moved.has_value() && moved->value == 6);
    CHECK(source.has_value() && source->value == 6); // 退回复制，来源不变

    co2::optional<CopyOnly> target;
    target = std::move(moved); // 目标为空
    CHECK(target.has_value() && target->value == 6);
    co2::optional<CopyOnly> other;
    other.emplace(7);
    target = std::move(other); // 目标有值
    CHECK(target.has_value() && target->value == 7);

    target = {};
    CHECK(not target.has_value());
    co2::optional<CopyOnly> empty;
    empty = {};
    CHECK(not empty.has_value());
}

// root = *root->next：来源 optional 归目标的值所有，销毁目标的旧值会连带销毁来源
// （codex2#6）。来源放在固定缓冲区里，被销毁时把字节清零：修复前的赋值先 reset，
// 再读到"已销毁、engaged 为 0"的来源，确定地得到空，不依赖 ASan 才能发现。
struct OwnedNode {
    std::string name;
    std::shared_ptr<co2::optional<OwnedNode>> next;
};

using OwnedSlot = co2::optional<OwnedNode>;

alignas(OwnedSlot) unsigned char ownedSourceBytes[sizeof(OwnedSlot)];

void destroyOwnedSource(OwnedSlot* destroyed) {
    destroyed->~OwnedSlot();
    unsigned char volatile* const bytes = ownedSourceBytes;
    for (std::size_t i = 0; i != sizeof(OwnedSlot); ++i)
        bytes[i] = 0;
}

std::shared_ptr<OwnedSlot> makeOwnedSource(std::string name) {
    auto* const slot = ::new (static_cast<void*>(ownedSourceBytes))
        OwnedSlot{OwnedNode{std::move(name), nullptr}};
    return std::shared_ptr<OwnedSlot>{slot, destroyOwnedSource};
}

void assignmentFromAnOptionalOwnedByTheTarget() {
    {
        OwnedSlot root{OwnedNode{"root", makeOwnedSource("child")}};
        root = *root->next; // 复制赋值
        CHECK(root.has_value());
        CHECK(root->name == "child");
        CHECK(root->next == nullptr);
    }
    {
        OwnedSlot root{OwnedNode{"root", makeOwnedSource("child")}};
        root = std::move(*root->next); // 移动赋值
        CHECK(root.has_value());
        CHECK(root->name == "child");
    }
    {
        // 来源为空：目标清空，之后不再读来源。
        OwnedSlot root{OwnedNode{"root", makeOwnedSource("child")}};
        root->next->reset();
        root = *root->next;
        CHECK(not root.has_value());
    }
}

// 同上，但 T 删除了移动构造、只能复制（codex3#9）：替换对象用复制构造出来再放进存储，
// 不能退回先 reset 再构造。
struct CopyOnlyNode {
    CopyOnlyNode(std::string n, std::shared_ptr<co2::optional<CopyOnlyNode>> p)
        : name{std::move(n)}, next{std::move(p)} {}
    CopyOnlyNode(CopyOnlyNode const&) = default;
    CopyOnlyNode(CopyOnlyNode&&) = delete;
    CopyOnlyNode& operator=(CopyOnlyNode const&) = default;
    CopyOnlyNode& operator=(CopyOnlyNode&&) = delete;
    std::string name;
    std::shared_ptr<co2::optional<CopyOnlyNode>> next;
};

using CopyOnlySlot = co2::optional<CopyOnlyNode>;

alignas(CopyOnlySlot) unsigned char copyOnlySourceBytes[sizeof(CopyOnlySlot)];

void destroyCopyOnlySource(CopyOnlySlot* destroyed) {
    destroyed->~CopyOnlySlot();
    unsigned char volatile* const bytes = copyOnlySourceBytes;
    for (std::size_t i = 0; i != sizeof(CopyOnlySlot); ++i)
        bytes[i] = 0;
}

std::shared_ptr<CopyOnlySlot> makeCopyOnlySource(std::string name) {
    auto* const slot = ::new (static_cast<void*>(copyOnlySourceBytes)) CopyOnlySlot;
    slot->emplace(std::move(name), nullptr);
    return std::shared_ptr<CopyOnlySlot>{slot, destroyCopyOnlySource};
}

void assignmentOfACopyOnlyValueFromAnOptionalOwnedByTheTarget() {
    {
        CopyOnlySlot root;
        root.emplace("root", makeCopyOnlySource("child"));
        root = *root->next; // 复制赋值
        CHECK(root.has_value());
        CHECK(root->name == "child");
        CHECK(root->next == nullptr);
    }
    {
        CopyOnlySlot root;
        root.emplace("root", makeCopyOnlySource("child"));
        root = std::move(*root->next); // 移动赋值，退回复制
        CHECK(root.has_value());
        CHECK(root->name == "child");
    }
    {
        CopyOnlySlot root;
        root.emplace("root", makeCopyOnlySource("child"));
        root = **root->next; // 值赋值
        CHECK(root.has_value());
        CHECK(root->name == "child");
    }
}

} // namespace

int main() {
    anEmptyOptionalHasNoValue();
    anOptionalValueAssignmentHandlesSelfAliasing();
    anOptionalOfANonMovableTypeAcceptsValueAssignment();
    assignmentDoesNotLoseTheTargetWhenOnlyTheMoveMayThrow();
    aResultStorageAssignmentHandlesSelfAliasing();
    anOptionalConvertsFromAndComparesWithItsValue();
    anOptionalOwnsExactlyOneValue();
    anOptionalHoldsMoveOnlyValues();
    optionalsOrderLikeStdOptional();
    anErrorHoldsACode();
    anErrorConvertsFromAnErrorCodeEnum();
    errorCodesCopyMoveAndAssign();
#if CO2_HAS_EXCEPTIONS
    anErrorHoldsAnException();
    raiseRethrowsTheOriginalExceptionOrThrowsSystemError();
    errorsCopyMoveAndAssignAcrossBothKinds();
#endif
    aCompletionIsExactlyOneOfThreeKinds();
    aResultIsAValueAnErrorOrStopped();
    aResultOwnsExactlyOneValue();
    aResultHoldsMoveOnlyValuesAndVoid();
    aResultOfErrorCodeRequiresExplicitDisambiguationAndSupportsRvalueError();
    anUnscopedErrorEnumStillMakesAnErrorForArithmeticValues();
    anErrorEnumMakesAnErrorWhenTIsOnlyExplicitlyConstructibleFromIt();
    anErrorEnumMakesAnErrorWhenTCannotTakeThatValueCategory();
    anErrorEnumConstantOrBitFieldMakesAnError();
    unitIsAnEmptyValue();
    resultsAndOptionalsIgnoreAnOverloadedAddressOf();
    containersOfNonCopyableOptionalsAndResultsGrowByMoving();
    bracesClearAnOptional();
    anOptionalOfACopyOnlyTypeMovesByCopying();
    assignmentFromAnotherTypeConstructsInPlace();
    assignmentFromAnOptionalOwnedByTheTarget();
    assignmentOfACopyOnlyValueFromAnOptionalOwnedByTheTarget();
    return 0;
}
