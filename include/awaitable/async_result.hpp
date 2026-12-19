#pragma once

#include <type_traits>
#include <utility>

namespace aw {
namespace detail {

// 按外层完成 token（RawToken）的值类别与 const 限定转发其内层成员 token（F-09）。
template <class Outer, class Member> struct forward_like {
    using raw = typename std::remove_reference<Outer>::type;
    using cv_member = typename std::conditional<std::is_const<raw>::value, Member const, Member>::type;
    using type =
        typename std::conditional<std::is_lvalue_reference<Outer>::value, cv_member&, cv_member>::type;
};
template <class Outer, class Member>
using forward_like_t = typename forward_like<Outer, Member>::type;

template <class T, class = void> struct has_pinned_executor : std::false_type {};
template <class T>
struct has_pinned_executor<T, typename std::conditional<false, typename T::aw_pinned_executor_tag, void>::type>
    : std::true_type {};

} // namespace detail

// §8.1 定制点：默认把 token 原样当回调交给 initiation。
template <class Token, class Signature> struct async_result {
    template <class Initiation, class RawToken, class... Args>
    static void initiate(Initiation&& init, RawToken&& token, Args&&... args) {
        std::forward<Initiation>(init)(std::forward<RawToken>(token), std::forward<Args>(args)...);
    }
};

template <class Token, class Signature, class Initiation, class... Args>
auto async_initiate(Initiation&& init, typename std::remove_reference<Token>::type& token,
                    Args&&... args) {
    return async_result<typename std::decay<Token>::type, Signature>::initiate(
        std::forward<Initiation>(init), static_cast<Token&&>(token), std::forward<Args>(args)...);
}

} // namespace aw
