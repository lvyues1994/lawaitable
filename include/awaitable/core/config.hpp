#pragma once

#define CO2_VERSION_MAJOR 0
#define CO2_VERSION_MINOR 3
#define CO2_VERSION_PATCH 0
#define CO2_VERSION_PRERELEASE "pre"
#define CO2_VERSION_STRING "0.3.0-pre"

#ifndef CO2_AWAIT_STORAGE_SIZE
#define CO2_AWAIT_STORAGE_SIZE (sizeof(void*) * 8U)
#endif

// MSVC 默认把 __cplusplus 钉在 199711L（除非 /Zc:__cplusplus），真实语言版本在 _MSVC_LANG。
#if defined(_MSVC_LANG)
#define CO2_CPLUSPLUS _MSVC_LANG
#else
#define CO2_CPLUSPLUS __cplusplus
#endif

#if CO2_CPLUSPLUS < 201402L
#error "co2 requires C++14 or newer"
#endif

// CO2_HAS_EXCEPTIONS：这个翻译单元有没有异常，由编译器的开关决定（GCC / Clang 的
// -fno-exceptions，MSVC 不带 /EH）。为 0 时库里不出现 try / catch / throw：
//   - 协程体变换里的 catch 不存在，promise 不需要 unhandled_exception()；
//   - co2::Error 只装错误码，没有装异常的那一半，Continuation::setException 也没有；
//   - Error::raise()——错误到达根、或者到达只能靠抛出来报告它的地方——是契约违规。
// 值、错误码、已停止这三种完成方式在两种构建下是同一份代码
// （docs/design/completion-channels.md）。
//
// 它不能手动指定：关着异常却让库保留 catch 没有意义，开着异常却让库去掉 catch 则是
// 资源泄漏。同一个程序的所有翻译单元必须用同一个异常开关编译，否则头文件里的内联函数
// 就有了两份不同的定义（ODR 违规）；MSVC 上由 detect_mismatch 在链接期检查。
#if defined(CO2_HAS_EXCEPTIONS)
#error "CO2_HAS_EXCEPTIONS follows the compiler's exception switch; do not define it"
#endif
// __EXCEPTIONS 只给老 GCC（5 以前没有 __cpp_exceptions）用。Clang 也定义它，但含义是
// "某种异常开着"：Objective-C++ 下 -fexceptions -fno-cxx-exceptions 时它有定义、
// __cpp_exceptions 没有，C++ 的 try / throw 用不了。
#if defined(__cpp_exceptions) || defined(_CPPUNWIND) ||                                \
    (defined(__GNUC__) && !defined(__clang__) && defined(__EXCEPTIONS))
#define CO2_HAS_EXCEPTIONS 1
#else
#define CO2_HAS_EXCEPTIONS 0
#endif

#if defined(_MSC_VER)
#if CO2_HAS_EXCEPTIONS
#pragma detect_mismatch("co2_exceptions", "enabled")
#else
#pragma detect_mismatch("co2_exceptions", "disabled")
#endif
#endif

// 代码里用 not / and / or 替代记号。MSVC 只有在 /permissive- 下才把它们当关键字；
// 默认模式下靠 <iso646.h> 的宏（_MSC_EXTENSIONS 开启时定义）兜底，消费方无需改编译选项。
// 每个根头文件都包含本文件，保证任何单独包含的头都能拿到这些定义。
#if defined(_MSC_VER) && !defined(__clang__)
#include <iso646.h>
#endif

// MSVC 的 C47xx 是代码生成阶段的警告：以函数开括号处的警告状态为准，函数体内再改无效。
// DSL 展开的 switch 状态机在 co_return 之后必然留下不可达的 break / 收尾语句，GCC 与
// Clang 不报，MSVC /W4 报 C4702。dsl.hpp 用这两个宏把生成的函数包起来。`number` 可以是
// 空格分隔的多个编号。
//
// C4702 的另一个来源是使用者的类型：某个操作（构造、析构、await_suspend 等）总是抛出时，
// 它内联进库的模板之后，排在后面的语句就不可达，警告报在库头文件的行号上，使用者改不了。
// 出现过这种情况的头文件整个包在这两个宏里。
#if defined(_MSC_VER) && !defined(__clang__)
#define CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(number)                                   \
    __pragma(warning(push)) __pragma(warning(disable : number))
#define CO2_DETAIL_MSVC_WARNING_POP __pragma(warning(pop))
#else
#define CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(number)
#define CO2_DETAIL_MSVC_WARNING_POP
#endif

// "这里是有意贯穿到下一个 case 标签"的标注。挂起点的 case 标签由宏展开在使用者的
// 协程体里，前面的语句顺着执行就会走到它；没有标注的话，开着 -Wimplicit-fallthrough 的
// 使用者（Clang 不在 -Wextra 里默认带它，但很多工程会开）在每一个挂起点上都收到一条
// 告警，而且告警落在他们自己的代码行上，把 co2 当系统头包含也压不掉。
//
// [[fallthrough]] 是 C++17 的；更早的标准下用编译器各自的拼写——Clang 在 C++14 里对标准
// 拼写报"C++17 扩展"，MSVC 则报"属性被忽略"。认不出的编译器上它是一条空语句。
#if CO2_CPLUSPLUS >= 201703L
#define CO2_DETAIL_FALLTHROUGH [[fallthrough]]
#elif defined(__clang__)
#define CO2_DETAIL_FALLTHROUGH [[clang::fallthrough]]
#elif defined(__GNUC__) && __GNUC__ >= 7
#define CO2_DETAIL_FALLTHROUGH __attribute__((fallthrough))
#else
#define CO2_DETAIL_FALLTHROUGH static_cast<void>(0)
#endif

// std::launder 与 __cpp_lib_launder 都在 <new> 里。放在这里、无条件包含，而不是夹在上面
// 某个 #if 分支里：C++14 下 launderPointer 也要编译，只是不用 launder。
#include <new>

namespace co2 {
namespace detail {

// 从字节缓冲（unsigned char[]、帧里的存储）取回其中用 placement new 构造的对象。
// C++17 起 reinterpret_cast<T*>(bytes) 得到的指针并不指向那个对象（两者不可指针互转），
// 按标准要经 std::launder 才能访问——对任何 T 都是如此，不只是含 const 或引用成员的
// 类型。主流编译器目前不会因为缺少它误编译，这是规范层面的加固。C++14 没有 launder，
// 也没有这条规则，退化为恒等函数。
//
// 它不是免费的：GCC 对 launder 的结果做不了存储转发与别名分析。热路径上只在取回对象
// 时调用一次、之后复用引用，能不经字节存储的地方（union 成员、new 表达式的结果）就不
// 调用，见 FrameCore 的"launder 的次数"。
template <class T> inline T* launderPointer(T* const pointer) noexcept {
#if defined(__cpp_lib_launder) && __cpp_lib_launder >= 201606L
    return std::launder(pointer);
#else
    return pointer;
#endif
}

} // namespace detail
} // namespace co2
