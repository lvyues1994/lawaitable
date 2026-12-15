#pragma once

#include <type_traits>

namespace co2 {
namespace detail {

// 只在 Copyable 时才是 Self 的复制构造 / 复制赋值的参数类型。
//
// 用法：`Self(CopyFrom<Self, is_copy_constructible<T>::value> const& other)`。条件成立时
// 它就是 `Self const&`，这个函数是普通的复制构造函数。不成立时参数换成 CopyDisabled
// ——一个无法构造的类型，这个函数永远不会被选中；而类里声明了移动构造，隐式的复制
// 构造 / 复制赋值被定义为删除（[class.copy]）。于是 is_copy_constructible<Self> 如实
// 反映 T，vector 的扩容之类按特征选择复制 / 移动的代码不会选中一个实例化不了的复制。
//
// C++14 没有 requires；与 libstdc++ 的 _Enable_copy_move 基类相比，这个写法不需要把
// 逻辑挪进存储基类，也不改变类的布局。
//
// CopyDisabled 没有默认构造函数，唯一的构造函数要一个私有类型的实参。只把默认构造
// 函数设为私有不够：访问检查发生在重载决议之后，{} 仍能"转换"成 CopyDisabled，
// opt = {} 就会在它与 operator=(optional&&) 之间二义（codex2#3）。
struct CopyDisabled {
  private:
    struct Key {};
    explicit CopyDisabled(Key) noexcept; // 只声明：不是聚合，{} 也转换不出来
};

template <class Self, bool Copyable>
using CopyFrom = typename std::conditional<Copyable, Self, CopyDisabled>::type;

template <int> struct TaggedDisabled {
  private:
    struct Key {};
    explicit TaggedDisabled(Key) noexcept;
};

template <class T, bool Enabled, int Tag>
using EnableTypeIf = typename std::conditional<Enabled, T, TaggedDisabled<Tag>>::type;

} // namespace detail
} // namespace co2
