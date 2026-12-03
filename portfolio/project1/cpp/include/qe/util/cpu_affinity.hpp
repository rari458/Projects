#pragma once

#include <cerrno>
#include <cstring>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>

namespace qe::util
{

inline void pin_thread_to_core(int core_id)
{
    if (core_id < 0 || core_id >= CPU_SETSIZE)
    {
        throw std::invalid_argument("pin_thread_to_core: invalid core_id");
    }

    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(static_cast<size_t>(core_id), &cpuset);

    const int rc = ::pthread_setaffinity_np(::pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (rc != 0)
    {
        throw std::runtime_error("pin_thread_to_core failed: " + std::string(std::strerror(rc)));
    }
}

} // namespace qe::util
