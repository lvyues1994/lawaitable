#pragma once

#include <cstddef>
#include <new>

#include "awaitable/core/contract.hpp"
#include "awaitable/core/detail/over_aligned.hpp"
#include "awaitable/exec/detail/thread_context.hpp"

namespace aw {
namespace detail {

// size 与 align 必须与释放时一致。不超过 max_align_t 时走线程局部回收缓存；
// 超对齐请求（align > max_align_t）旁路缓存，复用 core 的手工超对齐分配（C++14 兼容，F-27）。
inline void* recycling_allocate(mem_tag tag, std::size_t size,
                                std::size_t align = alignof(std::max_align_t)) {
    CO2_CONTRACT_CHECK(align != 0U && (align & (align - 1U)) == 0U);
    if (align > alignof(std::max_align_t)) {
        if (size > static_cast<std::size_t>(-1) - align - sizeof(void*)) throw std::bad_alloc{};
        void* const block = ::operator new(co2::detail::overAlignedBlockSize(size, align));
        return co2::detail::placeOverAligned(block, size, align);
    }
#if defined(AW_DISABLE_RECYCLING_ALLOCATOR)
    static_cast<void>(tag);
    return ::operator new(size);
#else
    if (thread_info* const info = thread_context::current_info())
        return info->allocate(tag, size, align);
    return thread_info::allocate_block(size);
#endif
}

inline void recycling_deallocate(mem_tag tag, void* pointer, std::size_t size,
                                 std::size_t align = alignof(std::max_align_t)) noexcept {
    if (pointer == nullptr) return;
    if (align > alignof(std::max_align_t)) {
        ::operator delete(co2::detail::overAlignedBlockOf(pointer));
        return;
    }
#if defined(AW_DISABLE_RECYCLING_ALLOCATOR)
    static_cast<void>(tag);
    static_cast<void>(size);
    ::operator delete(pointer);
#else
    if (thread_info* const info = thread_context::current_info()) {
        info->deallocate(tag, pointer, size);
        return;
    }
    ::operator delete(pointer);
#endif
}

} // namespace detail
} // namespace aw
