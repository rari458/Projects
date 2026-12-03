// cpp/include/qe/ipc/clock.hpp
#pragma once

#include <cstdint>
#include <ctime>

namespace qe::ipc
{

inline uint64_t monotonic_raw_ns() noexcept
{
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

} // namespace qe::ipc
