#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "awaitable/optional.hpp"
#include "awaitable/variant.hpp"
#include "check.hpp"

namespace {

struct MoveOnlyMayThrow {
    int v{0};
    MoveOnlyMayThrow() = default;
    explicit MoveOnlyMayThrow(int x) : v{x} {}
    MoveOnlyMayThrow(MoveOnlyMayThrow&& o) : v{o.v} {} // intentionally non-noexcept
    MoveOnlyMayThrow& operator=(MoveOnlyMayThrow&& o) {
        v = o.v;
        return *this;
    }
    MoveOnlyMayThrow(MoveOnlyMayThrow const&) = delete;
    MoveOnlyMayThrow& operator=(MoveOnlyMayThrow const&) = delete;
};

// Greedy templated constructor probing is_copy_constructible<decay_t<F>>:
// exercises lazy short-circuiting of optional(U&&) SFINAE during copy/move.
struct GreedyCallable {
    int id{0};
    GreedyCallable() = default;
    GreedyCallable(GreedyCallable const&) = default;
    GreedyCallable(GreedyCallable&&) = default;
    GreedyCallable& operator=(GreedyCallable const&) = default;
    GreedyCallable& operator=(GreedyCallable&&) = default;

    template <class F,
              typename std::enable_if<!std::is_same<typename std::decay<F>::type, GreedyCallable>::value &&
                                          std::is_copy_constructible<typename std::decay<F>::type>::value,
                                      int>::type = 0>
    GreedyCallable(F&&) : id{99} {}
};

struct TrackedThrowOnMove {
    static int live;
    static int throw_countdown;
    int tag{0};

    explicit TrackedThrowOnMove(int t = 1) : tag{t} { ++live; }
    TrackedThrowOnMove(TrackedThrowOnMove const& o) : tag{o.tag} { ++live; }
    TrackedThrowOnMove(TrackedThrowOnMove&& o) : tag{o.tag} {
        if (--throw_countdown == 0) throw std::runtime_error{"move failed"};
        ++live;
    }
    TrackedThrowOnMove& operator=(TrackedThrowOnMove&& o) {
        if (--throw_countdown == 0) throw std::runtime_error{"move-assign failed"};
        tag = o.tag;
        return *this;
    }
    ~TrackedThrowOnMove() {
        AW_CHECK(tag != -999);
        tag = -999;
        --live;
    }
};
int TrackedThrowOnMove::live = 0;
int TrackedThrowOnMove::throw_countdown = -1;

#if CO2_CPLUSPLUS < 201703L
struct ThrowingDefaultArgument {
    static bool throw_on_destroy;
    ~ThrowingDefaultArgument() noexcept(false) {
        if (throw_on_destroy) throw std::runtime_error{"argument destruction failed"};
    }
};
bool ThrowingDefaultArgument::throw_on_destroy = false;

struct TrackedDefaultArgument {
    static int live;
    static bool throw_in_constructor;

    explicit TrackedDefaultArgument(int) { ++live; }
    TrackedDefaultArgument(TrackedDefaultArgument const&, ThrowingDefaultArgument const& = {}) {
        if (throw_in_constructor) throw std::runtime_error{"copy failed"};
        ++live;
    }
    TrackedDefaultArgument(TrackedDefaultArgument&&, ThrowingDefaultArgument const& = {}) {
        if (throw_in_constructor) throw std::runtime_error{"move failed"};
        ++live;
    }
    ~TrackedDefaultArgument() { --live; }
};
int TrackedDefaultArgument::live = 0;
bool TrackedDefaultArgument::throw_in_constructor = false;
#endif

void optionalBasics() {
    aw::optional<int> empty;
    AW_CHECK(!empty.has_value());
    AW_CHECK(!empty);
    aw::optional<int> none{aw::nullopt};
    AW_CHECK(!none);
    aw::optional<std::string> text{std::string{"abc"}};
    AW_CHECK(text.has_value() && *text == "abc" && text->size() == 3U);
    AW_CHECK(text.value() == "abc");

    // Copy construction, copy assignment & self-assignment
    aw::optional<std::string> copied{text};
    AW_CHECK(copied && *copied == "abc");
    aw::optional<std::string> assigned;
    assigned = copied;
    AW_CHECK(assigned && *assigned == "abc");
    aw::optional<std::string>& alias = assigned;
    assigned = alias;
    AW_CHECK(assigned && *assigned == "abc");

    // Implicit converting construction
    aw::optional<std::string> conv = "hello";
    AW_CHECK(conv && *conv == "hello");

    // Const T & GreedyCallable / std::function non-recursion
    aw::optional<int const> ci{12};
    AW_CHECK(ci && *ci == 12);
    aw::optional<std::function<int()>> fn{[] { return 5; }};
    aw::optional<std::function<int()>> fn2{fn};
    AW_CHECK(fn2 && (*fn2)() == 5);
    aw::optional<GreedyCallable> g1{GreedyCallable{}};
    aw::optional<GreedyCallable> g2{g1};
    AW_CHECK(g2 && g2->id == 0);

    text.reset();
    AW_CHECK(!text);
    text.emplace(3U, 'x');
    AW_CHECK(*text == "xxx");

    bool threw = false;
    try {
        static_cast<void>(empty.value());
    } catch (aw::bad_optional_access const&) {
        threw = true;
    }
    AW_CHECK(threw);
}

void optionalMoveOnlyAndTraits() {
    static_assert(!std::is_copy_constructible<aw::optional<std::unique_ptr<int>>>::value,
                  "optional<move-only> must not advertise copy constructibility");
    static_assert(!std::is_copy_assignable<aw::optional<std::unique_ptr<int>>>::value,
                  "optional<move-only> must not advertise copy assignability");
    static_assert(!std::is_copy_constructible<aw::optional<MoveOnlyMayThrow>>::value,
                  "optional<MoveOnlyMayThrow> must not advertise copy constructibility");
    static_assert(std::is_copy_constructible<aw::optional<std::string>>::value,
                  "optional<string> must be copy constructible");

    aw::optional<std::unique_ptr<int>> a{std::unique_ptr<int>{new int{7}}};
    aw::optional<std::unique_ptr<int>> b{std::move(a)};
    AW_CHECK(b && **b == 7);
    aw::optional<std::unique_ptr<int>> c;
    c = std::move(b);
    AW_CHECK(c && **c == 7);

    // Regression for F-24: std::vector::resize / reallocation with non-noexcept move-only T
    std::vector<aw::optional<MoveOnlyMayThrow>> vec;
    vec.resize(2U);
    vec[0].emplace(42);
    vec.resize(8U);
    AW_CHECK(vec[0] && vec[0]->v == 42);

    // Nested optional<optional<MoveOnlyMayThrow>> (used by parallel_group)
    aw::optional<aw::optional<MoveOnlyMayThrow>> nested{aw::optional<MoveOnlyMayThrow>{MoveOnlyMayThrow{9}}};
    AW_CHECK(nested && *nested && (**nested).v == 9);
}

void variantBasicsAndConstAccess() {
    aw::variant<aw::monostate, int, std::string> v;
    AW_CHECK(v.index() == 0U && !v.valueless_by_exception());
    aw::variant<aw::monostate, int, std::string> w{aw::in_place_index<2>(), "hi"};
    AW_CHECK(w.index() == 2U);
    AW_CHECK(aw::get<2>(w) == "hi");
    AW_CHECK(aw::get_if<1>(&w) == nullptr);
    AW_CHECK(aw::get_if<2>(&w) != nullptr);

    // Regression for F-25: const get / get_if and copyable variant
    aw::variant<aw::monostate, int, std::string> const& cw = w;
    AW_CHECK(aw::get<2>(cw) == "hi");
    AW_CHECK(aw::get_if<1>(&cw) == nullptr);
    AW_CHECK(aw::get_if<2>(&cw) != nullptr && *aw::get_if<2>(&cw) == "hi");
    aw::variant<aw::monostate, int, std::string> copied{cw};
    AW_CHECK(copied.index() == 2U && aw::get<2>(copied) == "hi");
    v = cw;
    AW_CHECK(v.index() == 2U && aw::get<2>(v) == "hi");

    aw::variant<aw::monostate, int, std::string> moved{std::move(w)};
    AW_CHECK(moved.index() == 2U && aw::get<2>(moved) == "hi");

    static_assert(!std::is_copy_constructible<aw::variant<int, std::unique_ptr<int>>>::value,
                  "variant with move-only alternative must not be copy constructible");
    aw::variant<int, std::unique_ptr<int>> owner{aw::in_place_index<1>(), new int{5}};
    AW_CHECK(*aw::get<1>(owner) == 5);
}

void variantThrowingMoveAssignmentSafety() {
    // Regression for F-10: throwing move during variant move-assignment must not destroy unconstructed storage
    TrackedThrowOnMove::live = 0;
    {
        aw::variant<int, TrackedThrowOnMove> dst{aw::in_place_index<0>(), 10};
        aw::variant<int, TrackedThrowOnMove> src{aw::in_place_index<1>(), 77};
        AW_CHECK(TrackedThrowOnMove::live == 1);

        TrackedThrowOnMove::throw_countdown = 1;
        bool caught = false;
        try {
            dst = std::move(src);
        } catch (std::runtime_error const&) {
            caught = true;
        }
        AW_CHECK(caught);
        AW_CHECK(dst.valueless_by_exception());
        AW_CHECK(dst.index() == aw::variant_npos);
        AW_CHECK(aw::get_if<0>(&dst) == nullptr && aw::get_if<1>(&dst) == nullptr);

        // Moving from a valueless variant preserves valuelessness safely
        aw::variant<int, TrackedThrowOnMove> moved_valueless{std::move(dst)};
        AW_CHECK(moved_valueless.valueless_by_exception());

        bool bad_access = false;
        try {
            static_cast<void>(aw::get<1>(dst));
        } catch (aw::bad_variant_access const&) {
            bad_access = true;
        }
        AW_CHECK(bad_access);
    }
    AW_CHECK(TrackedThrowOnMove::live == 0);
}

#if CO2_CPLUSPLUS < 201703L
void variantThrowingDefaultArgumentSafety() {
    using variant_type = aw::variant<int, TrackedDefaultArgument>;
    for (bool move : {false, true}) {
        for (bool assignment : {false, true}) {
            for (int failure = 0; failure != 3; ++failure) {
                variant_type src{aw::in_place_index<1>(), 77};
                variant_type dst{aw::in_place_index<0>(), 10};
                TrackedDefaultArgument::throw_in_constructor = failure == 1;
                ThrowingDefaultArgument::throw_on_destroy = failure == 2;
                bool caught = false;
                try {
                    if (assignment) {
                        if (move) dst = std::move(src);
                        else dst = src;
                    } else {
                        if (move) {
                            variant_type result{std::move(src)};
                            AW_CHECK(result.index() == 1U);
                        } else {
                            variant_type result{src};
                            AW_CHECK(result.index() == 1U);
                        }
                    }
                } catch (std::runtime_error const&) {
                    caught = true;
                }
                TrackedDefaultArgument::throw_in_constructor = false;
                ThrowingDefaultArgument::throw_on_destroy = false;
                AW_CHECK(caught == (failure != 0));
                AW_CHECK(src.index() == 1U);
                AW_CHECK(!assignment || (failure == 0 ? dst.index() == 1U : dst.valueless_by_exception()));
                AW_CHECK(TrackedDefaultArgument::live == (assignment && failure == 0 ? 2 : 1));
            }
        }
    }
    AW_CHECK(TrackedDefaultArgument::live == 0);
}
#endif

} // namespace

int main() {
    optionalBasics();
    optionalMoveOnlyAndTraits();
    variantBasicsAndConstAccess();
    variantThrowingMoveAssignmentSafety();
#if CO2_CPLUSPLUS < 201703L
    variantThrowingDefaultArgumentSafety();
#endif
    return 0;
}
