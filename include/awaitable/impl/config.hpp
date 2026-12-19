#pragma once

namespace aw {
namespace detail {

template <class T> struct static_const {
    static constexpr T value{};
};
template <class T> constexpr T static_const<T>::value;

} // namespace detail
} // namespace aw

#if defined(__cpp_inline_variables) && __cpp_inline_variables >= 201606L
#define AW_INLINE_VARIABLE inline
#define AW_DEFINE_TAG_OBJECT(Type, Name) inline constexpr Type Name{}
#else
#define AW_INLINE_VARIABLE
#define AW_DEFINE_TAG_OBJECT(Type, Name)                                                           \
    namespace {                                                                                    \
    constexpr Type const& Name = ::aw::detail::static_const<Type>::value;                          \
    }
#endif
