#pragma once

#include <memory>
#include <type_traits>
#include <utility>

#include "awaitable/core/config.hpp"
#include "awaitable/core/detail/frame.hpp"
#include "awaitable/core/detail/preprocessor.hpp"

// co2 宏 DSL。生成的代码只做 [dcl.fct.def.coroutine] 与 [expr.await] 规定的调用：
//
//   auto f(int& value) CO2_BEG(Return, (value), int local{};) { ... } CO2_END
//
// 捕获列表必须是括号包裹的参数名（by-value 参数被移动进帧，引用保持引用）；捕获
// 列表之后的声明成为帧成员（跨挂起点存活的局部）。挂起点标签取 __LINE__，同一行
// 只能有一个挂起点。
//
// 以 _co2_ 开头的名字留给宏的展开使用。协程的参数、帧局部与协程体里的名字取这些名字时
// 的约定（codex6#1）：
//   - 宏不引入任何能遮蔽函数参数的名字：参数在帧里的副本、promise 的构造、协程体里的
//     引用都取到用户的参数，参数名是 _co2_at、_co2_built、_co2_params 也一样；
//   - 与 ramp 最外层块里的宏名字（_co2_allocator、_co2_capture_pack、_co2_body、
//     _co2_make_params、_co2_params_slot、_co2_return_type、_co2_promise_type、
//     _co2_capture_type_<参数名> 等）同名的参数是重复声明，编译错误；
//   - 挂起点展开里可见的名字见 CO2_DETAIL_AWAIT_IMPL 前的说明；_co2_final_suspend 是
//     CO2_END 的标签，同名的用户标签编译错误。

#define CO2_DETAIL_CAPTURE_TYPE(name)                                                  \
    using CO2_DETAIL_PP_CAT(_co2_capture_type_, name) = decltype(name);
#define CO2_DETAIL_CAPTURE_MEMBER(name)                                                \
    ::co2::detail::CapturedParam<CO2_DETAIL_PP_CAT(_co2_capture_type_, name)> name;
#define CO2_DETAIL_CAPTURE_FORWARD(name)                                               \
    {::co2::detail::CaptureInPlace{}, ::std::forward<decltype(name)>(name)},
#define CO2_DETAIL_CAPTURE_LVALUE(name) this->name.value,
// Body 通过引用访问帧里的参数副本；右值引用参数保持 T&& 以对齐标准协程的 decltype(name)。
#define CO2_DETAIL_CAPTURE_REF(name)                                                   \
    typename ::co2::detail::BodyParamRef<                                              \
        CO2_DETAIL_PP_CAT(_co2_capture_type_, name)>::type name;
// 引用与下面的 self 指针都用花括号绑定，避免把成员名展开成同名函数式宏。
#define CO2_DETAIL_CAPTURE_BIND(name)                                                  \
    , name{static_cast<typename ::co2::detail::BodyParamRef<                           \
          CO2_DETAIL_PP_CAT(_co2_capture_type_, name)>::type>(_co2_params.name.value)}

// 成员函数协程（CO2_BEG_MEMBER，object_parameter 为 1）多出的几处：隐式对象参数是第一个
// 协程参数（[dcl.fct.def.coroutine]/4）。this 作为指针 `self` 存进参数副本，排在最前；
// promise 的构造函数收到的是它指向的对象（左值 *this）；Body 里的 `self` 是这个指针的
// 副本，类型就是成员函数里 this 的类型，const 成员函数里指向 const。object_parameter
// 为 0 时这些宏都展开为空。
#define CO2_DETAIL_SELF_TYPE_0
#define CO2_DETAIL_SELF_TYPE_1 using _co2_self_type = decltype(this);
#define CO2_DETAIL_SELF_PACK_MEMBER_0
#define CO2_DETAIL_SELF_PACK_MEMBER_1 _co2_self_type self;
#define CO2_DETAIL_SELF_PROMISE_ARGUMENT_0
#define CO2_DETAIL_SELF_PROMISE_ARGUMENT_1 *this->self,
#define CO2_DETAIL_SELF_FORWARD_0
#define CO2_DETAIL_SELF_FORWARD_1 this,
#define CO2_DETAIL_SELF_BODY_MEMBER_0
#define CO2_DETAIL_SELF_BODY_MEMBER_1 _co2_self_type const self;
#define CO2_DETAIL_SELF_BODY_BIND_0
#define CO2_DETAIL_SELF_BODY_BIND_1 , self{_co2_params.self}

// 参数副本（_co2_capture_pack）与局部（_co2_body）是帧里两个独立的对象，这样销毁
// 顺序才能与标准一致：局部 → promise → 参数副本。
//
// 参数副本由 _co2_make_params 直接在帧里构造：它按引用捕获函数参数，等帧分配好之后才
// 把 by-value 参数移动进去——与标准一样恰好一次移动，中间没有栈上的副本。allocator
// 表达式在此之前求值。lambda 没有形参，地址与构造标志在 _co2_params_slot 里，函数参数
// 因此不会被同名的形参遮蔽（codex6#1，见 detail::ParamsSlot）。
#define CO2_DETAIL_BEG_IMPL(object_parameter, return_type, allocator, captures, ...)   \
    ->CO2_DETAIL_PP_REMOVE_PARENS(return_type) {                                       \
        using _co2_return_type = CO2_DETAIL_PP_REMOVE_PARENS(return_type);             \
        using _co2_promise_type =                                                      \
            typename ::co2::coroutine_traits<_co2_return_type>::promise_type;          \
        auto _co2_allocator = (allocator);                                             \
        CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_TYPE_, object_parameter)                     \
        CO2_DETAIL_PP_TUPLE_FOR_EACH(CO2_DETAIL_CAPTURE_TYPE, captures)                \
        struct _co2_capture_pack {                                                     \
            CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_PACK_MEMBER_, object_parameter)          \
            CO2_DETAIL_PP_TUPLE_FOR_EACH(CO2_DETAIL_CAPTURE_MEMBER, captures)          \
            _co2_promise_type* _co2_construct_promise(void* const _co2_at) {           \
                return ::co2::detail::constructPromise<_co2_promise_type>(             \
                    _co2_at,                                                           \
                    CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_PROMISE_ARGUMENT_,               \
                                      object_parameter)                                \
                        CO2_DETAIL_PP_TUPLE_FOR_EACH(                                  \
                            CO2_DETAIL_CAPTURE_LVALUE,                                 \
                            captures)::co2::detail::NoMoreParams{});                   \
            }                                                                          \
        };                                                                             \
        ::co2::detail::ParamsSlot _co2_params_slot;                                    \
        auto const _co2_make_params = [&] {                                            \
            _co2_params_slot.built =                                                   \
                (static_cast<void>(::new (_co2_params_slot.at) _co2_capture_pack{      \
                     CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_FORWARD_, object_parameter)     \
                         CO2_DETAIL_PP_TUPLE_FOR_EACH(CO2_DETAIL_CAPTURE_FORWARD,      \
                                                      captures)}),                     \
                 true);                                                                \
        };                                                                             \
        struct _co2_body final : ::co2::detail::BodyBase {                             \
            CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_BODY_MEMBER_, object_parameter)          \
            CO2_DETAIL_PP_TUPLE_FOR_EACH(CO2_DETAIL_CAPTURE_REF, captures)             \
            explicit _co2_body(_co2_capture_pack& _co2_params)                         \
                : ::co2::detail::BodyBase {}                                           \
            CO2_DETAIL_PP_CAT(CO2_DETAIL_SELF_BODY_BIND_, object_parameter)            \
            CO2_DETAIL_PP_TUPLE_FOR_EACH(CO2_DETAIL_CAPTURE_BIND, captures) {          \
                static_cast<void>(_co2_params);                                        \
            }                                                                          \
            __VA_ARGS__                                                                \
            CO2_DETAIL_MSVC_WARNING_PUSH_DISABLE(4702 4063)                            \
            ::co2::detail::FrameHeader*                                                \
            operator()(::co2::detail::FrameCore<_co2_promise_type, _co2_capture_pack,  \
                                                _co2_body>& _co2_context) {            \
                switch (_co2_context.suspendPoint) {                                   \
                case ::co2::detail::SuspendPoint{}:                                    \
                    _co2_context.finishInitialSuspend();

// 状态机在 co_return 之后的 break / 收尾语句对编译器而言不可达（C4702），见 config.hpp。
// 状态机的 case 值是行号，不是 SuspendPoint 的枚举项（它没有枚举项），MSVC 对此报 C4063。
#define CO2_END                                                                        \
    break;                                                                             \
    default:                                                                           \
        CO2_CONTRACT_FAIL("co2 coroutine resumed at an invalid suspend point");        \
        }                                                                              \
        _co2_context.returnVoidAtEnd();                                                \
        /* 让标签总有引用（没有 CO2_RETURN 的协程不报 unused-label） */                \
        goto _co2_final_suspend;                                                       \
    _co2_final_suspend:                                                                \
        return _co2_context.enterFinalSuspend();                                       \
        }                                                                              \
        CO2_DETAIL_MSVC_WARNING_POP                                                    \
        }                                                                              \
        ;                                                                              \
        return ::co2::detail::startCoroutine<_co2_return_type, _co2_promise_type,      \
                                             _co2_body, _co2_capture_pack>(            \
            _co2_make_params, _co2_params_slot, _co2_allocator);                       \
        }

#define CO2_DETAIL_BEG_WITH_LOCALS(return_type, captures, ...)                         \
    CO2_DETAIL_BEG_IMPL(0, return_type, ::co2::detail::DefaultFrameAllocator{},        \
                        captures, __VA_ARGS__)
#define CO2_DETAIL_BEG_WITHOUT_LOCALS(return_type, captures)                           \
    CO2_DETAIL_BEG_IMPL(0, return_type, ::co2::detail::DefaultFrameAllocator{},        \
                        captures, )
// 两个实参（返回类型、捕获列表）走 WITHOUT_LOCALS，三个及以上走 WITH_LOCALS。局部列表
// 里的每个顶层逗号都会多出一个宏实参；总数上限 64，见 preprocessor.hpp。
#define CO2_BEG(...)                                                                   \
    CO2_DETAIL_PP_ARG_65(__VA_ARGS__,                                                  \
                         CO2_DETAIL_PP_REPEAT_60(CO2_DETAIL_BEG_WITH_LOCALS),          \
                         CO2_DETAIL_BEG_WITH_LOCALS, CO2_DETAIL_BEG_WITH_LOCALS,       \
                         CO2_DETAIL_BEG_WITHOUT_LOCALS, CO2_DETAIL_BEG_WITHOUT_LOCALS, \
                         ~)                                                            \
    (__VA_ARGS__)

// 用调用方提供的 allocator 分配协程帧（std::allocator_arg 约定的宏形式）。allocator
// 表达式在捕获被转发之前求值。
#define CO2_DETAIL_BEG_ALLOC_WITH_LOCALS(return_type, allocator, captures, ...)        \
    CO2_DETAIL_BEG_IMPL(0, return_type, allocator, captures, __VA_ARGS__)
#define CO2_DETAIL_BEG_ALLOC_WITHOUT_LOCALS(return_type, allocator, captures)          \
    CO2_DETAIL_BEG_IMPL(0, return_type, allocator, captures, )
// 三个实参（返回类型、allocator、捕获列表）走 WITHOUT_LOCALS，四个及以上走 WITH_LOCALS。
#define CO2_BEG_WITH_ALLOCATOR(...)                                                    \
    CO2_DETAIL_PP_ARG_65(                                                              \
        __VA_ARGS__, CO2_DETAIL_PP_REPEAT_60(CO2_DETAIL_BEG_ALLOC_WITH_LOCALS),        \
        CO2_DETAIL_BEG_ALLOC_WITH_LOCALS, CO2_DETAIL_BEG_ALLOC_WITHOUT_LOCALS,         \
        CO2_DETAIL_BEG_ALLOC_WITHOUT_LOCALS, CO2_DETAIL_BEG_ALLOC_WITHOUT_LOCALS, ~)   \
    (__VA_ARGS__)

// 非静态成员函数的协程体：
//
//   auto Reader::read(int n) CO2_BEG_MEMBER(Task<int>, (n), int got{};) {
//       CO2_AWAIT_SET(got, self->source.next(n));
//       CO2_RETURN(got + self->offset);
//   }
//   CO2_END
//
// 与 CO2_BEG 的差别只有隐式对象参数：promise 的构造函数先收到 *this（左值）再是参数
// 副本，与标准一致；体内用 `self` 代替 `this`——协程体是局部类的成员函数，访问不到外层
// 的 this 和成员名，所以成员一律写成 self->member（私有成员同样可以访问）。self 是裸
// 指针：对象必须活到协程结束，和语言级协程捕获 this 的规则相同。
//
// override / final 跟在尾置返回类型之后，宏插不进去：带这些说明符的虚函数在类内声明、
// 在类外用 CO2_BEG_MEMBER 定义。用在静态成员函数或普通函数里是编译错误（没有 this）。
#define CO2_DETAIL_BEG_MEMBER_WITH_LOCALS(return_type, captures, ...)                  \
    CO2_DETAIL_BEG_IMPL(1, return_type, ::co2::detail::DefaultFrameAllocator{},        \
                        captures, __VA_ARGS__)
#define CO2_DETAIL_BEG_MEMBER_WITHOUT_LOCALS(return_type, captures)                    \
    CO2_DETAIL_BEG_IMPL(1, return_type, ::co2::detail::DefaultFrameAllocator{},        \
                        captures, )
#define CO2_BEG_MEMBER(...)                                                            \
    CO2_DETAIL_PP_ARG_65(                                                              \
        __VA_ARGS__, CO2_DETAIL_PP_REPEAT_60(CO2_DETAIL_BEG_MEMBER_WITH_LOCALS),       \
        CO2_DETAIL_BEG_MEMBER_WITH_LOCALS, CO2_DETAIL_BEG_MEMBER_WITH_LOCALS,          \
        CO2_DETAIL_BEG_MEMBER_WITHOUT_LOCALS, CO2_DETAIL_BEG_MEMBER_WITHOUT_LOCALS, ~) \
    (__VA_ARGS__)

#define CO2_DETAIL_BEG_MEMBER_ALLOC_WITH_LOCALS(return_type, allocator, captures, ...) \
    CO2_DETAIL_BEG_IMPL(1, return_type, allocator, captures, __VA_ARGS__)
#define CO2_DETAIL_BEG_MEMBER_ALLOC_WITHOUT_LOCALS(return_type, allocator, captures)   \
    CO2_DETAIL_BEG_IMPL(1, return_type, allocator, captures, )
#define CO2_BEG_MEMBER_WITH_ALLOCATOR(...)                                             \
    CO2_DETAIL_PP_ARG_65(                                                              \
        __VA_ARGS__, CO2_DETAIL_PP_REPEAT_60(CO2_DETAIL_BEG_MEMBER_ALLOC_WITH_LOCALS), \
        CO2_DETAIL_BEG_MEMBER_ALLOC_WITH_LOCALS,                                       \
        CO2_DETAIL_BEG_MEMBER_ALLOC_WITHOUT_LOCALS,                                    \
        CO2_DETAIL_BEG_MEMBER_ALLOC_WITHOUT_LOCALS,                                    \
        CO2_DETAIL_BEG_MEMBER_ALLOC_WITHOUT_LOCALS, ~)                                 \
    (__VA_ARGS__)

// 挂起点标签取自 __LINE__：头文件中的 inline/模板协程体在每个翻译单元展开出相同的
// token 序列（__COUNTER__ 会违反 ODR）。
#define CO2_DETAIL_SUSPEND_POINT_ID __LINE__

// 挂起点编号：行号 + 1（0 留给协程体起点）。类型见 detail::SuspendPoint——标签落进用户
// 自己的 switch 时无法转换成那个 switch 的条件类型，编译失败。
#define CO2_DETAIL_SUSPEND_POINT(unique)                                               \
    static_cast<::co2::detail::SuspendPoint>(static_cast<unsigned>(unique) + 1U)

// [expr.await]：awaitable → (await_transform) → operator co_await → awaiter →
// await_ready → await_suspend（void / bool / coroutine_handle）→ await_resume。
// `awaiter_type` 是最终 awaiter 的类型（括号包裹，允许含逗号的模板实参）；
// `awaitable_expression` 已经完成 await_transform。
//
// 恢复点（case 标签之后）比标准多一步：awaiter 有 await_completion() 时先问它这次等待
// 是怎么结束的；出错或已停止就此结束协程，不调用 await_resume()，见
// FrameCore::finishUnlessValue。
//
// 构造 awaiter 与第一次 await_ready 必须在同一个完整表达式（if 的条件）里：表达式里的
// 其余临时对象（awaiter 可能借用它们）活到 await_ready 之后才析构（与 cb51fc2 一致），
// 见设计稿 D10。未就绪时 awaiter 的地址记进 _co2_awaiter——placement new 给出的指针，
// await_suspend 直接用它，不再 launder。
//
// 宏引入的名字尽量不改变用户表达式的含义（codex6#1）。用户的 awaitable 表达式与
// resume 目标（CO2_AWAIT_SET 的变量）都写在这段展开里。除带编号的类型别名外，要注意：
//   - _co2_awaiter：在 if 的条件里声明，表达式只在它自己的初始化式里看见它，提到它
//     就是 auto 变量用在自己的初始化式里，编译错误；
//   - _co2_context（operator() 的形参）：捕获、帧局部或无初始化式的栈局部取这个名字时
//     被它遮蔽。类型对不上时编译错误；只在类型恰好对得上时静默。不用占位成员把这种
//     情形变成重复声明：那会让 -Wshadow 在每个挂起点报警。
// awaiter 的类型每个挂起点只推导一次，避免 C++20 默认模板实参里的 lambda 在多处
// 产生不同的闭包类型。类型别名带挂起点编号；恢复点不引入能遮蔽 resume 目标的局部。
// await_ready 在协程的词法作用域内调用，以保留成员函数和友元的访问权限。
//
// 不挂起（await_ready 为真，或 await_suspend 返回 false）时控制流顺着走进 case 标签：
// 这是有意的贯穿，标注出来，见 config.hpp 的 CO2_DETAIL_FALLTHROUGH。
#define CO2_DETAIL_AWAIT_IMPL(awaiter_type, resume, awaitable_expression, unique)      \
    CO2_DETAIL_AWAIT_NAMED(CO2_DETAIL_PP_CAT(_co2_awaiter_type_, unique),              \
                           CO2_DETAIL_PP_CAT(_co2_resumed_, unique), awaiter_type,     \
                           resume, awaitable_expression, unique)
#define CO2_DETAIL_AWAIT_NAMED(type_name, resumed_name, awaiter_type, resume, expr,    \
                               unique)                                                 \
    do {                                                                               \
        using type_name = CO2_DETAIL_PP_REMOVE_PARENS_I awaiter_type;                  \
        _co2_context.suspendPoint = CO2_DETAIL_SUSPEND_POINT(unique);                  \
        if (auto* const _co2_awaiter = [](auto& _co2_candidate) {                      \
                return _co2_candidate.await_ready() ? nullptr                          \
                                                    : ::std::addressof(_co2_candidate); \
            }(_co2_context.template emplaceAwaiter<type_name>(                         \
                ::co2::detail::getAwaiter(expr)))) {                                   \
            _co2_context.markSuspended();                                              \
            auto const _co2_outcome =                                                  \
                ::co2::detail::suspendWith(*_co2_awaiter, _co2_context.handle());      \
            if (_co2_outcome.suspended) return _co2_outcome.next;                      \
            _co2_context.markRunning();                                                \
        }                                                                              \
        CO2_DETAIL_FALLTHROUGH;                                                        \
    case CO2_DETAIL_SUSPEND_POINT(unique):                                             \
        {                                                                              \
            auto& resumed_name = _co2_context.template awaiter<type_name>();           \
            {                                                                          \
                ::co2::detail::FrameHeader* _co2_params_slot = nullptr;                \
                if (_co2_context.finishUnlessValue(resumed_name, _co2_params_slot))    \
                    return _co2_params_slot;                                           \
            }                                                                          \
            resume(resumed_name.await_resume());                                       \
            _co2_context.resetAwaiterAs(resumed_name);                                 \
        }                                                                              \
    } while (false)

// co_await e：经过 await_transform。
#define CO2_DETAIL_AWAIT(resume, expression, unique)                                   \
    CO2_DETAIL_AWAIT_IMPL(                                                             \
        (::co2::detail::AwaiterFor<_co2_promise_type, decltype((expression))>),        \
        resume, _co2_context.transform(expression), unique)

// yield / initial / final 隐式产生的 await：不经过
// await_transform（[expr.await]/3.2）。
#define CO2_DETAIL_AWAIT_UNTRANSFORMED(resume, expression, unique)                     \
    CO2_DETAIL_AWAIT_IMPL((::co2::detail::AwaiterOf<decltype((expression))>), resume,  \
                          (expression), unique)

#define CO2_AWAIT(expression)                                                          \
    CO2_DETAIL_AWAIT(static_cast<void>, expression, CO2_DETAIL_SUSPEND_POINT_ID)

#define CO2_AWAIT_SET(variable, expression)                                            \
    CO2_DETAIL_AWAIT((variable) =, expression, CO2_DETAIL_SUSPEND_POINT_ID)

// 表达式含 lambda 时 decltype 不可用，显式给出 awaitable 的类型。类型含逗号（模板实参）
// 时用括号包裹：CO2_AWAIT_AS((Awaitable<A, B>), e)。
//
// 给出的类型同时决定 awaiter 在帧里的形式：左值引用类型（T&）就地使用那个对象，与
// CO2_AWAIT 对左值表达式的默认行为相同；非引用类型（T）把它复制/移动进帧。左值所指的
// 对象活不过挂起点时——例如它属于表达式里的某个临时对象，*makeUnique() 这样——用后者
// 要一份副本。
#define CO2_AWAIT_AS(awaitable_type, expression)                                       \
    CO2_DETAIL_AWAIT_IMPL(                                                             \
        (::co2::detail::AwaiterFor<_co2_promise_type,                                  \
                                   CO2_DETAIL_PP_REMOVE_PARENS(awaitable_type)>),      \
        static_cast<void>, _co2_context.transform(expression),                         \
        CO2_DETAIL_SUSPEND_POINT_ID)

#define CO2_AWAIT_AS_SET(variable, awaitable_type, expression)                         \
    CO2_DETAIL_AWAIT_IMPL(                                                             \
        (::co2::detail::AwaiterFor<_co2_promise_type,                                  \
                                   CO2_DETAIL_PP_REMOVE_PARENS(awaitable_type)>),      \
        (variable) =, _co2_context.transform(expression), CO2_DETAIL_SUSPEND_POINT_ID)

// co_yield e ≡ co_await promise.yield_value(e)。
#define CO2_YIELD(...)                                                                 \
    CO2_DETAIL_AWAIT_UNTRANSFORMED(static_cast<void>,                                  \
                                   _co2_context.promise().yield_value(__VA_ARGS__),    \
                                   CO2_DETAIL_SUSPEND_POINT_ID)

#define CO2_DETAIL_RETURN_TOKENS(...) #__VA_ARGS__

// co_return [e]：return_void / return_value，然后离开协程体作用域，再 co_await
// final_suspend。用展开后记号的字符串长度判空，表达式末尾的函数式宏名不会被补上 ()。
// [stmt.return.coroutine]/2：co_return 之后是 goto final-suspend，体内
// 局部在 final_suspend 之前析构。用 goto 而不是 return：return 的操作数先于体内普通
// 局部的析构求值，enterFinalSuspend() 会先销毁帧局部、甚至释放整个帧，之后那些栈上的
// 局部才析构——顺序颠倒，引用帧局部的守卫会碰到已销毁/已释放的对象。goto 跳出所有
// 嵌套块，按正常顺序析构栈上的局部，然后在 CO2_END 的标签处进入 final_suspend。
#define CO2_RETURN(...)                                                                \
    do {                                                                               \
        _co2_context.returnTarget(                                                     \
            ::std::integral_constant<bool,                                             \
                sizeof(U"" CO2_DETAIL_RETURN_TOKENS(__VA_ARGS__)) ==                   \
                    sizeof(char32_t)>{},                                               \
            [](auto& _co2_promise) { _co2_promise.return_void(); })                    \
            .return_value(__VA_ARGS__);                                                \
        goto _co2_final_suspend;                                                       \
    } while (false)
