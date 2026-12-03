#include "qe/util/alloc_guard.hpp"

#include <algorithm>
#include <cstdlib>
#include <new>

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define QE_UNDER_TSAN 1
#endif
#endif
#if !defined(QE_UNDER_TSAN) && defined(__SANITIZE_THREAD__)
#define QE_UNDER_TSAN 1
#endif

namespace
{

thread_local uint32_t g_guard_depth = 0;
thread_local uint64_t g_violations = 0;
thread_local bool g_abort_on_violation = true;

inline void check_hot_alloc() noexcept
{
    if (g_guard_depth > 0) [[unlikely]]
    {
        ++g_violations;
        if (g_abort_on_violation) std::abort();
    }
}

#if !defined(QE_UNDER_TSAN)
void* checked_malloc(std::size_t size) noexcept
{
    check_hot_alloc();
    return std::malloc(size == 0 ? 1 : size);
}

void* checked_aligned_malloc(std::size_t size, std::size_t align) noexcept
{
    check_hot_alloc();
    const std::size_t eff_align = std::max(align, sizeof(void*));
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, eff_align, size == 0 ? 1 : size) != 0) return nullptr;
    return ptr;
}
#endif

} // namespace

namespace qe::util::detail
{

void alloc_guard_enter(bool abort_on_violation) noexcept
{
    if (g_guard_depth == 0) g_abort_on_violation = abort_on_violation;
    ++g_guard_depth;
}

void alloc_guard_exit() noexcept
{
    if (g_guard_depth > 0) --g_guard_depth;
}

uint64_t alloc_guard_violations() noexcept { return g_violations; }
void alloc_guard_reset_violations() noexcept { g_violations = 0; }

} // namespace qe::util::detail

#if defined(QE_UNDER_TSAN)

extern "C" void __sanitizer_malloc_hook(const volatile void*, std::size_t)
{
    check_hot_alloc();
}

#else

void* operator new(std::size_t size)
{
    void* p = checked_malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return checked_malloc(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return checked_malloc(size); }

void* operator new(std::size_t size, std::align_val_t al)
{
    void* p = checked_aligned_malloc(size, static_cast<std::size_t>(al));
    if (!p) throw std::bad_alloc();
    return p;
}

void* operator new[](std::size_t size, std::align_val_t al) { return ::operator new(size, al); }

void* operator new(std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept
{
    return checked_aligned_malloc(size, static_cast<std::size_t>(al));
}

void* operator new[](std::size_t size, std::align_val_t al, const std::nothrow_t&) noexcept
{
    return checked_aligned_malloc(size, static_cast<std::size_t>(al));
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }

#endif
