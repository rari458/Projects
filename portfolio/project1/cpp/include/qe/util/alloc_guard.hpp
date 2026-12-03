#pragma once

#include <cstdint>

namespace qe::util
{

namespace detail
{
void alloc_guard_enter(bool abort_on_violation) noexcept;
void alloc_guard_exit() noexcept;
uint64_t alloc_guard_violations() noexcept;
void alloc_guard_reset_violations() noexcept;
} // namespace detail

class ScopedZeroAllocGuard
{
public:
    explicit ScopedZeroAllocGuard(bool abort_on_violation = true) noexcept
    {
        detail::alloc_guard_reset_violations();
        detail::alloc_guard_enter(abort_on_violation);
    }

    ScopedZeroAllocGuard(const ScopedZeroAllocGuard&) = delete;
    ScopedZeroAllocGuard& operator=(const ScopedZeroAllocGuard&) = delete;

    ~ScopedZeroAllocGuard() noexcept { detail::alloc_guard_exit(); }

    [[nodiscard]] uint64_t violations() const noexcept { return detail::alloc_guard_violations(); }
};

} // namespace qe::util
